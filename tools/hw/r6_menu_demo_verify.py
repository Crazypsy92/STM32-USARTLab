#!/usr/bin/env python3
"""R6 OLED + EC11 menu + Run Demo Test bench (PC side, stdlib only).

Verification boundary (honest split):
  * EC11 rotation/click events are injected through the firmware's real input
    points (s_total_count encoder accumulator + s_single_click event flag) over
    SWD; no test result variable is written directly.
  * VOFA+ FireWater frames are captured from the real CH340 /dev/ttyUSB0.
  * Physical knob turning and the visual look of the OLED still need the user's
    desktop check; this script only proves the SWD-injected path.

Steps:
  1) resource guard: clean-build Flash < 80% (52,428 B), delta <= 2,500 B target;
  2) menu RX Mode cycles Ring -> PingPong -> SimDouble (SWD + serial stat?);
     Wave preset click cycles 0.25Hz/1024 -> 1Hz/500 -> 2Hz/800 -> default,
     each checked against SWD wave cfg and measured FireWater period/amplitude;
  3) Run Demo Test full ~7.5 s run: 3 strategy stages with 3 distinct wave
     steps, per-stage self-test, mid-run serial stat?, final restore + PASS;
     no rx/tx drops, no reset;
  4) second click mid-run cancels and restores strategy/wave;
  5) restore default baseline (Ring + 115200 + Vofa Plot ON + Echo OFF),
     OpenOCD remains online.

Raw logs / data go under docs/hw_verify/R6_menu_demo/.
"""

import argparse
import hashlib
import json
import os
import re
import select
import socket
import subprocess
import sys
import termios
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ELF = ROOT / "build" / "Debug" / "STM32-USARTLab.elf"
BIN = ROOT / "build" / "Debug" / "STM32-USARTLab.bin"
OUT_DEFAULT = ROOT / "docs" / "hw_verify" / "R6_menu_demo"

R5_BASELINE = {
    "flash_bytes": 46780,
    "ram_bytes": 9552,
    "bin_bytes": 46780,
    "bin_sha256": "23802667b0c17676152228aab48cc125b46c9b45751736d5c4759de45d56975a",
    "elf_sha256": "ff42736a12005fabc7624979b59ab04047eb9ac0e457bf929dc70cbce6d986",
}
FLASH_LIMIT = 52428          # 80% of 64 KiB
RAM_LIMIT = 16384            # 80% of 20 KiB
FLASH_DELTA_TARGET = 2500    # soft target from the R6 task
DEFAULT_BAUD = 115200
USART1_SR = 0x40013800
USART1_CR1 = 0x4001380C
USART1_CR3 = 0x40013814
USART1_BRR = 0x40013808
DMA1_CCR5 = 0x40020058
USART_SR_ERROR = 0x000F
BRR_115200 = 0x271

MODE_RING = 0
MODE_PINGPONG = 1
MODE_SIMDOUBLE = 2
MODE_NAMES = {0: "Ring", 1: "PingPong", 2: "SimDouble"}
MODE_ARGS = {0: "ring", 1: "pingpong", 2: "simdouble"}

# Ring Monitor menu item indices (order defined in app_menu_test.c)
ITEM_SUMMARY = 0
ITEM_WAVE = 1
ITEM_STATS = 2
ITEM_DEMO_ITEMS = 3
ITEM_DEMO = 4
ITEM_RX_MODE = 5
ITEM_ECHO = 6
ITEM_VOFA = 7
ITEM_FLUSH = 8
ITEM_SELFTEST = 9
ITEM_CLR_STATS = 10

WAVE_PRESETS = [
    # click count from default -> expected (period_ms, amp, label)
    (1, 1000, 500, "1.00/500"),
    (2, 500, 800, "2.00/800"),
    (3, 4000, 1024, "0.25/1024"),
]
DEMO_STAGES = [
    # stage, mode, period_ms, amp, expected shape
    (1, MODE_RING, 1000, 1024, "triangle"),
    (2, MODE_PINGPONG, 500, 700, "square"),
    (3, MODE_SIMDOUBLE, 1000, 400, "sawtooth"),
]

FIREWATER_RE = re.compile(rb"^(\d+),(\d+),(\d+),(\d+)$")
REPLY_RE = re.compile(rb"(?m)^#[^\n]*\n")


class RunLog:
    def __init__(self, path):
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text("", encoding="utf-8")
        self.lock = threading.Lock()

    def __call__(self, msg):
        line = "[%s] %s" % (datetime.now().strftime("%H:%M:%S"), msg)
        print(line, flush=True)
        with self.lock:
            with open(self.path, "a", encoding="utf-8") as f:
                f.write(line + "\n")
                f.flush()
                os.fsync(f.fileno())


def atomic_json(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(obj, f, indent=2, ensure_ascii=False)
    os.replace(tmp, path)


def resolve_symbols(elf):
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
        "g_uart_strategy_last_result", "g_uart_strategy_switch_count",
        "g_uart_bench", "g_usart_test", "g_vofa_plot_enabled",
        "s_vofa_wave_period_ms", "s_vofa_wave_amp",
        "g_sys_reset_cause", "g_sys_clock_degraded", "g_sys_reset_csr_raw",
        "g_oled", "s_items_ring",
    ]
    missing = [n for n in required if n not in full]
    if missing:
        raise RuntimeError("missing ELF symbols: %s" % missing)
    return {n: full[n][0] for n in required}, {
        n: {"addr": full[n][0], "size": full[n][1]} for n in required
    }


