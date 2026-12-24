#!/usr/bin/env python3
"""R7.1 RX Mode display / async switch / VOFA ch0 phase minimal board check.

Only the focused R7.1 changes are exercised (no full R7 long bench):
  1) Four real EC11 menu clicks through Ring Monitor -> RX Mode:
     Ring -> PingPong -> SimDouble -> RxneIdle -> Ring.
     After EACH click immediately check:
       real OLED framebuffer text (decoded via OLED_F8x16 font from target)
         == serial `stat?` returned mode
         == captured VOFA+ FireWater ch0 waveform type.
     Also observe the strategy mailbox, switch count, and ch0 phase origin reset.
  2) One Echo=ON real serial-stream click to verify the post-switch OLED force
     refresh is not blocked by the Echo-stream yield path.
  3) Restore the default baseline (Ring, 115200, Vofa Plot ON, Echo OFF,
     default wave 0.25 Hz / 1024).

Evidence is written under docs/hw_verify/R7.1_rx_mode_fix/.
The script uses SWD only to inject the real EC11 menu event flags
(s_total_count / s_single_click), read memory, and inject the strategy mailbox
exactly like the existing R6/R7 benches; serial bytes come from /dev/ttyUSB0.
"""

import argparse
import json
import re
import subprocess
import sys
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import r7_rxne_bench as r7  # noqa: E402

ELF = ROOT / "build" / "Debug" / "STM32-USARTLab.elf"
BIN = ROOT / "build" / "Debug" / "STM32-USARTLab.bin"
OUT_DEFAULT = ROOT / "docs" / "hw_verify" / "R7.1_rx_mode_fix"

ITEM_RX_MODE = 5
MODE_DISPLAY = {0: "Ring", 1: "PingPong", 2: "SimDouble", 3: "RXNE"}
MODE_STAT = {0: "Ring", 1: "PingPong", 2: "SimDouble", 3: "RxneIdle"}
MODE_SHAPE = {0: "triangle", 1: "square", 2: "sawtooth", 3: "pulse"}
TEST_SEQUENCE = [
    (r7.MODE_PINGPONG, "square"),
    (r7.MODE_SIMDOUBLE, "sawtooth"),
    (r7.MODE_RXNEIDLE, "pulse"),
    (r7.MODE_RING, "triangle"),
]
WAVE_PERIOD_US = 500
WAVE_AMP = 800


def resolve_symbols_ext(elf):
    out = subprocess.run(
        ["arm-none-eabi-nm", "-n", "--print-size", str(elf)],
        capture_output=True, text=True, check=True,
    ).stdout
    full = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        try:
            full[parts[3]] = (int(parts[0], 16), int(parts[1], 16))
        except ValueError:
            continue
    required = [
        "g_menu_demo", "hmenu", "s_menu_main", "s_menu_ring",
        "s_total_count", "s_single_click", "s_long_press",
        "g_uart_strategy_mode", "g_uart_strategy_req",
        "g_uart_strategy_cmd", "g_uart_strategy_ack",
        "g_uart_strategy_last_result", "g_uart_strategy_switch_count",
        "g_uart_bench", "g_usart_test", "g_vofa_plot_enabled",
        "s_vofa_wave_period_ms", "s_vofa_wave_amp",
        "s_vofa_wave_phase_origin_ms", "g_sys_tick",
        "g_sys_reset_cause", "g_sys_clock_degraded",
        "g_uart_cmd_enabled", "hMyUart", "g_oled", "OLED_F8x16",
        "s_rx_mode_refresh_pending",
    ]
    missing = [n for n in required if n not in full]
    if missing:
        raise RuntimeError("missing ELF symbols: %s" % missing)
    return {n: full[n][0] for n in required}, {
        n: {"addr": full[n][0], "size": full[n][1]} for n in required
    }


