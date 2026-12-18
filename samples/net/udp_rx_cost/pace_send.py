#!/usr/bin/env python3
# Copyright (c) 2026 Powersoft S.p.A.
# SPDX-License-Identifier: Apache-2.0
"""Smoothly-paced UDP sender speaking the iperf2/zperf datagram format.

Usage for udp_rx_cost (PC side):
  build: west build -b mimxrt1170_evk@B/mimxrt1176/cm7 samples/net/udp_rx_cost -- \
         -DEXTRA_CONF_FILE=best.conf -DEXTRA_DTC_OVERLAY_FILE=best-1if.overlay
  on the board: udp_rx start 5001
  on the PC:    python3 pace_send.py --dest <board IPv4> --port 5001 --size 64 --pps 60000 --duration 16

Why this exists: iperf 2.2.x "kalman" pacing emits
line-rate packet trains whose *instantaneous* rate overruns any small RX ring
regardless of the average -b setting. This sender enforces a fixed
inter-packet gap with a hybrid sleep/busy-wait, so the offered load is
genuinely smooth and the board's *sustained* capacity can be measured
separately from its *burst tolerance*.

The payload carries the zperf/iperf2 UDP header (big-endian): a non-negative
sequence id per data packet and a negative id as FIN, which makes the Zephyr
zperf server close the session and print its report on the console.

If the sender falls behind schedule by more than --reset-gap gaps, the
schedule is re-anchored instead of catching up with a burst (a catch-up burst
would defeat the whole point); the report counts those resets.
"""
import argparse
import socket
import struct
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dest", required=True)
    ap.add_argument("--port", type=int, default=5001)
    ap.add_argument("--size", type=int, default=1470)
    ap.add_argument("--pps", type=float, required=True)
    ap.add_argument("--duration", type=float, default=10.0)
    ap.add_argument("--bind", default=None, help="local source IP")
    ap.add_argument("--ttl", type=int, default=1, help="multicast TTL")
    ap.add_argument("--reset-gap", type=float, default=8.0,
                    help="re-anchor schedule when late by more than this many gaps")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if args.bind:
        sock.bind((args.bind, 0))
    if 224 <= int(args.dest.split(".")[0]) <= 239:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, args.ttl)
        if args.bind:
            sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF,
                            socket.inet_aton(args.bind))

    payload = bytearray(args.size)
    gap = 1.0 / args.pps
    total = int(args.pps * args.duration)

    late_max = 0.0
    resets = 0
    t0 = time.perf_counter()
    next_t = t0

    for seq in range(total):
        now = time.perf_counter()
        late = now - next_t
        if late > late_max:
            late_max = late
        if late > args.reset_gap * gap:
            next_t = now          # re-anchor: never burst to catch up
            resets += 1
        while now < next_t:
            if next_t - now > 0.0004:
                time.sleep(0.0002)
            now = time.perf_counter()
        wall = time.time()
        struct.pack_into("!IIII", payload, 0,
                         seq & 0x7FFFFFFF, int(wall),
                         int((wall % 1.0) * 1e6), 0)
        sock.sendto(payload, (args.dest, args.port))
        next_t += gap

    elapsed = time.perf_counter() - t0

    # FIN: negative id, repeated like iperf does so one loss cannot hang the
    # session report.
    fin_id = (-total) & 0xFFFFFFFF
    for _ in range(4):
        wall = time.time()
        struct.pack_into("!IIII", payload, 0,
                         fin_id, int(wall), int((wall % 1.0) * 1e6), 0)
        sock.sendto(payload, (args.dest, args.port))
        time.sleep(0.05)

    print(f"sent {total} x {args.size} B in {elapsed:.3f} s = "
          f"{total / elapsed:.0f} pps = "
          f"{total * args.size * 8 / elapsed / 1e6:.1f} Mbit/s payload | "
          f"max lateness {late_max * 1e3:.2f} ms, schedule resets {resets}")


if __name__ == "__main__":
    main()
