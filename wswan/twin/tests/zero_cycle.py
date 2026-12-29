#!/usr/bin/env python3
"""Opcodes that take no cycles (the guard in v30mz_execute). Usage: python3 -I zero_cycle.py TWIN; exit code 0 = both hold.
1. a ROM that runs into a bank of 0xFF: FF FF is an undefined form that takes no cycles, so without the guard the frame never ends.
2. a wait loop with interrupts off (cli; L: hlt; inc [n]; jmp L): once an interrupt is pending the HLT returns at once and takes
   no cycles in this core. That is a working game's loop: it must keep its 7 cycles a turn (a guard on every opcode makes it 8)."""
import os, subprocess, sys, tempfile

def rom(code, fill):
    top = bytearray([fill] * 65536)
    top[:len(code)] = code
    top[-16:] = bytes([0xEA, 0, 0, 0, 0xF0, 0, 0x01, 0, 0x78, 0, 0, 0x01, 0x04, 0, 0, 0])   # 8 KiB SRAM
    return bytes([0xFF] * 65536) + bytes(top)

def run(twin, d, name, data, frames):
    with open(os.path.join(d, name + ".ws"), "wb") as f:
        f.write(data)
    srm = os.path.join(d, name + ".srm")
    try:
        r = subprocess.run([twin, os.path.join(d, name + ".ws"), "--frames", str(frames), "--srm", srm],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30).returncode
    except subprocess.TimeoutExpired:
        return None
    return open(srm, "rb").read() if r == 0 and os.path.exists(srm) else b""

twin, bad = sys.argv[1], 0
with tempfile.TemporaryDirectory() as d:
    # bank 1 (the last one, F000:0000): map bank 0 (nothing but FF) at segment 2000, jump there
    crash = run(twin, d, "ff", rom(bytes([0xFA, 0xB0, 0x00, 0xE6, 0xC2, 0xEA, 0x00, 0x00, 0x00, 0x20]), 0xFF), 30)
    print(("ok  " if crash is not None else "FAIL"), "a program lost in undefined opcodes: the frames",
          "end" if crash is not None else "never end")
    bad |= crash is None
    # ds = 1000 (SRAM bank 0), counter cleared, every interrupt enabled, then the loop
    code = bytes([0xFA, 0xB0, 0x00, 0xE6, 0xC1, 0xB8, 0x00, 0x10, 0x8E, 0xD8, 0x31, 0xC0, 0xA3, 0x00, 0x00, 0xB0, 0xFF, 0xE6, 0xB2,
                  0xF4, 0xFF, 0x06, 0x00, 0x00, 0xEB, 0xF9])
    s = run(twin, d, "hlt", rom(code, 0x90), 10)
    turns = s[0] | s[1] << 8 if s else 0
    per = 9 * 159 * 256 / turns if turns else 0       # the first interrupt comes at the end of the first frame
    ok = 6.8 < per < 7.2
    print(("ok  " if ok else "FAIL"), "cli/hlt loop: %.2f cycles a turn (7)" % per)
    bad |= not ok
sys.exit(1 if bad else 0)