class OledText:
    """Decode OLED_Device.DisplayBuf into text rows via the target font table."""

    def __init__(self, ocd, sym):
        self.o = ocd
        self.sym = sym
        # OLED_F8x16: 95 printable ASCII glyphs, 16 bytes each = 380 words.
        words = ocd.read_words(sym["OLED_F8x16"], 380)
        font = b"".join(w.to_bytes(4, "little") for w in words)
        self.fonts = [font[i * 16:(i + 1) * 16] for i in range(95)]
        self.blank = self.fonts[0]

    def _glyph_match(self, block):
        inv = bytes((~b) & 0xFF for b in block)
        for idx, font in enumerate(self.fonts):
            # The selected menu row is XOR-inverted by the cursor overlay;
            # menu text cells are 8 pixels wide and fully inside that rect.
            if block == font or inv == font:
                return chr(32 + idx)
        return "?"

    def read_row(self, y):
        # One row is two 8-pixel pages; read 2*128 bytes = 64 words.
        page0 = y // 8
        base = self.sym["g_oled"] + page0 * 128
        words = self.o.read_words(base, 64)
        buf = b"".join(w.to_bytes(4, "little") for w in words)
        p0, p1 = buf[:128], buf[128:]
        chars = []
        for i in range(15):          # item_x_offset=4, 15 cols of 8 px
            x0 = 4 + 8 * i
            block = p0[x0:x0 + 8] + p1[x0:x0 + 8]
            chars.append(self._glyph_match(block))
        return "".join(chars).rstrip()

    def read_screen(self):
        return {y: self.read_row(y) for y in (0, 16, 32, 48)}


class ExtBoard(r7.Board):
    def menu_detail(self):
        h = self.o.read_word(self.sym["hmenu"])
        if h == 0:
            return {"hmenu": 0, "item_index": -1, "cursor_index": -1}
        word = self.o.read_word(h + 0x0C)
        cursor_index = self.o.read_byte(h + 19)
        return {
            "hmenu": h,
            "item_index": (word >> 16) & 0xFFFF,
            "cursor_index": cursor_index,
        }

    def rx_text(self, oled, detail):
        """Read the framebuffer row currently occupied by item_indices RX Mode."""
        if detail["item_index"] != ITEM_RX_MODE:
            return None, None
        row = ITEM_RX_MODE - (detail["item_index"] - detail["cursor_index"])
        if row < 0 or row > 3:
            return None, None
        line = oled.read_row(row * 16)
        tokens = line.split()
        shown = tokens[-1] if tokens else ""
        return line, shown


def send_stat_keep_stream(link, timeout=1.2):
    """Send stat? without clearing already captured FireWater frame lines."""
    link.write_all(b"stat?\n")
    deadline = time.perf_counter() + timeout
    reply = None
    while time.perf_counter() < deadline:
        for _ts, line in link.line_snapshot():
            s = line.strip()
            if s.startswith(b"#stat"):
                reply = s.decode("utf-8", "replace")
        if reply is not None:
            break
        time.sleep(0.004)
    return reply


def wait_mode_bytes(board, target, timeout=1.0):
    """Fast SWD poll of the small mailbox bytes; returns (ok, elapsed_s)."""
    t0 = time.perf_counter()
    deadline = t0 + timeout
    while time.perf_counter() < deadline:
        mode = board.o.read_byte(board.sym["g_uart_strategy_mode"])
        req = board.o.read_byte(board.sym["g_uart_strategy_req"])
        if mode == target and req == r7.MODE_NONE:
            return True, time.perf_counter() - t0
        time.sleep(0.001)
    return False, time.perf_counter() - t0


