#!/usr/bin/env python3
"""Read the on-target RTT microsecond histogram and derive p50 / p99 / max.

Bucket layout (must match BSP/Inc/app_can_test.h):
  bucket 0..15 : 64 us linear buckets covering [0, 1024) us
  bucket 16..30: edges 1280,1536,1792,2048,2560,3072,3584,4096,
                 5120,6144,8192,10240,12288,16384,24576 us
  bucket 31    : >= 24576 us

p50/p99 are reported as an estimated midpoint plus the containing bucket range
(the histogram is intentionally tiny; exact min/max are read from stats).

Example:
  python3 tools/hw/rtt_hist.py --port-a 4444 --port-b 4445
"""
import argparse
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gdb_target import (decode_stats, decode_tp_stats, decode_sys,
                        STATS_ADDR, TP_STATS_ADDR, SYS_ADDR, HIST_ADDR,
                        STATS_LEN, TP_STATS_LEN, SYS_LEN, HIST_BUCKETS)
from ocd_telnet import OCD

_PAT = re.compile(r"^0x[0-9a-fA-F]+:\s*(.*)$")


def _read(o, cmd, addr, width, n):
    out = o.cmd(f"{cmd} 0x{addr:08X} {n}")
    vals = []
    for line in out.replace("\x00", "\n").splitlines():
        m = _PAT.match(line.strip())
        if not m:
            continue
        for tok in m.group(1).split():
            try:
                vals.append(int(tok, 16))
            except ValueError:
                pass
    if len(vals) < n:
        raise RuntimeError(f"short {cmd} read {len(vals)}/{n} @0x{addr:08X}")
    return vals[:n]


def _mdw(o, addr, n):
    return _read(o, "mdw", addr, 4, n)


def _mdh(o, addr, n):
    return _read(o, "mdh", addr, 2, n)

_HI_EDGES = [1280, 1536, 1792, 2048, 2560, 3072, 3584, 4096, 5120,
             6144, 8192, 10240, 12288, 16384, 24576]


def bucket_range(i):
    """Return [lo, hi) in microseconds for bucket i (hi=None = open ended)."""
    if i < 16:
        return i * 64, (i + 1) * 64
    if i < 31:
        return _HI_EDGES[i - 16], _HI_EDGES[i - 15]
    return _HI_EDGES[-1], None


def percentile(hist, q):
    total = sum(hist)
    if total == 0:
        return None
    target = q * total
    acc = 0
    for i, n in enumerate(hist):
        acc += n
        if acc >= target:
            lo, hi = bucket_range(i)
            if hi is None:
                return {"bucket": i, "lo": lo, "hi": None, "est": lo}
            return {"bucket": i, "lo": lo, "hi": hi, "est": (lo + hi) / 2.0}
    return None


def board_report(name, ocd):
    hist = _mdh(ocd, HIST_ADDR, HIST_BUCKETS)
    st = decode_stats(_mdw(ocd, STATS_ADDR, STATS_LEN // 4))
    st.update(decode_tp_stats(_mdw(ocd, TP_STATS_ADDR, TP_STATS_LEN // 4)))
    st.update(decode_sys(_mdw(ocd, SYS_ADDR, SYS_LEN // 4)))
    total = sum(hist)
    out = {
        "board": name,
        "hist": hist,
        "samples_hist": total,
        "samples_stats": st["rtt_samples"],
        "min_us": st["rtt_us_min"],
        "max_us": st["rtt_us_max"],
        "p50": percentile(hist, 0.50),
        "p99": percentile(hist, 0.99),
        "bitrate": st["can_bitrate"],
        "stress_level": st["stress_level"],
    }
    return out


def fmt_pct(p):
    if p is None:
        return "n/a"
    hi = "inf" if p["hi"] is None else str(p["hi"])
    return f"~{p['est']:.0f}us (bucket {p['bucket']}: {p['lo']}..{hi})"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port-a", type=int, default=4444)
    ap.add_argument("--port-b", type=int, default=4445)
    ap.add_argument("--out", default="")
    a = ap.parse_args()

    oa, ob = OCD(a.port_a), OCD(a.port_b)
    reports = []
    try:
        for name, ocd in (("A", oa), ("B", ob)):
            rep = board_report(name, ocd)
            reports.append(rep)
            print(f"[{name}] samples(hist)={rep['samples_hist']} "
                  f"samples(stats)={rep['samples_stats']} "
                  f"min={rep['min_us']}us max={rep['max_us']}us "
                  f"p50={fmt_pct(rep['p50'])} p99={fmt_pct(rep['p99'])} "
                  f"bitrate={rep['bitrate']} level={rep['stress_level']}")
            for i, n in enumerate(rep["hist"]):
                if n:
                    lo, hi = bucket_range(i)
                    print(f"    bucket {i:2d} [{lo:>6}, {'inf' if hi is None else hi:>6}) us : {n}")
    finally:
        oa.close()
        ob.close()

    if a.out:
        Path(a.out).parent.mkdir(parents=True, exist_ok=True)
        Path(a.out).write_text(json.dumps(reports, indent=2))
        print(f"json -> {a.out}")


if __name__ == "__main__":
    main()
