"""Watch writes to given RAM addresses until the first restart: probe_watch.py 0x30fa2320 [...]"""
import sys
import emu
from unicorn import UC_HOOK_MEM_WRITE

addrs = [int(a, 16) for a in sys.argv[1:]]
e = emu.T369()
e.stop_on_restart = True
def hook(uc, access, addr, size, value, ud):
    for a in addrs:
        if addr <= a < addr + size:
            print(f"clock {e.clock:9d} pc {e.pc():08x} write {addr:08x} size {size} value {value:#x}  lr {uc.reg_read(emu.UC_ARM_REG_LR):08x}")
for a in addrs:
    e.uc.hook_add(UC_HOOK_MEM_WRITE, hook, begin=a & ~3, end=(a & ~3) + 3)
e.run(0, 100_000_000)
print("stop:", e.stop_reason)
