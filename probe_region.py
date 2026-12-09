"""Log all accesses to given address ranges until first restart: probe_region.py 0x1c000000:0x1c010000 ..."""
import sys
import emu
from unicorn import UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ

ranges = [tuple(int(x, 16) for x in a.split(":")) for a in sys.argv[1:]]
e = emu.T369()
e.stop_on_restart = True
for lo, hi in ranges:
    e.uc.mem_map(lo & ~0xFFFF, ((hi - (lo & ~0xFFFF)) + 0xFFFF) & ~0xFFFF)
log = []
def w(uc, access, addr, size, value, ud): log.append(("W", e.clock, e.pc(), addr, size, value))
def r(uc, access, addr, size, value, ud):
    log.append(("R", e.clock, e.pc(), addr, size, int.from_bytes(bytes(uc.mem_read(addr, size)), "little")))
for lo, hi in ranges:
    e.uc.hook_add(UC_HOOK_MEM_WRITE, w, begin=lo, end=hi - 1)
    e.uc.hook_add(UC_HOOK_MEM_READ, r, begin=lo, end=hi - 1)
e.run(0, 100_000_000)
print("stop:", e.stop_reason, "entries:", len(log))
for k, clk, pc, a, s, v in log[:120]:
    print(f"{k} clk {clk:8d} pc {pc:08x} {a:08x} s{s} {v:#x}")
