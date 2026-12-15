/*
 * Copyright (c) 2026 Powersoft S.p.A.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * UDP TX cost bench: one thread sends UDP datagrams on a raw net_context as
 * fast as the stack takes them. When the CPU is 100 % busy (the "busy" value
 * that the stats command prints), the cost of one datagram in CPU cycles is
 * the CPU frequency divided by the datagrams per second.
 *
 * There is no socket layer and no pacing in the send loop, so the result is
 * the cost of the stack, the L2 and the driver for each datagram.
 *
 * Datagram format: the iperf2 UDP header (id, tv_sec, tv_usec, id2, big
 * endian) with zero time fields, the rest zero, so "iperf -s -u" on a PC counts
 * the datagrams. The time fields stay zero because reading and converting the
 * uptime for each datagram costs about 200 cycles, which is not stack cost.
 * At the end the thread sends 10 FIN datagrams (negative id).
 *
 * An optional rate (datagrams per second) paces the sender: each loop sends
 * the datagrams that are due since the start, then sleeps one tick. Use it to
 * count calls at a known rate; the cost measurement uses the maximum rate.
 */

#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <cmsis_core.h>

#define TX_MAX_LEN   1472U /* UDP payload of one full frame with MTU 1500 */
#define TX_HDR_LEN   16U   /* iperf2 UDP datagram header */
#define TX_FIN_COUNT 10U
#define TX_LOCAL_PORT 5002U

enum tx_mode {
	TX_MODE_SENDTO = 0,    /* unbound context, net_context_sendto() */
	TX_MODE_BOUND = 1,     /* bound to the interface address, net_context_sendto() */
	TX_MODE_CONNECTED = 2, /* bound and connected, net_context_send() */
};

K_THREAD_STACK_DEFINE(udp_tx_stack, 2048);
static struct k_thread udp_tx_thread;
static struct net_context *tx_ctx;
static struct net_sockaddr_in tx_dst;
static uint8_t __aligned(4) tx_buf[TX_MAX_LEN];

static uint32_t tx_len;
static enum tx_mode tx_mode;
static enum tx_mode tx_ctx_mode; /* mode of the open context */
static uint32_t tx_seconds;
static uint32_t tx_pps; /* 0 = maximum rate */

/* Written by the sender thread only, read by the shell */
static volatile bool tx_running;
static volatile uint32_t tx_sent;     /* datagrams that the stack accepted */
static volatile uint32_t tx_err;      /* send calls that returned an error */
static volatile int tx_last_err;
static volatile uint32_t tx_run_ms;   /* duration of the last run, FIN excluded */
static volatile uint32_t tx_run_sent; /* datagrams of the last run */
static volatile uint32_t tx_busy_pct10; /* CPU busy in the last run, 0.1 % units */

/**
 * @brief Send one datagram with the given iperf2 id and count the result.
 *
 * @param id iperf2 datagram id (negative for the FIN datagrams)
 */
static void tx_send_one(int32_t id)
{
	int ret;

	sys_put_be32((uint32_t)id, &tx_buf[0]);
	if (tx_ctx_mode == TX_MODE_CONNECTED) {
		ret = net_context_send(tx_ctx, tx_buf, tx_len, NULL, K_FOREVER, NULL);
	} else {
		ret = net_context_sendto(tx_ctx, tx_buf, tx_len,
					 (const struct net_sockaddr *)&tx_dst, sizeof(tx_dst),
					 NULL, K_FOREVER, NULL);
	}
	if (ret < 0) {
		tx_err++;
		tx_last_err = ret;
		return;
	}
	tx_sent++;
}

/**
 * @brief CPU busy share between two CPU stats samples, in 0.1 % units.
 *
 * @param before CPU stats at the start of the run
 * @param after CPU stats at the end of the run
 * @return busy share, or 0 if no time passed
 */
static uint32_t tx_busy_share(const k_thread_runtime_stats_t *before,
			      const k_thread_runtime_stats_t *after)
{
	uint64_t all = after->execution_cycles - before->execution_cycles;
	uint64_t idle = after->idle_cycles - before->idle_cycles;

	if (all == 0U) {
		return 0U;
	}
	return (uint32_t)(((all - idle) * 1000U) / all);
}

