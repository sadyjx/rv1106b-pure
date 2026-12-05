#!/usr/bin/env python3
"""Classify missing downlink seq: network vs transport vs parse."""
import re
import sys
from pathlib import Path


def load_ints(path: Path) -> list[int]:
    out: list[int] = []
    if not path.exists():
        return out
    for line in path.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        out.append(int(line.split(",")[0]))
    return out


def urc_count(raw: bytes) -> int:
    return raw.count(b'+MQTTURC: "publish"')


def seq_in_raw(raw: bytes, seq: int) -> bool:
    # Payload fragment in URC: ...,254,254,B,<seq>,
    pat = f"B,{seq},".encode()
    return pat in raw


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: analyze_down_loss.py <round_dir>", file=sys.stderr)
        return 2
    d = Path(sys.argv[1])
    pub = load_ints(d / "pub_seq.log")
    host = load_ints(d / "host_seq.log")
    raw_path = d / "host_raw.bin"
    raw = raw_path.read_bytes() if raw_path.exists() else b""
    summary = (d / "probe.log").read_text(errors="replace")

    pub_set = set(pub)
    host_set = set(host)
    missing_host = sorted(pub_set - host_set)
    extra_host = sorted(host_set - pub_set)

    bench: dict[str, str] = {}
    m = re.search(
        r"mqtt_down_bench_summary .* rx=(\d+) loss_gaps=(\d+) .* last_seq=(\d+).* blk_dn_crc=(\d+) .* retries=(\d+)",
        summary,
    )
    if m:
        bench = dict(zip(["rx", "loss_gaps", "last_seq", "blk_dn_crc", "retries"], m.groups()))
    else:
        m2 = re.search(
            r"mqtt_updown_combo_summary .* down_rx=(\d+) down_loss_gaps=(\d+) .* blk_dn_crc=(\d+) .* retries=(\d+)",
            summary,
        )
        if m2:
            bench = dict(zip(["rx", "loss_gaps", "blk_dn_crc", "retries"], m2.groups()))
            bench["last_seq"] = "?"

    def status_rx_drop(block: str) -> tuple[int, int]:
        m2 = re.search(r"size=\d+ crc=(\d+) fmt=\d+ rx_drop=(\d+)", block)
        if not m2:
            return -1, -1
        return int(m2.group(2)), int(m2.group(1))

    def slice_status(tag: str) -> str:
        i = summary.find(f"loss_loc status_{tag}\n")
        if i < 0:
            return ""
        return summary[i : i + 800]

    sb, eb = status_rx_drop(slice_status("begin")), status_rx_drop(slice_status("end"))
    dr = eb[0] - sb[0] if sb[0] >= 0 and eb[0] >= 0 else -1
    ec = eb[1] - sb[1] if sb[1] >= 0 and eb[1] >= 0 else -1

    print(f"round={d.name}")
    print(f"pub_n={len(pub)} host_parsed_n={len(host)} urc_in_raw={urc_count(raw)} raw_bytes={len(raw)}")
    if bench:
        print(f"bench_rx={bench['rx']} loss_gaps={bench['loss_gaps']} last_seq={bench['last_seq']} "
              f"blk_dn_crc={bench['blk_dn_crc']} retries={bench['retries']}")
    print(f"delta_rx_drop={dr} delta_err_crc={ec}")
    print(f"missing_on_host={len(missing_host)} extra_on_host={len(extra_host)}")

    verdicts: dict[str, str] = {}
    for seq in missing_host[:50]:
        if not seq_in_raw(raw, seq):
            verdicts[str(seq)] = "网络丢"
        else:
            verdicts[str(seq)] = "我们传丢(解析)"
    if len(missing_host) > 50:
        print(f"... trunc missing list, total {len(missing_host)}")

    for seq, v in sorted(verdicts.items(), key=lambda x: int(x[0])):
        in_raw = seq_in_raw(raw, int(seq))
        print(f"  seq={seq} verdict={v} in_raw={in_raw}")

    if dr > 0:
        print(f"note: 658 rx_drop +{dr} during round -> likely ring overflow on UART path")
    if not missing_host and bench.get("loss_gaps", "0") != "0":
        print("note: loss_gaps>0 but host_seq matches pub; check non-B payloads or seq log timing")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