def elf_resources(elf, bin_path):
    size_out = subprocess.run(
        ["arm-none-eabi-size", str(elf)],
        capture_output=True, text=True, check=True,
    ).stdout.splitlines()
    nums = size_out[1].split()
    text, data, bss = int(nums[0]), int(nums[1]), int(nums[2])
    return {
        "text": text, "data": data, "bss": bss,
        "flash_bytes": text + data,
        "ram_bytes": data + bss,
        "flash_pct": round((text + data) * 100.0 / 65536.0, 2),
        "ram_pct": round((data + bss) * 100.0 / 20480.0, 2),
        "bin_bytes": bin_path.stat().st_size,
        "bin_sha256": hashlib.sha256(bin_path.read_bytes()).hexdigest(),
        "elf_sha256": hashlib.sha256(elf.read_bytes()).hexdigest(),
    }


class Ocd:
    def __init__(self, port=4444, timeout=3.0):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(0.05)
        try:
            while True:
                if not self.sock.recv(65536):
                    break
        except Exception:
            pass
        self.sock.settimeout(timeout)

    def cmd(self, command, settle=0.03):
        self.sock.sendall((command + "\n").encode())
        time.sleep(settle)
        out = bytearray()
        self.sock.settimeout(0.02)
        while True:
            try:
                chunk = self.sock.recv(65536)
                if not chunk:
                    break
                out += chunk
            except socket.timeout:
                break
        self.sock.settimeout(3.0)
        return out.decode("utf-8", "replace").replace("\x00", "")

    def read_byte(self, addr):
        out = self.cmd("mdb 0x%08X 1" % addr)
        m = re.search(r"0x%08x:\s+([0-9a-fA-F]{2})" % addr, out)
        return int(m.group(1), 16) if m else None

    def write_byte(self, addr, value):
        self.cmd("mwb 0x%08X 0x%02X" % (addr, value & 0xFF))

    def read_word(self, addr):
        return self.read_words(addr, 1)[0]

    def write_word(self, addr, value):
        self.cmd("mww 0x%08X 0x%08X" % (addr, value & 0xFFFFFFFF))

    def read_words(self, addr, count):
        out = self.cmd("mdw 0x%08X %d" % (addr, count))
        words = []
        for line in out.splitlines():
            m = re.match(r"^\s*0x[0-9a-fA-F]+:\s*(.*)$", line)
            if not m:
                continue
            for tok in m.group(1).split():
                if re.fullmatch(r"[0-9a-fA-F]{8}", tok):
                    words.append(int(tok, 16))
        if len(words) < count:
            raise RuntimeError("mdw 0x%08X %d returned %d words"
                               % (addr, count, len(words)))
        return words[:count]

    def close(self):
        self.sock.close()