def do_switch_click(link, board, oled, target, shape, log,
                    payload_prefix="") -> dict:
    detail = board.menu_detail()
    if detail["item_index"] != ITEM_RX_MODE:
        raise RuntimeError("RX Mode item not focused: %r" % (detail,))
    if board.bench()["active_mode"] == target:
        raise RuntimeError("target mode already active: %r" % (target,))

    before_bench = board.bench()
    origin_before = board.o.read_word(board.sym["s_vofa_wave_phase_origin_ms"])
    tick_before = board.o.read_word(board.sym["g_sys_tick"])
    switch_before = before_bench["switch_count"]

    link.clear()
    time.sleep(0.03)             # leave the next 10 Hz FireWater frame inside window
    link.clear()
    t_click = time.perf_counter()
    board.o.write_byte(board.sym["s_single_click"], 1)

    ok, wait_s = wait_mode_bytes(board, target, timeout=1.0)
    if not ok:
        raise RuntimeError("mode did not become %s: %r" % (target, board.bench()))
    t_mode = time.perf_counter()

    expected_oled = MODE_DISPLAY[target]
    line = None
    shown = None
    oled_polls = 0
    t_oled = None
    deadline = time.perf_counter() + 1.0
    while time.perf_counter() < deadline:
        oled_polls += 1
        detail = board.menu_detail()
        line, shown = board.rx_text(oled, detail)
        if shown == expected_oled:
            t_oled = time.perf_counter()
            break
        time.sleep(0.002)
    if t_oled is None:
        raise RuntimeError("OLED text did not reach %r (row=%r shown=%r)"
                           % (expected_oled, line, shown))

    # Required serial stat? check, keeping captured FireWater frames.
    stat_reply = send_stat_keep_stream(link)
    stat = r7.parse_stat(stat_reply or "")
    t_stat = time.perf_counter()

    # Capture at least 2.5 periods of the new 2 Hz waveform after the switch.
    t_switch = t_mode
    capture_until = t_switch + 1.30
    if time.perf_counter() < capture_until:
        time.sleep(capture_until - time.perf_counter())

    lines = link.line_snapshot()
    frames, replies = r7.frames_from_lines(lines, start_time=t_click)
    seg = [f for f in frames if f["t"] >= (t_switch - t_click)]
    wave = r7.classify_wave(seg, WAVE_PERIOD_US, WAVE_AMP, shape)

    after_bench = board.bench()
    origin_after = board.o.read_word(board.sym["s_vofa_wave_phase_origin_ms"])
    tick_after = board.o.read_word(board.sym["g_sys_tick"])
    phase_reset_ok = bool(
        origin_after != origin_before and
        origin_after >= tick_before and
        origin_after <= tick_after + 50
    )
    hw = board.hw_snapshot()

    entry = {
        "clicked_at": datetime.now(timezone.utc).isoformat(),
        "before_mode": before_bench["active_mode"],
        "target_mode": target,
        "expected_oled": expected_oled,
        "expected_stat": MODE_STAT[target],
        "expected_shape": shape,
        "swd_mode_after": board.o.read_byte(board.sym["g_uart_strategy_mode"]),
        "swd_req_after": board.o.read_byte(board.sym["g_uart_strategy_req"]),
        "bench_active_mode": after_bench["active_mode"],
        "bench_req_mode": after_bench["req_mode"],
        "last_result": after_bench["switch_last_result"],
        "switch_count_before": switch_before,
        "switch_count_after": after_bench["switch_count"],
        "mode_change_latency_ms": round(wait_s * 1000.0, 2),
        "oled_text": line,
        "oled_shown": shown,
        "oled_update_after_mode_ms": round((t_oled - t_mode) * 1000.0, 2),
        "oled_update_after_click_ms": round((t_oled - t_click) * 1000.0, 2),
        "oled_polls": oled_polls,
        "stat_reply": stat_reply,
        "stat_mode": stat.get("mode"),
        "stat_rx_drop": stat.get("rx_drop"),
        "stat_tx_drop": stat.get("tx_drop"),
        "stat_reply_ms": round((t_stat - t_mode) * 1000.0, 2),
        "captured_frames": len(seg),
        "captured_shape": wave["shape"].get("shape"),
        "captured_max": wave["wave_max"],
        "captured_period_s": wave["estimated_period_s"],
        "wave_pass": wave["pass"],
        "wave_rx_drop_max": wave["rx_drop_max"],
        "wave_tx_drop_max": wave["tx_drop_max"],
        "phase_origin_before": origin_before,
        "phase_origin_after": origin_after,
        "phase_tick_before": tick_before,
        "phase_tick_after": tick_after,
        "phase_reset_ok": phase_reset_ok,
        "hw": hw,
        "pass": bool(
            after_bench["active_mode"] == target and
            after_bench["req_mode"] == r7.MODE_NONE and
            after_bench["switch_last_result"] == 1 and
            after_bench["switch_count"] == switch_before + 1 and
            shown == expected_oled and
            stat.get("mode") == MODE_STAT[target] and
            stat.get("rx_drop") == 0 and stat.get("tx_drop") == 0 and
            wave["pass"] and
            wave["shape"].get("shape") == shape and
            phase_reset_ok and
            hw["sr_error_bits"] == 0 and
            r7.expected_hw(hw, target)
        ),
    }
    return entry


