#!/usr/bin/env python3
"""R4 USART1 RX buffer-strategy bench (PC side, stdlib only).

Covers every strategy exposed by uart_strategy_get():
  Ring (0), PingPong (1), SimDouble (2)

  1) basic + critical packets: 115200 & 460800, >=4096 B echo byte-exact and
     1/17/511/1023/1024/1025 B mixed critical packets (2 cycles, real line gaps);
  2) overflow/recovery: echo off, feed 4096 B into a buffer much smaller than
     that, check no hang / accurate rx_total+rx_dropped, Flush RX then 2048 B
     echo byte-exact with zero drops/errors;
  3) runtime hot switch without reset: Ring->PingPong->SimDouble->Ring x3,
     2048 B echo immediately after each switch, zero wrong bytes / no lock.

Strategy switch, Flush RX and Clear Stats go through the firmware RAM mailbox
serviced by uart_strategy_task() in the main loop (same path the menu uses).
No firmware symbols other than the ones resolved from the current ELF are
assumed stable.  Restores Ring + 115200 + Echo OFF + Vofa Plot ON at the end.

Prerequisite: OpenOCD telnet 127.0.0.1:4444, /dev/ttyUSB0 wired to PA9/PA10.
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
OUT_DEFAULT = ROOT / "docs" / "hw_verify" / "R4_strategy_bench"

USART1_SR = 0x40013800
USART1_DR = 0x40013804
USART1_BRR = 0x40013808
USART1_CR1 = 0x4001380C
USART1_CR3 = 0x40013814
DMA1_CCR5 = 0x40020058

CR1_UE = 0x2000
CR1_IDLEIE = 0x0010
CR3_DMAR = 0x0040
USART_SR_ERROR = 0x000F          # PE|FE|NE|ORE
USART_SR_IDLE = 0x0010
USART_SR_RXNE = 0x0020

MODE_RING = 0
MODE_PINGPONG = 1
MODE_SIMDOUBLE = 2
MODE_NAMES = {0: "Ring", 1: "PingPong", 2: "SimDouble"}
MODE_NONE = 0xFF

CMD_FLUSH_RX = 0x01
CMD_CLEAR_STATS = 0x02
CMD_ACK_MASK = 0xFF

# APB2=72 MHz, OVER8=0 -> baud = 72e6 / BRR
BAUD_TABLE = [(115200, 0x271), (460800, 0x9C)]
BRR_BY_BAUD = dict(BAUD_TABLE)
DEFAULT_BAUD = 115200
HOT_SWITCH_BAUD = 460800

CRITICAL_LENGTHS = [1, 17, 511, 1023, 1024, 1025]
CRITICAL_CYCLES = 2

BENCH_FIELDS = [
    "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
    "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
    "rx_dma_wrap", "rx_dma_err", "switch_count", "switch_last_result",
    "rx_available", "rx_capacity", "rx_peak", "tx_peak", "last_rx_byte",
    "active_mode", "req_mode", "cmd_ack", "reserved",
]
BENCH_WORDS = len(BENCH_FIELDS)

STAT_KEYS = [
    "rx_total", "rx_dropped", "tx_total", "tx_dropped", "tx_sent",
    "rx_ore", "rx_fe", "rx_ne", "rx_pe", "rx_idle_events",
    "rx_dma_wrap", "rx_dma_err", "rx_available", "rx_peak", "tx_peak",
]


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
    table = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        try:
            table[parts[3]] = int(parts[0], 16)
        except ValueError:
            continue
    required = [
        "g_uart_strategy_mode", "g_uart_strategy_req", "g_uart_strategy_cmd",
        "g_uart_strategy_ack", "g_uart_strategy_switch_count",
        "g_uart_strategy_last_result", "g_uart_bench", "g_usart_test",
        "g_vofa_plot_enabled", "g_sys_reset_cause", "g_sys_clock_degraded",
    ]
    missing = [n for n in required if n not in table]
    if missing:
        raise RuntimeError("missing ELF symbols: %s" % missing)
    return {n: table[n] for n in required}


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
    def __init__(self, ocd, sym):
        self.o = ocd
        self.sym = sym

    def bench(self):
        w = self.o.read_words(self.sym["g_uart_bench"], BENCH_WORDS)
        return dict(zip(BENCH_FIELDS, w))

    def stats_delta(self, before, after):
        return {k: after[k] - before[k] for k in STAT_KEYS}

    def set_echo(self, enable):
        addr = self.sym["g_usart_test"]          # echo_enabled is first byte
        self.o.write_byte(addr, 1 if enable else 0)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != (1 if enable else 0):
            raise RuntimeError("echo write mismatch: %r" % got)
        return got

    def set_vofa(self, enable):
        addr = self.sym["g_vofa_plot_enabled"]
        self.o.write_byte(addr, 1 if enable else 0)
        time.sleep(0.005)
        got = self.o.read_byte(addr)
        if got != (1 if enable else 0):
            raise RuntimeError("vofa write mismatch: %r" % got)
        return got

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

    def switch_mode(self, mode, timeout=2.0):
        """Write the RAM request mailbox and wait until main loop applies it."""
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
                    if b2["req_mode"] == MODE_NONE and b2["active_mode"] == mode:
                        return {"already_active": False, "before": start,
                                "after": b2, "switched": True}
                time.sleep(0.004)
        raise RuntimeError("strategy switch to %d timed out: %r"
                           % (mode, self.bench()))

    def command(self, bits, timeout=1.5):
        """Send Flush RX / Clear Stats command bits and wait for ack."""
        ack_addr = self.sym["g_uart_strategy_ack"]
        cmd_addr = self.sym["g_uart_strategy_cmd"]
        old = self.o.read_byte(ack_addr)
        for _attempt in range(3):
            self.o.write_byte(cmd_addr, bits)
            deadline = time.perf_counter() + timeout
            while time.perf_counter() < deadline:
                b = self.bench()
                if b["cmd_ack"] != old and b.get("cmd_ack") is not None:
                    # confirm command byte cleared and ack advanced in firmware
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
        return {
            "usart1_sr": sr,
            "sr_error_bits": sr & USART_SR_ERROR,
            "sr_idle": 1 if (sr & USART_SR_IDLE) else 0,
            "sr_rxne": 1 if (sr & USART_SR_RXNE) else 0,
            "usart1_cr1": self.cr1(),
            "usart1_cr3": self.cr3(),
            "dmar": 1 if (self.cr3() & CR3_DMAR) else 0,
            "idleie": 1 if (self.cr1() & CR1_IDLEIE) else 0,
            "dma1_ccr5": self.dma_ccr5(),
            "dma_ch5_enabled": 1 if (self.dma_ccr5() & 1) else 0,
        }


# ---------------------------------------------------------------------------
# Serial port + background reader (same pattern as R3)
# ---------------------------------------------------------------------------
class SerialLink:
    def __init__(self, path, baud=DEFAULT_BAUD):
        self.path = path
        self.baud = baud
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self._apply_baud(baud)
        self.buf = bytearray()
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

    def clear(self):
        with self.lock:
            self.buf.clear()
            self.rx_count = 0
            self.first_rx_at = None
            self.last_rx_at = None

    def snapshot(self):
        with self.lock:
            return bytes(self.buf)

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


# ---------------------------------------------------------------------------
# Payload / analysis helpers
# ---------------------------------------------------------------------------
def safe_payload(n, seed=0):
    """Bytes 0xC0..0xFF: never look like ASCII Vofa/FireWater frames."""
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
    need = sent
    timeout = max(timeout_extra, len(payload) / (baud / 10.0) * 3.0 + 1.0)
    link.wait_received(need, timeout)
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


def zero_rx_errors(d):
    """Byte-integrity criteria.

    rx_ne (noise error) is reported separately: R3 already classified the
    sporadic rx_ne counter under byte-exact traffic as CH340/USB-TTL physical
    noise; the *flag* is cleared by the ISR and checked separately via
    USART1->SR error bits, which must be zero.
    """
    return all(d[k] == 0 for k in ("rx_fe", "rx_ore", "rx_pe",
                                   "rx_dma_err", "rx_dropped", "tx_dropped"))


# ---------------------------------------------------------------------------
# Test 1: basic echo + critical packets
# ---------------------------------------------------------------------------
def test_basic_for_mode(link, board, mode, baud, log):
    board.set_echo(False)
    board.set_vofa(False)
    switch = board.switch_mode(mode)
    baud_info = change_baud(link, board, baud)

    board.set_echo(True)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.03)

    payload = safe_payload(4096, seed=baud + mode * 101)
    st0 = board.bench()
    sr_before = board.sr()
    ex = echo_exchange(link, payload, baud)
    time.sleep(0.02)
    st1 = board.bench()
    hw1 = board.hw_snapshot()
    analysis = analyse_exact(payload[:ex["sent_bytes"]], ex["got"])
    d = delta_row(st0, st1)
    throughput = round(len(ex["got"]) / ex["elapsed_s"], 1) if ex["elapsed_s"] > 0 else 0.0
    echo_res = {
        "mode": MODE_NAMES[mode],
        "baud": baud,
        "switch": switch,
        "baud_info": baud_info,
        "payload_bytes": len(payload),
        "send_requested": ex["sent_requested"],
        "sent_bytes": ex["sent_bytes"],
        "received_bytes": ex["received_bytes"],
        "elapsed_s": ex["elapsed_s"],
        "throughput_Bps": throughput,
        "nominal_wire_Bps": baud / 10.0,
        "efficiency_pct": round(throughput / (baud / 10.0) * 100.0, 1),
        "analysis": analysis,
        "sr_before": sr_before,
        "hw_after": hw1,
        "stats_before": st0,
        "stats_after": st1,
        "stat_delta": d,
    }
    echo_res["pass"] = bool(
        ex["sent_bytes"] == len(payload)
        and analysis["exact"]
        and zero_rx_errors(d)
        and st1["rx_available"] == 0
        and hw1["sr_error_bits"] == 0
        and hw1["dmar"] == 1
        and hw1["idleie"] == 1
        and hw1["dma_ch5_enabled"] == 1
    )
    log("  basic %-9s @%d: sent=%d got=%d exact=%s %.1f B/s (%.1f%%) "
        "drop=%d txdrop=%d fe=%d ne=%d ore=%d pe=%d sr_err=%d pass=%s"
        % (MODE_NAMES[mode], baud, ex["sent_bytes"], ex["received_bytes"],
           analysis["exact"], throughput, echo_res["efficiency_pct"],
           d["rx_dropped"], d["tx_dropped"], d["rx_fe"], d["rx_ne"],
           d["rx_ore"], d["rx_pe"], hw1["sr_error_bits"], echo_res["pass"]))

    # --- critical mixed packet lengths, real line idle gaps ---
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.02)
    st2 = board.bench()
    sent_buf = bytearray()
    per_length = {str(n): 0 for n in CRITICAL_LENGTHS}
    packet_count = 0
    t_crit0 = time.perf_counter()
    for c in range(CRITICAL_CYCLES):
        for idx, n in enumerate(CRITICAL_LENGTHS):
            pkt = safe_payload(n, seed=c * 1000 + idx * 37 + 13 + mode * 7)
            sent = link.write_all(pkt)
            sent_buf += pkt[:sent]
            per_length[str(n)] += 1
            packet_count += 1
            link.tcdrain()
            time.sleep(0.002)
    total_sent = len(sent_buf)
    timeout = max(3.0, total_sent / (baud / 10.0) * 3.0 + 2.0)
    link.wait_received(total_sent, timeout)
    time.sleep(0.05)
    got = link.snapshot()
    t_crit_end = time.perf_counter()
    st3 = board.bench()
    hw3 = board.hw_snapshot()
    dcrit = delta_row(st2, st3)
    crit_analysis = analyse_exact(bytes(sent_buf), got)
    crit = {
        "mode": MODE_NAMES[mode],
        "baud": baud,
        "cycles": CRITICAL_CYCLES,
        "lengths": CRITICAL_LENGTHS,
        "per_length_counts": per_length,
        "packets_sent": packet_count,
        "total_bytes": total_sent,
        "cycle_bytes": sum(CRITICAL_LENGTHS),
        "per_packet_gap_method": "tcdrain() then sleep(2 ms), real line idle gap",
        "send_elapsed_s": t_crit_end - t_crit0,
        "analysis": crit_analysis,
        "stats_before": st2,
        "stats_after": st3,
        "stat_delta": dcrit,
        "hw_after": hw3,
    }
    need_wrap = mode in (MODE_RING, MODE_PINGPONG)
    crit["pass"] = bool(
        crit_analysis["exact"]
        and crit_analysis["sent_bytes"] == total_sent
        and zero_rx_errors(dcrit)
        and dcrit["rx_idle_events"] > 0
        and (not need_wrap or dcrit["rx_dma_wrap"] > 0)
        and st3["rx_available"] == 0
        and hw3["sr_error_bits"] == 0
        and hw3["dma_ch5_enabled"] == 1
    )
    log("  critical %-9s @%d: bytes=%d packets=%d exact=%s wrong=%d lost=%d "
        "idle+=%d wrap+=%d drop=%d fe=%d ne=%d pass=%s"
        % (MODE_NAMES[mode], baud, total_sent, packet_count,
           crit_analysis["exact"], crit_analysis["wrong_bytes_prefix"],
           crit_analysis["lost_bytes"], dcrit["rx_idle_events"],
           dcrit["rx_dma_wrap"], dcrit["rx_dropped"], dcrit["rx_fe"],
           dcrit["rx_ne"], crit["pass"]))

    board.set_echo(False)
    row = {
        "mode": MODE_NAMES[mode],
        "mode_id": mode,
        "baud": baud,
        "basic_echo": echo_res,
        "critical_packets": crit,
        "pass": bool(echo_res["pass"] and crit["pass"]),
    }
    return row


# ---------------------------------------------------------------------------
# Test 2: overflow + Flush RX + clean recovery
# ---------------------------------------------------------------------------
def test_overflow_for_mode(link, board, mode, baud, log):
    board.set_echo(False)
    board.set_vofa(False)
    switch = board.switch_mode(mode)
    baud_info = change_baud(link, board, baud)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.03)

    st0 = board.bench()
    overflow_payload = safe_payload(4096, seed=700 + mode * 31)
    link.clear()
    t0 = time.perf_counter()
    sent = link.write_all(overflow_payload)
    link.tcdrain()
    time.sleep(0.30)        # no consumer: let IDLE/poll settle
    st1 = board.bench()
    hw1 = board.hw_snapshot()
    d_ov = delta_row(st0, st1)
    ov = {
        "mode": MODE_NAMES[mode],
        "mode_id": mode,
        "baud": baud,
        "switch": switch,
        "baud_info": baud_info,
        "consumer": "Echo OFF, Vofa OFF (no RX consumer)",
        "payload_bytes": len(overflow_payload),
        "sent_bytes": sent,
        "stats_before": st0,
        "stats_after": st1,
        "stat_delta": d_ov,
        "rx_available_after": st1["rx_available"],
        "rx_capacity": st1["rx_capacity"],
        "rx_peak_after": st1["rx_peak"],
        "usart1_sr_after": hw1["usart1_sr"],
        "sr_error_bits_after": hw1["sr_error_bits"],
        "alive_mode": st1["active_mode"],
        "elapsed_s": time.perf_counter() - t0,
    }
    # Accounting: every byte is either accepted into strategy storage or counted
    # as dropped at arrival.  (Buffered bytes remain in rx_total.)
    ov["accounted_bytes"] = d_ov["rx_total"] + d_ov["rx_dropped"]
    ov["accounting_exact"] = (ov["accounted_bytes"] == sent)
    ov["dropped_positive"] = d_ov["rx_dropped"] > 0
    ov["available_le_capacity"] = st1["rx_available"] <= st1["rx_capacity"]

    # Flush RX and verify buffer drained
    flush_ack = board.command(CMD_FLUSH_RX)
    time.sleep(0.05)
    st2 = board.bench()
    ov["flush_command"] = flush_ack
    ov["rx_available_after_flush"] = st2["rx_available"]

    # Clear stats, then recover with 2048 B echo
    clear_ack = board.command(CMD_CLEAR_STATS)
    st3 = board.bench()
    board.set_echo(True)
    link.clear()
    time.sleep(0.03)
    st4 = board.bench()
    payload = safe_payload(2048, seed=900 + mode * 41)
    ex = echo_exchange(link, payload, baud)
    time.sleep(0.03)
    st5 = board.bench()
    hw5 = board.hw_snapshot()
    d_rec = delta_row(st4, st5)
    rec_analysis = analyse_exact(payload[:ex["sent_bytes"]], ex["got"])
    rec = {
        "clear_stats_command": clear_ack,
        "stats_after_clear": st3,
        "recovery_payload_bytes": len(payload),
        "recovery_sent": ex["sent_bytes"],
        "recovery_received": ex["received_bytes"],
        "recovery_analysis": rec_analysis,
        "recovery_stats_before": st4,
        "recovery_stats_after": st5,
        "recovery_stat_delta": d_rec,
        "recovery_hw_after": hw5,
    }
    rec["pass"] = bool(
        ex["sent_bytes"] == len(payload)
        and rec_analysis["exact"]
        and zero_rx_errors(d_rec)
        and st5["rx_available"] == 0
        and hw5["sr_error_bits"] == 0
        and hw5["dma_ch5_enabled"] == 1
        and hw5["dmar"] == 1
        and hw5["idleie"] == 1
    )
    ov["recovery"] = rec
    ov["pass"] = bool(
        sent == len(overflow_payload)
        and ov["alive_mode"] == mode
        and ov["dropped_positive"]
        and ov["accounting_exact"]
        and ov["available_le_capacity"]
        and st1["rx_available"] > 0
        and st2["rx_available"] == 0
        and hw1["sr_error_bits"] == 0
        and hw1["dma_ch5_enabled"] == 1
        and rec["pass"]
    )
    log("  overflow %-9s @%d: sent=%d rx_total+=%d rx_drop+=%d avail=%d/%d "
        "accounted=%d flush_avail=%d recovery_exact=%s pass=%s"
        % (MODE_NAMES[mode], baud, sent, d_ov["rx_total"], d_ov["rx_dropped"],
           st1["rx_available"], st1["rx_capacity"], ov["accounted_bytes"],
           st2["rx_available"], rec_analysis["exact"], ov["pass"]))
    board.set_echo(False)
    return ov


# ---------------------------------------------------------------------------
# Test 3: hot switch stress, no reset / power cycle
# ---------------------------------------------------------------------------
def test_hot_switch(link, board, log, out_dir, baud=HOT_SWITCH_BAUD):
    board.set_echo(False)
    board.set_vofa(False)
    board.switch_mode(MODE_RING)
    baud_info = change_baud(link, board, baud)
    board.set_echo(True)
    board.command(CMD_FLUSH_RX)
    board.command(CMD_CLEAR_STATS)
    link.clear()
    time.sleep(0.05)

    reset_before = board.reset_cause()
    clock_before = board.clock_degraded()
    rows = []
    sequence = [MODE_PINGPONG, MODE_SIMDOUBLE, MODE_RING]
    overall_pass = True
    for rnd in range(1, 4):
        for target in sequence:
            time.sleep(0.01)   # let previous TX byte leave the shift register
            before = board.bench()
            t0 = time.perf_counter()
            switch = board.switch_mode(target)
            t_switch = time.perf_counter() - t0
            after_switch = board.bench()

            link.clear()
            payload = safe_payload(2048, seed=rnd * 100 + target * 17)
            st0 = board.bench()
            ex = echo_exchange(link, payload, baud)
            time.sleep(0.02)
            st1 = board.bench()
            hw = board.hw_snapshot()
            analysis = analyse_exact(payload[:ex["sent_bytes"]], ex["got"])
            d = delta_row(st0, st1)
            switched_ok = bool(
                switch["switched"]
                and switch["after"]["switch_count"] == before["switch_count"] + 1
                and switch["after"]["switch_last_result"] == 1
                and switch["after"]["active_mode"] == target
            )
            row = {
                "round": rnd,
                "target_mode": MODE_NAMES[target],
                "target_mode_id": target,
                "baud": baud,
                "switch": switch,
                "switch_elapsed_s": t_switch,
                "stats_after_switch": after_switch,
                "payload_bytes": len(payload),
                "sent_bytes": ex["sent_bytes"],
                "received_bytes": ex["received_bytes"],
                "elapsed_s": ex["elapsed_s"],
                "throughput_Bps": round(len(ex["got"]) / ex["elapsed_s"], 1)
                                  if ex["elapsed_s"] > 0 else 0.0,
                "analysis": analysis,
                "stats_before_payload": st0,
                "stats_after_payload": st1,
                "stat_delta": d,
                "hw_after": hw,
                "reset_cause": board.reset_cause(),
                "clock_degraded": board.clock_degraded(),
            }
            row["pass"] = bool(
                switched_ok
                and ex["sent_bytes"] == len(payload)
                and analysis["exact"]
                and zero_rx_errors(d)
                and d["rx_total"] == len(payload)
                and st1["rx_available"] == 0
                and hw["sr_error_bits"] == 0
                and hw["sr_rxne"] == 0
                and hw["dma_ch5_enabled"] == 1
                and hw["dmar"] == 1
                and hw["idleie"] == 1
                and row["reset_cause"] == reset_before
                and row["clock_degraded"] == clock_before
            )
            overall_pass = overall_pass and row["pass"]
            rows.append(row)
            log("  hot-switch r%d -> %-9s: switch=%.1f ms, sent=%d got=%d "
                "exact=%s wrong=%d drop=%d fe=%d ne=%d ore=%d pe=%d "
                "sr_err=%d dma_en=%d reset=%s pass=%s"
                % (rnd, MODE_NAMES[target], t_switch * 1000.0,
                   ex["sent_bytes"], ex["received_bytes"], analysis["exact"],
                   analysis["wrong_bytes_prefix"], d["rx_dropped"],
                   d["rx_fe"], d["rx_ne"], d["rx_ore"], d["rx_pe"],
                   hw["sr_error_bits"], hw["dma_ch5_enabled"],
                   row["reset_cause"], row["pass"]))
            rows[-1]["entries_so_far"] = len(rows)
            # Persist incrementally
            out = {
                "name": "hot_switch",
                "baud": baud,
                "baud_info": baud_info,
                "cycle": "Ring->PingPong->SimDouble->Ring x3",
                "reset_cause_before": reset_before,
                "reset_cause_after": board.reset_cause(),
                "clock_degraded_before": clock_before,
                "clock_degraded_after": board.clock_degraded(),
                "note": "no power cycle, no target reset during the whole cycle",
                "rows": rows,
                "pass": bool(overall_pass and len(rows) == 9),
            }
            atomic_json(Path(out_dir) / "03_hot_switch.json", out)
    board.set_echo(False)
    return {
        "name": "hot_switch",
        "baud": baud,
        "baud_info": baud_info,
        "cycle": "Ring->PingPong->SimDouble->Ring x3",
        "reset_cause_before": reset_before,
        "reset_cause_after": board.reset_cause(),
        "clock_degraded_before": clock_before,
        "clock_degraded_after": board.clock_degraded(),
        "note": "no power cycle, no target reset during the whole cycle",
        "rows": rows,
        "pass": bool(overall_pass and len(rows) == 9),
    }


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--ocd-port", type=int, default=4444)
    ap.add_argument("--out-dir", default=str(OUT_DEFAULT))
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    log = RunLog(out_dir / "run.log")
    sym = resolve_symbols(ELF)
    meta = {
        "started_at": datetime.now(timezone.utc).isoformat(),
        "port": args.port,
        "elf": str(ELF),
        "elf_sha256": hashlib.sha256(ELF.read_bytes()).hexdigest(),
        "bin_sha256": hashlib.sha256(
            (ROOT / "build" / "Debug" / "STM32-USARTLab.bin").read_bytes()).hexdigest(),
        "symbols": {k: hex(v) for k, v in sym.items()},
        "bench_words": BENCH_WORDS,
        "baud_table_brr": {str(b): hex(brr) for b, brr in BAUD_TABLE},
        "control_path": "SWD byte writes -> g_uart_strategy_req/cmd -> uart_strategy_task()",
        "critical_lengths": CRITICAL_LENGTHS,
        "critical_cycles": CRITICAL_CYCLES,
        "modes": MODE_NAMES,
    }
    result = {"meta": meta, "tests": {}}
    link = None
    board = None
    ocd = None
    try:
        log("symbols: %s" % meta["symbols"])
        ocd = Ocd(args.ocd_port)
        board = Board(ocd, sym)
        link = SerialLink(args.port, DEFAULT_BAUD)
        time.sleep(0.4)

        # ---- bring firmware to a known quiet state ----
        board.set_vofa(False)
        board.set_echo(False)
        board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
        link.set_baud(DEFAULT_BAUD)
        board.switch_mode(MODE_RING)
        board.command(CMD_FLUSH_RX)
        board.command(CMD_CLEAR_STATS)
        link.clear()
        time.sleep(0.05)

        # PC -> MCU link probe with no consumer: 200 B must enter RX ring
        st0 = board.bench()
        probe = safe_payload(200, seed=3)
        link.write_all(probe)
        link.tcdrain()
        time.sleep(0.15)
        st1 = board.bench()
        probe_res = {
            "sent": len(probe),
            "rx_total_delta": st1["rx_total"] - st0["rx_total"],
            "rx_dropped_delta": st1["rx_dropped"] - st0["rx_dropped"],
            "sr_error_bits": board.sr() & USART_SR_ERROR,
            "alive": (st1["rx_total"] - st0["rx_total"] == len(probe)),
        }
        meta["link_probe"] = probe_res
        log("link probe: %s" % probe_res)
        if not probe_res["alive"]:
            raise RuntimeError("PC->MCU link probe failed: %r" % probe_res)
        board.command(CMD_FLUSH_RX)
        board.command(CMD_CLEAR_STATS)

        # ---- test 1 ----
        log("=== test 1: per-strategy basic echo + critical packets ===")
        rows = []
        for mode in (MODE_RING, MODE_PINGPONG, MODE_SIMDOUBLE):
            for baud, _brr in BAUD_TABLE:
                log("mode=%s baud=%d" % (MODE_NAMES[mode], baud))
                row = test_basic_for_mode(link, board, mode, baud, log)
                rows.append(row)
                result["tests"]["basic_echo"] = rows
                atomic_json(out_dir / "01_basic_echo.json", rows)
                atomic_json(out_dir / "raw_results.json", result)

        # ---- test 2 ----
        log("=== test 2: overflow + Flush RX + clean recovery ===")
        ov_rows = []
        for mode in (MODE_RING, MODE_PINGPONG, MODE_SIMDOUBLE):
            log("overflow mode=%s" % MODE_NAMES[mode])
            row = test_overflow_for_mode(link, board, mode, HOT_SWITCH_BAUD, log)
            ov_rows.append(row)
            result["tests"]["overflow_recovery"] = ov_rows
            atomic_json(out_dir / "02_overflow_recovery.json", ov_rows)
            atomic_json(out_dir / "raw_results.json", result)

        # ---- test 3 ----
        log("=== test 3: runtime hot switch stress @%d ===" % HOT_SWITCH_BAUD)
        hot = test_hot_switch(link, board, log, out_dir)
        result["tests"]["hot_switch"] = hot
        atomic_json(out_dir / "03_hot_switch.json", hot)
        atomic_json(out_dir / "raw_results.json", result)

    except Exception as exc:
        log("ERROR: %r" % (exc,))
        result["error"] = repr(exc)
    finally:
        # ---- restore default baseline: Ring + 115200 + Echo OFF + Vofa ON ----
        try:
            if board is not None and link is not None:
                board.set_echo(False)
                board.set_vofa(False)
                board.set_baud_mcu(BRR_BY_BAUD[DEFAULT_BAUD])
                link.set_baud(DEFAULT_BAUD)
                board.switch_mode(MODE_RING)
                board.command(CMD_FLUSH_RX)
                board.set_echo(False)
                board.set_vofa(True)
                time.sleep(0.05)
                link.clear()
                time.sleep(1.25)      # capture ~12 Vofa FireWater lines
                vofa_lines = re.findall(rb"\d+,\d+,\d+,\d+\n", link.snapshot())
                b = board.bench()
                baseline = {
                    "mode": MODE_NAMES.get(b["active_mode"], b["active_mode"]),
                    "active_mode": b["active_mode"],
                    "req_mode": b["req_mode"],
                    "brr": board.o.read_word(USART1_BRR),
                    "echo_enabled": board.o.read_byte(sym["g_usart_test"]),
                    "vofa_enabled": board.o.read_byte(sym["g_vofa_plot_enabled"]),
                    "vofa_lines_in_1_25s": len(vofa_lines),
                    "sr_error_bits": board.sr() & USART_SR_ERROR,
                    "dma_ch5_enabled": 1 if (board.dma_ccr5() & 1) else 0,
                    "reset_cause": board.reset_cause(),
                    "clock_degraded": board.clock_degraded(),
                    "bench": b,
                }
                baseline["pass"] = bool(
                    baseline["active_mode"] == MODE_RING
                    and baseline["req_mode"] == MODE_NONE
                    and baseline["brr"] == BRR_BY_BAUD[DEFAULT_BAUD]
                    and baseline["echo_enabled"] == 0
                    and baseline["vofa_enabled"] == 1
                    and baseline["vofa_lines_in_1_25s"] >= 5
                    and baseline["sr_error_bits"] == 0
                    and baseline["dma_ch5_enabled"] == 1
                )
                result["baseline_restored"] = baseline
                atomic_json(out_dir / "baseline_restored.json", baseline)
                log("baseline restored: %s" % baseline)
        except Exception as exc:
            log("restore baseline failed: %r" % (exc,))
            result["restore_error"] = repr(exc)
        if link is not None:
            link.close()
        if ocd is not None:
            ocd.close()

    result["meta"]["finished_at"] = datetime.now(timezone.utc).isoformat()
    result["meta"]["run_log"] = str(out_dir / "run.log")
    summary = {
        "basic_echo": all(r.get("pass") for r in result["tests"].get("basic_echo", []))
                      if result["tests"].get("basic_echo") else False,
        "overflow_recovery": all(r.get("pass") for r in result["tests"].get("overflow_recovery", []))
                             if result["tests"].get("overflow_recovery") else False,
        "hot_switch": bool(result["tests"].get("hot_switch", {}).get("pass")),
        "baseline_restored": bool(result.get("baseline_restored", {}).get("pass")),
    }
    result["summary"] = summary
    atomic_json(out_dir / "raw_results.json", result)
    print("=== R4 summary ===")
    for k, v in summary.items():
        print("%-20s %s" % (k, "PASS" if v else "FAIL"))
    print("raw data:", out_dir)
    return 0 if all(summary.values()) and "error" not in result else 1


if __name__ == "__main__":
    sys.exit(main())
