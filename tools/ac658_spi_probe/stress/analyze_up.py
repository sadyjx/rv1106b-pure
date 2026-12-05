#!/usr/bin/env python3
"""从探针 stderr/合并日志解析 pub_timing 与 status_peak / bench 摘要。"""
import argparse
import re
import sys

PUB = re.compile(
    r"pub_timing bytes=(\d+) at_to_prompt_ms=(\d+) blk_ms=(\d+) wait_tx_ms=(\d+) "
    r"ack_ms=(\d+) total_ms=(\d+) blk=(\d)"
)
PEAK = re.compile(r"status_peak tx_used=(\d+) rx_used=(\d+) rx_unsent=(\d+)")
BENCH = re.compile(
    r"bench_up size=(\d+) count=(\d+) ok=(\d+) peak_tx_used=(\d+) peak_rx_used=(\d+) peak_rx_unsent=(\d+)"
)
BJ = re.compile(r"bj_time (\S+) (.+)")


def pct(xs, p):
    if not xs:
        return None
    ys = sorted(xs)
    return ys[min(len(ys) - 1, int(round((p / 100) * (len(ys) - 1))))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("path", nargs="?", help="log file; default stdin")
    args = ap.parse_args()
    fh = open(args.path, "r", errors="replace") if args.path else sys.stdin
    totals = []
    blks = []
    waits = []
    acks = []
    bytes_list = []
    peak_tx = peak_rx = peak_un = 0
    bj = {}
    bench = None
    for line in fh:
        m = PUB.search(line)
        if m:
            b, _ap, blk, wt, ack, tot, _blkf = m.groups()
            bytes_list.append(int(b))
            blks.append(int(blk))
            waits.append(int(wt))
            acks.append(int(ack))
            totals.append(int(tot))
            continue
        m = PEAK.search(line)
        if m:
            peak_tx = max(peak_tx, int(m.group(1)))
            peak_rx = max(peak_rx, int(m.group(2)))
            peak_un = max(peak_un, int(m.group(3)))
            continue
        m = BENCH.search(line)
        if m:
            bench = m.groups()
            continue
        m = BJ.search(line)
        if m:
            bj[m.group(1)] = m.group(2)

    if not totals:
        print("no pub_timing lines")
        return 1
    n = len(totals)
    b = bytes_list[0] if bytes_list else 0
    thr = [bytes_list[i] * 1000.0 / totals[i] for i in range(n) if totals[i] > 0]
    print("pubs=%d payload_bytes=%d" % (n, b))
    print(
        "total_ms min=%d p50=%s p95=%s max=%d"
        % (min(totals), pct(totals, 50), pct(totals, 95), max(totals))
    )
    if thr:
        print("B/s p50=%.1f p95=%.1f max=%.1f" % (pct(thr, 50), pct(thr, 95), max(thr)))
    print(
        "blk_ms avg=%.1f wait_tx_ms avg=%.1f ack_ms avg=%.1f"
        % (sum(blks) / len(blks), sum(waits) / len(waits), sum(acks) / len(acks))
    )
    print("peak_tx_used=%d peak_rx_used=%d peak_rx_unsent=%d" % (peak_tx, peak_rx, peak_un))
    if bj:
        print("bj_time %s" % bj)
    if bench:
        print("bench_line size=%s count=%s ok=%s peaks=%s,%s,%s" % bench)
    return 0


if __name__ == "__main__":
    sys.exit(main())