def test_stream_force_refresh(link, board, oled, log):
    """Echo=ON stream: switch Ring->PingPong and require prompt OLED update."""
    target = r7.MODE_PINGPONG
    board.set_echo(True)
    board.set_vofa(False)
    time.sleep(0.05)
    before = board.bench()
    detail = board.menu_detail()
    if detail["item_index"] != ITEM_RX_MODE:
        raise RuntimeError("RX Mode item not focused: %r" % (detail,))
    link.clear()
    payload = bytes(0x80 + (i * 17 & 0x3F) for i in range(2048))
    link.write_all(payload)
    t_write = time.perf_counter()
    time.sleep(0.012)
    t_click = time.perf_counter()
    board.o.write_byte(board.sym["s_single_click"], 1)

    ok, wait_s = wait_mode_bytes(board, target, timeout=1.0)
    if not ok:
        raise RuntimeError("stream switch failed: %r" % (board.bench(),))
    t_mode = time.perf_counter()

    expected = MODE_DISPLAY[target]
    shown = None
    line = None
    deadline = time.perf_counter() + 1.0
    t_oled = None
    while time.perf_counter() < deadline:
        detail = board.menu_detail()
        line, shown = board.rx_text(oled, detail)
        if shown == expected:
            t_oled = time.perf_counter()
            break
        time.sleep(0.002)
    if t_oled is None:
        raise RuntimeError("stream OLED did not update: %r/%r" % (line, shown))

    after = board.bench()
    hw = board.hw_snapshot()
    rx_delta = after["rx_total"] - before["rx_total"]
    tx_delta = after["tx_total"] - before["tx_total"]
    time.sleep(0.25)
    board.set_echo(False)
    time.sleep(0.05)
    board.set_vofa(False)
    # Flush the leftover echoed bytes before returning to parser mode.
    board.command(r7.CMD_FLUSH_RX)
    time.sleep(0.05)

    entry = {
        "target_mode": target,
        "echo_enabled_during_click": True,
        "stream_payload_bytes": len(payload),
        "mode_change_latency_ms": round(wait_s * 1000.0, 2),
        "oled_text": line,
        "oled_shown": shown,
        "oled_update_after_mode_ms": round((t_oled - t_mode) * 1000.0, 2),
        "oled_update_after_click_ms": round((t_oled - t_click) * 1000.0, 2),
        "stream_rx_total_before": before["rx_total"],
        "stream_rx_total_after": after["rx_total"],
        "stream_rx_total_delta": rx_delta,
        "stream_tx_total_before": before["tx_total"],
        "stream_tx_total_after": after["tx_total"],
        "stream_tx_total_delta": tx_delta,
        "bench_active_mode": after["active_mode"],
        "bench_req_mode": after["req_mode"],
        "hw": hw,
        "pass": bool(
            after["active_mode"] == target and
            after["req_mode"] == r7.MODE_NONE and
            shown == expected and
            hw["sr_error_bits"] == 0 and
            r7.expected_hw(hw, target) and
            tx_delta > 0 and
            (t_oled - t_mode) < 0.15
        ),
    }
    # Return to Ring before baseline restore.
    board.set_echo(False)
    board.switch_mode(r7.MODE_RING)
    time.sleep(0.05)
    return entry


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--ocd-port", type=int, default=4444)
    ap.add_argument("--out-dir", default=str(OUT_DEFAULT))
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    log = r7.RunLog(out_dir / "run.log")
    sym, sizes = resolve_symbols_ext(ELF)
    log("symbols: %s" % {k: hex(v) for k, v in sym.items()})
    res = {
        "meta": {
            "started_at": datetime.now(timezone.utc).isoformat(),
            "elf": str(ELF),
            "bin": str(BIN),
            "elf_sha256": r7.digest(ELF.read_bytes()),
            "bin_sha256": r7.digest(BIN.read_bytes()),
            "symbol_sizes": sizes,
            "ports": {"serial": args.port, "ocd": args.ocd_port},
        },
        "switches": [],
    }
    ocd = None
    link = None
    board = None
    try:
        res["resources"] = r7.test_resources(out_dir, log)
        ocd = r7.Ocd(args.ocd_port)
        ocd.settle = 0.004
        link = r7.SerialLink(args.port, r7.DEFAULT_BAUD)
        board = ExtBoard(ocd, sym)
        oled = OledText(ocd, sym)
        time.sleep(0.3)

        r7.bring_default_swd(link, board)
        board.set_cmd_enabled(1)
        board.set_echo(False)
        board.set_vofa(True)
        link.set_baud(r7.DEFAULT_BAUD)
        reset_expect = board.reset_cause()
        log("boot baseline: mode=%s reset=0x%02X vofa=%d echo=%d wave=%s"
            % (r7.MODE_NAMES.get(board.bench()["active_mode"]),
               reset_expect, board.o.read_byte(sym["g_vofa_plot_enabled"]),
               board.o.read_byte(sym["g_usart_test"]), board.wave_cfg()))

        # Temporary 2 Hz / 800 for short-window shape classification only.
        rep = r7.serial_command(link, "wave=2,800")
        if board.wave_cfg() != {"period_ms": WAVE_PERIOD_US, "amp": WAVE_AMP}:
            raise RuntimeError("cannot set temporary wave: %s" % rep)
        if not board.ensure_ring_menu():
            raise RuntimeError("cannot enter Ring Monitor menu")
        if not board.wheel_to(ITEM_RX_MODE):
            raise RuntimeError("cannot focus RX Mode item")
        time.sleep(0.08)
        log("menu ready: %r oled=%r" % (board.menu_detail(),
                                        oled.read_screen()))

        for target, shape in TEST_SEQUENCE:
            entry = do_switch_click(link, board, oled, target, shape, log)
            res["switches"].append(entry)
            log("RX Mode %s -> %s: OLED=%r stat=%s shape=%s "
                "max=%s mode_lat=%.1fms oled_lat=%.1fms phase_reset=%s pass=%s"
                % (r7.MODE_NAMES.get(entry["before_mode"]),
                   r7.MODE_NAMES.get(entry["target_mode"]),
                   entry["oled_text"], entry["stat_mode"],
                   entry["captured_shape"], entry["captured_max"],
                   entry["mode_change_latency_ms"],
                   entry["oled_update_after_mode_ms"],
                   entry["phase_reset_ok"], entry["pass"]))
            (out_dir / "01_switch_evidence.json").write_text(
                json.dumps(res["switches"], indent=2, ensure_ascii=False),
                encoding="utf-8")

        stream = test_stream_force_refresh(link, board, oled, log)
        res["echo_stream_force_refresh"] = stream
        log("Echo stream force-refresh: OLED=%r oled_lat=%.1fms "
            "rx_delta=%d tx_delta=%d pass=%s"
            % (stream["oled_text"], stream["oled_update_after_mode_ms"],
               stream["stream_rx_total_delta"],
               stream["stream_tx_total_delta"], stream["pass"]))

        # Restore default baseline and verify it the same way as R7.
        baseline = r7.final_baseline(board, link, out_dir, log, reset_expect)
        res["baseline_restored"] = baseline
        res["final_pending_flag"] = board.o.read_byte(
            sym["s_rx_mode_refresh_pending"])
        res["final_demo_state"] = board.demo_state()
        res["final_oled"] = oled.read_screen()
        res["openocd_online"] = True
        res["finished_at"] = datetime.now(timezone.utc).isoformat()

        checks = {
            "resources": bool(res["resources"]["pass"]),
            "four_mode_switches": bool(
                len(res["switches"]) == 4 and
                all(e["pass"] for e in res["switches"])
            ),
            "echo_stream_force_refresh": bool(stream["pass"]),
            "baseline_restored": bool(baseline["pass"]),
            "pending_flag_cleared": bool(res["final_pending_flag"] == 0),
        }
        res["checks"] = checks
        res["pass"] = bool(all(checks.values()))
        r7.atomic_json(out_dir / "raw_results.json", res)
        log("R7.1 summary: %s" % checks)
        print("=== R7.1 summary ===")
        for k, v in checks.items():
            print("%-26s %s" % (k, "PASS" if v else "FAIL"))
        print("raw data:", out_dir)
        return 0 if res["pass"] else 1
    except Exception as exc:
        res["error"] = repr(exc)
        log("ERROR: %r" % (exc,))
        try:
            r7.atomic_json(out_dir / "raw_results.json", res)
        except Exception:
            pass
        return 1
    finally:
        if link is not None:
            link.close()
        if ocd is not None:
            ocd.close()


if __name__ == "__main__":
    sys.exit(main())
