/*
 * Copyright (c) 2026 Powersoft S.p.A.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * UDP RX cost bench: a raw net_context receives UDP datagrams that a PC sends
 * at a fixed rate. The receive callback reads the iperf2 id of each datagram,
 * counts it and frees the packet: there is no socket layer, so the result is
 * the cost of the driver, the L2, the stack and the kernel for each frame.
 *
 * How the CPU cost is measured: a spinner thread at the lowest priority
 * counts loop turns. Every cycle that the receive path takes (interrupts,
 * work queue, RX threads, timer) is a cycle that the spinner does not get.
 * "udp_rx cal" measures the turns per second without traffic, "udp_rx run"
 * the turns in a window under traffic. Then:
 *
 *   cycles taken = (turns expected - turns counted) / turns per cycle
 *   cost of one frame = cycles taken / frames received in the window
 *
 * The thread runtime statistics are not used: on this architecture they are
 * updated at a thread switch only, so an interrupt is charged to the thread
 * that it interrupts, also to the idle thread (inferred from the kernel
 * source), and an idle-based busy share reads low at a low frame rate.
 *
 * "udp_rx burn" adds a known load (a timer that busy-waits a given number of
 * cycles at a given rate) to check the method: the cost per timer event must
 * grow by the same number of cycles as the busy wait.
 *
 * Datagram format: the iperf2 UDP header (id first, big endian). A negative
 * id is a FIN datagram; the next datagram starts again at id 0.
 */

#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/igmp.h>
#include <cmsis_core.h>

/* NOPs in each spinner turn: makes the turn counter wrap after about a
 * minute, not after a few seconds (windows must be shorter than a wrap).
 */
#define SPIN_INNER_NOPS 8U

K_THREAD_STACK_DEFINE(spin_stack, 512);
static struct k_thread spin_thread;
static volatile uint32_t spin_turns;

/* Turns per second without traffic, from "udp_rx cal" (0 = not measured) */
static uint64_t spin_turns_per_sec;

static struct net_context *rx_ctx;

/* Written by the receive callback only (one RX thread), read by the shell;
 * a torn read between two counters is acceptable for a bench.
 */
static volatile uint32_t rx_count; /* datagrams with an id >= 0 */
static volatile uint32_t rx_fin;   /* FIN datagrams (id < 0) */
static volatile uint32_t rx_lost;  /* sum of the id gaps */
static volatile uint32_t rx_ooo;   /* id lower than the next expected id */
static int32_t rx_next_id;

/* Counters of a bench patch of the ENET driver: zero without the patch */
__weak volatile uint32_t bench_enet_rx_irq;    /* RX interrupts */
__weak volatile uint32_t bench_enet_rx_runs;   /* RX work handler runs (wake-ups) */
__weak volatile uint32_t bench_enet_rx_frames; /* frames given to the stack */
__weak volatile uint32_t bench_enet_rx_nomem;  /* runs that stopped on -ENOMEM */

static struct k_timer burn_timer;
static volatile uint32_t burn_cycles;
static volatile uint32_t burn_events;

/** @brief One sample of all counters, taken with interrupts locked. */
struct rx_snap {
	int64_t ticks;
	uint32_t turns;
	uint32_t rx;
	uint32_t lost;
	uint32_t burns;
	uint32_t irq;
	uint32_t runs;
	uint32_t frames;
	uint32_t nomem;
};

/**
 * @brief Spinner thread: count turns forever at the lowest priority.
 */
static void spin_main(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		for (uint32_t i = 0U; i < SPIN_INNER_NOPS; i++) {
			__asm__ volatile("nop");
		}
		spin_turns++;
	}
}

/**
 * @brief Receive callback: read the iperf2 id, count, free the packet.
 *
 * The cursor of a UDP packet is at the start of the UDP payload.
 */
static void rx_recv_cb(struct net_context *context, struct net_pkt *pkt,
		       union net_ip_header *ip_hdr, union net_proto_header *proto_hdr, int status,
		       void *user_data)
{
	uint32_t raw_id;
	int32_t id;

	ARG_UNUSED(context);
	ARG_UNUSED(ip_hdr);
	ARG_UNUSED(proto_hdr);
	ARG_UNUSED(status);
	ARG_UNUSED(user_data);

	if (pkt == NULL) {
		return;
	}
	if (net_pkt_read_be32(pkt, &raw_id) != 0) {
		net_pkt_unref(pkt);
		return;
	}
	id = (int32_t)raw_id;
	if (id < 0) {
		rx_fin++;
		rx_next_id = 0;
		net_pkt_unref(pkt);
		return;
	}
	rx_count++;
	if (id > rx_next_id) {
		rx_lost += (uint32_t)(id - rx_next_id);
	} else if (id < rx_next_id) {
		rx_ooo++;
	}
	if (id >= rx_next_id) {
		rx_next_id = id + 1;
	}
	net_pkt_unref(pkt);
}

