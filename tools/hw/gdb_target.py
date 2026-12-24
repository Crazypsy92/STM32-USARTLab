#!/usr/bin/env python3
"""Minimal GDB/OpenOCD helper for reading the STM32F103 can_menu stats over SWD.

Requires two OpenOCD instances (one per ST-Link) listening on GDB ports:
  board A (PB7=GND)  -> 3333
  board B (PB7=float) -> 3334
"""
import argparse
import re
import struct
import subprocess
import sys

try:
    from symbols import addr as _sym_addr
    STATS_ADDR = _sym_addr("g_can_test_stats", 0x20001BD8)
    TP_STATS_ADDR = _sym_addr("g_can_tp_stats", 0x20001994)
    HIST_ADDR = _sym_addr("g_rtt_hist", 0x20001B92)
    SYS_ADDR = _sym_addr("g_sys_reset_csr_raw", 0x200019C8)
except Exception:  # nm unavailable: keep last known-good fallback
    STATS_ADDR = 0x20001BD8
    TP_STATS_ADDR = 0x20001994
    HIST_ADDR = 0x20001B92
    SYS_ADDR = 0x200019C8
STATS_LEN = 200
TP_STATS_LEN = 52
HIST_BUCKETS = 32
SYS_LEN = 12

FIELDS = [
    ("state", "B", 0), ("init_status", "i", 4),
    ("tx_ok", "I", 8), ("tx_error", "I", 12),
    ("rx_ok", "I", 16), ("rx_match", "I", 20), ("rx_mismatch", "I", 24),
    ("last_tx_id", "I", 28), ("last_rx_id", "I", 32),
    ("last_tx_dlc", "B", 36), ("last_rx_dlc", "B", 37),
    ("tec", "H", 38), ("rec", "H", 40),
    ("error_warning", "B", 42), ("error_passive", "B", 43),
    ("bus_off", "B", 44), ("fifo0_overrun", "B", 45),
    ("node_role", "B", 46), ("link_state", "B", 47),
    ("ack_count", "I", 48), ("timeout_count", "I", 52),
    ("last_seq", "H", 56), ("last_val", "H", 58), ("peer_rec", "B", 60),
    ("rx_valid", "I", 64), ("rx_dropped", "I", 68),
    ("test_mode", "B", 72), ("current_dlc", "B", 73),
    ("dlc_match", "I", 76), ("payload_mismatch", "I", 80),
    ("link_lost_count", "I", 84), ("link_recover_count", "I", 88),
    ("fifo_overrun_count", "I", 92),
    ("ew_count", "I", 96), ("ep_count", "I", 100), ("boff_count", "I", 104),
    ("last_lec", "B", 108), ("reply_suppress", "B", 109),
    ("reply_suppressed_count", "I", 112),
    ("tx_dropped", "I", 116), ("tx_queue_peak", "I", 120),
    ("rtt_us_last", "I", 124), ("rtt_us_min", "I", 128), ("rtt_us_max", "I", 132),
    ("seq_gap_count", "I", 136), ("seq_dup_or_ooo_count", "I", 140),
    ("boff_recover_us", "I", 144),
    # E7: 8-byte protocol (roll+crc8) and independent heartbeat
    ("crc_err_count", "I", 148), ("roll_err_count", "I", 152),
    ("hb_rx_ok", "I", 156), ("hb_tx_ok", "I", 160),
    ("hb_timeout_count", "I", 164), ("hb_recover_count", "I", 168),
    ("inject_count", "I", 172),
    ("hb_timeout", "B", 176), ("hb_pause", "B", 177),
    ("inject_enable", "B", 178),
    # P1-R3: high-load stress / bitrate switch / IWDG observation
    ("can_bitrate", "I", 180), ("rtt_samples", "I", 184),
    ("hl_tx_frames", "I", 188), ("rtt_pending_miss", "I", 192),
    ("stress_level", "B", 196), ("hl_active", "B", 197),
    ("rst_iwdg", "B", 198), ("clk_degraded", "B", 199),
]

# P1-R3 sys_guard globals (BSP/Src/sys_guard.c).
SYS_FIELDS = [
    ("rst_csr_raw", "I", 0), ("reset_cause", "B", 4),
    ("clock_degraded", "B", 5), ("crash_trigger", "B", 6),
    ("crash_active", "B", 7), ("iwdg_enabled", "B", 8),
]