class SerialLink:
    def __init__(self, path, baud=DEFAULT_BAUD):
        self.path = path
        self.baud = baud
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self._apply_baud(baud)
        self.buf = bytearray()
        self.lines = []          # (perf_counter, raw line bytes incl '\n')
        self._linebuf = bytearray()
        self.lock = threading.Lock()
        self.running = True
        self.thread = threading.Thread(target=self._reader, daemon=True)
        self.thread.start()

    def _apply_baud(self, baud):
        const = getattr(termios, "B%d" % baud, None)
        if const is None:
            raise RuntimeError("termios has no B%d" % baud)
        t = termios.tcgetattr(self.fd)
        t[0] = 0
        t[1] = 0
        t[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        t[3] = 0
        t[4] = const
        t[5] = const
        t[6][termios.VMIN] = 0
        t[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, t)
        self.baud = baud

    def _reader(self):
        while self.running:
            try:
                r, _, _ = select.select([self.fd], [], [], 0.005)
            except (OSError, ValueError):
                break
            if not r:
                continue
            try:
                data = os.read(self.fd, 65536)
            except (BlockingIOError, OSError):
                continue
            if not data:
                continue
            now = time.perf_counter()
            with self.lock:
                self.buf.extend(data)
                self._linebuf.extend(data)
                while True:
                    idx = self._linebuf.find(b"\n")
                    if idx < 0:
                        break
                    line = bytes(self._linebuf[:idx + 1])
                    del self._linebuf[:idx + 1]
                    self.lines.append((now, line))

    def clear(self):
        with self.lock:
            self.buf.clear()
            self.lines.clear()
            self._linebuf.clear()

    def snapshot(self):
        with self.lock:
            return bytes(self.buf)

    def line_snapshot(self):
        with self.lock:
            return list(self.lines)

    def send_raw(self, data, timeout=2.0):
        view = memoryview(data)
        sent = 0
        deadline = time.perf_counter() + timeout
        while sent < len(view) and time.perf_counter() < deadline:
            _, w, _ = select.select([], [self.fd], [], 0.05)
            if not w:
                continue
            try:
                n = os.write(self.fd, view[sent:])
                if n > 0:
                    sent += n
            except BlockingIOError:
                continue
            except OSError:
                time.sleep(0.001)
        return sent

    def close(self):
        self.running = False
        self.thread.join(timeout=0.5)
        try:
            os.close(self.fd)
        except OSError:
            pass


class Target:
    def __init__(self, ocd, sym, link):
        self.o = ocd
        self.sym = sym
        self.link = link

    # ---------- basic SWD state ----------
    def mode(self):
        return self.o.read_byte(self.sym["g_uart_strategy_mode"])

    def req_mode(self):
        return self.o.read_byte(self.sym["g_uart_strategy_req"])

    def last_result(self):
        return self.o.read_byte(self.sym["g_uart_strategy_last_result"])

    def echo(self):
        return self.o.read_byte(self.sym["g_usart_test"])

    def vofa(self):
        return self.o.read_byte(self.sym["g_vofa_plot_enabled"])

    def wave_cfg(self):
        return {
            "period_ms": self.o.read_word(self.sym["s_vofa_wave_period_ms"]),
            "amp": self.o.read_word(self.sym["s_vofa_wave_amp"]) & 0xFFFF,
        }

    def demo_state(self):
        w = self.o.read_words(self.sym["g_menu_demo"], 6)
        return {
            "active": w[0] & 0xFF,
            "result": (w[0] >> 8) & 0xFF,
            "stage": (w[0] >> 16) & 0xFF,
            "done_mask": (w[0] >> 24) & 0xFF,
            "fail_mask": w[1] & 0xFF,
            "cancelled": (w[1] >> 8) & 0xFF,
            "saved_mode": (w[1] >> 16) & 0xFF,
            "runs": w[2],
            "passes": w[3],
            "fails": w[4],
            "cancels": w[5],
        }

    def reset_cause(self):
        return self.o.read_byte(self.sym["g_sys_reset_cause"])

    def clock_degraded(self):
        return self.o.read_byte(self.sym["g_sys_clock_degraded"])

    def bench(self):
        fields = [
            "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
            "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
            "rx_dma_wrap", "rx_dma_err", "switch_count", "switch_last_result",
            "rx_available", "rx_capacity", "rx_peak", "tx_peak",
            "last_rx_byte", "active_mode", "req_mode", "cmd_ack", "reserved",
        ]
        w = self.o.read_words(self.sym["g_uart_bench"], len(fields))
        return dict(zip(fields, w))

    def hw_snapshot(self):
        sr = self.o.read_word(USART1_SR)
        cr1 = self.o.read_word(USART1_CR1)
        cr3 = self.o.read_word(USART1_CR3)
        return {
            "usart1_sr": sr,
            "sr_error_bits": sr & USART_SR_ERROR,
            "usart1_cr1": cr1,
            "usart1_cr3": cr3,
            "dmar": 1 if (cr3 & 0x0040) else 0,
            "idleie": 1 if (cr1 & 0x0010) else 0,
            "dma1_ccr5": self.o.read_word(DMA1_CCR5),
            "dma_ch5_enabled": 1 if (self.o.read_word(DMA1_CCR5) & 1) else 0,
        }

    # ---------- real EC11 input injection ----------
    def wheel(self, steps):
        if steps == 0:
            return
        cur = self.o.read_word(self.sym["s_total_count"])
        # 4 quadrature counts per mechanical detent; negative delta => WHEEL_DOWN
        self.o.write_word(self.sym["s_total_count"],
                          (cur - steps * 4) & 0xFFFFFFFF)
        time.sleep(0.12)

    def click(self, settle=0.18):
        self.o.write_byte(self.sym["s_single_click"], 1)
        time.sleep(settle)

    def back(self, settle=0.15):
        self.o.write_byte(self.sym["s_long_press"], 1)
        time.sleep(settle)

    def menu_state(self):
        h = self.o.read_word(self.sym["hmenu"])
        if h == 0:
            return None, -1
        w = self.o.read_word(h + 0x0C)
        return h, (w >> 16) & 0xFFFF

    def wheel_to(self, target, tries=10):
        for _ in range(tries):
            _, idx = self.menu_state()
            if idx == target:
                return True
            self.wheel(target - idx)
            time.sleep(0.06)
        return self.menu_state()[1] == target

    def ensure_ring_menu(self):
        ring = self.sym["s_menu_ring"]
        main = self.sym["s_menu_main"]
        for _ in range(10):
            h, _idx = self.menu_state()
            if h == ring:
                return True
            if h is None:
                self.click()
                continue
            if h == main:
                if not self.wheel_to(1):
                    raise RuntimeError("cannot select Ring Monitor in main menu")
                self.click()
                time.sleep(0.15)
                continue
            self.back()
        return self.menu_state()[0] == ring

    def click_item(self, index, settle=0.18):
        if not self.wheel_to(index):
            raise RuntimeError("cannot select menu item %d (now %r)"
                               % (index, self.menu_state()))
        self.click(settle)


def wait_replies(link, min_count=1, timeout=2.0):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        snap = link.snapshot()
        replies = [m.group(0).decode("utf-8", "replace").strip()
                   for m in REPLY_RE.finditer(snap)]
        if len(replies) >= min_count:
            return replies
        time.sleep(0.01)
    snap = link.snapshot()
    return [m.group(0).decode("utf-8", "replace").strip()
            for m in REPLY_RE.finditer(snap)]


def send_cmd(link, text, min_replies=1, timeout=2.0):
    link.clear()
    link.send_raw((text + "\n").encode())
    return wait_replies(link, min_replies, timeout)


def parse_stat(reply):
    out = {}
    m = re.search(r"mode=([A-Za-z0-9_]+)", reply or "")
    if m:
        out["mode"] = m.group(1)
    for k, v in re.findall(r"([a-z_]+)=(\d+)", reply or ""):
        out[k] = int(v)
    return out


def wait_mode(target, mode, timeout=1.5):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        if (target.mode() == mode and target.req_mode() == 0xFF and
                target.last_result() == 1):
            return True
        time.sleep(0.01)
    return False


def wait_demo_idle(target, timeout=12.0):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        ds = target.demo_state()
        if ds["active"] == 0:
            return ds
        time.sleep(0.05)
    return target.demo_state()


def restore_baseline(target, link, log):
    # Most robust command order: leave Echo first if it was on, then defaults.
    send_cmd(link, "echo=0")
    send_cmd(link, "wave=0,1024")
    send_cmd(link, "mode=ring")
    send_cmd(link, "plot=1")
    send_cmd(link, "flush")
    if not wait_mode(target, MODE_RING):
        raise RuntimeError("baseline mode restore failed: %r"
                           % (target.mode(), target.req_mode()))
    reps = send_cmd(link, "stat?")
    stat = parse_stat(reps[-1] if reps else "")
    return {
        "mode": MODE_NAMES.get(target.mode()),
        "req_mode": target.req_mode(),
        "echo": target.echo(),
        "vofa": target.vofa(),
        "wave_cfg": target.wave_cfg(),
        "stat_reply": reps[-1] if reps else None,
        "stat_mode": stat.get("mode"),
        "brr": target.o.read_word(USART1_BRR),
        "reset_cause": target.reset_cause(),
        "clock_degraded": target.clock_degraded(),
        "sr_error_bits": target.hw_snapshot()["sr_error_bits"],
        "pass": bool(
            target.mode() == MODE_RING and target.req_mode() == 0xFF and
            target.echo() == 0 and target.vofa() == 1 and
            target.wave_cfg() == {"period_ms": 4000, "amp": 1024} and
            stat.get("mode") == "Ring" and
            target.o.read_word(USART1_BRR) == BRR_115200
        ),
    }


def frames_from_lines(lines, start_time=None):
    frames = []
    replies = []
    for ts, line in lines:
        t = ts - start_time if start_time is not None else ts
        s = line.strip()
        if s.startswith(b"#"):
            replies.append({"t": round(t, 3), "line": s.decode("utf-8", "replace")})
            continue
        m = FIREWATER_RE.match(s)
        if m:
            frames.append({
                "t": round(t, 4),
                "values": [int(x) for x in m.groups()],
            })
    return frames, replies


def capture_wave(link, seconds):
    link.clear()
    time.sleep(0.02)
    start = time.perf_counter()
    time.sleep(seconds)
    lines = link.line_snapshot()
    frames, replies = frames_from_lines(lines, start)
    frames = [f for f in frames if f["t"] >= 0]
    return {
        "seconds": seconds,
        "raw_lines": len(lines),
        "frames": frames,
        "replies": replies,
    }


def wave_measure(frames):
    if not frames:
        return {"frames": 0, "pass": False}
    values = [f["values"][0] for f in frames]
    times = [f["t"] for f in frames]
    mid = (max(values) + min(values)) / 2.0
    crossings = []
    for i in range(1, len(values)):
        a = values[i - 1] - mid
        b = values[i] - mid
        if a <= 0.0 < b:
            frac = -a / (b - a) if b != a else 0.0
            crossings.append(times[i - 1] + frac * (times[i] - times[i - 1]))
    period = None
    if len(crossings) >= 2:
        diffs = [crossings[i] - crossings[i - 1]
                 for i in range(1, len(crossings))]
        period = sum(diffs) / len(diffs)
    return {
        "frames": len(frames),
        "wave_min": min(values),
        "wave_max": max(values),
        "upward_crossings": len(crossings),
        "estimated_period_s": round(period, 4) if period else None,
        "rx_drop_max": max(f["values"][2] for f in frames),
        "tx_drop_max": max(f["values"][3] for f in frames),
        "rx_used_max": max(f["values"][1] for f in frames),
    }


def classify_shape(frames, amp):
    """Classify the FireWater ch0 pattern as triangle / square / sawtooth."""
    values = [f["values"][0] for f in frames]
    n = len(values)
    if n < 4 or amp <= 0:
        return {"shape": "insufficient", "n": n}
    lo_hi = sum(1 for v in values
                if v <= 0.12 * amp or v >= 0.88 * amp) / float(n)
    inter = sum(1 for v in values
                if 0.15 * amp < v < 0.85 * amp) / float(n)
    diffs = [values[i] - values[i - 1] for i in range(1, n)]
    moves = [d for d in diffs if abs(d) > 0.05 * amp]
    pos_step = (sum(1 for d in moves if d > 0) / float(len(moves))
                if moves else 0.0)
    if lo_hi >= 0.75:
        shape = "square"
    elif inter >= 0.40 and pos_step >= 0.70:
        shape = "sawtooth"
    elif inter >= 0.40 and 0.25 <= pos_step <= 0.75:
        shape = "triangle"
    else:
        shape = "other"
    return {
        "shape": shape,
        "lo_hi_frac": round(lo_hi, 3),
        "inter_frac": round(inter, 3),
        "pos_step_frac": round(pos_step, 3),
    }


def classify_menu_wave(frames, expected_period_ms, expected_amp,
                       expected_shape=None):
    m = wave_measure(frames)
    exp_period = expected_period_ms / 1000.0
    exp_amp = expected_amp
    shape = classify_shape(frames, exp_amp)
    period_ok = (m["estimated_period_s"] is not None and
                 abs(m["estimated_period_s"] - exp_period) <=
                 max(0.15, 0.18 * exp_period))
    amp_ok = (m["wave_max"] >= 0.65 * exp_amp and
              m["wave_max"] <= exp_amp + 8)
    shape_ok = (expected_shape is None or
                shape.get("shape") == expected_shape)
    m.update({
        "expected_period_s": exp_period,
        "expected_amp": exp_amp,
        "shape": shape,
        "expected_shape": expected_shape,
        "period_ok": bool(period_ok),
        "amp_ok": bool(amp_ok),
        "shape_ok": bool(shape_ok),
        "drop_ok": bool(m["rx_drop_max"] == 0 and m["tx_drop_max"] == 0),
        "pass": bool(period_ok and amp_ok and shape_ok and
                     m["rx_drop_max"] == 0 and m["tx_drop_max"] == 0),
    })
    return m


def test_resources(out_dir, log):
    after = elf_resources(ELF, BIN)
    before = dict(R5_BASELINE)
    res = {
        "before_r5": before,
        "after_r6": after,
        "flash_delta_bytes": after["flash_bytes"] - before["flash_bytes"],
        "ram_delta_bytes": after["ram_bytes"] - before["ram_bytes"],
        "flash_limit_bytes": FLASH_LIMIT,
        "ram_limit_bytes": RAM_LIMIT,
        "flash_delta_target_bytes": FLASH_DELTA_TARGET,
        "flash_guard_ok": after["flash_bytes"] < FLASH_LIMIT,
        "flash_delta_target_ok": (after["flash_bytes"] - before["flash_bytes"])
                                 <= FLASH_DELTA_TARGET,
        "ram_guard_ok": after["ram_bytes"] < RAM_LIMIT,
        "pass": bool(after["flash_bytes"] < FLASH_LIMIT and
                     after["ram_bytes"] < RAM_LIMIT),
    }
    atomic_json(out_dir / "01_resources.json", res)
    log("resources: Flash %d -> %d (%+d B, %.2f%%, guard<80%%=%s, target<=+%d=%s); "
        "RAM %d -> %d (%+d B, %.2f%%)"
        % (before["flash_bytes"], after["flash_bytes"],
           res["flash_delta_bytes"], after["flash_pct"],
           "PASS" if res["flash_guard_ok"] else "FAIL",
           FLASH_DELTA_TARGET,
           "PASS" if res["flash_delta_target_ok"] else "OVER",
           before["ram_bytes"], after["ram_bytes"],
           res["ram_delta_bytes"], after["ram_pct"]))
    return res


def test_menu_ops(target, link, out_dir, log):
    result = {"rx_mode": [], "wave_presets": [], "initial": {}}
    result["initial"] = {
        "mode": MODE_NAMES.get(target.mode()),
        "wave_cfg": target.wave_cfg(),
        "menu_state": list(target.menu_state()),
    }
    if not target.ensure_ring_menu():
        raise RuntimeError("cannot enter Ring Monitor menu")
    result["ring_focus"] = list(target.menu_state())

    # ---- 1) RX Mode one-click cycle Ring -> PingPong -> SimDouble -> Ring ----
    # 临时设 2 Hz/800 便于短窗口内同时验证三种图案（Square/Saw/Triangle）。
    send_cmd(link, "wave=2,800")
    if target.wave_cfg() != {"period_ms": 500, "amp": 800}:
        raise RuntimeError("cannot set temporary fast wave for mode-shape test")
    into_mode = {MODE_PINGPONG: "square", MODE_SIMDOUBLE: "sawtooth",
                 MODE_RING: "triangle"}
    for expected in (MODE_PINGPONG, MODE_SIMDOUBLE, MODE_RING):
        before = target.mode()
        if not target.wheel_to(ITEM_RX_MODE):
            raise RuntimeError("cannot select RX Mode item")
        target.click()          # single click cycles to next strategy
        if not wait_mode(target, expected, timeout=2.0):
            raise RuntimeError("RX Mode menu did not switch %s -> %s (now %r/%r)"
                               % (MODE_NAMES.get(before),
                                  MODE_NAMES.get(expected),
                                  target.mode(), target.req_mode()))
        reps = send_cmd(link, "stat?")
        stat = parse_stat(reps[-1] if reps else "")
        cap = capture_wave(link, 1.4)
        wave = classify_menu_wave(cap["frames"], 500, 800,
                                  into_mode[expected])
        entry = {
            "step": before,
            "before": MODE_NAMES.get(before),
            "after": MODE_NAMES.get(target.mode()),
            "expected": MODE_NAMES.get(expected),
            "switch_count": target.o.read_word(
                target.sym["g_uart_bench"] + 4 * 12),
            "stat_reply": reps[-1] if reps else None,
            "stat_mode": stat.get("mode"),
            "stat_rx_drop": stat.get("rx_drop"),
            "stat_tx_drop": stat.get("tx_drop"),
            "serial_wave": wave,
            "pass": bool(
                target.mode() == expected and
                target.req_mode() == 0xFF and
                target.last_result() == 1 and
                stat.get("mode") == MODE_NAMES.get(expected) and
                stat.get("rx_drop") == 0 and stat.get("tx_drop") == 0 and
                wave["pass"] and
                wave["shape"]["shape"] == into_mode[expected]
            ),
        }
        result["rx_mode"].append(entry)
        log("RX Mode one-click %s -> %s stat=%s shape=%s serial(period=%s max=%s) pass=%s"
            % (entry["before"], entry["after"], entry["stat_mode"],
               wave["shape"]["shape"], wave["estimated_period_s"],
               wave["wave_max"], entry["pass"]))
    # restore default wave before the preset-click test
    send_cmd(link, "wave=0,1024")
    if target.wave_cfg() != {"period_ms": 4000, "amp": 1024}:
        raise RuntimeError("cannot restore default wave after mode-shape test")

    # ---- 2) Wave preset: 4 presets via a single EC11 click each ----
    if not target.wheel_to(ITEM_WAVE):
        raise RuntimeError("cannot select Wave item")
    start_wave = target.wave_cfg()
    for clicks, exp_period, exp_amp, label in WAVE_PRESETS:
        t0 = time.perf_counter()
        target.click(settle=0.12)
        # wait until SWD wave cfg changes to expected
        deadline = time.perf_counter() + 1.0
        while time.perf_counter() < deadline:
            cfg = target.wave_cfg()
            if cfg == {"period_ms": exp_period, "amp": exp_amp}:
                break
            time.sleep(0.01)
        latency_ms = round((time.perf_counter() - t0) * 1000.0, 1)
        swd_cfg = target.wave_cfg()
        cap_seconds = {4000: 8.6, 1000: 2.4, 500: 1.6}[exp_period]
        cap = capture_wave(link, cap_seconds)
        summary = classify_menu_wave(cap["frames"], exp_period, exp_amp, "triangle")
        entry = {
            "clicks_from_default": clicks,
            "label": label,
            "start_wave_cfg": start_wave,
            "swd_wave_cfg": swd_cfg,
            "swd_latency_ms": latency_ms,
            "capture_seconds": cap_seconds,
            "serial": summary,
            "swd_matches": bool(
                swd_cfg == {"period_ms": exp_period, "amp": exp_amp}),
            "pass": bool(
                swd_cfg == {"period_ms": exp_period, "amp": exp_amp} and
                summary["pass"]
            ),
        }
        result["wave_presets"].append(entry)
        log("Wave preset %s: SWD=%s latency=%.1fms serial(period=%s amp_max=%s) pass=%s"
            % (label, swd_cfg, latency_ms,
               summary["estimated_period_s"], summary["wave_max"],
               entry["pass"]))
        # dump raw numeric frames for this preset
        (out_dir / ("02_wave_%s_frames.log" % label.replace("/", "_"))).write_text(
            "".join("%.3f %s\n" % (f["t"], f["values"])
                    for f in cap["frames"]),
            encoding="utf-8")

    result["pass"] = bool(
        all(e["pass"] for e in result["rx_mode"]) and
        all(e["pass"] for e in result["wave_presets"]) and
        target.mode() == MODE_RING and
        target.wave_cfg() == {"period_ms": 4000, "amp": 1024}
    )
    atomic_json(out_dir / "02_menu_ops.json", result)
    log("menu ops pass=%s" % result["pass"])
    return result


def capture_demo(target, link, max_seconds=12.0):
    """Run one full Demo test already triggered; capture serial and SWD stages."""
    link.clear()
    start = time.perf_counter()
    stage_log = []
    menu_nudge = None
    sent_cmd = False
    saw_active = False
    last_poll = -1.0

    while time.perf_counter() - start < max_seconds:
        elapsed = time.perf_counter() - start
        if not sent_cmd and elapsed >= 2.8:
            link.send_raw(b"stat?\n")
            sent_cmd = True
        if (elapsed - last_poll) >= 0.12:
            ds = target.demo_state()
            mode = target.mode()
            wc = target.wave_cfg()
            stage_log.append({
                "t": round(elapsed, 3),
                "demo": ds,
                "mode": mode,
                "wave": wc,
            })
            if ds["active"]:
                saw_active = True
            if (menu_nudge is None and ds["active"] and ds["stage"] >= 2):
                h, idx = target.menu_state()
                target.wheel(1)
                h2, idx2 = target.menu_state()
                target.wheel(-1)
                h3, idx3 = target.menu_state()
                menu_nudge = {
                    "t": round(time.perf_counter() - start, 3),
                    "before_index": idx,
                    "during_index": idx2,
                    "after_index": idx3,
                    "during_demo_active": bool(ds["active"]),
                    "pass": bool(h == h2 == h3 and idx2 == idx + 1 and
                                 idx3 == idx),
                }
            last_poll = time.perf_counter() - start
            if saw_active and ds["active"] == 0:
                break
        time.sleep(0.01)

    elapsed = time.perf_counter() - start
    lines = link.line_snapshot()
    frames, replies = frames_from_lines(lines, start)
    return {
        "seconds": round(elapsed, 3),
        "frames": frames,
        "replies": replies,
        "stage_log": stage_log,
        "menu_nudge": menu_nudge,
    }


def stage_windows(stage_log):
    windows = {}
    for stage in (1, 2, 3):
        obs = [e for e in stage_log if e["demo"]["stage"] == stage]
        if not obs:
            continue
        windows[stage] = (obs[0]["t"], obs[-1]["t"])
    return windows


def test_demo_run(target, link, out_dir, log):
    if not target.ensure_ring_menu():
        raise RuntimeError("cannot enter Ring Monitor menu")
    reset_before = target.reset_cause()
    base_state = {
        "mode": target.mode(),
        "wave": target.wave_cfg(),
        "vofa": target.vofa(),
        "echo": target.echo(),
        "reset_cause": reset_before,
    }
    if not target.wheel_to(ITEM_DEMO):
        raise RuntimeError("cannot select Demo item")
    target.click(settle=0.12)
    cap = capture_demo(target, link)
    ds_final = wait_demo_idle(target, timeout=1.0)
    final_mode = target.mode()
    final_wave = target.wave_cfg()
    final_vofa = target.vofa()
    final_echo = target.echo()
    reset_after = target.reset_cause()

    frames = cap["frames"]
    # A stage window only covers observations where the demo stage, active
    # strategy and wave config all match that stage's expected target.  This
    # excludes the brief switch/restore transition at stage boundaries.
    windows = {}
    for stage, mode, period_ms, amp, _shape_name in DEMO_STAGES:
        obs = [e for e in cap["stage_log"]
               if e["demo"]["stage"] == stage and e["mode"] == mode and
               e["wave"] == {"period_ms": period_ms, "amp": amp}]
        if obs:
            windows[stage] = (obs[0]["t"], obs[-1]["t"])
    stage_checks = []
    for stage, mode, period_ms, amp, shape_name in DEMO_STAGES:
        win = windows.get(stage)
        seg = []
        if win is not None:
            lo, hi = win[0], win[1]
            seg = [f for f in frames if lo <= f["t"] <= hi]
        summary = classify_menu_wave(seg, period_ms, amp, shape_name)
        obs = [e for e in cap["stage_log"]
               if e["demo"]["stage"] == stage and
               e["demo"]["done_mask"] & (1 << (stage - 1))]
        swd_obs = [e for e in cap["stage_log"] if e["demo"]["stage"] == stage]
        mode_ok = any(e["mode"] == mode for e in swd_obs)
        cfg_ok = any(e["wave"] == {"period_ms": period_ms, "amp": amp}
                     for e in swd_obs)
        entry = {
            "stage": stage,
            "expected_mode": MODE_NAMES[mode],
            "expected_wave": {"period_ms": period_ms, "amp": amp},
            "expected_shape": shape_name,
            "window": list(win) if win else None,
            "swd_observations": len(swd_obs),
            "swd_mode_seen": mode_ok,
            "swd_wave_seen": cfg_ok,
            "swd_done_observed": bool(obs),
            "serial": summary,
            "pass": bool(mode_ok and cfg_ok and summary["pass"]),
        }
        stage_checks.append(entry)
        log("Demo stage %d %s: window=%s swd_mode=%s swd_wave=%s "
            "serial(period=%s max=%s shape=%s) pass=%s"
            % (stage, entry["expected_mode"], entry["window"],
               mode_ok, cfg_ok, summary["estimated_period_s"],
               summary["wave_max"], summary["shape"]["shape"],
               entry["pass"]))

    stage_order = []
    for e in cap["stage_log"]:
        st = e["demo"]["stage"]
        if not stage_order or stage_order[-1] != st:
            stage_order.append(st)
    all_frames_drop_zero = bool(frames) and all(
        f["values"][2] == 0 and f["values"][3] == 0 for f in frames)
    stat_replies = [r for r in cap["replies"] if r["line"].startswith("#stat")]
    mid_stat_ok = any(
        "#stat mode=" in r["line"] and "rx_drop=0" in r["line"] and
        "tx_drop=0" in r["line"] for r in stat_replies)
    nudge = cap["menu_nudge"] or {}

    result = {
        "baseline": base_state,
        "duration_s": cap["seconds"],
        "stage_order": stage_order,
        "stage_checks": stage_checks,
        "frame_count": len(frames),
        "all_frames_rx_tx_drop_zero": all_frames_drop_zero,
        "mid_run_stat_replies": stat_replies,
        "mid_run_serial_stat_ok": mid_stat_ok,
        "menu_nudge_during_demo": nudge,
        "final_demo_state": ds_final,
        "final_mode": MODE_NAMES.get(final_mode),
        "final_wave": final_wave,
        "final_vofa": final_vofa,
        "final_echo": final_echo,
        "reset_cause_before": reset_before,
        "reset_cause_after": reset_after,
        "no_reset": bool(reset_before == reset_after),
        "baseline_restore_ok": bool(
            final_mode == base_state["mode"] and
            final_wave == {"period_ms": 4000, "amp": 1024} and
            final_vofa == 1 and final_echo == 0
        ),
        "pass": bool(
            ds_final["result"] == 2 and ds_final["active"] == 0 and
            ds_final["done_mask"] == 0x07 and ds_final["fail_mask"] == 0 and
            ds_final["cancelled"] == 0 and
            stage_order == [1, 2, 3, 0] and
            all(e["pass"] for e in stage_checks) and
            result_all_drops_ok(frames) and
            mid_stat_ok and nudge.get("pass", False) and
            final_mode == base_state["mode"] and
            final_wave == {"period_ms": 4000, "amp": 1024} and
            final_vofa == 1 and final_echo == 0 and
            reset_before == reset_after
        ),
    }
    # raw artifacts
    (out_dir / "03_demo_frames.log").write_text(
        "".join("%.3f %s\n" % (f["t"], f["values"]) for f in frames),
        encoding="utf-8")
    (out_dir / "03_demo_stage_log.json").write_text(
        json.dumps(cap["stage_log"], indent=2, ensure_ascii=False),
        encoding="utf-8")
    atomic_json(out_dir / "03_demo_run.json", result)
    log("Demo run: duration=%.2fs frames=%d stages=%s final=%s pass=%s"
        % (cap["seconds"], len(frames), stage_order, ds_final,
           result["pass"]))
    return result


def result_all_drops_ok(frames):
    return bool(frames) and all(
        f["values"][2] == 0 and f["values"][3] == 0 for f in frames)


def test_demo_cancel(target, link, out_dir, log):
    if not target.ensure_ring_menu():
        raise RuntimeError("cannot enter Ring Monitor menu")
    if not target.wheel_to(ITEM_DEMO):
        raise RuntimeError("cannot select Demo item")
    reset_before = target.reset_cause()
    before_runs = target.demo_state()["runs"]
    before_cancels = target.demo_state()["cancels"]
    target.click(settle=0.12)
    t0 = time.perf_counter()
    deadline = t0 + 4.0
    reached_stage2 = False
    while time.perf_counter() < deadline:
        ds = target.demo_state()
        if ds["active"] and ds["stage"] >= 2 and target.mode() == MODE_PINGPONG:
            reached_stage2 = True
            break
        if not ds["active"]:
            break
        time.sleep(0.04)
    cancelled_at = time.perf_counter() - t0
    target.click(settle=0.12)   # second click cancels
    ds_final = wait_demo_idle(target, timeout=3.0)
    restore_s = time.perf_counter() - t0
    reset_after = target.reset_cause()
    final_mode = target.mode()
    final_wave = target.wave_cfg()
    result = {
        "reached_stage2_pingpong": reached_stage2,
        "cancel_click_at_s": round(cancelled_at, 3),
        "finished_at_s": round(restore_s, 3),
        "demo_state": ds_final,
        "final_mode": MODE_NAMES.get(final_mode),
        "final_wave": final_wave,
        "final_vofa": target.vofa(),
        "final_echo": target.echo(),
        "reset_cause_before": reset_before,
        "reset_cause_after": reset_after,
        "no_reset": bool(reset_before == reset_after),
        "pass": bool(
            reached_stage2 and ds_final["active"] == 0 and
            ds_final["result"] == 4 and ds_final["cancelled"] == 1 and
            ds_final["runs"] == before_runs + 1 and
            ds_final["cancels"] == before_cancels + 1 and
            final_mode == MODE_RING and
            final_wave == {"period_ms": 4000, "amp": 1024} and
            target.vofa() == 1 and target.echo() == 0 and
            reset_before == reset_after
        ),
    }
    atomic_json(out_dir / "04_demo_cancel.json", result)
    log("Demo cancel: stage2=%s duration=%.2fs state=%s pass=%s"
        % (reached_stage2, restore_s, ds_final, result["pass"]))
    return result


def final_baseline(target, link, out_dir, log, reset_expect):
    baseline = restore_baseline(target, link, log)
    baseline["reset_expect"] = reset_expect
    baseline["no_reset"] = bool(baseline["reset_cause"] == reset_expect)
    cap = capture_wave(link, 1.3)
    frames = cap["frames"]
    baseline["vofa_frames_1_3s"] = len(frames)
    baseline["vofa_frames_ok"] = bool(
        len(frames) >= 5 and result_all_drops_ok(frames))
    baseline["hw"] = target.hw_snapshot()
    baseline["bench"] = target.bench()
    baseline["reset_cause"] = target.reset_cause()
    baseline["clock_degraded"] = target.clock_degraded()
    baseline["openocd_online"] = True
    baseline["pass"] = bool(
        baseline["pass"] and baseline["no_reset"] and
        baseline["vofa_frames_ok"] and
        baseline["hw"]["sr_error_bits"] == 0 and
        baseline["clock_degraded"] == 0
    )
    atomic_json(out_dir / "baseline_restored.json", baseline)
    log("baseline restored: mode=%s brr=0x%X echo=%d vofa=%d wave=%s "
        "frames=%d reset=%s pass=%s"
        % (baseline["mode"], baseline["brr"], baseline["echo"],
           baseline["vofa"], baseline["wave_cfg"],
           baseline["vofa_frames_1_3s"], baseline["no_reset"],
           baseline["pass"]))
    return baseline


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--ocd-port", type=int, default=4444)
    ap.add_argument("--out-dir", default=str(OUT_DEFAULT))
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    log = RunLog(out_dir / "run.log")
    sym, optional = resolve_symbols(ELF)
    meta = {
        "started_at": datetime.now(timezone.utc).isoformat(),
        "port": args.port,
        "elf": str(ELF),
        "symbols": {k: hex(v) for k, v in sym.items()},
        "symbol_sizes": optional,
        "baud": DEFAULT_BAUD,
        "event_injection": "SWD writes to s_total_count (4 counts/detent) and "
                           "s_single_click (real menu event flag); no result variable write",
        "honest_scope": "SWD-injected events verified; physical EC11 rotation "
                        "and OLED visual appearance need user desktop check",
    }
    result = {"meta": meta, "tests": {}}
    link = target = ocd = None
    try:
        log("symbols: %s" % meta["symbols"])
        result["tests"]["resources"] = test_resources(out_dir, log)
        ocd = Ocd(args.ocd_port)
        link = SerialLink(args.port, DEFAULT_BAUD)
        target = Target(ocd, sym, link)
        time.sleep(0.3)

        # Bring board to the known default baseline before any menu injection.
        base0 = restore_baseline(target, link, log)
        result["tests"]["initial_baseline"] = base0
        if not base0["pass"]:
            raise RuntimeError("initial baseline restore failed: %r" % base0)
        reset_expect = target.reset_cause()
        log("initial baseline ok, reset_cause=0x%02X" % reset_expect)

        result["tests"]["menu_ops"] = test_menu_ops(target, link, out_dir, log)
        if not result["tests"]["menu_ops"]["pass"]:
            log("WARNING: menu ops had failures, continuing to demo capture")

        # Cancel test first, then the full run so the final demo status is PASS.
        result["tests"]["demo_cancel"] = test_demo_cancel(
            target, link, out_dir, log)
        result["tests"]["demo_run"] = test_demo_run(target, link, out_dir, log)
        result["tests"]["baseline_restored"] = final_baseline(
            target, link, out_dir, log, reset_expect)

    except Exception as exc:
        log("ERROR: %r" % (exc,))
        result["error"] = repr(exc)
    finally:
        try:
            if target is not None and link is not None and \
                    "baseline_restored" not in result["tests"]:
                result["tests"]["baseline_restored"] = final_baseline(
                    target, link, out_dir, log,
                    result.get("tests", {}).get("initial_baseline", {})
                    .get("reset_cause", 0))
            if target is not None:
                final = {
                    "active_mode": target.mode(),
                    "req_mode": target.req_mode(),
                    "echo": target.echo(),
                    "vofa": target.vofa(),
                    "wave_cfg": target.wave_cfg(),
                    "demo_state": target.demo_state(),
                    "reset_cause": target.reset_cause(),
                    "clock_degraded": target.clock_degraded(),
                    "hw": target.hw_snapshot(),
                    "brr": target.o.read_word(USART1_BRR),
                    "openocd_online": True,
                }
                result["final_state"] = final
                atomic_json(out_dir / "final_state.json", final)
                log("final_state: mode=%s brr=0x%X echo=%d vofa=%d wave=%s"
                    % (MODE_NAMES.get(final["active_mode"]), final["brr"],
                       final["echo"], final["vofa"], final["wave_cfg"]))
        except Exception as exc:
            log("final state failed: %r" % (exc,))
            result["final_state_error"] = repr(exc)
        if link is not None:
            link.close()
        if ocd is not None:
            ocd.close()

    result["meta"]["finished_at"] = datetime.now(timezone.utc).isoformat()
    summary = {
        "resources": bool(result["tests"].get("resources", {}).get("pass")),
        "menu_ops": bool(result["tests"].get("menu_ops", {}).get("pass")),
        "demo_run": bool(result["tests"].get("demo_run", {}).get("pass")),
        "demo_cancel": bool(result["tests"].get("demo_cancel", {}).get("pass")),
        "baseline_restored": bool(
            result["tests"].get("baseline_restored", {}).get("pass")),
    }
    result["summary"] = summary
    atomic_json(out_dir / "raw_results.json", result)
    print("=== R6 summary ===")
    for k, v in summary.items():
        print("%-20s %s" % (k, "PASS" if v else "FAIL"))
    print("raw data:", out_dir)
    return 0 if all(summary.values()) and "error" not in result else 1


if __name__ == "__main__":
    sys.exit(main())
