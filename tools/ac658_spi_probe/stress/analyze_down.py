#!/usr/bin/env python3
"""解析探针 stdout 里的下行。

每条形如:
    down mid=<id> len=<n>
    down_ts=<monotonic_ms> mid=<id> len=<n>
    <payload 一行，建议 seq,epoch_ms>

统计丢号、乱序、重复，以及 down_ts 间隔。
--live 时用本机墙上时钟减去载荷里的 epoch_ms，作为端到端延迟。
离线重放不要加 --live（那个时间戳是分析时刻，不是收包时刻）。
"""
import argparse
import calendar
import datetime
import sys
import time


def wall_to_ms(s):
    # down_wall=YYYY-MM-DD HH:MM:SS（板端 localtime；对时后按 UTC 解析与 epoch_ms 对齐）
    try:
        dt = datetime.datetime.strptime(s.strip(), "%Y-%m-%d %H:%M:%S")
        return int(calendar.timegm(dt.timetuple()) * 1000)
    except ValueError:
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--live", action="store_true")
    ap.add_argument("path", nargs="?", help="省略则读 stdin")
    args = ap.parse_args()
    fh = open(args.path, "r", errors="replace") if args.path else sys.stdin

    seqs = []
    arrivals = []
    delays = []
    pending = None
    pending_wall = None
    for raw in fh:
        line = raw.rstrip("\n")
        if line.startswith("down_wall="):
            rest = line[len("down_wall=") :]
            if " down_ts=" in rest:
                wall_s, tail = rest.split(" down_ts=", 1)
                pending_wall = wall_to_ms(wall_s)
                pending = int(tail.split()[0])
            continue
        if line.startswith("down_ts="):
            parts = {}
            for tok in line.split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    parts[k] = v
            if "down_ts" in parts:
                pending = int(parts["down_ts"])
            continue
        if pending is None or line.startswith("down ") or line.startswith("csq ") or line.startswith("urc "):
            continue
        if not line:
            pending = None
            continue
        seq = None
        epoch = None
        if "," in line:
            a, b = line.split(",", 1)
            if a.isdigit():
                seq = int(a)
            if b.isdigit():
                epoch = int(b)
        if seq is None:
            pending = None
            continue
        seqs.append(seq)
        arrivals.append(pending)
        if epoch is not None:
            if pending_wall is not None:
                delays.append(pending_wall - epoch)
            elif args.live:
                delays.append(int(time.time() * 1000) - epoch)
        pending = None
        pending_wall = None

    if not seqs:
        print("no seq payloads")
        return 1
    seen = {}
    dups = []
    reorder = []
    high = -1
    for s in seqs:
        seen[s] = seen.get(s, 0) + 1
        if seen[s] > 1:
            dups.append(s)
        if high >= 0 and s < high:
            reorder.append(s)
        high = max(high, s)
    lo, hi = min(seqs), max(seqs)
    missing = [i for i in range(lo, hi + 1) if i not in seen]
    gaps = [arrivals[i] - arrivals[i - 1] for i in range(1, len(arrivals))]
    def pct(xs, p):
        if not xs:
            return None
        ys = sorted(xs)
        return ys[min(len(ys) - 1, int(round((p / 100) * (len(ys) - 1))))]

    print("count=%d first=%d last=%d unique=%d" % (len(seqs), seqs[0], seqs[-1], len(seen)))
    print("missing=%d %s" % (len(missing), missing[:20]))
    print("dup=%d %s" % (len(dups), dups[:20]))
    print("reorder=%d %s" % (len(reorder), reorder[:20]))
    if gaps:
        print("inter_ms min=%d p50=%s p95=%s max=%d" % (min(gaps), pct(gaps, 50), pct(gaps, 95), max(gaps)))
    if delays:
        print("e2e_ms min=%d p50=%s p95=%s max=%d" % (min(delays), pct(delays, 50), pct(delays, 95), max(delays)))
    else:
        print("e2e_ms=n/a (pass --live while the probe is still printing)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
