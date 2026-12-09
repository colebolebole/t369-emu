"""Histogram of calls to the C library memclr (0x20868B78): caller, address, size."""
import collections, sys
import emu
from unicorn import UC_HOOK_CODE
from unicorn.arm_const import *
e = emu.T369()
calls = collections.Counter()
first = {}
def hook(uc, addr, size, ud):
    r0, r1, lr = (uc.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_LR))
    if r1 >= 0x1000:
        k = (lr & ~1, r0, r1)
        calls[k] += 1
        first.setdefault(k, e.clock)
e.uc.hook_add(UC_HOOK_CODE, hook, begin=0x20868B78, end=0x20868B79)
e.run(0, int(sys.argv[1]) if len(sys.argv) > 1 else 300_000_000)
for (lr, a, n), c in calls.most_common(15):
    print(f"x{c:<5} from {lr:08x} clear {a:08x} size {n:#x} ({n} bytes) first clock {first[(lr, a, n)]}")
