#!/usr/bin/env python3
"""Analyse a dual-board sample CSV: measured frame rate, estimated bus load and
drop rates for the P1-R3 high-load stress runs.

The CSV is produced by tools/hw/sample.py. Counters are cumulative; this script
uses first/last row differences (same convention as docs/CAN_Experiment_Summary).

Bus-load estimate assumes one Classical CAN 2.0A 8-byte data frame:
  ~112 bit nominal (incl. 3-bit IFS) .. ~120 bit with typical bit stuffing.
Use --bits to override.

Example:
  python3 tools/hw/hl_analyze.py --csv docs/hw_verify/hl1_30pct.csv \
      --label "HL-1 ~30%"
"""
import argparse
import csv
import sys
from pathlib import Path

FIELDS = ["tx_ok", "ack_count", "rx_ok", "rx_valid", "hl_tx_frames",
          "rtt_samples", "rtt_pending_miss", "boff_count", "crc_err_count",
          "hb_timeout_count", "seq_gap_count", "seq_dup_or_ooo_count",
          "tx_dropped", "fifo_overrun_count", "rx_dropped", "tec", "rec",
          "link_state", "hb_timeout", "link_lost_count", "link_recover_count",
          "stress_level", "hl_active", "can_bitrate", "rtt_us_min",
          "rtt_us_max", "rtt_us_last"]


def load_csv(path):
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    out = {}
    for board in ("A", "B"):
        br = [r for r in rows if r.get("board") == board]
        out[board] = br
    return out


def num(row, key):
    try:
        return int(row[key])
    except (KeyError, ValueError, TypeError):
        return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv", required=True)
    ap.add_argument("--label", default="")
    ap.add_argument("--bits", type=int, default=112)
    ap.add_argument("--bitrate", type=int, default=500000)
    a = ap.parse_args()

    data = load_csv(a.csv)
    if len(data["A"]) < 2 or len(data["B"]) < 2:
        print("not enough samples", file=sys.stderr)
        return 2

    res = {}
    for board in ("A", "B"):
        first, last = data[board][0], data[board][-1]
        dt = float(last["t_s"]) - float(first["t_s"])
        d = {k: num(last, k) - num(first, k) for k in FIELDS
             if k not in ("link_state", "hb_timeout", "stress_level",
                          "hl_active", "can_bitrate", "rtt_us_min",
                          "rtt_us_max", "rtt_us_last")}
        d["dt"] = dt
        d["last"] = last
        res[board] = d

    dt_a = res["A"]["dt"]
    dt_b = res["B"]["dt"]
    if dt_a <= 0 or dt_b <= 0:
        print("bad time window", file=sys.stderr)
        return 2

    # 两板窗口可能相差一个采样点，用各自窗口换算成速率再比较，避免把
    # “采样窗口短 1 s”误算成丢帧。
    fps = res["A"]["tx_ok"] / dt_a + res["B"]["tx_ok"] / dt_b
    load = fps * a.bits / a.bitrate * 100.0
    load120 = fps * 120 / a.bitrate * 100.0

    req_rate = res["A"]["hl_tx_frames"] / dt_a
    rep_rate = res["B"]["rx_ok"] / dt_b
    ack_rate = res["A"]["ack_count"] / dt_a
    a2b_loss = max(0.0, (req_rate - rep_rate) / req_rate * 100.0) if req_rate else 0.0
    b2a_loss = max(0.0, (rep_rate - ack_rate) / rep_rate * 100.0) if rep_rate else 0.0

    print(f"== {a.label or a.csv} ==")
    print(f"window A={dt_a:.2f}s B={dt_b:.2f}s  "
          f"A.tx +{res['A']['tx_ok']}  B.tx +{res['B']['tx_ok']}  "
          f"measured={fps:.1f} frames/s")
    print(f"estimated bus load: {load:.1f}% @{a.bits}bit/frame, "
          f"{load120:.1f}% @120bit/frame (500 kbit/s base)")
    print(f"A->B: requests {req_rate:.1f}/s, B valid requests {rep_rate:.1f}/s, "
          f"loss={a2b_loss:.3f}%")
    print(f"B->A: replies ~{rep_rate:.1f}/s, A matched ACKs {ack_rate:.1f}/s, "
          f"loss={b2a_loss:.3f}%")
    for board in ("A", "B"):
        d = res[board]
        last = d["last"]
        print(f"[{board}] ack +{d['ack_count']} rx +{d['rx_ok']} "
              f"BOFF +{d['boff_count']} CrcErr +{d['crc_err_count']} "
              f"HbTO +{d['hb_timeout_count']} SeqGap +{d['seq_gap_count']} "
              f"SeqDup +{d['seq_dup_or_ooo_count']} TxDrop +{d['tx_dropped']} "
              f"FOVR +{d['fifo_overrun_count']} RxDrop +{d['rx_dropped']} "
              f"RTT miss +{d['rtt_pending_miss']} samples +{d['rtt_samples']}  "
              f"TEC={last['tec']} REC={last['rec']} Link={last['link_state']} "
              f"HbTO={last['hb_timeout']} LOST +{d['link_lost_count']} "
              f"RECOV +{d['link_recover_count']}  "
              f"RTTmin={last['rtt_us_min']}us max={last['rtt_us_max']}us last={last['rtt_us_last']}us")

    checks = [
        ("0 BOFF", res["A"]["boff_count"] == 0 and res["B"]["boff_count"] == 0),
        ("0 CrcErr", res["A"]["crc_err_count"] == 0 and res["B"]["crc_err_count"] == 0),
        ("0 HbTO", res["A"]["hb_timeout_count"] == 0 and res["B"]["hb_timeout_count"] == 0),
        ("0 SeqDup", res["A"]["seq_dup_or_ooo_count"] == 0 and
         res["B"]["seq_dup_or_ooo_count"] == 0),
    ]
    ok = all(v for _, v in checks)
    print("checks: " + ", ".join(f"{n}={'PASS' if v else 'FAIL'}" for n, v in checks))
    print(f"result: {'PASS' if ok else 'FAIL'} (drops exposed above; "
          f"see TxDrop/FOVR/SeqGap)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