/**
 * @brief Sender thread: send for tx_seconds at the maximum rate, then the FIN
 *        datagrams.
 */
static void tx_main(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_thread_runtime_stats_t before;
	k_thread_runtime_stats_t after;
	int64_t length = k_ms_to_ticks_ceil64((uint64_t)tx_seconds * MSEC_PER_SEC);
	uint32_t sent_before = tx_sent;
	int32_t id = 0;
	int64_t start;

	(void)k_thread_runtime_stats_cpu_get(0, &before);
	start = k_uptime_ticks();
	while ((k_uptime_ticks() - start) < length) {
		if (tx_pps == 0U) {
			tx_send_one(id);
			id++;
			continue;
		}
		uint64_t elapsed_us = k_ticks_to_us_floor64(k_uptime_ticks() - start);
		uint64_t due = elapsed_us * tx_pps / USEC_PER_SEC;

		while ((uint64_t)id < due) {
			tx_send_one(id);
			id++;
		}
		k_sleep(K_TICKS(1));
	}
	tx_run_ms = (uint32_t)k_ticks_to_ms_floor64(k_uptime_ticks() - start);
	(void)k_thread_runtime_stats_cpu_get(0, &after);
	tx_run_sent = tx_sent - sent_before;
	tx_busy_pct10 = tx_busy_share(&before, &after);

	for (uint32_t i = 0U; i < TX_FIN_COUNT; i++) {
		tx_send_one(-id);
		k_msleep(10);
	}
	tx_running = false;
}

/**
 * @brief Open a new context in tx_mode. The bound modes use the IPv4 address
 *        of the default interface and port TX_LOCAL_PORT.
 *
 * @param sh shell for the error messages
 * @return 0 on success, a negative errno otherwise
 */
static int tx_open(const struct shell *sh)
{
	struct net_sockaddr_in local = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(TX_LOCAL_PORT),
	};
	struct net_in_addr *addr;
	int ret;

	if (tx_ctx != NULL) {
		(void)net_context_put(tx_ctx);
		tx_ctx = NULL;
	}
	ret = net_context_get(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP, &tx_ctx);
	if (ret < 0) {
		shell_error(sh, "net_context_get %d", ret);
		tx_ctx = NULL;
		return ret;
	}
	tx_ctx_mode = tx_mode;
	if (tx_mode == TX_MODE_SENDTO) {
		return 0;
	}
	addr = net_if_ipv4_get_global_addr(net_if_get_default(), NET_ADDR_PREFERRED);
	if (addr == NULL) {
		shell_error(sh, "no IPv4 address");
		return -ENOENT;
	}
	local.sin_addr = *addr;
	ret = net_context_bind(tx_ctx, (struct net_sockaddr *)&local, sizeof(local));
	if ((ret == 0) && (tx_mode == TX_MODE_CONNECTED)) {
		ret = net_context_connect(tx_ctx, (struct net_sockaddr *)&tx_dst, sizeof(tx_dst),
					  NULL, K_NO_WAIT, NULL);
	}
	if (ret < 0) {
		shell_error(sh, "bind/connect %d", ret);
	}
	return ret;
}

/**
 * @brief "udp_tx start <ip> <port> <payload bytes> <seconds> [pps]".
 */
