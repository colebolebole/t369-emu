"""Log hardware register accesses made after a function is entered (first N calls).

Captures until the function returns to its caller, or for a fixed number of emulated
instructions (some handlers never return normally, e.g. OS interrupt wrappers).
usage: probe_window.py <func_addr_hex> [calls] [steps] [window_clock]"""
import sys
import emu
from unicorn import UC_HOOK_CODE
from unicorn.arm_const import *

FUNC = int(sys.argv[1], 16)
MAXCALLS = int(sys.argv[2]) if len(sys.argv) > 2 else 3
STEPS = int(sys.argv[3]) if len(sys.argv) > 3 else 20_000_000
WINDOW = int(sys.argv[4]) if len(sys.argv) > 4 else 20000
e = emu.T369()
calls = []          # dicts: lr, args, start_clock, accesses, ret
active = []

orig_note = e.periph._note
def note(addr, kind, size, val):
    orig_note(addr, kind, size, val)
    for c in active:
        if e.clock - c["start"] <= WINDOW and len(c["acc"]) < 200:
            c["acc"].append((e.pc(), kind, addr, val))
e.periph._note = note

def enter(uc, addr, size, ud):
    if len(calls) >= MAXCALLS:
        return
    lr = uc.reg_read(UC_ARM_REG_LR) & ~1
    c = {"lr": lr, "args": [uc.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)],
         "start": e.clock, "acc": [], "ret": None}
    calls.append(c); active.append(c)
    def ret(uc2, a2, s2, ud2, c=c):
        if c["ret"] is None:
            c["ret"] = uc2.reg_read(UC_ARM_REG_R0)
            if c in active:
                active.remove(c)
    e.uc.hook_add(UC_HOOK_CODE, ret, begin=lr, end=lr + 1)
e.uc.hook_add(UC_HOOK_CODE, enter, begin=FUNC, end=FUNC + 1)
e.run(0, STEPS)
for c in calls:
    rv = "did not return" if c["ret"] is None else hex(c["ret"])
    print(f"call from {c['lr']:#x} args {[hex(a) for a in c['args']]} at clock {c['start']} -> {rv}")
    for pc, kind, addr, val in c["acc"][:60]:
        print(f"   {kind} {addr:08x} = {val:#x}  (pc {pc:08x})")
