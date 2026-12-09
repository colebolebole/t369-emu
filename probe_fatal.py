"""Log every call to the firmware's fatal-error handler (0x200A4314) with args, caller and any string."""
import struct
import emu
from unicorn import UC_HOOK_CODE
from unicorn.arm_const import *

FATAL = 0x200A4314
e = emu.T369()
hits = []
def s_at(uc, a):
    try:
        b = bytes(uc.mem_read(a, 80)).split(b"\0")[0]
        return b.decode("latin-1") if b and all(32 <= c < 127 for c in b) else None
    except Exception:
        return None
def hook(uc, addr, size, ud):
    r0, r1, r2, lr = (uc.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_LR))
    sp = uc.reg_read(UC_ARM_REG_SP)
    st = bytes(uc.mem_read(sp, 0x100))
    rets = [hex(v - 1) for v in struct.unpack("<64I", st) if 0x200a0000 <= v < 0x21800000 and v & 1][:6]
    hits.append((e.clock, r0, r1, r2, lr, s_at(uc, r1), rets))
e.uc.hook_add(UC_HOOK_CODE, hook, begin=FATAL, end=FATAL + 1)
import sys
e.run(0, int(sys.argv[1]) if len(sys.argv) > 1 else 60_000_000)
for clk, r0, r1, r2, lr, s, rets in [h for h in hits if h[1] != 2][:8] + [h for h in hits if h[1] == 2][-4:]:
    print(f"clock {clk}: fatal(r0={r0:#x}, r1={r1:#x}, r2={r2:#x}) from {lr:#x} {('str=' + repr(s)) if s else ''} stack {rets}")
print("total:", len(hits))
