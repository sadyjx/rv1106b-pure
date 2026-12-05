#!/usr/bin/env python3
import glob
import os
import re
import sys

BJ_OFFSET = 8 * 3600  # board logs UTC; worker 表用北京时间 +8


def utc_to_bj(s):
    if not s:
        return ""
    return s  # logs already tagged bj= in runner; bench uses board TZ


def parse_up(path):
    d = {}
    if not os.path.isfile(path):
        return d
    for line in open(path, errors="replace"):
        if line.startswith("pubs="):
            m = re.search(r"pubs=(\d+) payload_bytes=(\d+)", line)
            if m:
                d["pubs"], d["bytes"] = int(m.group(1)), int(m.group(2))
        if "total_ms" in line and "p50=" in line:
            m = re.search(r"p50=(\S+) p95=(\S+)", line)
            if m:
                d["p50_ms"], d["p95_ms"] = m.group(1), m.group(2)
        if line.startswith("B/s"):
            m = re.search(r"p50=(\S+) p95=(\S+)", line)
            if m:
                d["bps_p50"], d["bps_p95"] = m.group(1), m.group(2)
        if "peak_tx_used=" in line:
            m = re.search(
                r"peak_tx_used=(\d+) peak_rx_used=(\d+) peak_rx_unsent=(\d+)", line
            )
            if m:
                d["ptx"], d["prx"], d["pru"] = m.groups()
        if "blk_ms avg=" in line:
            m = re.search(r"blk_ms avg=([\d.]+)", line)
            if m:
                d["blk_avg"] = m.group(1)
        if "bj_time" in line:
            d["bj"] = line.strip()
    return d


def parse_down(path):
    d = {}
    if not os.path.isfile(path):
        return d
    text = open(path, errors="replace").read()
    for k in ("count=", "missing=", "dup=", "reorder=", "e2e_ms"):
        if k in text:
            for line in text.splitlines():
                if line.startswith(k.split("=")[0] + "=") or line.startswith("e2e_ms"):
                    d.setdefault("lines", []).append(line)
    m = re.search(r"down_pub_sent=(\d+) payload_size=(\d+)", text)
    if m:
        sent, sz = int(m.group(1)), int(m.group(2))
        d["bps"] = f"{sent * sz // 60}"
        d["sent"] = str(sent)
        d["size"] = str(sz)
    return d


def sha_ok(out_dir, tag):
    p = os.path.join(out_dir, f"{tag}_recv_sha_parts.txt")
    if not os.path.isfile(p):
        p = glob.glob(os.path.join(out_dir, f"*{tag}*sha_parts.txt"))
        p = p[0] if p else ""
    if not p or not os.path.isfile(p):
        return ""
    for line in open(p):
        if "match_src" in line:
            return "OK" if "True" in line else "FAIL"
    return ""


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/ac658_matrix_logs"
    meta = open(os.path.join(out, "meta.txt")).read() if os.path.isfile(os.path.join(out, "meta.txt")) else ""
    print("=== AC658 BLK 对照矩阵汇总 ===")
    print(meta.strip())
    print("fw=0x25CDD8FB (658 未改)")
    print()
    rows = [
        ("上", "否", "1024", "up_whole_1024x30"),
        ("上", "否", "2048", "up_whole_2048x30"),
        ("上", "否", "4000", "up_whole_4000x30"),
        ("上", "是", "50KB/4000片 p300", "up_50k_p300x3"),
        ("上", "是", "50KB/4000片 p100", "up_50k_p100x3"),
        ("上", "是", "200KB/4000片 p500", "up_200k_p500x3"),
        ("下", "否", "256", "down_256_60s"),
        ("下", "否", "480", "down_480_60s"),
        ("下", "是", "1KB", "down_1k_60s"),
        ("下", "是", "4KB", "down_4k_60s"),
    ]
    print("|方向|分块|包长|B/s p50|单条/片 p50 p95 ms|丢乱重|peak_tx|peak_rx|SHA|备注|")
    print("|---|---|---|---|---|---|---|---|---|---|")
    for dir_, chunk, size, tag in rows:
        ap = os.path.join(out, f"{tag}_analysis.txt")
        u = parse_up(ap) if tag.startswith("up") else {}
        dn = parse_down(ap) if tag.startswith("down") else {}
        sha = sha_ok(out, tag) if "50k" in tag or "200k" in tag else ""
        if u:
            bps = u.get("bps_p50", "?")
            lat = f"{u.get('p50_ms','?')} {u.get('p95_ms','?')}"
            pk = f"{u.get('ptx','?')}/{u.get('prx','?')}"
            note = u.get("bj", "")[:60]
            if "blk_avg" in u:
                note += f" blk_avg={u['blk_avg']}ms"
        elif dn:
            bps = dn.get("bps", "?")
            lat = " ".join(dn.get("lines", [])[:2])
            pk = "见日志"
            note = f"sent={dn.get('sent','?')}"
        else:
            bps = lat = pk = note = "缺日志"
        print(
            f"|{dir_}|{chunk}|{size}|{bps}|{lat}|{dn.get('lines',['-'])[0] if dn else '0'}|{pk}|{sha}|{note}|"
        )


if __name__ == "__main__":
    main()