# E8 lightweight CAN-TP counters (BSP/Src/can_tp.c, can_tp_stats_t).
TP_FIELDS = [
    ("tp_tx_ok", "I", 0), ("tp_rx_ok", "I", 4), ("tp_tx_fail", "I", 8),
    ("tp_crc_err_count", "I", 12), ("tp_seq_err_count", "I", 16),
    ("tp_timeout_count", "I", 20), ("tp_tx_timeout_count", "I", 24),
    ("tp_abort_count", "I", 28), ("tp_drop_cf_count", "I", 32),
    ("tp_corrupt_count", "I", 36), ("tp_fc_tx_fail", "I", 40),
    ("tp_elapsed_ms", "I", 44),
    ("tp_tx_state", "B", 48), ("tp_rx_state", "B", 49),
    ("tp_inject", "B", 50), ("tp_run_done", "B", 51),
]


def gdb(port, commands, timeout=25):
    args = ["timeout", str(timeout), "gdb-multiarch", "-q", "-batch",
            "-ex", "set pagination off",
            "-ex", f"target extended-remote 127.0.0.1:{port}"]
    for c in commands:
        args += ["-ex", c]
    args += ["-ex", "detach"]
    p = subprocess.run(args, capture_output=True, text=True, errors="replace")
    return p.stdout + p.stderr


def read_words(port, addr, nwords):
    out = gdb(port, [f"x/{nwords}xw 0x{addr:08X}"])
    words = []
    for line in out.splitlines():
        m = re.match(r"^0x[0-9a-fA-F]+:\s*(.*)$", line)
        if not m:
            continue
        for tok in m.group(1).split():
            try:
                words.append(int(tok, 16))
            except ValueError:
                pass
    if len(words) < nwords:
        raise RuntimeError(f"short read {len(words)}/{nwords}:\n{out}")
    return words[:nwords]


def decode_stats(words):
    raw = b"".join(struct.pack("<I", w) for w in words)
    vals = {}
    for name, fmt, off in FIELDS:
        vals[name] = struct.unpack_from("<" + fmt, raw, off)[0]
    return vals


def decode_tp_stats(words):
    raw = b"".join(struct.pack("<I", w) for w in words)
    vals = {}
    for name, fmt, off in TP_FIELDS:
        vals[name] = struct.unpack_from("<" + fmt, raw, off)[0]
    return vals


def decode_sys(words):
    raw = b"".join(struct.pack("<I", w) for w in words)
    vals = {}
    for name, fmt, off in SYS_FIELDS:
        vals[name] = struct.unpack_from("<" + fmt, raw, off)[0]
    return vals


def decode_hist(words):
    raw = b"".join(struct.pack("<I", w) for w in words)
    return list(struct.unpack_from("<" + "H" * HIST_BUCKETS, raw, 0))


def read_stats(port):
    st = decode_stats(read_words(port, STATS_ADDR, STATS_LEN // 4))
    tp = decode_tp_stats(read_words(port, TP_STATS_ADDR, TP_STATS_LEN // 4))
    st.update(tp)
    st.update(decode_sys(read_words(port, SYS_ADDR, SYS_LEN // 4)))
    return st


def read_hist(port):
    """Return the 32-bucket RTT histogram (uint16 counts, cumulative)."""
    return decode_hist(read_words(port, HIST_ADDR, HIST_BUCKETS // 2))


def call(port, expr, timeout=30):
    return gdb(port, [f"call (int)({expr})"], timeout=timeout)


def reset_run(port):
    return gdb(port, ["monitor reset run"], timeout=25)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--stats", action="store_true")
    ap.add_argument("--call", help="C expression to call, e.g. 'GetTick_ms()'")
    ap.add_argument("--reset", action="store_true")
    a = ap.parse_args()

    if a.reset:
        print(reset_run(a.port))
    if a.call:
        print(call(a.port, a.call))
    if a.stats:
        st = read_stats(a.port)
        for k, v in st.items():
            print(f"{k:28s} {v}")


if __name__ == "__main__":
    sys.exit(main())