static int cmd_start(const struct shell *sh, size_t argc, char **argv)
{
	int ret;

	if (tx_running) {
		shell_error(sh, "already running");
		return -EBUSY;
	}
	tx_dst.sin_family = NET_AF_INET;
	tx_dst.sin_port = net_htons((uint16_t)strtoul(argv[2], NULL, 10));
	if (net_addr_pton(NET_AF_INET, argv[1], &tx_dst.sin_addr) < 0) {
		shell_error(sh, "bad address %s", argv[1]);
		return -EINVAL;
	}
	tx_len = CLAMP(strtoul(argv[3], NULL, 10), TX_HDR_LEN, TX_MAX_LEN);
	tx_seconds = strtoul(argv[4], NULL, 10);
	tx_pps = (argc > 5) ? strtoul(argv[5], NULL, 10) : 0U;

	/* A connected context keeps its destination, so open it again each time */
	if ((tx_ctx == NULL) || (tx_ctx_mode != tx_mode) || (tx_mode == TX_MODE_CONNECTED)) {
		ret = tx_open(sh);
		if (ret < 0) {
			return ret;
		}
	}
	tx_running = true;
	k_thread_create(&udp_tx_thread, udp_tx_stack, K_THREAD_STACK_SIZEOF(udp_tx_stack), tx_main, NULL,
			NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(&udp_tx_thread, "udp_tx");
	shell_print(sh, "started: mode %d, %u B, %u s, %u pps (0 = max)", (int)tx_mode, tx_len,
		    tx_seconds, tx_pps);
	return 0;
}

/**
 * @brief "udp_tx stats": counters and the result of the last run.
 */
static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	uint32_t pps = (tx_run_ms != 0U) ? (uint32_t)((uint64_t)tx_run_sent * 1000U / tx_run_ms)
					 : 0U;

	shell_print(sh, "sent %u err %u last %d running %u", tx_sent, tx_err, tx_last_err,
		    tx_running ? 1U : 0U);
	shell_print(sh, "last run: %u datagrams in %u ms = %u/s, busy %u.%u %%", tx_run_sent,
		    tx_run_ms, pps, tx_busy_pct10 / 10U, tx_busy_pct10 % 10U);
	return 0;
}

/**
 * @brief "udp_tx mode <0|1|2>": context mode of the next start.
 */
static int cmd_mode(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	tx_mode = (enum tx_mode)MIN(strtoul(argv[1], NULL, 10), (unsigned long)TX_MODE_CONNECTED);
	shell_print(sh, "mode %d", (int)tx_mode);
	return 0;
}

static struct k_mutex mtx_test;
static struct k_mutex mtx_held[8];

/**
 * @brief "udp_tx mtx <pairs> <held>": CPU cycles of one uncontended k_mutex
 *        lock/unlock pair while the thread holds <held> other mutexes (0..8).
 *
 * Interrupts are locked during the loop, so only the mutex code is counted.
 * The DWT cycle counter of the Cortex-M core counts CPU cycles; the image does
 * not start it by itself.
 */
static int cmd_mtx(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	uint32_t pairs = MAX(strtoul(argv[1], NULL, 10), 1UL);
	uint32_t held = MIN(strtoul(argv[2], NULL, 10), ARRAY_SIZE(mtx_held));
	uint32_t t0;
	uint32_t t1;
	unsigned int key;

	k_mutex_init(&mtx_test);
	for (uint32_t i = 0U; i < held; i++) {
		k_mutex_init(&mtx_held[i]);
		(void)k_mutex_lock(&mtx_held[i], K_FOREVER);
	}
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	key = irq_lock();
	t0 = DWT->CYCCNT;
	for (uint32_t i = 0U; i < pairs; i++) {
		(void)k_mutex_lock(&mtx_test, K_FOREVER);
		(void)k_mutex_unlock(&mtx_test);
	}
	t1 = DWT->CYCCNT;
	irq_unlock(key);
	for (uint32_t i = held; i > 0U; i--) {
		(void)k_mutex_unlock(&mtx_held[i - 1U]);
	}
	shell_print(sh, "mtx held %u: %u cycles per lock/unlock pair", held,
		    (t1 - t0) / pairs);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(udp_tx_cmds,
	SHELL_CMD_ARG(start, NULL, "<ip> <port> <payload bytes> <seconds> [pps, 0 = max]",
		      cmd_start, 5, 1),
	SHELL_CMD_ARG(stats, NULL, "Counters and result of the last run", cmd_stats, 1, 0),
	SHELL_CMD_ARG(mode, NULL, "<0 sendto | 1 bound | 2 connected>", cmd_mode, 2, 0),
	SHELL_CMD_ARG(mtx, NULL, "<pairs> <held mutexes>", cmd_mtx, 3, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(udp_tx, &udp_tx_cmds, "UDP TX cost bench", NULL);

int main(void)
{
	return 0;
}
