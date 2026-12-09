"""Block-level trace inside one call of a function: probe_calls.py <func> [steps]"""
import sys
import emu
from unicorn import UC_HOOK_CODE, UC_HOOK_BLOCK
from unicorn.arm_const import *

FUNC = int(sys.argv[1], 16)
STEPS = int(sys.argv[2]) if len(sys.argv) > 2 else 40_000_000
e = emu.T369()
state = {"on": False, "lr": None, "trace": [], "done": False}
def blk(uc, addr, size, ud):
    if state["on"]:
        if addr == state["lr"]:
            state["on"] = False; state["done"] = True
            state["ret"] = uc.reg_read(UC_ARM_REG_R0)
        elif len(state["trace"]) < 3000:
            state["trace"].append((addr, uc.reg_read(UC_ARM_REG_R0)))
def enter(uc, addr, size, ud):
    if not state["on"] and not state["done"]:
        state["on"] = True
        state["lr"] = uc.reg_read(UC_ARM_REG_LR) & ~1
e.uc.hook_add(UC_HOOK_BLOCK, blk)
e.uc.hook_add(UC_HOOK_CODE, enter, begin=FUNC, end=FUNC + 1)
e.run(0, STEPS)
seen = []
for a, r0 in state["trace"]:
    if not seen or seen[-1][0] != a:
        seen.append((a, r0))
print("returned", hex(state.get("ret", -1)), "blocks", len(state["trace"]))
print(" ".join(f"{a:08x}" for a, _ in seen[:400]))
