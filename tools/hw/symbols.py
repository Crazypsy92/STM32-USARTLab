#!/usr/bin/env python3
"""Resolve firmware symbol addresses from build/Debug/can_menu.elf.

AGENTS.md requires re-checking addresses with arm-none-eabi-nm after every
rebuild.  Using this helper keeps the host scripts from silently targeting a
stale RAM layout.
"""
import subprocess
from pathlib import Path

ELF = Path(__file__).resolve().parents[2] / "build" / "Debug" / "can_menu.elf"

_CACHE = {}


def load():
    if _CACHE:
        return _CACHE
    out = subprocess.run(
        ["arm-none-eabi-nm", "-n", "--print-size", str(ELF)],
        capture_output=True, text=True, check=True,
    ).stdout
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        try:
            address = int(parts[0], 16)
            size = int(parts[1], 16)
        except ValueError:
            continue
        _CACHE[parts[3]] = (address, size)
    return _CACHE


def addr(name, default=None):
    table = load()
    if name in table:
        return table[name][0]
    if default is not None:
        return default
    raise KeyError(f"symbol {name!r} not found in {ELF}")


if __name__ == "__main__":
    import sys
    for sym in sys.argv[1:]:
        print(f"{sym:28s} 0x{addr(sym):08X}")
