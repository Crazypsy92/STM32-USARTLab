#!/usr/bin/env python3
"""Drive the real OLED menu through SWD RAM writes (no CPU halt).

The firmware reads the EC11 accumulator and the debounced click flag from RAM
every main-loop iteration, so injecting those values is equivalent to turning
the encoder / pressing the knob, without stopping the target.
"""
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ocd_telnet import OCD
from symbols import addr as _sym

HMENU = _sym("hmenu", 0x20000F58)
TOTAL = _sym("s_total_count", 0x20000054)
CLICK = _sym("s_single_click", 0x20001448)
MONITOR = _sym("s_menu_monitor", 0x200013F4)
MENU_MAIN = _sym("s_menu_main", 0x200013B8)
STATS = _sym("g_can_test_stats", 0x200019C8)
TP_STATS = _sym("g_can_tp_stats", 0x20001994)
TEST_SEL = _sym("s_can_test_sel", 0x200013B0)
# P1-R3 RAM injection entry points (no menu navigation, no CPU halt).
MODE_REQ = _sym("g_can_mode_req", 0x20001BD4)
LEVEL_REQ = _sym("g_can_stress_level_req", 0x20001BD3)
BITRATE_REQ = _sym("g_can_bitrate_req", 0x20001BD2)
CRASH_TRIGGER = _sym("g_sys_crash_trigger", 0x200019CE)
CRASH_ACTIVE = _sym("g_sys_crash_active", 0x200019CF)
RESET_CAUSE = _sym("g_sys_reset_cause", 0x200019CC)


def _words(o, addr, n=1):
    out = o.cmd(f"mdw 0x{addr:08X} {n}")
    ws = []
    for line in out.replace("\x00", "\n").splitlines():
        line = line.strip()
        if line.startswith("0x") and ":" in line:
            for tok in line.split(":", 1)[1].split():
                try:
                    ws.append(int(tok, 16))
                except ValueError:
                    pass
    return ws


def state(o):
    h = _words(o, HMENU)[0]
    if h == 0:
        return None, -1
    return h, _words(o, h + 0x0E)[0] & 0xFFFF


def wheel(o, steps):
    """steps > 0 moves selection down (increases item_index)."""
    c = _words(o, TOTAL)[0]
    o.cmd(f"mww 0x{TOTAL:08X} 0x{(c - steps * 4) & 0xFFFFFFFF:08X}")
    time.sleep(0.12)


def click(o):
    o.cmd(f"mwb 0x{CLICK:08X} 0x01")
    time.sleep(0.15)


def wheel_to(o, target, tries=6):
    for _ in range(tries):
        _, idx = state(o)
        if idx == target:
            return True
        wheel(o, target - idx)
        time.sleep(0.05)
    _, idx = state(o)
    return idx == target


def enter_monitor(o):
    h, idx = state(o)
    if h == MONITOR:
        return True
    if h != MENU_MAIN:
        # back out to main via the title item (long-press equivalent)
        click(o)
        time.sleep(0.1)
        if state(o)[0] != MENU_MAIN:
            return False
    if not wheel_to(o, 3):
        return False
    click(o)
    time.sleep(0.15)
    return state(o)[0] == MONITOR


def monitor_action(o, index):
    """index: 1 CAN Mode, 2 Test, 3 B Mute, 4 Rx Stall, 5 Tx Burst,
    6 CrcInj, 7 HbPause, 8 CrcErr, ... 41 TpDrop, 42 TpCor,
    43 TpOK, 44 TpTO, 45 TpCRC."""
    if not enter_monitor(o):
        raise RuntimeError("cannot enter Monitor")
    if not wheel_to(o, index):
        raise RuntimeError(f"cannot select Monitor item {index}, now {state(o)}")
    click(o)
    return state(o)


def test_mode(o):
    """Return g_can_test_stats.test_mode (byte offset 72)."""
    return _words(o, STATS + 72, 1)[0] & 0xFF


def set_test_mode_abs(o, target, index=2):
    """Select the 'Test' enum absolute value (0..4) via the real menu path."""
    cur = _words(o, TEST_SEL, 1)[0] & 0xFFFFFFFF
    if cur & 0x80000000:
        cur -= 0x100000000
    set_enum(o, index, target - cur)
    return test_mode(o)


def _write_byte(o, addr, value):
    o.cmd(f"mwb 0x{addr:08X} 0x{value & 0xFF:02X}")


def request_test_mode(o, mode):
    """Write g_can_mode_req = mode+1 (0=PingPong ... 4=CAN_TP)."""
    _write_byte(o, MODE_REQ, (mode + 1) & 0xFF)
    time.sleep(0.05)


def request_stress_level(o, level):
    """0=Legacy(10ms), 1=~30% bus load, 2=~50% bus load."""
    _write_byte(o, LEVEL_REQ, level & 0xFF)
    time.sleep(0.05)


def request_bitrate(o, bitrate_hz):
    """1=250 kbit/s, 2=500 kbit/s (consumed by App_CAN_Test_Task)."""
    _write_byte(o, BITRATE_REQ, 1 if bitrate_hz == 250000 else 2)
    time.sleep(0.05)


def trigger_crash(o):
    """Spin the main loop >2 s without feeding IWDG (reset self-recovery test)."""
    _write_byte(o, CRASH_TRIGGER, 1)


def tp_inject(o, bit):
    """One-shot TP fault trigger: bit 0x01=TpDropCF, 0x02=TpCorrupt."""
    o.cmd(f"mwb 0x{TP_STATS + 50:08X} 0x{bit & 0xFF:02X}")


def set_enum(o, index, choice):
    """Edit an ENUM item: enter edit, move by choice, click to commit."""
    if not enter_monitor(o):
        raise RuntimeError("cannot enter Monitor")
    if not wheel_to(o, index):
        raise RuntimeError(f"cannot select item {index}")
    click(o)  # enter edit mode
    time.sleep(0.1)
    wheel(o, choice)
    click(o)  # commit
    time.sleep(0.2)


if __name__ == "__main__":
    o = OCD(int(sys.argv[1]))
    print(state(o))
    o.close()