/**
 * @brief Timer callback of "udp_rx burn": busy-wait burn_cycles CPU cycles.
 */
static void burn_cb(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	uint32_t start = DWT->CYCCNT;

	while ((DWT->CYCCNT - start) < burn_cycles) {
	}
	burn_events++;
}

static void rx_snap_take(struct rx_snap *snap)
{
	unsigned int key = irq_lock();

	snap->ticks = k_uptime_ticks();
	snap->turns = spin_turns;
	snap->rx = rx_count;
	snap->lost = rx_lost;
	snap->burns = burn_events;
	snap->irq = bench_enet_rx_irq;
	snap->runs = bench_enet_rx_runs;
	snap->frames = bench_enet_rx_frames;
	snap->nomem = bench_enet_rx_nomem;
	irq_unlock(key);
}

/**
 * @brief Spinner turns per second in a window.
 *
 * @param a snapshot at the start of the window
 * @param b snapshot at the end of the window
 * @return turns per second
 */
static uint64_t window_turn_rate(const struct rx_snap *a, const struct rx_snap *b)
{
	uint64_t ticks = (uint64_t)(b->ticks - a->ticks);

	return (uint64_t)(b->turns - a->turns) * CONFIG_SYS_CLOCK_TICKS_PER_SEC / ticks;
}

/**
 * @brief "udp_rx cal <seconds>": spinner turns per second without traffic.
 */
static int cmd_cal(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	uint32_t sec = MAX(strtoul(argv[1], NULL, 10), 1UL);
	struct rx_snap a;
	struct rx_snap b;
	uint64_t cpu_hz = sys_clock_hw_cycles_per_sec();
	uint64_t rate;

	rx_snap_take(&a);
	k_sleep(K_SECONDS(sec));
	rx_snap_take(&b);
	rate = window_turn_rate(&a, &b);
	spin_turns_per_sec = rate;
	shell_print(sh, "cal %u s: %llu turns/s (%llu.%02llu cycles/turn), rx %u", sec, rate,
		    cpu_hz / rate, (cpu_hz * 100U / rate) % 100U, b.rx - a.rx);
	return 0;
}

/**
 * @brief "udp_rx run <seconds>": CPU cost of the traffic in a window.
 *
 * Prints the frames per second, the CPU share taken from the spinner and
 * the cycles per frame (and per burn event if a burn timer runs).
 */
static int cmd_run(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	uint32_t sec = MAX(strtoul(argv[1], NULL, 10), 1UL);
	uint64_t cpu_hz = sys_clock_hw_cycles_per_sec();
	struct rx_snap a;
	struct rx_snap b;
	uint64_t ticks;
	uint64_t expected;
	int64_t taken_turns;
	int64_t taken_cycles;
	uint32_t rx;
	uint32_t runs;

	if (spin_turns_per_sec == 0U) {
		shell_error(sh, "run \"udp_rx cal\" first");
		return -EINVAL;
	}
	rx_snap_take(&a);
	k_sleep(K_SECONDS(sec));
	rx_snap_take(&b);

	ticks = (uint64_t)(b.ticks - a.ticks);
	expected = spin_turns_per_sec * ticks / CONFIG_SYS_CLOCK_TICKS_PER_SEC;
	taken_turns = (int64_t)expected - (int64_t)(b.turns - a.turns);
	taken_cycles = taken_turns * (int64_t)cpu_hz / (int64_t)spin_turns_per_sec;
	rx = b.rx - a.rx;
	runs = b.runs - a.runs;

	/* Signed values: without traffic the taken share is noise around 0 */
	shell_print(sh, "run %u ms: rx %u = %llu/s, lost %u, taken %lld ppm of the CPU",
		    (uint32_t)k_ticks_to_ms_floor64(ticks), rx,
		    (uint64_t)rx * CONFIG_SYS_CLOCK_TICKS_PER_SEC / ticks, b.lost - a.lost,
		    taken_turns * 1000000 / (int64_t)expected);
	if (rx != 0U) {
		shell_print(sh, "cost %lld cycles/frame", taken_cycles / (int64_t)rx);
	}
	if (b.burns != a.burns) {
		uint32_t burns = b.burns - a.burns;

		shell_print(sh, "burn %u events, %lld cycles/event", burns,
			    taken_cycles / (int64_t)burns);
	}
	if (runs != 0U) {
		shell_print(sh, "driver irq %u runs %u frames %u nomem %u, frames/run %u.%02u",
			    b.irq - a.irq, runs, b.frames - a.frames, b.nomem - a.nomem,
			    (b.frames - a.frames) / runs,
			    ((b.frames - a.frames) * 100U / runs) % 100U);
	}
	return 0;
}

