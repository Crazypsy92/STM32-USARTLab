#!/usr/bin/env python3
"""R7 RxneIdle (no-DMA, RXNE+IDLE) + four-strategy board bench (PC side, stdlib only).

Real hardware path (no mocked serial bytes):
  * STM32F103C8T6 PA9/PA10 <-> CH340 /dev/ttyUSB0 (real data, real echo)
  * OpenOCD telnet 127.0.0.1:4444: SWD strategy mailbox / register snapshots.
  * Run Demo Test is triggered through the firmware's real EC11 menu event
    injection points (s_total_count / s_single_click); no result variable is
    written directly.  No test result is fabricated.

Tests:
  0) serial entry: mode=rxne through the real UART command parser, then ring.
  1) all four strategies 4096 B echo @115200/460800 (throughput table) and
     RxneIdle critical packets 1/17/511/1023/1024/1025 B with real line gaps;
     captures rx_isr_cnt / rx_idle_events / rx_ore / throughput.
  2) RxneIdle overflow (parser paused = no consumer) >1024 B, exact rx_dropped,
     Flush RX, then 2048 B echo recovery with zero wrong bytes.
  3) hot switch Ring -> PingPong -> SimDouble -> RxneIdle -> Ring x3 (12
     switches) @460800, each followed immediately by 2048 B echo; verifies
     DMA<->non-DMA switch (DMAR/RXNEIE/DMA EN) and zero residual bytes.
  4) Run Demo Test 4 stages via SWD-injected EC11 click; captures real VOFA+
     FireWater stream and verifies 4 waveforms + final default baseline.

Final state: Ring + 115200 + Vofa Plot ON + Echo OFF, OpenOCD online.
Raw artifacts go to docs/hw_verify/R7_rxne_bench/.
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
OUT_DEFAULT = ROOT / "docs" / "hw_verify" / "R7_rxne_bench"

R6_BASELINE = {
    "flash_bytes": 49200,
    "ram_bytes": 9664,
    "bin_sha256": "da0ba7f50047d5bbcac54591adf8c719dbd838818580ce01c6abd917a3be8b37",
    "elf_sha256": "1c7513152d9b0b1bb0ac4460e2f4c181ba6290f719ae9246927f7a0640052fdf",
}
FLASH_64K = 65536
FLASH_80PCT = 52428
RAM_LIMIT = 16384

DEFAULT_BAUD = 115200
HOT_SWITCH_BAUD = 460800
BAUD_TABLE = [(115200, 0x271), (460800, 0x9C)]
BRR_BY_BAUD = dict(BAUD_TABLE)

USART1_SR = 0x40013800
USART1_DR = 0x40013804
USART1_BRR = 0x40013808
USART1_CR1 = 0x4001380C
USART1_CR3 = 0x40013814
DMA1_CCR5 = 0x40020058
CR1_RXNEIE = 0x0020
CR1_IDLEIE = 0x0010
CR3_DMAR = 0x0040
USART_SR_ERROR = 0x000F
USART_SR_IDLE = 0x0010
USART_SR_RXNE = 0x0020

MODE_RING = 0
MODE_PINGPONG = 1
MODE_SIMDOUBLE = 2
MODE_RXNEIDLE = 3
MODE_NAMES = {0: "Ring", 1: "PingPong", 2: "SimDouble", 3: "RxneIdle"}
MODE_ARGS = {0: "ring", 1: "pingpong", 2: "simdouble", 3: "rxne"}
MODE_NONE = 0xFF

CMD_FLUSH_RX = 0x01
CMD_CLEAR_STATS = 0x02

CRITICAL_LENGTHS = [1, 17, 511, 1023, 1024, 1025]

BENCH_FIELDS = [
    "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
    "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
    "rx_dma_wrap", "rx_dma_err", "switch_count", "switch_last_result",
    "rx_available", "rx_capacity", "rx_peak", "tx_peak", "last_rx_byte",
    "active_mode", "req_mode", "cmd_ack", "rx_isr_cnt",
]
STAT_KEYS = [
    "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
    "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
    "rx_dma_wrap", "rx_dma_err", "rx_available", "rx_peak", "tx_peak",
    "rx_isr_cnt",
]

# Ring Monitor menu item indices (order in app_menu_test.c)
ITEM_SUMMARY = 0
ITEM_WAVE = 1
ITEM_STATS = 2
ITEM_DEMO_ITEMS = 3
ITEM_DEMO = 4
ITEM_RX_MODE = 5

DEMO_STAGES = [
    # stage, mode, period_ms, amp, expected shape
    (1, MODE_RING, 1000, 1024, "triangle"),
    (2, MODE_PINGPONG, 500, 700, "square"),
    (3, MODE_SIMDOUBLE, 1000, 400, "sawtooth"),
    (4, MODE_RXNEIDLE, 1000, 600, "pulse"),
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
        "g_uart_strategy_cmd", "g_uart_strategy_ack",
        "g_uart_strategy_last_result", "g_uart_strategy_switch_count",
        "g_uart_bench", "g_usart_test", "g_vofa_plot_enabled",
        "s_vofa_wave_period_ms", "s_vofa_wave_amp",
        "g_sys_reset_cause", "g_sys_clock_degraded",
        "g_uart_cmd_enabled", "hMyUart",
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
        "flash_pct_64k": round((text + data) * 100.0 / 65536.0, 2),
        "ram_pct_20k": round((data + bss) * 100.0 / 20480.0, 2),
        "bin_bytes": bin_path.stat().st_size,
        "bin_sha256": hashlib.sha256(bin_path.read_bytes()).hexdigest(),
        "elf_sha256": hashlib.sha256(elf.read_bytes()).hexdigest(),
    }


class Ocd:
    def __init__(self, port=4444, timeout=3.0, settle=0.02):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.sock.settimeout(0.05)
        self.settle = settle
        try:
            while True:
                if not self.sock.recv(65536):
                    break
        except Exception:
            pass
        self.sock.settimeout(timeout)

    def cmd(self, command, settle=None):
        if settle is None:
            settle = self.settle
        self.sock.sendall((command + "\n").encode())
        time.sleep(settle)
        out = bytearray()
        self.sock.settimeout(0.03)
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
        self.lines = []          # (perf_counter, raw line incl '\n')
        self._linebuf = bytearray()
        self.lock = threading.Lock()
        self.rx_count = 0
        self.first_rx_at = None
        self.last_rx_at = None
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
                now = time.perf_counter()
                with self.lock:
                    self.buf.extend(data)
                    self.rx_count += len(data)
                    if self.first_rx_at is None:
                        self.first_rx_at = now
                    self.last_rx_at = now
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
            self.rx_count = 0
            self.first_rx_at = None
            self.last_rx_at = None
            self.lines.clear()
            self._linebuf.clear()

    def snapshot(self):
        with self.lock:
            return bytes(self.buf)

    def line_snapshot(self):
        with self.lock:
            return list(self.lines)

    def received_len(self):
        with self.lock:
            return self.rx_count

    def write_all(self, data, timeout=None):
        view = memoryview(data)
        sent = 0
        if timeout is None:
            timeout = max(2.0, len(data) / (self.baud / 10.0) * 3.0 + 1.0)
        deadline = time.perf_counter() + timeout
        while sent < len(view) and time.perf_counter() < deadline:
            _, w, _ = select.select([], [self.fd], [], 0.1)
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

    def wait_received(self, nbytes, timeout):
        deadline = time.perf_counter() + timeout
        while time.perf_counter() < deadline:
            if self.received_len() >= nbytes:
                return True
            time.sleep(0.0005)
        return self.received_len() >= nbytes

    def close(self):
        self.running = False
        self.thread.join(timeout=0.5)
        try:
            os.close(self.fd)
        except OSError:
            pass


class Board:
    def __init__(self, ocd, sym):
        self.o = ocd
        self.sym = sym

    def bench(self):
        w = self.o.read_words(self.sym["g_uart_bench"], len(BENCH_FIELDS))
        return dict(zip(BENCH_FIELDS, w))

    def stats_delta(self, before, after):
        return {k: after[k] - before[k] for k in STAT_KEYS}

    def set_echo(self, enable):
        addr = self.sym["g_usart_test"]      # echo_enabled is first byte
        val = 1 if enable else 0
        self.o.write_byte(addr, val)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != val:
            raise RuntimeError("echo write mismatch: %r" % got)
        return got

    def set_vofa(self, enable):
        addr = self.sym["g_vofa_plot_enabled"]
        val = 1 if enable else 0
        self.o.write_byte(addr, val)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != val:
            raise RuntimeError("vofa write mismatch: %r" % got)
        return got

    def set_cmd_enabled(self, enable):
        addr = self.sym["g_uart_cmd_enabled"]
        val = 1 if enable else 0
        self.o.write_byte(addr, val)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != val:
            raise RuntimeError("g_uart_cmd_enabled write mismatch: %r" % got)
        return got

    def set_baud_mcu(self, brr):
        cr1 = self.o.read_word(USART1_CR1)
        self.o.write_word(USART1_CR1, cr1 & ~0x2000)
        time.sleep(0.01)
        self.o.write_word(USART1_BRR, brr)
        self.o.read_word(USART1_SR)
        self.o.read_word(USART1_DR)
        self.o.write_word(USART1_CR1, cr1 | 0x2000)
        time.sleep(0.02)
        return self.o.read_word(USART1_BRR)

    def switch_mode(self, mode, timeout=2.0):
        start = self.bench()
        if start["active_mode"] == mode and start["req_mode"] == MODE_NONE:
            return {"already_active": True, "before": start, "after": start,
                    "switched": False}
        req_addr = self.sym["g_uart_strategy_req"]
        for _attempt in range(3):
            self.o.write_byte(req_addr, mode)
            deadline = time.perf_counter() + timeout
            while time.perf_counter() < deadline:
                b = self.bench()
                if (b["req_mode"] == MODE_NONE and b["active_mode"] == mode and
                        b["switch_last_result"] == 1):
                    time.sleep(0.01)
                    b2 = self.bench()
                    if (b2["req_mode"] == MODE_NONE and
                            b2["active_mode"] == mode):
                        return {"already_active": False, "before": start,
                                "after": b2, "switched": True}
                time.sleep(0.004)
        raise RuntimeError("strategy switch to %d timed out: %r"
                           % (mode, self.bench()))

    def command(self, bits, timeout=1.5):
        ack_addr = self.sym["g_uart_strategy_ack"]
        cmd_addr = self.sym["g_uart_strategy_cmd"]
        old = self.o.read_byte(ack_addr)
        for _attempt in range(3):
            self.o.write_byte(cmd_addr, bits)
            deadline = time.perf_counter() + timeout
            while time.perf_counter() < deadline:
                b = self.bench()
                if b["cmd_ack"] != old:
                    if self.o.read_byte(cmd_addr) == 0:
                        return {"ack_before": old, "ack_after": b["cmd_ack"]}
                time.sleep(0.003)
        raise RuntimeError("command 0x%02X timed out" % bits)

    def sr(self):
        return self.o.read_word(USART1_SR)

    def cr1(self):
        return self.o.read_word(USART1_CR1)

    def cr3(self):
        return self.o.read_word(USART1_CR3)

    def dma_ccr5(self):
        return self.o.read_word(DMA1_CCR5)

    def reset_cause(self):
        return self.o.read_byte(self.sym["g_sys_reset_cause"])

    def clock_degraded(self):
        return self.o.read_byte(self.sym["g_sys_clock_degraded"])

    def hw_snapshot(self):
        sr = self.sr()
        cr1 = self.cr1()
        cr3 = self.cr3()
        ccr5 = self.dma_ccr5()
        return {
            "usart1_sr": sr,
            "sr_error_bits": sr & USART_SR_ERROR,
            "sr_idle": 1 if (sr & USART_SR_IDLE) else 0,
            "sr_rxne": 1 if (sr & USART_SR_RXNE) else 0,
            "usart1_cr1": cr1,
            "rxneie": 1 if (cr1 & CR1_RXNEIE) else 0,
            "idleie": 1 if (cr1 & CR1_IDLEIE) else 0,
            "usart1_cr3": cr3,
            "dmar": 1 if (cr3 & CR3_DMAR) else 0,
            "dma1_ccr5": ccr5,
            "dma_ch5_enabled": 1 if (ccr5 & 1) else 0,
        }

    # ---- EC11 menu state / real input injection (same as R6) ----
    def menu_state(self):
        h = self.o.read_word(self.sym["hmenu"])
        if h == 0:
            return None, -1
        w = self.o.read_word(h + 0x0C)
        return h, (w >> 16) & 0xFFFF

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

    def wheel_to(self, target, tries=12):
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
        for _ in range(12):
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

    def wave_cfg(self):
        w = self.o.read_words(self.sym["s_vofa_wave_period_ms"], 2)
        return {"period_ms": w[0], "amp": w[1] & 0xFFFF}


# ---------------------------------------------------------------------------
# Payload / protocol helpers
# ---------------------------------------------------------------------------
def safe_payload(n, seed=0):
    """Bytes 0xC0..0xFF: never look like ASCII FireWater/commands."""
    return bytes(0xC0 + ((seed + i * 37 + 11) & 0x3F) for i in range(n))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def analyse_exact(sent, got):
    exact = sent == got
    n = min(len(sent), len(got))
    wrong = 0
    if not exact:
        for i in range(n):
            if sent[i] != got[i]:
                wrong += 1
    return {
        "exact": exact,
        "sent_bytes": len(sent),
        "got_bytes": len(got),
        "wrong_bytes_prefix": wrong,
        "lost_bytes": max(0, len(sent) - len(got)),
        "extra_bytes": max(0, len(got) - len(sent)),
        "sha256_sent": digest(sent),
        "sha256_got": digest(got),
    }


def echo_exchange(link, payload, baud, timeout_extra=2.0):
    link.clear()
    t0 = time.perf_counter()
    sent = link.write_all(payload)
    timeout = max(timeout_extra, len(payload) / (baud / 10.0) * 3.0 + 1.0)
    link.wait_received(sent, timeout)
    time.sleep(0.02)
    got = link.snapshot()
    t_end = time.perf_counter()
    last = link.last_rx_at if link.last_rx_at is not None else t_end
    elapsed = max(0.0, last - t0)
    return {
        "sent_requested": len(payload),
        "sent_bytes": sent,
        "received_bytes": len(got),
        "elapsed_s": elapsed,
        "wall_elapsed_s": t_end - t0,
        "got": got,
    }


def change_baud(link, board, baud):
    board.set_echo(False)
    board.set_vofa(False)
    time.sleep(0.03)
    link.tcdrain()
    rb = board.set_baud_mcu(BRR_BY_BAUD[baud])
    link.set_baud(baud)
    time.sleep(0.06)
    board.command(CMD_FLUSH_RX)
    link.clear()
    return {
        "baud": baud,
        "brr_written": BRR_BY_BAUD[baud],
        "brr_readback": rb,
        "mcu_baud_actual": round(72_000_000.0 / rb, 1) if rb else None,
    }


def delta_row(before, after):
    return {k: after[k] - before[k] for k in STAT_KEYS}


def pure_errors(d):
    return {k: d[k] for k in ("rx_fe", "rx_ne", "rx_ore", "rx_pe",
                              "rx_dropped", "tx_dropped", "rx_dma_err")}


def link_errors_zero(d):
    """Strict byte-integrity criteria; rx_ne recorded separately."""
    return all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe",
                                   "rx_dropped", "tx_dropped", "rx_dma_err"))


def expected_hw(hw, mode):
    if mode == MODE_RXNEIDLE:
        return (hw["dmar"] == 0 and hw["dma_ch5_enabled"] == 0 and
                hw["rxneie"] == 1 and hw["idleie"] == 1)
    return (hw["dmar"] == 1 and hw["dma_ch5_enabled"] == 1 and
            hw["rxneie"] == 0 and hw["idleie"] == 1)


def serial_command(link, text, timeout=2.0):
    link.clear()
    link.write_all((text + "\n").encode())
    deadline = time.perf_counter() + timeout
    data = b""
    while time.perf_counter() < deadline:
        data = link.snapshot()
        if b"\n" in data and (b"#ok" in data or b"#stat" in data or
                              b"#err" in data):
            break
        time.sleep(0.005)
    time.sleep(0.01)
    return link.snapshot().decode("utf-8", "replace")


def wait_mode(board, mode, timeout=2.0):
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        b = board.bench()
        if (b["active_mode"] == mode and b["req_mode"] == MODE_NONE and
                b["switch_last_result"] == 1):
            return True
        time.sleep(0.01)
    return False


def parse_stat(reply):
    out = {}
    m = re.search(r"mode=([A-Za-z0-9_]+)", reply or "")
    if m:
        out["mode"] = m.group(1)
    for k, v in re.findall(r"([a-z_]+)=(\d+)", reply or ""):
        out[k] = int(v)
    return out


# ---------------------------------------------------------------------------
# Waveform classification
# ---------------------------------------------------------------------------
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
    """Classify ch0 as triangle / square / sawtooth / pulse(25%)."""
    values = [f["values"][0] for f in frames]
    n = len(values)
    if n < 4 or amp <= 0:
        return {"shape": "insufficient", "n": n}
    lo_frac = sum(1 for v in values if v <= 0.12 * amp) / float(n)
    hi_frac = sum(1 for v in values if v >= 0.88 * amp) / float(n)
    lo_hi = lo_frac + hi_frac
    inter = sum(1 for v in values
                if 0.15 * amp < v < 0.85 * amp) / float(n)
    diffs = [values[i] - values[i - 1] for i in range(1, n)]
    moves = [d for d in diffs if abs(d) > 0.05 * amp]
    pos_step = (sum(1 for d in moves if d > 0) / float(len(moves))
                if moves else 0.0)
    if lo_hi >= 0.75:
        # pulse 25% duty: high fraction ~0.2-0.3; square ~0.4-0.6 at 10 Hz
        shape = "pulse" if hi_frac <= 0.36 else "square"
    elif inter >= 0.40 and pos_step >= 0.70:
        shape = "sawtooth"
    elif inter >= 0.40 and 0.25 <= pos_step <= 0.75:
        shape = "triangle"
    else:
        shape = "other"
    return {
        "shape": shape,
        "lo_frac": round(lo_frac, 3),
        "hi_frac": round(hi_frac, 3),
        "lo_hi_frac": round(lo_hi, 3),
        "inter_frac": round(inter, 3),
        "pos_step_frac": round(pos_step, 3),
    }


def classify_wave(frames, expected_period_ms, expected_amp,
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


# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
def test_resources(out_dir, log):
    after = elf_resources(ELF, BIN)
    before = dict(R6_BASELINE)
    res = {
        "before_r6": before,
        "after_r7": after,
        "flash_delta_bytes": after["flash_bytes"] - before["flash_bytes"],
        "ram_delta_bytes": after["ram_bytes"] - before["ram_bytes"],
        "flash_limit_64k": FLASH_64K,
        "flash_limit_80pct_soft": FLASH_80PCT,
        "ram_limit_80pct": RAM_LIMIT,
        "flash_strict_64k_ok": after["flash_bytes"] < FLASH_64K,
        "flash_within_80pct_ok": after["flash_bytes"] < FLASH_80PCT,
        "ram_within_80pct_ok": after["ram_bytes"] < RAM_LIMIT,
        "pass": bool(after["flash_bytes"] < FLASH_64K and
                     after["ram_bytes"] < RAM_LIMIT),
    }
    atomic_json(out_dir / "01_resources.json", res)
    log("resources: Flash %d -> %d (%+d B, %.2f%% of 64 KiB, <64K=%s, <80%%=%s); "
        "RAM %d -> %d (%+d B, %.2f%%)"
        % (before["flash_bytes"], after["flash_bytes"],
           res["flash_delta_bytes"], after["flash_pct_64k"],
           "PASS" if res["flash_strict_64k_ok"] else "FAIL",
           "PASS" if res["flash_within_80pct_ok"] else "OVER",
           before["ram_bytes"], after["ram_bytes"],
           res["ram_delta_bytes"], after["ram_pct_20k"]))
    return res


def bring_default_swd(link, board):
    board.set_cmd_enabled(1)
    board.set_echo(False)
    board.set_vofa(False)
    board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
    link.set_baud(DEFAULT_BAUD)
    board.switch_mode(MODE_RING)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.05)


def test_serial_mode_entry(link, board, out_dir, log):
    bring_default_swd(link, board)
    reset_before = board.reset_cause()
    reply1 = serial_command(link, "mode=rxne")
    ok_switch = wait_mode(board, MODE_RXNEIDLE, timeout=2.5)
    rxne_mode_actual = board.bench()["active_mode"]
    hw_rxne = board.hw_snapshot()
    reply2 = serial_command(link, "stat?")
    stat = parse_stat(reply2)
    reply3 = serial_command(link, "mode=ring")
    ok_back = wait_mode(board, MODE_RING, timeout=2.5)
    hw_ring = board.hw_snapshot()
    res = {
        "echo_off_parser_enabled": True,
        "mode_rxne_reply": reply1.strip(),
        "switch_to_rxne_ok": ok_switch,
        "rxne_mode_actual": MODE_NAMES.get(rxne_mode_actual),
        "stat_reply": reply2.strip(),
        "stat_mode": stat.get("mode"),
        "hw_rxne": hw_rxne,
        "mode_ring_reply": reply3.strip(),
        "switch_back_ring_ok": ok_back,
        "hw_ring": hw_ring,
        "reset_cause_before": reset_before,
        "reset_cause_after": board.reset_cause(),
        "pass": bool(
            "#ok mode=rxne" in reply1 and ok_switch and
            stat.get("mode") == "RxneIdle" and
            expected_hw(hw_rxne, MODE_RXNEIDLE) and
            hw_rxne["sr_error_bits"] == 0 and
            "#ok mode=ring" in reply3 and ok_back and
            expected_hw(hw_ring, MODE_RING) and
            hw_ring["sr_error_bits"] == 0 and
            board.reset_cause() == reset_before
        ),
    }
    atomic_json(out_dir / "00_serial_entry.json", res)
    log("serial entry mode=rxne: reply=%r mode=%s back=%s hw_rxne(dmar=%d rxneie=%d "
        "dma_en=%d) hw_ring(dmar=%d rxneie=%d dma_en=%d) pass=%s"
        % (res["mode_rxne_reply"], res["stat_mode"], ok_back,
           hw_rxne["dmar"], hw_rxne["rxneie"], hw_rxne["dma_ch5_enabled"],
           hw_ring["dmar"], hw_ring["rxneie"], hw_ring["dma_ch5_enabled"],
           res["pass"]))
    return res


def test_four_strategy_echo(link, board, out_dir, log):
    rows = []
    for mode in (MODE_RING, MODE_PINGPONG, MODE_SIMDOUBLE, MODE_RXNEIDLE):
        for baud, _brr in BAUD_TABLE:
            board.set_cmd_enabled(1)
            board.set_echo(False)
            board.set_vofa(False)
            reset_before = board.reset_cause()
            clock_before = board.clock_degraded()
            switch = board.switch_mode(mode)
            baud_info = change_baud(link, board, baud)
            board.command(CMD_CLEAR_STATS)
            board.set_echo(True)
            link.clear()
            time.sleep(0.03)
            payload = safe_payload(4096, seed=baud + mode * 101)
            st0 = board.bench()
            ex = echo_exchange(link, payload, baud)
            time.sleep(0.02)
            st1 = board.bench()
            hw = board.hw_snapshot()
            analysis = analyse_exact(payload[:ex["sent_bytes"]], ex["got"])
            d = delta_row(st0, st1)
            throughput = (round(len(ex["got"]) / ex["elapsed_s"], 1)
                          if ex["elapsed_s"] > 0 else 0.0)
            nominal = baud / 10.0
            is_rxne = (mode == MODE_RXNEIDLE)
            switch_ok = bool(
                (not switch["switched"] and switch["already_active"] and
                 switch["after"]["active_mode"] == mode) or
                (switch["switched"] and
                 switch["after"]["switch_count"] ==
                 switch["before"]["switch_count"] + 1 and
                 switch["after"]["active_mode"] == mode)
            )
            pass_row = bool(
                switch_ok and
                ex["sent_bytes"] == len(payload) and
                analysis["exact"] and
                link_errors_zero(d) and
                d["rx_total"] == len(payload) and
                st1["rx_available"] == 0 and
                hw["sr_error_bits"] == 0 and
                expected_hw(hw, mode) and
                (d["rx_isr_cnt"] == len(payload) if is_rxne
                 else d["rx_isr_cnt"] == 0) and
                board.reset_cause() == reset_before and
                board.clock_degraded() == clock_before
            )
            row = {
                "mode": MODE_NAMES[mode],
                "mode_id": mode,
                "baud": baud,
                "switch": switch,
                "baud_info": baud_info,
                "payload_bytes": len(payload),
                "sent_bytes": ex["sent_bytes"],
                "received_bytes": ex["received_bytes"],
                "elapsed_s": ex["elapsed_s"],
                "throughput_Bps": throughput,
                "nominal_wire_Bps": nominal,
                "efficiency_pct": round(throughput / nominal * 100.0, 1),
                "analysis": analysis,
                "stats_before": st0,
                "stats_after": st1,
                "stat_delta": d,
                "hw_after": hw,
                "reset_cause_before": reset_before,
                "reset_cause_after": board.reset_cause(),
                "clock_degraded_before": clock_before,
                "clock_degraded_after": board.clock_degraded(),
                "pass": pass_row,
            }
            rows.append(row)
            log("echo %-9s @%d: sent=%d got=%d exact=%s %.1f B/s (%.1f%%) "
                "rx_drop=%d tx_drop=%d ore=%d fe=%d ne=%d pe=%d "
                "idle+=%d wrap+=%d isr=%d dmar=%d rxneie=%d dma_en=%d pass=%s"
                % (MODE_NAMES[mode], baud, ex["sent_bytes"],
                   ex["received_bytes"], analysis["exact"], throughput,
                   row["efficiency_pct"], d["rx_dropped"], d["tx_dropped"],
                   d["rx_ore"], d["rx_fe"], d["rx_ne"], d["rx_pe"],
                   d["rx_idle_events"], d["rx_dma_wrap"], d["rx_isr_cnt"],
                   hw["dmar"], hw["rxneie"], hw["dma_ch5_enabled"],
                   pass_row))
            atomic_json(out_dir / "01a_four_strategy_echo.json", rows)
            board.set_echo(False)
    result = {
        "rows": rows,
        "pass": bool(len(rows) == 8 and all(r["pass"] for r in rows)),
    }
    atomic_json(out_dir / "01a_four_strategy_echo.json", result)
    log("four-strategy echo pass=%s" % result["pass"])
    return result


def test_rxne_critical(link, board, out_dir, log, basic_rows):
    critical = []
    for baud, _brr in BAUD_TABLE:
        board.set_echo(False)
        board.set_vofa(False)
        board.switch_mode(MODE_RXNEIDLE)
        change_baud(link, board, baud)
        board.set_echo(True)
        board.command(CMD_CLEAR_STATS)
        link.clear()
        time.sleep(0.03)
        for idx, n in enumerate(CRITICAL_LENGTHS):
            board.command(CMD_CLEAR_STATS)
            link.clear()
            time.sleep(0.02)
            payload = safe_payload(n, seed=baud + idx * 37 + 13)
            st0 = board.bench()
            sent = link.write_all(payload)
            link.tcdrain()
            time.sleep(0.003)     # real line idle gap -> IDLE frame end
            timeout = max(2.0, n / (baud / 10.0) * 3.0 + 1.0)
            link.wait_received(sent, timeout)
            time.sleep(0.02)
            got = link.snapshot()
            st1 = board.bench()
            hw = board.hw_snapshot()
            analysis = analyse_exact(payload[:sent], got)
            d = delta_row(st0, st1)
            throughput = (round(len(got) / (n / (baud / 10.0) * 2.0), 1)
                          if n > 0 else 0.0)
            row = {
                "mode": "RxneIdle",
                "baud": baud,
                "length": n,
                "sent_bytes": sent,
                "received_bytes": len(got),
                "analysis": analysis,
                "stats_before": st0,
                "stats_after": st1,
                "stat_delta": d,
                "hw_after": hw,
                "approx_roundtrip_Bps": throughput,
                "pass": bool(
                    sent == n and len(got) == n and analysis["exact"] and
                    link_errors_zero(d) and d["rx_total"] == n and
                    d["rx_isr_cnt"] == n and d["rx_idle_events"] >= 1 and
                    st1["rx_available"] == 0 and
                    hw["sr_error_bits"] == 0 and
                    expected_hw(hw, MODE_RXNEIDLE)
                ),
            }
            critical.append(row)
            log("critical RxneIdle @%d len=%d: got=%d exact=%s idle+=%d "
                "isr=%d ore=%d fe=%d ne=%d rx_drop=%d pass=%s"
                % (baud, n, len(got), analysis["exact"],
                   d["rx_idle_events"], d["rx_isr_cnt"], d["rx_ore"],
                   d["rx_fe"], d["rx_ne"], d["rx_dropped"], row["pass"]))
            atomic_json(out_dir / "01_rxne_basic.json", {
                "basic_4096": basic_rows,
                "critical": critical,
            })
        board.set_echo(False)
    rxne_basic = [r for r in basic_rows if r["mode_id"] == MODE_RXNEIDLE]
    throughput_by_baud = {str(r["baud"]): r["throughput_Bps"]
                          for r in rxne_basic}
    scaling = None
    if "115200" in throughput_by_baud and throughput_by_baud["115200"]:
        scaling = round(throughput_by_baud["460800"] /
                        throughput_by_baud["115200"], 2)
    result = {
        "basic_4096": rxne_basic,
        "throughput_Bps_by_baud": throughput_by_baud,
        "throughput_scaling_460800_over_115200": scaling,
        "critical": critical,
        "rx_ore_any": any(r["stat_delta"]["rx_ore"] != 0 for r in critical) or
                      any(r["stat_delta"]["rx_ore"] != 0 for r in rxne_basic),
        "pass": bool(
            len(rxne_basic) == 2 and all(r["pass"] for r in rxne_basic) and
            len(critical) == len(CRITICAL_LENGTHS) * 2 and
            all(r["pass"] for r in critical)
        ),
    }
    atomic_json(out_dir / "01_rxne_basic.json", result)
    log("RxneIdle basic+critical pass=%s (throughput %s, scaling=%s, rx_ore_any=%s)"
        % (result["pass"], throughput_by_baud, scaling,
           result["rx_ore_any"]))
    return result


def test_overflow_rxne(link, board, out_dir, log):
    rows = []
    for baud, _brr in BAUD_TABLE:
        board.set_cmd_enabled(0)      # parser paused -> truly no RX consumer
        board.set_echo(False)
        board.set_vofa(False)
        board.switch_mode(MODE_RXNEIDLE)
        baud_info = change_baud(link, board, baud)
        board.command(CMD_CLEAR_STATS)
        link.clear()
        time.sleep(0.03)
        st0 = board.bench()
        payload = safe_payload(4096, seed=700 + baud + 13)
        sent = link.write_all(payload)
        link.tcdrain()
        time.sleep(0.35)
        st1 = board.bench()
        hw1 = board.hw_snapshot()
        d_ov = delta_row(st0, st1)
        accounted = d_ov["rx_total"] + d_ov["rx_dropped"]
        expected_drop = len(payload) - 1024
        ov_pass = bool(
            sent == len(payload) and
            d_ov["rx_total"] == 1024 and
            d_ov["rx_dropped"] == expected_drop and
            accounted == sent and
            d_ov["rx_isr_cnt"] == sent and
            st1["rx_available"] == 1024 and
            st1["rx_capacity"] == 1024 and
            st1["rx_peak"] == 1024 and
            d_ov["rx_ore"] == 0 and
            d_ov["rx_fe"] == 0 and
            d_ov["rx_pe"] == 0 and
            hw1["sr_error_bits"] == 0 and
            expected_hw(hw1, MODE_RXNEIDLE)
        )
        flush_ack = board.command(CMD_FLUSH_RX)
        time.sleep(0.05)
        st2 = board.bench()
        board.command(CMD_CLEAR_STATS)
        board.set_echo(True)
        link.clear()
        time.sleep(0.03)
        st3 = board.bench()
        rec_payload = safe_payload(2048, seed=900 + baud + 41)
        ex = echo_exchange(link, rec_payload, baud)
        time.sleep(0.03)
        st4 = board.bench()
        hw4 = board.hw_snapshot()
        rec_analysis = analyse_exact(rec_payload[:ex["sent_bytes"]], ex["got"])
        d_rec = delta_row(st3, st4)
        rec_pass = bool(
            ex["sent_bytes"] == len(rec_payload) and
            rec_analysis["exact"] and
            link_errors_zero(d_rec) and
            d_rec["rx_total"] == len(rec_payload) and
            d_rec["rx_isr_cnt"] == len(rec_payload) and
            st4["rx_available"] == 0 and
            hw4["sr_error_bits"] == 0 and
            expected_hw(hw4, MODE_RXNEIDLE)
        )
        row = {
            "mode": "RxneIdle",
            "baud": baud,
            "baud_info": baud_info,
            "consumer": "Echo OFF, Vofa OFF, g_uart_cmd_enabled=0 (no consumer)",
            "payload_bytes": len(payload),
            "sent_bytes": sent,
            "stats_before": st0,
            "stats_after": st1,
            "stat_delta": d_ov,
            "accounted_bytes": accounted,
            "expected_drop_bytes": expected_drop,
            "rx_available_after": st1["rx_available"],
            "rx_capacity": st1["rx_capacity"],
            "rx_peak": st1["rx_peak"],
            "hw_after": hw1,
            "flush_command": flush_ack,
            "rx_available_after_flush": st2["rx_available"],
            "recovery_payload_bytes": len(rec_payload),
            "recovery_sent": ex["sent_bytes"],
            "recovery_received": ex["received_bytes"],
            "recovery_analysis": rec_analysis,
            "recovery_stats_before": st3,
            "recovery_stats_after": st4,
            "recovery_stat_delta": d_rec,
            "recovery_hw_after": hw4,
            "pass": bool(
                ov_pass and st2["rx_available"] == 0 and rec_pass
            ),
        }
        rows.append(row)
        log("overflow RxneIdle @%d: sent=%d rx_total+=%d rx_drop+=%d "
            "accounted=%d isr=%d idle+=%d ore=%d flush_avail=%d "
            "recovery_exact=%s wrong=%d pass=%s"
            % (baud, sent, d_ov["rx_total"], d_ov["rx_dropped"],
               accounted, d_ov["rx_isr_cnt"], d_ov["rx_idle_events"],
               d_ov["rx_ore"], st2["rx_available"], rec_analysis["exact"],
               rec_analysis["wrong_bytes_prefix"], row["pass"]))
        atomic_json(out_dir / "02_overflow_recovery.json", rows)
        board.set_echo(False)
        board.set_cmd_enabled(1)
    result = {
        "rows": rows,
        "pass": bool(len(rows) == 2 and all(r["pass"] for r in rows)),
    }
    atomic_json(out_dir / "02_overflow_recovery.json", result)
    log("overflow/recovery pass=%s" % result["pass"])
    return result


def test_hot_switch(link, board, out_dir, log, rounds=3):
    board.set_cmd_enabled(1)
    board.set_echo(False)
    board.set_vofa(False)
    board.switch_mode(MODE_RING)
    baud_info = change_baud(link, board, HOT_SWITCH_BAUD)
    board.set_echo(True)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.05)
    reset_before = board.reset_cause()
    clock_before = board.clock_degraded()
    rows = []
    sequence = [MODE_PINGPONG, MODE_SIMDOUBLE, MODE_RXNEIDLE, MODE_RING]
    overall_pass = True
    for rnd in range(1, rounds + 1):
        for target in sequence:
            time.sleep(0.01)
            before = board.bench()
            t0 = time.perf_counter()
            switch = board.switch_mode(target)
            t_switch = time.perf_counter() - t0
            after_switch = board.bench()
            time.sleep(0.01)
            after_wait = board.bench()
            hw_pre = board.hw_snapshot()
            switched_ok = bool(
                switch["switched"] and
                switch["after"]["switch_count"] == before["switch_count"] + 1 and
                switch["after"]["switch_last_result"] == 1 and
                after_wait["active_mode"] == target and
                after_wait["req_mode"] == MODE_NONE and
                after_wait["rx_total"] == 0 and
                after_wait["rx_available"] == 0 and
                after_wait["rx_isr_cnt"] == 0 and
                hw_pre["sr_error_bits"] == 0 and
                hw_pre["sr_rxne"] == 0
            )
            link.clear()
            payload = safe_payload(2048, seed=rnd * 100 + target * 17)
            st0 = board.bench()
            ex = echo_exchange(link, payload, HOT_SWITCH_BAUD)
            time.sleep(0.02)
            st1 = board.bench()
            hw = board.hw_snapshot()
            analysis = analyse_exact(payload[:ex["sent_bytes"]], ex["got"])
            d = delta_row(st0, st1)
            is_rxne = (target == MODE_RXNEIDLE)
            row_pass = bool(
                switched_ok and
                ex["sent_bytes"] == len(payload) and
                analysis["exact"] and
                link_errors_zero(d) and
                d["rx_total"] == len(payload) and
                d["rx_isr_cnt"] == (len(payload) if is_rxne else 0) and
                st1["rx_available"] == 0 and
                hw["sr_error_bits"] == 0 and
                hw["sr_rxne"] == 0 and
                expected_hw(hw, target) and
                board.reset_cause() == reset_before and
                board.clock_degraded() == clock_before
            )
            row = {
                "round": rnd,
                "target_mode": MODE_NAMES[target],
                "target_mode_id": target,
                "baud": HOT_SWITCH_BAUD,
                "switch": switch,
                "switch_elapsed_s": t_switch,
                "stats_after_switch": after_switch,
                "stats_after_switch_wait": after_wait,
                "hw_before_payload": hw_pre,
                "residual_zero_before_payload": switched_ok,
                "payload_bytes": len(payload),
                "sent_bytes": ex["sent_bytes"],
                "received_bytes": ex["received_bytes"],
                "elapsed_s": ex["elapsed_s"],
                "throughput_Bps": (round(len(ex["got"]) / ex["elapsed_s"], 1)
                                   if ex["elapsed_s"] > 0 else 0.0),
                "analysis": analysis,
                "stats_before_payload": st0,
                "stats_after_payload": st1,
                "stat_delta": d,
                "hw_after": hw,
                "reset_cause": board.reset_cause(),
                "clock_degraded": board.clock_degraded(),
                "pass": row_pass,
            }
            overall_pass = overall_pass and row_pass
            rows.append(row)
            log("hot-switch r%d -> %-9s: switch=%.1f ms residual_zero=%s "
                "sent=%d got=%d exact=%s wrong=%d drop=%d ore=%d fe=%d ne=%d "
                "isr=%d dmar=%d rxneie=%d dma_en=%d reset=%s pass=%s"
                % (rnd, MODE_NAMES[target], t_switch * 1000.0,
                   switched_ok, ex["sent_bytes"], ex["received_bytes"],
                   analysis["exact"], analysis["wrong_bytes_prefix"],
                   d["rx_dropped"], d["rx_ore"], d["rx_fe"], d["rx_ne"],
                   d["rx_isr_cnt"], hw["dmar"], hw["rxneie"],
                   hw["dma_ch5_enabled"], row["reset_cause"], row_pass))
            out = {
                "name": "hot_switch_four_strategies",
                "baud": HOT_SWITCH_BAUD,
                "baud_info": baud_info,
                "cycle": "Ring->PingPong->SimDouble->RxneIdle->Ring x%d"
                         % rounds,
                "rounds": rounds,
                "switch_count_expected": rounds * 4,
                "reset_cause_before": reset_before,
                "reset_cause_after": board.reset_cause(),
                "clock_degraded_before": clock_before,
                "clock_degraded_after": board.clock_degraded(),
                "note": "no power cycle, no target reset during the whole cycle",
                "rows": rows,
                "pass": bool(overall_pass and len(rows) == rounds * 4 and
                             len(rows) >= 8),
            }
            atomic_json(out_dir / "03_hot_switch.json", out)
    board.set_echo(False)
    return out


def capture_demo(board, link, max_seconds=16.0):
    link.clear()
    start = time.perf_counter()
    stage_log = []
    last_poll = -1.0
    saw_active = False
    while time.perf_counter() - start < max_seconds:
        elapsed = time.perf_counter() - start
        if (elapsed - last_poll) >= 0.08:
            ds = board.demo_state()
            mode = board.o.read_byte(board.sym["g_uart_strategy_mode"])
            wc = board.wave_cfg()
            stage_log.append({
                "t": round(elapsed, 3),
                "demo": ds,
                "mode": mode,
                "wave": wc,
            })
            if ds["active"]:
                saw_active = True
            last_poll = time.perf_counter() - start
            if saw_active and ds["active"] == 0:
                break
        time.sleep(0.005)
    elapsed = time.perf_counter() - start
    lines = link.line_snapshot()
    frames, replies = frames_from_lines(lines, start)
    return {
        "seconds": round(elapsed, 3),
        "frames": frames,
        "replies": replies,
        "stage_log": stage_log,
    }


def test_demo_four(link, board, out_dir, log):
    board.set_cmd_enabled(1)
    board.set_echo(False)
    board.set_vofa(False)
    board.switch_mode(MODE_RING)
    change_baud(link, board, DEFAULT_BAUD)
    board.set_vofa(True)
    link.clear()
    time.sleep(0.05)
    if not board.ensure_ring_menu():
        raise RuntimeError("cannot enter Ring Monitor menu")
    reset_before = board.reset_cause()
    clock_before = board.clock_degraded()
    base_state = {
        "mode": board.bench()["active_mode"],
        "wave": board.wave_cfg(),
        "vofa": board.o.read_byte(board.sym["g_vofa_plot_enabled"]),
        "echo": board.o.read_byte(board.sym["g_usart_test"]),
        "reset_cause": reset_before,
    }
    if not board.wheel_to(ITEM_DEMO):
        raise RuntimeError("cannot select Demo item")
    before_demo = board.demo_state()
    board.click(settle=0.12)
    cap = capture_demo(board, link)
    # Wait until restore/idle completes if not already observed.
    deadline = time.perf_counter() + 2.0
    ds_final = board.demo_state()
    while time.perf_counter() < deadline and ds_final["active"] != 0:
        time.sleep(0.05)
        ds_final = board.demo_state()
    final_mode = board.bench()["active_mode"]
    final_wave = board.wave_cfg()
    final_vofa = board.o.read_byte(board.sym["g_vofa_plot_enabled"])
    final_echo = board.o.read_byte(board.sym["g_usart_test"])
    reset_after = board.reset_cause()
    clock_after = board.clock_degraded()

    frames = cap["frames"]
    stage_checks = []
    for stage, mode, period_ms, amp, shape_name in DEMO_STAGES:
        obs = [e for e in cap["stage_log"]
               if e["demo"]["stage"] == stage and e["mode"] == mode and
               e["wave"] == {"period_ms": period_ms, "amp": amp}]
        win = (obs[0]["t"], obs[-1]["t"]) if obs else None
        seg = [f for f in frames if win and win[0] <= f["t"] <= win[1]]
        summary = classify_wave(seg, period_ms, amp, shape_name)
        done_obs = [e for e in cap["stage_log"]
                    if e["demo"]["stage"] == stage and
                    (e["demo"]["done_mask"] & (1 << (stage - 1)))]
        entry = {
            "stage": stage,
            "expected_mode": MODE_NAMES[mode],
            "expected_wave": {"period_ms": period_ms, "amp": amp},
            "expected_shape": shape_name,
            "window": list(win) if win else None,
            "swd_observations": len(obs),
            "swd_done_observed": bool(done_obs),
            "serial": summary,
            "pass": bool(win is not None and done_obs and summary["pass"]),
        }
        stage_checks.append(entry)
        log("Demo stage %d %s: window=%s swd_obs=%d done_seen=%s "
            "serial(period=%s max=%s shape=%s hi_frac=%s) pass=%s"
            % (stage, entry["expected_mode"], entry["window"], len(obs),
               bool(done_obs), summary["estimated_period_s"],
               summary["wave_max"], summary["shape"].get("shape"),
               summary["shape"].get("hi_frac"), entry["pass"]))

    stage_order = []
    for e in cap["stage_log"]:
        st = e["demo"]["stage"]
        if not stage_order or stage_order[-1] != st:
            stage_order.append(st)
    all_frames_drop_zero = bool(frames) and all(
        f["values"][2] == 0 and f["values"][3] == 0 for f in frames)
    result = {
        "baseline": base_state,
        "demo_before": before_demo,
        "duration_s": cap["seconds"],
        "stage_order": stage_order,
        "stage_checks": stage_checks,
        "frame_count": len(frames),
        "all_frames_rx_tx_drop_zero": all_frames_drop_zero,
        "final_demo_state": ds_final,
        "final_mode": MODE_NAMES.get(final_mode),
        "final_wave": final_wave,
        "final_vofa": final_vofa,
        "final_echo": final_echo,
        "reset_cause_before": reset_before,
        "reset_cause_after": reset_after,
        "clock_degraded_before": clock_before,
        "clock_degraded_after": clock_after,
        "no_reset": bool(reset_before == reset_after),
        "pass": bool(
            ds_final["result"] == 2 and ds_final["active"] == 0 and
            ds_final["stage"] == 0 and
            ds_final["done_mask"] == 0x0F and
            ds_final["fail_mask"] == 0 and
            ds_final["cancelled"] == 0 and
            ds_final["runs"] == before_demo["runs"] + 1 and
            stage_order == [1, 2, 3, 4, 0] and
            len(stage_checks) == 4 and
            all(e["pass"] for e in stage_checks) and
            all_frames_drop_zero and
            final_mode == base_state["mode"] and
            final_wave == {"period_ms": 4000, "amp": 1024} and
            final_vofa == 1 and final_echo == 0 and
            reset_before == reset_after and
            clock_before == clock_after
        ),
    }
    (out_dir / "04_demo_frames.log").write_text(
        "".join("%.3f %s\n" % (f["t"], f["values"]) for f in frames),
        encoding="utf-8")
    (out_dir / "04_demo_stage_log.json").write_text(
        json.dumps(cap["stage_log"], indent=2, ensure_ascii=False),
        encoding="utf-8")
    atomic_json(out_dir / "04_demo_run.json", result)
    log("Demo run: duration=%.2fs frames=%d stages=%s final=%s pass=%s"
        % (cap["seconds"], len(frames), stage_order, ds_final,
           result["pass"]))
    return result


def final_baseline(board, link, out_dir, log, reset_expect):
    board.set_cmd_enabled(1)
    board.set_echo(False)
    # Make sure the serial console is at 115200 before serial commands.
    if board.o.read_word(USART1_BRR) != BRR_BY_BAUD[DEFAULT_BAUD]:
        board.set_vofa(False)
        board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
        link.set_baud(DEFAULT_BAUD)
        time.sleep(0.05)
        board.command(CMD_FLUSH_RX)
    else:
        link.set_baud(DEFAULT_BAUD)
    board.command(CMD_FLUSH_RX)
    replies = {}
    for text in ("echo=0", "wave=0,1024", "mode=ring", "plot=1", "flush"):
        replies[text] = serial_command(link, text).strip()
    if not wait_mode(board, MODE_RING, timeout=2.5):
        raise RuntimeError("baseline mode restore failed: %r"
                           % (board.bench(),))
    time.sleep(0.05)
    link.clear()
    time.sleep(1.3)
    frames, _rep = frames_from_lines(link.line_snapshot())
    stat_reply = serial_command(link, "stat?")
    stat = parse_stat(stat_reply)
    bench = board.bench()
    hw = board.hw_snapshot()
    baseline = {
        "mode": MODE_NAMES.get(bench["active_mode"]),
        "active_mode": bench["active_mode"],
        "req_mode": bench["req_mode"],
        "echo": board.o.read_byte(board.sym["g_usart_test"]),
        "vofa": board.o.read_byte(board.sym["g_vofa_plot_enabled"]),
        "wave_cfg": board.wave_cfg(),
        "brr": board.o.read_word(USART1_BRR),
        "parser_enabled": board.o.read_byte(board.sym["g_uart_cmd_enabled"]),
        "stat_reply": stat_reply.strip(),
        "stat_mode": stat.get("mode"),
        "vofa_frames_1_3s": len(frames),
        "vofa_drop_zero": all(f["values"][2] == 0 and f["values"][3] == 0
                              for f in frames),
        "hw": hw,
        "bench": bench,
        "replies": replies,
        "reset_cause": board.reset_cause(),
        "reset_expect": reset_expect,
        "no_reset": bool(board.reset_cause() == reset_expect),
        "clock_degraded": board.clock_degraded(),
        "openocd_online": True,
    }
    baseline["pass"] = bool(
        baseline["mode"] == "Ring" and
        baseline["req_mode"] == MODE_NONE and
        baseline["echo"] == 0 and baseline["vofa"] == 1 and
        baseline["wave_cfg"] == {"period_ms": 4000, "amp": 1024} and
        baseline["brr"] == BRR_BY_BAUD[DEFAULT_BAUD] and
        baseline["parser_enabled"] == 1 and
        baseline["stat_mode"] == "Ring" and
        baseline["vofa_frames_1_3s"] >= 5 and
        baseline["vofa_drop_zero"] and
        baseline["no_reset"] and baseline["clock_degraded"] == 0 and
        expected_hw(hw, MODE_RING) and hw["sr_error_bits"] == 0
    )
    atomic_json(out_dir / "baseline_restored.json", baseline)
    log("baseline restored: mode=%s brr=0x%X echo=%d vofa=%d wave=%s "
        "frames=%d reset=%s hw(dmar=%d rxneie=%d dma_en=%d) pass=%s"
        % (baseline["mode"], baseline["brr"], baseline["echo"],
           baseline["vofa"], baseline["wave_cfg"],
           baseline["vofa_frames_1_3s"], baseline["no_reset"],
           hw["dmar"], hw["rxneie"], hw["dma_ch5_enabled"],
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
    sym, sizes = resolve_symbols(ELF)
    meta = {
        "started_at": datetime.now(timezone.utc).isoformat(),
        "port": args.port,
        "elf": str(ELF),
        "symbols": {k: hex(v) for k, v in sym.items()},
        "symbol_sizes": sizes,
        "baud": DEFAULT_BAUD,
        "baud_table": {str(b): hex(brr) for b, brr in BAUD_TABLE},
        "critical_lengths": CRITICAL_LENGTHS,
        "modes": MODE_NAMES,
        "event_injection": "SWD writes to s_total_count (4 counts/detent) and "
                           "s_single_click (real menu event flag); no result variable write",
        "honest_scope": "SWD-injected EC11 events and real CH340 serial verified; "
                        "physical knob rotation and OLED visual appearance need "
                        "the user's desktop check",
    }
    result = {"meta": meta, "tests": {}}
    link = board = ocd = None
    try:
        log("symbols: %s" % meta["symbols"])
        result["tests"]["resources"] = test_resources(out_dir, log)
        ocd = Ocd(args.ocd_port)
        link = SerialLink(args.port, DEFAULT_BAUD)
        board = Board(ocd, sym)
        time.sleep(0.3)
        bring_default_swd(link, board)
        reset_expect = board.reset_cause()
        log("initial baseline (SWD): mode=%s reset_cause=0x%02X parser=%d"
            % (MODE_NAMES.get(board.bench()["active_mode"]), reset_expect,
               board.o.read_byte(sym["g_uart_cmd_enabled"])))

        result["tests"]["serial_entry"] = test_serial_mode_entry(
            link, board, out_dir, log)
        result["tests"]["four_strategy_echo"] = test_four_strategy_echo(
            link, board, out_dir, log)
        basic_rows = result["tests"]["four_strategy_echo"]["rows"]
        result["tests"]["rxne_basic_critical"] = test_rxne_critical(
            link, board, out_dir, log, basic_rows)
        result["tests"]["overflow_recovery"] = test_overflow_rxne(
            link, board, out_dir, log)
        result["tests"]["hot_switch"] = test_hot_switch(
            link, board, out_dir, log, rounds=3)
        result["tests"]["demo_run"] = test_demo_four(
            link, board, out_dir, log)
        result["tests"]["baseline_restored"] = final_baseline(
            board, link, out_dir, log, reset_expect)

    except Exception as exc:
        log("ERROR: %r" % (exc,))
        result["error"] = repr(exc)
    finally:
        try:
            if board is not None and link is not None and \
                    "baseline_restored" not in result["tests"]:
                board.set_cmd_enabled(1)
                result["tests"]["baseline_restored"] = final_baseline(
                    board, link, out_dir, log,
                    result.get("tests", {}).get("serial_entry", {})
                    .get("reset_cause_before", 0))
            if board is not None:
                final = {
                    "active_mode": board.bench()["active_mode"],
                    "req_mode": board.bench()["req_mode"],
                    "echo": board.o.read_byte(board.sym["g_usart_test"]),
                    "vofa": board.o.read_byte(board.sym["g_vofa_plot_enabled"]),
                    "wave_cfg": board.wave_cfg(),
                    "parser_enabled": board.o.read_byte(
                        board.sym["g_uart_cmd_enabled"]),
                    "demo_state": board.demo_state(),
                    "reset_cause": board.reset_cause(),
                    "clock_degraded": board.clock_degraded(),
                    "hw": board.hw_snapshot(),
                    "brr": board.o.read_word(USART1_BRR),
                    "openocd_online": True,
                }
                result["final_state"] = final
                atomic_json(out_dir / "final_state.json", final)
                log("final_state: mode=%s brr=0x%X echo=%d vofa=%d wave=%s "
                    "parser=%d"
                    % (MODE_NAMES.get(final["active_mode"]), final["brr"],
                       final["echo"], final["vofa"], final["wave_cfg"],
                       final["parser_enabled"]))
        except Exception as exc:
            log("final state failed: %r" % (exc,))
            result["final_state_error"] = repr(exc)
        if link is not None:
            link.close()
        if ocd is not None:
            ocd.close()

    result["meta"]["finished_at"] = datetime.now(timezone.utc).isoformat()
    tests = result["tests"]
    summary = {
        "resources": bool(tests.get("resources", {}).get("pass")),
        "serial_entry": bool(tests.get("serial_entry", {}).get("pass")),
        "four_strategy_echo": bool(
            tests.get("four_strategy_echo", {}).get("pass")),
        "rxne_basic_critical": bool(
            tests.get("rxne_basic_critical", {}).get("pass")),
        "overflow_recovery": bool(
            tests.get("overflow_recovery", {}).get("pass")),
        "hot_switch": bool(tests.get("hot_switch", {}).get("pass")),
        "demo_run": bool(tests.get("demo_run", {}).get("pass")),
        "baseline_restored": bool(
            tests.get("baseline_restored", {}).get("pass")),
    }
    result["summary"] = summary
    atomic_json(out_dir / "raw_results.json", result)
    print("=== R7 summary ===")
    for k, v in summary.items():
        print("%-22s %s" % (k, "PASS" if v else "FAIL"))
    print("raw data:", out_dir)
    return 0 if all(summary.values()) and "error" not in result else 1


if __name__ == "__main__":
    sys.exit(main())
