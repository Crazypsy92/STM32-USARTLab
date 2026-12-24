#!/usr/bin/env python3
"""R5 union RX pool + decoupled serial command parser bench (PC side, stdlib only).

Verifies on real hardware (STM32F103 USART1 PA9/PA10 <-> CH340 /dev/ttyUSB0,
OpenOCD 127.0.0.1:4444):
  1) resource comparison: R4 baseline vs current ELF Flash/RAM/bin;
  2) shared union pool regression @460800: >=9 runtime hot switches across
     Ring/PingPong/SimDouble, each followed by a byte-exact 2048 B echo;
  3) command parser full matrix on all three strategies @460800:
       mode= / stat? / flush / plot= / echo= / wave=2,500
       split packet (byte-by-byte), coalesced 3 commands, >128 B overlong
       garbage + immediate legal stat?, invalid args;
     every reply is a '#' line so FireWater numeric frames keep parsing;
  4) restore default baseline Ring + 115200 + Vofa Plot ON + Echo OFF and keep
     OpenOCD online.

All results are written as raw JSON/log under docs/hw_verify/R5_union_cmd/.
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
MAP = ROOT / "build" / "Debug" / "STM32-USARTLab.map"
OUT_DEFAULT = ROOT / "docs" / "hw_verify" / "R5_union_cmd"

# R4 clean-build baseline (docs/hw_verify/R4_strategy_bench/result.md)
R4_BASELINE = {
    "flash_bytes": 43760,
    "ram_bytes": 11464,
    "bin_bytes": 43760,
    "bin_sha256": "1a659ff0d70fdda97ef5b13a31f1c0720bfcbafd5e43a52d47ba9dd2c4f3a762",
    "elf_sha256": "82385a5f23b40f9b2a8481c50b3be60bb214216643c5fa27c1cd4f4d7a5eb874",
}
RAM_TARGET_MAX = 9600  # "压回 9.6 KB 以内" (9.6 KiB = 9830 B; strict decimal 9600 B)

USART1_SR = 0x40013800
USART1_DR = 0x40013804
USART1_BRR = 0x40013808
USART1_CR1 = 0x4001380C
USART1_CR3 = 0x40013814
DMA1_CCR5 = 0x40020058

CR1_UE = 0x2000
CR1_IDLEIE = 0x0010
CR3_DMAR = 0x0040
USART_SR_ERROR = 0x000F
USART_SR_IDLE = 0x0010
USART_SR_RXNE = 0x0020

MODE_RING = 0
MODE_PINGPONG = 1
MODE_SIMDOUBLE = 2
MODE_NAMES = {0: "Ring", 1: "PingPong", 2: "SimDouble"}
MODE_ARGS = {0: "ring", 1: "pingpong", 2: "simdouble"}
MODE_NONE = 0xFF

CMD_FLUSH_RX = 0x01
CMD_CLEAR_STATS = 0x02

BAUD_TABLE = [(115200, 0x271), (460800, 0x9C)]
BRR_BY_BAUD = dict(BAUD_TABLE)
DEFAULT_BAUD = 115200
TEST_BAUD = 460800

BENCH_FIELDS = [
    "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
    "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
    "rx_dma_wrap", "rx_dma_err", "switch_count", "switch_last_result",
    "rx_available", "rx_capacity", "rx_peak", "tx_peak", "last_rx_byte",
    "active_mode", "req_mode", "cmd_ack", "reserved",
]
BENCH_WORDS = len(BENCH_FIELDS)

REPLY_RE = re.compile(rb"(?m)^#[^\n]*\n")
FIREWATER_RE = re.compile(rb"(?m)^(\d+),(\d+),(\d+),(\d+)\r?\n")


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
        "g_uart_strategy_mode", "g_uart_strategy_req", "g_uart_strategy_cmd",
        "g_uart_strategy_ack", "g_uart_strategy_switch_count",
        "g_uart_strategy_last_result", "g_uart_bench", "g_usart_test",
        "g_vofa_plot_enabled", "g_sys_reset_cause", "g_sys_clock_degraded",
        "g_sys_reset_csr_raw",
    ]
    missing = [n for n in required if n not in full]
    if missing:
        raise RuntimeError("missing ELF symbols: %s" % missing)
    sym = {n: full[n][0] for n in required}
    optional = {}
    for n in ("s_vofa_wave_period_ms", "s_vofa_wave_amp", "s_rx_pool",
              "hMyUart", "s_line", "s_reply"):
        if n in full:
            optional[n] = {"addr": full[n][0], "size": full[n][1]}
    return sym, optional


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

    def cmd(self, command, settle=0.04):
        self.sock.sendall((command + "\n").encode())
        time.sleep(settle)
        out = bytearray()
        self.sock.settimeout(0.05)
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


class Board:
    def __init__(self, ocd, sym, optional):
        self.o = ocd
        self.sym = sym
        self.optional = optional

    def bench(self):
        w = self.o.read_words(self.sym["g_uart_bench"], BENCH_WORDS)
        return dict(zip(BENCH_FIELDS, w))

    def set_echo(self, enable):
        addr = self.sym["g_usart_test"]
        self.o.write_byte(addr, 1 if enable else 0)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != (1 if enable else 0):
            raise RuntimeError("echo write mismatch: %r" % got)
        return got

    def get_echo(self):
        return self.o.read_byte(self.sym["g_usart_test"])

    def set_vofa(self, enable):
        addr = self.sym["g_vofa_plot_enabled"]
        self.o.write_byte(addr, 1 if enable else 0)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != (1 if enable else 0):
            raise RuntimeError("vofa write mismatch: %r" % got)
        return got

    def get_vofa(self):
        return self.o.read_byte(self.sym["g_vofa_plot_enabled"])

    def get_wave_cfg(self):
        p = self.optional.get("s_vofa_wave_period_ms")
        a = self.optional.get("s_vofa_wave_amp")
        if p is None or a is None:
            return None
        return {
            "period_ms": self.o.read_word(p["addr"]),
            "amp": int(self.o.read_byte(a["addr"]) |
                       (self.o.read_byte(a["addr"] + 1) << 8)),
        }

    def set_baud_mcu(self, brr):
        cr1 = self.o.read_word(USART1_CR1)
        self.o.write_word(USART1_CR1, cr1 & ~CR1_UE)
        time.sleep(0.01)
        self.o.write_word(USART1_BRR, brr)
        self.o.read_word(USART1_SR)
        self.o.read_word(USART1_DR)
        self.o.write_word(USART1_CR1, cr1 | CR1_UE)
        time.sleep(0.02)
        return self.o.read_word(USART1_BRR)

    def switch_mode_swd(self, mode, timeout=2.0):
        start = self.bench()
        if start["active_mode"] == mode and start["req_mode"] == MODE_NONE:
            return {"already_active": True, "before": start, "after": start}
        req_addr = self.sym["g_uart_strategy_req"]
        for _ in range(3):
            self.o.write_byte(req_addr, mode)
            deadline = time.perf_counter() + timeout
            while time.perf_counter() < deadline:
                b = self.bench()
                if (b["req_mode"] == MODE_NONE and
                        b["active_mode"] == mode and
                        b["switch_last_result"] == 1):
                    time.sleep(0.01)
                    return {"already_active": False, "before": start,
                            "after": self.bench()}
                time.sleep(0.004)
        raise RuntimeError("SWD switch to %d timed out: %r" % (mode, self.bench()))

    def command(self, bits, timeout=1.5):
        ack_addr = self.sym["g_uart_strategy_ack"]
        cmd_addr = self.sym["g_uart_strategy_cmd"]
        old = self.o.read_byte(ack_addr)
        for _ in range(3):
            self.o.write_byte(cmd_addr, bits)
            deadline = time.perf_counter() + timeout
            while time.perf_counter() < deadline:
                b = self.bench()
                if b["cmd_ack"] != old and self.o.read_byte(cmd_addr) == 0:
                    return {"ack_before": old, "ack_after": b["cmd_ack"]}
                time.sleep(0.003)
        raise RuntimeError("command 0x%02X timed out" % bits)

    def sr(self):
        return self.o.read_word(USART1_SR)

    def dma_ccr5(self):
        return self.o.read_word(DMA1_CCR5)

    def reset_cause(self):
        return self.o.read_byte(self.sym["g_sys_reset_cause"])

    def clock_degraded(self):
        return self.o.read_byte(self.sym["g_sys_clock_degraded"])

    def hw_snapshot(self):
        sr = self.sr()
        cr1 = self.o.read_word(USART1_CR1)
        cr3 = self.o.read_word(USART1_CR3)
        return {
            "usart1_sr": sr,
            "sr_error_bits": sr & USART_SR_ERROR,
            "usart1_cr1": cr1,
            "usart1_cr3": cr3,
            "dmar": 1 if (cr3 & CR3_DMAR) else 0,
            "idleie": 1 if (cr1 & CR1_IDLEIE) else 0,
            "dma1_ccr5": self.dma_ccr5(),
            "dma_ch5_enabled": 1 if (self.dma_ccr5() & 1) else 0,
        }


class SerialLink:
    def __init__(self, path, baud=DEFAULT_BAUD):
        self.path = path
        self.baud = baud
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self._apply_baud(baud)
        self.buf = bytearray()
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

    def set_baud(self, baud):
        try:
            termios.tcdrain(self.fd)
        except OSError:
            pass
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        self._apply_baud(baud)
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        time.sleep(0.05)

    def tcdrain(self):
        try:
            termios.tcdrain(self.fd)
        except OSError:
            pass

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
            if data:
                with self.lock:
                    self.buf.extend(data)

    def clear(self):
        with self.lock:
            self.buf.clear()

    def snapshot(self):
        with self.lock:
            return bytes(self.buf)

    def write_all(self, data, timeout=None):
        view = memoryview(data)
        sent = 0
        if timeout is None:
            timeout = max(1.0, len(data) / (self.baud / 10.0) * 3.0 + 1.0)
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


def safe_payload(n, seed=0):
    return bytes(0xC0 + ((seed + i * 37 + 11) & 0x3F) for i in range(n))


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
    link.write_all((text + "\n").encode())
    return wait_replies(link, min_replies, timeout)


def send_cmd_bytes(link, chunks, gap, min_replies=1, timeout=2.5):
    link.clear()
    for b in chunks:
        link.write_all(bytes([b]))
        time.sleep(gap)
    return wait_replies(link, min_replies, timeout)


def parse_stat(reply):
    out = {}
    m = re.search(r"mode=([A-Za-z0-9_]+)", reply)
    if m:
        out["mode"] = m.group(1)
    for k, v in re.findall(r"([a-z_]+)=(\d+)", reply):
        out[k] = int(v)
    return out


def wait_mode(board, mode, timeout=2.0):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        b = board.bench()
        if (b["active_mode"] == mode and b["req_mode"] == MODE_NONE and
                b["switch_last_result"] == 1):
            return b
        time.sleep(0.005)
    raise RuntimeError("serial mode switch to %d timed out: %r"
                       % (mode, board.bench()))


def wait_echo_exact(link, payload, timeout=3.0):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        got = link.snapshot()
        if len(got) >= len(payload):
            return got
        time.sleep(0.005)
    return link.snapshot()


def capture_firewater(link, seconds, poll=0.01):
    link.clear()
    processed = 0
    frames = []
    start = time.perf_counter()
    while time.perf_counter() - start < seconds:
        time.sleep(poll)
        snap = link.snapshot()
        if len(snap) <= processed:
            continue
        chunk = snap[processed:]
        idx = chunk.rfind(b"\n")
        if idx < 0:
            continue
        complete = chunk[:idx + 1]
        processed += idx + 1
        for line in complete.splitlines():
            m = re.fullmatch(rb"(\d+),(\d+),(\d+),(\d+)", line.strip())
            if m:
                frames.append((time.perf_counter() - start,
                               [int(x) for x in m.groups()]))
            elif line.startswith(b"#"):
                # reply line interleaved with numeric frames: ignored by FireWater
                pass
    return frames


def estimate_period_frames(values):
    """Dominant period in samples via autocorrelation (triangle wave)."""
    n = len(values)
    if n < 8:
        return None, []
    mean = sum(values) / float(n)
    x = [v - mean for v in values]
    max_lag = min(n // 2, max(2, n - 6))
    corrs = []
    for lag in range(2, max_lag + 1):
        s = sum(x[i] * x[i + lag] for i in range(n - lag))
        a = sum(x[i] * x[i] for i in range(n - lag))
        b = sum(x[i + lag] * x[i + lag] for i in range(n - lag))
        c = s / ((a * b) ** 0.5) if a > 0 and b > 0 else 0.0
        corrs.append((lag, round(c, 4)))
    if not corrs:
        return None, []
    best = max(c for _, c in corrs)
    if best <= 0:
        return None, corrs
    # smallest lag that is nearly as good as the best correlation
    for lag, c in corrs:
        if c >= 0.90 * best:
            return lag, corrs
    return corrs[0][0], corrs


def wave_summary(frames):
    if not frames:
        return {"frames": 0, "pass": False}
    times = [t for t, _ in frames]
    waves = [v[0] for _, v in frames]
    others = [v[1:] for _, v in frames]
    n = len(frames)
    avg_dt = (times[-1] - times[0]) / float(n - 1) if n > 1 else 0.0
    lag, corrs = estimate_period_frames(waves)
    return {
        "frames": n,
        "avg_frame_interval_s": round(avg_dt, 4),
        "wave_max": max(waves),
        "wave_min": min(waves),
        "wave_values_sample": waves[:12],
        "rx_used_max": max(v[0] for v in others),
        "rx_drop_max": max(v[1] for v in others),
        "tx_drop_max": max(v[2] for v in others),
        "period_lag_frames": lag,
        "estimated_period_s": round(lag * avg_dt, 3) if lag and avg_dt else None,
        "autocorr_top": corrs[:8],
    }


def count_numeric_frames(data):
    return len(FIREWATER_RE.findall(data))


def test_resources(out_dir, log):
    after = elf_resources(ELF, BIN)
    before = dict(R4_BASELINE)
    reclaimed = before["ram_bytes"] - after["ram_bytes"]
    res = {
        "before_r4": before,
        "after_r5": after,
        "ram_reclaimed_bytes": reclaimed,
        "ram_target_max_bytes": RAM_TARGET_MAX,
        "flash_delta_bytes": after["flash_bytes"] - before["flash_bytes"],
        "pass": bool(
            reclaimed >= 1843 and
            after["ram_bytes"] <= 9830 and
            after["flash_bytes"] <= 52428
        ),
        "notes": [
            "before values are the R4 clean-build baseline recorded in "
            "docs/hw_verify/R4_strategy_bench/result.md",
            "after values parse arm-none-eabi-size on the freshly clean-built ELF; "
            "RAM includes .data + .bss + _user_heap_stack reservation",
        ],
    }
    atomic_json(out_dir / "01_resources.json", res)
    log("resources: Flash %d -> %d (%+d B), RAM %d -> %d (%+d B), reclaimed %d B, target<=%d: %s"
        % (before["flash_bytes"], after["flash_bytes"], res["flash_delta_bytes"],
           before["ram_bytes"], after["ram_bytes"], -reclaimed, reclaimed,
           RAM_TARGET_MAX, "PASS" if res["pass"] else "FAIL"))
    return res


def test_hot_switch_pool(link, board, log, out_dir):
    board.set_echo(False)
    board.set_vofa(False)
    board.set_baud_mcu(BRR_BY_BAUD[TEST_BAUD])
    link.set_baud(TEST_BAUD)
    board.switch_mode_swd(MODE_RING)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.05)

    rows = []
    reset_before = board.reset_cause()
    clock_before = board.clock_degraded()
    targets = [MODE_PINGPONG, MODE_SIMDOUBLE, MODE_RING] * 3
    overall = True
    for idx, target in enumerate(targets, 1):
        before = board.bench()
        replies = send_cmd(link, "mode=" + MODE_ARGS[target])
        cmd_ok = bool(replies) and replies[-1] == "#ok mode=" + MODE_ARGS[target]
        b_after_switch = wait_mode(board, target)
        switch_delta = b_after_switch["switch_count"] - before["switch_count"]

        # enable Echo through the serial parser (also proves parser drives mutex)
        reps = send_cmd(link, "echo=1")
        echo_cmd_ok = bool(reps) and reps[-1] == "#ok echo=1"
        echo_on = board.get_echo() == 1
        vofa_off = board.get_vofa() == 0

        board.command(CMD_CLEAR_STATS)
        time.sleep(0.02)
        link.clear()
        payload = safe_payload(2048, seed=idx * 7 + target)
        sent = link.write_all(payload)
        got = wait_echo_exact(link, payload, timeout=3.0)
        time.sleep(0.02)
        got = link.snapshot()
        wrong = sum(1 for a, b in zip(payload, got) if a != b) + abs(len(payload) - len(got))
        exact = (sent == len(payload) and got == payload)
        st = board.bench()
        hw = board.hw_snapshot()

        # return to parser mode via serial while Echo is ON: a leading '\n'
        # clears the long binary line, then echo=0 is parsed by the feed path
        link.clear()
        link.write_all(b"\necho=0\n")
        reps_off = wait_replies(link, 1, timeout=2.0)
        echo_off_cmd_ok = bool(reps_off) and reps_off[-1] == "#ok echo=0"
        echo_off = board.get_echo() == 0

        errors = {k: st[k] for k in
                  ("rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_dma_err")}
        row = {
            "event": idx,
            "target_mode": MODE_NAMES[target],
            "active_mode": b_after_switch["active_mode"],
            "switch_count_delta": switch_delta,
            "mode_cmd_reply": replies[-1] if replies else None,
            "mode_cmd_ok": cmd_ok,
            "echo_on_cmd_ok": echo_cmd_ok,
            "echo_on_state": echo_on,
            "vofa_off_after_echo_on": vofa_off,
            "payload_bytes": len(payload),
            "sent_bytes": sent,
            "received_bytes": len(got),
            "wrong_bytes_or_len_diff": wrong,
            "byte_exact": exact,
            "rx_total": st["rx_total"],
            "rx_dropped": st["rx_dropped"],
            "tx_total": st["tx_total"],
            "tx_dropped": st["tx_dropped"],
            "tx_sent": st["tx_sent"],
            "rx_available": st["rx_available"],
            "errors": errors,
            "hw": hw,
            "echo_off_cmd_ok": echo_off_cmd_ok,
            "echo_off_state": echo_off,
        }
        row["pass"] = bool(
            cmd_ok and switch_delta == 1 and b_after_switch["active_mode"] == target
            and echo_cmd_ok and echo_on and vofa_off
            and exact and wrong == 0
            and st["rx_total"] == len(payload)
            and st["rx_dropped"] == 0
            and st["tx_dropped"] == 0
            and st["rx_available"] == 0
            and all(errors[k] == 0 for k in ("rx_ore", "rx_fe", "rx_pe", "rx_dma_err"))
            and hw["sr_error_bits"] == 0
            and echo_off_cmd_ok and echo_off
        )
        overall = overall and row["pass"]
        rows.append(row)
        log("hot switch %d/9 %s -> %s: exact=%s wrong=%d rx_drop=%d tx_drop=%d "
            "rx_ne=%d sr_err=%d pass=%s"
            % (idx, MODE_NAMES[before["active_mode"]], MODE_NAMES[target],
               exact, wrong, st["rx_dropped"], st["tx_dropped"],
               st["rx_ne"], hw["sr_error_bits"], row["pass"]))
        atomic_json(out_dir / "02_shared_pool_stress.json", {
            "baud": TEST_BAUD,
            "rows": rows,
            "events": len(rows),
            "pass": overall,
        })

    board.set_echo(False)
    board.set_vofa(False)
    res = {
        "baud": TEST_BAUD,
        "switch_events": len(rows),
        "payload_bytes_each": 2048,
        "reset_cause_before": reset_before,
        "reset_cause_after": board.reset_cause(),
        "clock_degraded_before": clock_before,
        "clock_degraded_after": board.clock_degraded(),
        "rows": rows,
        "pass": bool(overall and len(rows) == 9),
    }
    atomic_json(out_dir / "02_shared_pool_stress.json", res)
    log("shared pool stress: %d/%d events pass" %
        (sum(1 for r in rows if r["pass"]), len(rows)))
    return res


def check_swd_state(board, mode, label, log):
    b = board.bench()
    return {
        "label": label,
        "bench": b,
        "mode_ok": b["active_mode"] == mode and b["req_mode"] == MODE_NONE,
    }


def test_cmd_parser(link, board, log, out_dir):
    board.set_echo(False)
    board.set_vofa(False)
    board.set_baud_mcu(BRR_BY_BAUD[TEST_BAUD])
    link.set_baud(TEST_BAUD)
    board.switch_mode_swd(MODE_RING)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.05)

    rows = []
    reset_before = board.reset_cause()
    clock_before = board.clock_degraded()

    for target in (MODE_PINGPONG, MODE_SIMDOUBLE, MODE_RING):
        mode_name = MODE_NAMES[target]
        arg = MODE_ARGS[target]
        log("=== command suite mode=%s ===" % mode_name)
        row = {"mode": mode_name}
        all_ok = True

        # 1) mode= remote hot switch
        before = board.bench()
        reps = send_cmd(link, "mode=" + arg)
        b_after = wait_mode(board, target)
        row["mode_cmd"] = {
            "reply": reps[-1] if reps else None,
            "ok": bool(reps) and reps[-1] == "#ok mode=" + arg,
            "active_mode": b_after["active_mode"],
            "switch_count_delta": b_after["switch_count"] - before["switch_count"],
        }
        all_ok = all_ok and row["mode_cmd"]["ok"] and b_after["active_mode"] == target

        # 2) stat? numeric fields compared with SWD bench
        reps = send_cmd(link, "stat?")
        stat_reply = reps[-1] if reps else ""
        parsed = parse_stat(stat_reply)
        time.sleep(0.03)
        st = board.bench()
        expected = {
            "mode": mode_name,
            "rx_total": st["rx_total"],
            "rx_drop": st["rx_dropped"],
            "tx_drop": st["tx_dropped"],
            "rx_ne": st["rx_ne"],
            "rx_fe": st["rx_fe"],
            "rx_ore": st["rx_ore"],
        }
        stat_ok = all(parsed.get(k) == v for k, v in expected.items())
        row["stat"] = {
            "reply": stat_reply,
            "parsed": parsed,
            "expected_from_swd": expected,
            "ok": stat_ok,
        }
        all_ok = all_ok and stat_ok

        # 3) flush
        reps = send_cmd(link, "flush")
        row["flush"] = {
            "reply": reps[-1] if reps else None,
            "ok": bool(reps) and reps[-1] == "#ok flush",
        }
        all_ok = all_ok and row["flush"]["ok"]

        # 4) plot / echo mutex and Echo=ON path (parser feed)
        reps = send_cmd(link, "plot=1")
        plot1_reply = reps[-1] if reps else None
        plot1_state = {"vofa": board.get_vofa(), "echo": board.get_echo()}
        reps = send_cmd(link, "echo=1")
        echo1_reply = reps[-1] if reps else None
        echo1_state = {"vofa": board.get_vofa(), "echo": board.get_echo()}
        # small echo payload ending with '\n' leaves parser line state clean
        link.clear()
        echo_payload = b"R5-echo-" + bytes(range(0x80, 0x88)) + b"\n"
        sent = link.write_all(echo_payload)
        got = wait_echo_exact(link, echo_payload, timeout=1.5)
        time.sleep(0.02)
        got = link.snapshot()
        echo_exact = (sent == len(echo_payload) and got == echo_payload)
        time.sleep(0.05)
        reps = send_cmd(link, "echo=0")
        echo0_reply = reps[-1] if reps else None
        echo0_state = {"vofa": board.get_vofa(), "echo": board.get_echo()}
        reps = send_cmd(link, "plot=1")
        plot_on_reply = reps[-1] if reps else None
        plot_on_state = {"vofa": board.get_vofa(), "echo": board.get_echo()}
        mutex = {
            "plot1_reply": plot1_reply,
            "plot1_state": plot1_state,
            "echo1_reply": echo1_reply,
            "echo1_state": echo1_state,
            "echo_payload_exact": echo_exact,
            "echo0_reply": echo0_reply,
            "echo0_state": echo0_state,
            "plot_on_reply": plot_on_reply,
            "plot_on_state": plot_on_state,
        }
        mutex["ok"] = bool(
            plot1_reply == "#ok plot=1" and plot1_state == {"vofa": 1, "echo": 0}
            and echo1_reply == "#ok echo=1" and echo1_state == {"vofa": 0, "echo": 1}
            and echo_exact
            and echo0_reply == "#ok echo=0" and echo0_state == {"vofa": 0, "echo": 0}
            and plot_on_reply == "#ok plot=1" and plot_on_state == {"vofa": 1, "echo": 0}
        )
        row["mutex"] = mutex
        all_ok = all_ok and mutex["ok"]

        # 5) wave=2,500: capture default (4s period, amp 1024) then new 2Hz/500
        default_frames = capture_firewater(link, 4.3)
        default_sum = wave_summary(default_frames)
        reps = send_cmd(link, "wave=2,500")
        wave_reply = reps[-1] if reps else None
        wave_cfg_after = board.get_wave_cfg()
        new_frames = capture_firewater(link, 2.7)
        new_sum = wave_summary(new_frames)
        wave_ok = bool(
            wave_reply == "#ok wave=2,500"
            and default_sum["frames"] >= 30
            and default_sum["wave_max"] >= 950
            and new_sum["frames"] >= 20
            and new_sum["wave_max"] <= 500 and new_sum["wave_max"] >= 400
            and new_sum["wave_min"] <= 120
            and new_sum["estimated_period_s"] is not None
            and 0.4 <= new_sum["estimated_period_s"] <= 0.6
            and (wave_cfg_after is None or wave_cfg_after == {"period_ms": 500, "amp": 500})
        )
        row["wave"] = {
            "default_capture": default_sum,
            "wave_reply": wave_reply,
            "wave_cfg_after": wave_cfg_after,
            "new_capture": new_sum,
            "ok": wave_ok,
        }
        all_ok = all_ok and wave_ok
        log("wave %s: default max=%s frames=%s; new max=%s min=%s period=%ss cfg=%s ok=%s"
            % (mode_name, default_sum.get("wave_max"), default_sum.get("frames"),
               new_sum.get("wave_max"), new_sum.get("wave_min"),
               new_sum.get("estimated_period_s"), wave_cfg_after, wave_ok))

        # restore default wave config for subsequent modes / baseline
        reps = send_cmd(link, "wave=0,1024")
        row["wave_restore"] = {
            "reply": reps[-1] if reps else None,
            "cfg": board.get_wave_cfg(),
            "ok": bool(reps) and reps[-1] == "#ok wave=0,1024"
                  and (board.get_wave_cfg() is None
                       or board.get_wave_cfg() == {"period_ms": 4000, "amp": 1024}),
        }
        all_ok = all_ok and row["wave_restore"]["ok"]

        # 6) split packet: send stat? byte by byte (15 ms gaps)
        split_bytes = list(b"stat?\n")
        reps = send_cmd_bytes(link, split_bytes, 0.015, min_replies=1, timeout=2.5)
        split_ok = bool(reps) and reps[-1].startswith("#stat mode=%s " % mode_name)
        row["split"] = {
            "command": "stat?",
            "byte_gap_ms": 15,
            "replies": reps,
            "ok": split_ok,
        }
        all_ok = all_ok and split_ok

        # 7) coalesced: three commands in one write
        link.clear()
        coalesced = b"echo=0\nstat?\nstat?\n"
        sent = link.write_all(coalesced)
        reps = wait_replies(link, 3, timeout=2.5)
        coalesced_ok = bool(
            sent == len(coalesced) and len(reps) >= 3
            and reps[0] == "#ok echo=0"
            and reps[1].startswith("#stat mode=%s " % mode_name)
            and reps[2].startswith("#stat mode=%s " % mode_name)
        )
        row["coalesced"] = {
            "command": coalesced.decode().replace("\n", "\\n"),
            "replies": reps,
            "ok": coalesced_ok,
        }
        all_ok = all_ok and coalesced_ok

        # 8) overlong garbage (>128 B, no newline) followed immediately by legal stat?
        link.clear()
        garbage_cmd = (b"A" * 200) + b"\nstat?\n"
        sent = link.write_all(garbage_cmd)
        time.sleep(0.05)
        reps = wait_replies(link, 1, timeout=2.5)
        # ensure no err reply and exactly the one legal stat reply
        overlong_ok = bool(
            sent == len(garbage_cmd) and len(reps) == 1
            and reps[0].startswith("#stat mode=%s " % mode_name)
            and board.bench()["active_mode"] == target
        )
        row["overlong"] = {
            "garbage_bytes": 200,
            "sent_bytes": sent,
            "replies": reps,
            "active_mode": board.bench()["active_mode"],
            "ok": overlong_ok,
        }
        all_ok = all_ok and overlong_ok

        # 9) invalid args must reply #err and not change state, then recover
        reps_bad_mode = send_cmd(link, "mode=nope")
        reps_bad_wave = send_cmd(link, "wave=99,500")
        reps_ok = send_cmd(link, "stat?")
        invalid_ok = bool(
            reps_bad_mode and reps_bad_mode[-1] == "#err mode"
            and reps_bad_wave and reps_bad_wave[-1] == "#err wave"
            and reps_ok and reps_ok[-1].startswith("#stat mode=%s " % mode_name)
            and board.bench()["active_mode"] == target
        )
        row["invalid"] = {
            "mode_bad_reply": reps_bad_mode[-1] if reps_bad_mode else None,
            "wave_bad_reply": reps_bad_wave[-1] if reps_bad_wave else None,
            "recover_reply": reps_ok[-1] if reps_ok else None,
            "ok": invalid_ok,
        }
        all_ok = all_ok and invalid_ok

        # leave plot off before next mode
        reps = send_cmd(link, "plot=0")
        row["plot_off"] = {
            "reply": reps[-1] if reps else None,
            "vofa": board.get_vofa(),
            "ok": bool(reps) and reps[-1] == "#ok plot=0" and board.get_vofa() == 0,
        }
        all_ok = all_ok and row["plot_off"]["ok"]

        row["pass"] = bool(all_ok)
        rows.append(row)
        atomic_json(out_dir / "03_cmd_parser.json", {
            "baud": TEST_BAUD,
            "rows": rows,
            "pass": all(r["pass"] for r in rows),
        })
        log("command suite mode=%s: %s" % (mode_name, "PASS" if row["pass"] else "FAIL"))

    res = {
        "baud": TEST_BAUD,
        "reset_cause_before": reset_before,
        "reset_cause_after": board.reset_cause(),
        "clock_degraded_before": clock_before,
        "clock_degraded_after": board.clock_degraded(),
        "rows": rows,
        "pass": bool(len(rows) == 3 and all(r["pass"] for r in rows)),
    }
    atomic_json(out_dir / "03_cmd_parser.json", res)
    return res


def restore_baseline(link, board, out_dir, log, sym, optional):
    board.set_echo(False)
    board.set_vofa(False)
    board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
    link.set_baud(DEFAULT_BAUD)
    board.switch_mode_swd(MODE_RING)
    board.command(CMD_FLUSH_RX)
    # restore default wave if it is not already default
    wc = board.get_wave_cfg()
    if wc is not None and wc != {"period_ms": 4000, "amp": 1024}:
        reps = send_cmd(link, "wave=0,1024")
        log("restore wave: %r" % (reps,))
    board.set_echo(False)
    board.set_vofa(True)
    time.sleep(0.05)
    link.clear()
    time.sleep(1.25)
    snap = link.snapshot()
    vofa_lines = FIREWATER_RE.findall(snap)
    b = board.bench()
    hw = board.hw_snapshot()
    wc = board.get_wave_cfg()
    baseline = {
        "mode": MODE_NAMES.get(b["active_mode"], b["active_mode"]),
        "active_mode": b["active_mode"],
        "req_mode": b["req_mode"],
        "brr": board.o.read_word(USART1_BRR),
        "echo_enabled": board.get_echo(),
        "vofa_enabled": board.get_vofa(),
        "wave_cfg": wc,
        "vofa_lines_in_1_25s": len(vofa_lines),
        "vofa_first_lines": [b",".join(x).decode() for x in vofa_lines[:5]],
        "sr_error_bits": hw["sr_error_bits"],
        "dma_ch5_enabled": hw["dma_ch5_enabled"],
        "dmar": hw["dmar"],
        "idleie": hw["idleie"],
        "reset_cause": board.reset_cause(),
        "clock_degraded": board.clock_degraded(),
        "bench": b,
        "hw": hw,
    }
    baseline["pass"] = bool(
        baseline["active_mode"] == MODE_RING
        and baseline["req_mode"] == MODE_NONE
        and baseline["brr"] == BRR_BY_BAUD[DEFAULT_BAUD]
        and baseline["echo_enabled"] == 0
        and baseline["vofa_enabled"] == 1
        and netwave_ok(wc)
        and baseline["vofa_lines_in_1_25s"] >= 5
        and baseline["sr_error_bits"] == 0
        and baseline["dma_ch5_enabled"] == 1 and baseline["dmar"] == 1
        and baseline["idleie"] == 1
    )
    # parser still works in the restored baseline
    reps = send_cmd(link, "stat?")
    baseline["stat_reply_after_restore"] = reps[-1] if reps else None
    baseline["parser_ok_after_restore"] = bool(
        reps and reps[-1].startswith("#stat mode=Ring "))
    baseline["pass"] = bool(baseline["pass"] and baseline["parser_ok_after_restore"])
    atomic_json(out_dir / "baseline_restored.json", baseline)
    log("baseline restored: %s" % {k: baseline[k] for k in
        ("mode", "brr", "echo_enabled", "vofa_enabled", "wave_cfg",
         "vofa_lines_in_1_25s", "sr_error_bits", "pass")})
    return baseline


def netwave_ok(wc):
    return wc is None or wc == {"period_ms": 4000, "amp": 1024}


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
        "optional_symbols": {k: {"addr": hex(v["addr"]), "size": v["size"]}
                             for k, v in optional.items()},
        "baud_table_brr": {str(b): hex(brr) for b, brr in BAUD_TABLE},
        "modes": MODE_NAMES,
        "test_baud": TEST_BAUD,
        "control_path": "serial '#' replies + SWD mailbox/bench verification",
    }
    result = {"meta": meta, "tests": {}}
    link = board = ocd = None
    try:
        log("symbols: %s" % meta["symbols"])
        result["tests"]["resources"] = test_resources(out_dir, log)
        ocd = Ocd(args.ocd_port)
        board = Board(ocd, sym, optional)
        link = SerialLink(args.port, DEFAULT_BAUD)
        time.sleep(0.4)

        # bring firmware to a quiet known state at 115200
        board.set_echo(False)
        board.set_vofa(False)
        board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
        link.set_baud(DEFAULT_BAUD)
        board.switch_mode_swd(MODE_RING)
        board.command(CMD_FLUSH_RX)
        board.command(CMD_CLEAR_STATS)
        link.clear()
        time.sleep(0.05)
        # link + parser probe at default baud
        reps = send_cmd(link, "stat?")
        probe = {
            "reply": reps[-1] if reps else None,
            "pass": bool(reps and reps[-1].startswith("#stat mode=Ring ")),
        }
        meta["serial_probe"] = probe
        log("serial probe @115200: %s" % probe)
        if not probe["pass"]:
            raise RuntimeError("serial parser probe failed: %r" % probe)

        result["tests"]["hot_switch_pool"] = test_hot_switch_pool(
            link, board, log, out_dir)
        result["tests"]["cmd_parser"] = test_cmd_parser(
            link, board, log, out_dir)
        result["tests"]["baseline_restored"] = restore_baseline(
            link, board, out_dir, log, sym, optional)

    except Exception as exc:
        log("ERROR: %r" % (exc,))
        result["error"] = repr(exc)
    finally:
        try:
            if board is not None and link is not None:
                if "baseline_restored" not in result["tests"]:
                    result["tests"]["baseline_restored"] = restore_baseline(
                        link, board, out_dir, log, sym, optional)
                # final state snapshot while OpenOCD stays online
                b = board.bench()
                final = {
                    "active_mode": b["active_mode"],
                    "req_mode": b["req_mode"],
                    "bench": b,
                    "hw": board.hw_snapshot(),
                    "brr": board.o.read_word(USART1_BRR),
                    "echo_enabled": board.get_echo(),
                    "vofa_enabled": board.get_vofa(),
                    "wave_cfg": board.get_wave_cfg(),
                    "reset_cause": board.reset_cause(),
                    "clock_degraded": board.clock_degraded(),
                    "openocd_online": True,
                }
                result["final_state"] = final
                atomic_json(out_dir / "final_state.json", final)
                log("final_state: active=%s brr=0x%X echo=%d vofa=%d wave=%s"
                    % (MODE_NAMES.get(final["active_mode"]),
                       final["brr"], final["echo_enabled"],
                       final["vofa_enabled"], final["wave_cfg"]))
        except Exception as exc:
            log("final state failed: %r" % (exc,))
            result["final_state_error"] = repr(exc)
        if link is not None:
            link.close()
        if ocd is not None:
            ocd.close()

    result["meta"]["finished_at"] = datetime.now(timezone.utc).isoformat()
    result["meta"]["run_log"] = str(out_dir / "run.log")
    summary = {
        "resources": bool(result["tests"].get("resources", {}).get("pass")),
        "hot_switch_pool": bool(result["tests"].get("hot_switch_pool", {}).get("pass")),
        "cmd_parser": bool(result["tests"].get("cmd_parser", {}).get("pass")),
        "baseline_restored": bool(result["tests"].get("baseline_restored", {}).get("pass")),
    }
    result["summary"] = summary
    atomic_json(out_dir / "raw_results.json", result)
    print("=== R5 summary ===")
    for k, v in summary.items():
        print("%-20s %s" % (k, "PASS" if v else "FAIL"))
    print("raw data:", out_dir)
    return 0 if all(summary.values()) and "error" not in result else 1


if __name__ == "__main__":
    sys.exit(main())