/**
 * @brief "udp_rx start <port> [group]": bind a UDP context and register the
 *        receive callback; with a group, join it on the default interface.
 */
static int cmd_start(const struct shell *sh, size_t argc, char **argv)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_addr.s_addr = NET_INADDR_ANY,
	};
	int ret;

	if (rx_ctx != NULL) {
		shell_error(sh, "already started");
		return -EBUSY;
	}
	if (argc > 2) {
		struct net_in_addr group;

		if ((net_addr_pton(NET_AF_INET, argv[2], &group) < 0) ||
		    !net_ipv4_is_addr_mcast(&group)) {
			shell_error(sh, "bad group %s", argv[2]);
			return -EINVAL;
		}
		ret = net_ipv4_igmp_join(net_if_get_default(), &group, NULL);
		if (ret < 0) {
			shell_error(sh, "join %d (needs CONFIG_NET_IPV4_IGMP)", ret);
			return ret;
		}
	}
	ret = net_context_get(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP, &rx_ctx);
	if (ret < 0) {
		shell_error(sh, "net_context_get %d", ret);
		rx_ctx = NULL;
		return ret;
	}
	addr.sin_port = net_htons((uint16_t)strtoul(argv[1], NULL, 10));
	ret = net_context_bind(rx_ctx, (struct net_sockaddr *)&addr, sizeof(addr));
	if (ret == 0) {
		ret = net_context_recv(rx_ctx, rx_recv_cb, K_NO_WAIT, NULL);
	}
	if (ret < 0) {
		shell_error(sh, "bind/recv %d", ret);
		(void)net_context_put(rx_ctx);
		rx_ctx = NULL;
		return ret;
	}
	shell_print(sh, "started on port %s%s%s", argv[1], (argc > 2) ? ", group " : "",
		    (argc > 2) ? argv[2] : "");
	return 0;
}

/**
 * @brief "udp_rx burn <cycles> <rate>": a timer that busy-waits <cycles> CPU
 *        cycles <rate> times per second (rate 0 stops it).
 */
static int cmd_burn(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	uint32_t rate = strtoul(argv[2], NULL, 10);

	k_timer_stop(&burn_timer);
	burn_cycles = strtoul(argv[1], NULL, 10);
	if (rate != 0U) {
		k_timeout_t period = K_USEC(USEC_PER_SEC / rate);

		k_timer_start(&burn_timer, period, period);
	}
	shell_print(sh, "burn %u cycles at %u/s", burn_cycles, rate);
	return 0;
}

/**
 * @brief "udp_rx stats": the counters since the boot.
 */
static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "rx %u fin %u lost %u ooo %u, cal %llu turns/s", rx_count, rx_fin,
		    rx_lost, rx_ooo, spin_turns_per_sec);
	shell_print(sh, "driver irq %u runs %u frames %u nomem %u", bench_enet_rx_irq,
		    bench_enet_rx_runs, bench_enet_rx_frames, bench_enet_rx_nomem);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(udp_rx_cmds,
	SHELL_CMD_ARG(start, NULL, "<port> [IPv4 multicast group]", cmd_start, 2, 1),
	SHELL_CMD_ARG(cal, NULL, "<seconds>: spinner rate without traffic", cmd_cal, 2, 0),
	SHELL_CMD_ARG(run, NULL, "<seconds>: CPU cost in a window", cmd_run, 2, 0),
	SHELL_CMD_ARG(burn, NULL, "<cycles> <rate, 0 = stop>: known test load", cmd_burn, 3, 0),
	SHELL_CMD_ARG(stats, NULL, "Counters since the boot", cmd_stats, 1, 0),
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(udp_rx, &udp_rx_cmds, "UDP RX cost bench", NULL);

int main(void)
{
	/* The burn timer measures its busy wait with the DWT cycle counter */
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	k_timer_init(&burn_timer, burn_cb, NULL);

	k_thread_create(&spin_thread, spin_stack, K_THREAD_STACK_SIZEOF(spin_stack), spin_main,
			NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&spin_thread, "spin");
	return 0;
}
