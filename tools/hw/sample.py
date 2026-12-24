#!/usr/bin/env python3
"""Dual-board non-intrusive sampler for can_menu g_can_test_stats over OpenOCD telnet.

Example:
  python3 tools/hw/sample.py --duration 60 --interval 1 --out docs/hw_verify/t1.csv
"""
import argparse
import csv
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gdb_target import (decode_stats, decode_tp_stats, decode_sys,
                        STATS_ADDR, TP_STATS_ADDR, SYS_ADDR,
                        STATS_LEN, TP_STATS_LEN, SYS_LEN)
from ocd_telnet import OCD

NWORDS = STATS_LEN // 4
TP_NWORDS = TP_STATS_LEN // 4

KEY = ["state", "init_status", "node_role", "link_state", "tx_ok", "tx_error",
       "rx_ok", "rx_valid", "ack_count", "timeout_count", "tec", "rec", "bus_off",
       "fifo_overrun_count", "rx_dropped",
       "link_lost_count", "link_recover_count", "ep_count", "ew_count",
       "boff_count", "boff_recover_us", "tx_dropped", "tx_queue_peak",
       "rtt_us_last", "rtt_us_min", "rtt_us_max", "seq_gap_count",
       "seq_dup_or_ooo_count", "test_mode", "reply_suppress",
       "reply_suppressed_count", "last_seq", "peer_rec",
       "crc_err_count", "roll_err_count", "hb_rx_ok", "hb_tx_ok",
       "hb_timeout_count", "hb_recover_count", "inject_count",
       "hb_timeout", "hb_pause", "inject_enable",
       "tp_tx_ok", "tp_rx_ok", "tp_tx_fail", "tp_crc_err_count",
       "tp_seq_err_count", "tp_timeout_count", "tp_tx_timeout_count",
       "tp_abort_count", "tp_drop_cf_count", "tp_corrupt_count",
       "tp_fc_tx_fail", "tp_elapsed_ms", "tp_tx_state", "tp_rx_state",
       "tp_inject", "tp_run_done",
       # P1-R3
       "can_bitrate", "rtt_samples", "hl_tx_frames", "rtt_pending_miss",
       "stress_level", "hl_active", "rst_iwdg", "clk_degraded",
       "reset_cause", "crash_active", "iwdg_enabled"]


def _mdw_words(ocd, addr, nwords):
    out = ocd.cmd(f"mdw 0x{addr:08X} {nwords}")
    words = []
    for line in out.replace("\x00", "\n").splitlines():
        m = re.match(r"^0x[0-9a-fA-F]+:\s*(.*)$", line.strip())
        if not m:
            continue
        for tok in m.group(1).split():
            try:
                words.append(int(tok, 16))
            except ValueError:
                pass
    if len(words) < nwords:
        raise RuntimeError(f"short read {len(words)}/{nwords} @0x{addr:08X}: {out!r}")
    return words[:nwords]


def read_stats(ocd):
    st = decode_stats(_mdw_words(ocd, STATS_ADDR, NWORDS))
    st.update(decode_tp_stats(_mdw_words(ocd, TP_STATS_ADDR, TP_NWORDS)))
    st.update(decode_sys(_mdw_words(ocd, SYS_ADDR, SYS_LEN // 4)))
    return st


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port-a", type=int, default=4444)
    ap.add_argument("--port-b", type=int, default=4445)
    ap.add_argument("--duration", type=float, default=60.0)
    ap.add_argument("--interval", type=float, default=1.0)
    ap.add_argument("--out", default="docs/hw_verify/sample.csv")
    ap.add_argument("--label", default="")
    a = ap.parse_args()

    oa, ob = OCD(a.port_a), OCD(a.port_b)

    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    rows = []
    t_start = time.time()
    fields = ["t_s", "board"] + KEY
    try:
        while True:
            t = time.time() - t_start
            if t > a.duration:
                break
            for board, ocd in (("A", oa), ("B", ob)):
                try:
                    st = read_stats(ocd)
                except Exception as exc:  # keep sampling on transient error
                    print(f"WARN {board} t={t:.1f}: {exc}", file=sys.stderr)
                    continue
                rows.append({"t_s": round(t, 3), "board": board,
                             **{k: st.get(k, "") for k in KEY}})
            time.sleep(max(0.0, a.interval - 0.05))
    finally:
        oa.close()
        ob.close()

    with open(a.out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)

    print(f"label={a.label} samples={len(rows)} file={a.out}")
    for board in ("A", "B"):
        br = [r for r in rows if r["board"] == board]
        if len(br) < 2:
            continue
        first, last = br[0], br[-1]
        dt = last["t_s"] - first["t_s"]
        print(f"[{board}] t={dt:.1f}s  "
              f"ack +{last['ack_count']-first['ack_count']}  "
              f"tx +{last['tx_ok']-first['tx_ok']}  "
              f"rx +{last['rx_ok']-first['rx_ok']}  "
              f"TO +{last['timeout_count']-first['timeout_count']}  "
              f"LOST +{last['link_lost_count']-first['link_lost_count']}  "
              f"EP +{last['ep_count']-first['ep_count']}  "
              f"BOFF +{last['boff_count']-first['boff_count']}  "
              f"FOVR +{last['fifo_overrun_count']-first['fifo_overrun_count']}  "
              f"RxDrop +{last['rx_dropped']-first['rx_dropped']}  "
              f"TxDrop +{last['tx_dropped']-first['tx_dropped']}  "
              f"SeqGap +{last['seq_gap_count']-first['seq_gap_count']}  "
              f"SeqDup +{last['seq_dup_or_ooo_count']-first['seq_dup_or_ooo_count']}  "
              f"CrcErr +{last['crc_err_count']-first['crc_err_count']}  "
              f"RollErr +{last['roll_err_count']-first['roll_err_count']}  "
              f"TpTxOK +{last['tp_tx_ok']-first['tp_tx_ok']}  "
              f"TpRxOK +{last['tp_rx_ok']-first['tp_rx_ok']}  "
              f"TpTO +{last['tp_timeout_count']-first['tp_timeout_count']}  "
              f"TpCrcErr +{last['tp_crc_err_count']-first['tp_crc_err_count']}  "
              f"TpSeqErr +{last['tp_seq_err_count']-first['tp_seq_err_count']}  "
              f"TpDrop +{last['tp_drop_cf_count']-first['tp_drop_cf_count']}  "
              f"TpCorrupt +{last['tp_corrupt_count']-first['tp_corrupt_count']}  "
              f"TpElapsed={last['tp_elapsed_ms']}ms  "
              f"HbTO +{last['hb_timeout_count']-first['hb_timeout_count']}  "
              f"HbRx +{last['hb_rx_ok']-first['hb_rx_ok']}  "
              f"RTT last={last['rtt_us_last']} min={last['rtt_us_min']} max={last['rtt_us_max']}  "
              f"TEC={last['tec']} REC={last['rec']} Link={last['link_state']}  "
              f"BR={last['can_bitrate']} Lvl={last['stress_level']} "
              f"HLframes +{last['hl_tx_frames']-first['hl_tx_frames']} "
              f"RTTn +{last['rtt_samples']-first['rtt_samples']} "
              f"PMiss +{last['rtt_pending_miss']-first['rtt_pending_miss']} "
              f"Rst={last['reset_cause']} IWDG={last['iwdg_enabled']}")


if __name__ == "__main__":
    main()
