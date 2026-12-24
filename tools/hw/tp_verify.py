#!/usr/bin/env python3
"""E8 CAN-TP board verification runner (non-halting SWD sampling).

Modes:
  tp1     : clean 1000 x 32 B run, no injection
  tp2     : clean run + N x TpDropCF (middle CF dropped, receiver timeout)
  tp3     : clean run + N x TpCorrupt (1 payload bit flipped, CRC reject)
  regress : switch both boards back to an existing mode and sample

The receiver (B) is always switched to CAN_TP before the sender (A), so the
1000-transfer counter starts from a clean state with no setup timeouts.
"""
import argparse
import csv
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ocd_telnet import OCD
from sample import read_stats, KEY
from menu_action import set_test_mode_abs, test_mode, tp_inject


def both(oa, ob):
    return read_stats(oa), read_stats(ob)


def switch_mode(oa, ob, mode):
    """Menu-driven mode switch. Monitor page is entered on demand."""
    set_test_mode_abs(oa, mode)
    set_test_mode_abs(ob, mode)
    time.sleep(0.3)
    return test_mode(oa), test_mode(ob)


def clean_start(oa, ob):
    """Reset both to PingPong, put B in CAN_TP first, then start A."""
    switch_mode(oa, ob, 0)
    time.sleep(0.4)
    set_test_mode_abs(ob, 4)
    time.sleep(0.3)
    if test_mode(ob) != 4:
        raise RuntimeError(f"B failed to enter CAN_TP (mode={test_mode(ob)})")
    set_test_mode_abs(oa, 4)
    if test_mode(oa) != 4:
        raise RuntimeError(f"A failed to enter CAN_TP (mode={test_mode(oa)})")


def wait_counter(ocd, key, baseline, timeout=2.0, interval=0.05):
    deadline = time.time() + timeout
    while time.time() < deadline:
        st = read_stats(ocd)
        if st[key] > baseline:
            return st
        time.sleep(interval)
    return read_stats(ocd)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["tp1", "tp2", "tp3", "regress"], required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--duration", type=float, default=8.0)
    ap.add_argument("--interval", type=float, default=0.1)
    ap.add_argument("--inject", type=int, default=3, help="number of injections (tp2/tp3)")
    ap.add_argument("--spacing", type=float, default=0.35, help="seconds between injections")
    ap.add_argument("--regress-mode", type=int, default=0,
                    help="0=PingPong 1=DlcScan 2=ExtId 3=Stress for --mode regress")
    a = ap.parse_args()

    oa, ob = OCD(4444), OCD(4445)
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    rows = []
    events = []
    fields = ["t_s", "board"] + KEY
    t0 = time.time()

    def sample():
        sa, sb = both(oa, ob)
        t = round(time.time() - t0, 3)
        rows.append({"t_s": t, "board": "A", **{k: sa.get(k, "") for k in KEY}})
        rows.append({"t_s": t, "board": "B", **{k: sb.get(k, "") for k in KEY}})
        return sa, sb

    try:
        if a.mode == "regress":
            # Park A in CAN_TP first so no business frames reach B while B
            # switches; then B -> target, then A -> target.  This avoids the
            # pre-existing mode-switch sequence-baseline transient.
            set_test_mode_abs(oa, 4)
            time.sleep(0.3)
            if test_mode(ob) == a.regress_mode:
                # Same-value re-selection may not invoke the firmware enum
                # callback; force a real transition so stats/baselines reset.
                set_test_mode_abs(ob, 0 if a.regress_mode != 0 else 1)
                time.sleep(0.3)
            set_test_mode_abs(ob, a.regress_mode)
            time.sleep(0.3)
            set_test_mode_abs(oa, a.regress_mode)
            time.sleep(0.3)
            print("switch ->", test_mode(oa), test_mode(ob))
            while time.time() - t0 < a.duration:
                sample()
                time.sleep(a.interval)
        else:
            clean_start(oa, ob)
            inject_key = "tp_drop_cf_count" if a.mode == "tp2" else "tp_corrupt_count"
            inject_bit = 0x01 if a.mode == "tp2" else 0x02
            done = 0
            next_inject = time.time()
            while time.time() - t0 < a.duration:
                sa, sb = sample()
                if (a.mode in ("tp2", "tp3") and done < a.inject
                        and time.time() >= next_inject):
                    ev = {"n": done + 1, "t": round(time.time() - t0, 3),
                          "tx_ok_before": sa["tp_tx_ok"],
                          "rx_ok_before": sb["tp_rx_ok"]}
                    tp_inject(oa, inject_bit)
                    aa = wait_counter(oa, inject_key, sa[inject_key])
                    ev["consumed_t"] = round(time.time() - t0, 3)
                    ev["tx_ok_after_consume"] = aa["tp_tx_ok"]
                    if a.mode == "tp2":
                        bb = wait_counter(ob, "tp_timeout_count",
                                          sb["tp_timeout_count"], timeout=1.5)
                        ev["rx_timeout_after"] = bb["tp_timeout_count"]
                        ev["tx_fail_after"] = aa["tp_tx_fail"]
                    else:
                        bb = wait_counter(ob, "tp_crc_err_count",
                                          sb["tp_crc_err_count"], timeout=1.5)
                        ev["rx_crc_after"] = bb["tp_crc_err_count"]
                        ev["tx_fail_after"] = aa["tp_tx_fail"]
                    events.append(ev)
                    print("INJECT", ev)
                    done += 1
                    next_inject = time.time() + a.spacing
                if sa["tp_run_done"] and done >= (a.inject if a.mode in ("tp2", "tp3") else 0):
                    # one more sample after the run settles
                    sample()
                    break
                time.sleep(a.interval)
            sample()
    finally:
        oa.close()
        ob.close()

    with open(a.out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)

    # Final summary from the last A/B rows.
    ra = [r for r in rows if r["board"] == "A"][-1]
    rb = [r for r in rows if r["board"] == "B"][-1]
    print(f"mode={a.mode} samples={len(rows)} file={a.out}")
    print("A:", {k: ra[k] for k in (
        "test_mode", "tp_tx_ok", "tp_tx_fail", "tp_crc_err_count",
        "tp_seq_err_count", "tp_timeout_count", "tp_tx_timeout_count",
        "tp_abort_count", "tp_drop_cf_count", "tp_corrupt_count",
        "tp_elapsed_ms", "tp_run_done", "hb_timeout", "tec", "rec", "link_state")})
    print("B:", {k: rb[k] for k in (
        "test_mode", "tp_rx_ok", "tp_tx_fail", "tp_crc_err_count",
        "tp_seq_err_count", "tp_timeout_count", "tp_tx_timeout_count",
        "tp_abort_count", "tp_drop_cf_count", "tp_corrupt_count",
        "tp_elapsed_ms", "tp_run_done", "hb_timeout", "tec", "rec", "link_state")})


if __name__ == "__main__":
    main()
