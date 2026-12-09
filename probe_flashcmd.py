"""Log writes into the flash windows (command sequences) and the reads right after, until first restart."""
import emu
from unicorn import UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ

e = emu.T369()
e.stop_on_restart = True
log = []
armed = [0]
def w(uc, access, addr, size, value, ud):
    log.append(("W", e.clock, e.pc(), addr, size, value)); armed[0] = 40
def r(uc, access, addr, size, value, ud):
    if armed[0] > 0:
        armed[0] -= 1
        v = int.from_bytes(bytes(uc.mem_read(addr, size)), "little")
        log.append(("R", e.clock, e.pc(), addr, size, v))
for base in (0x00000000, 0x20000000):
    e.uc.hook_add(UC_HOOK_MEM_WRITE, w, begin=base, end=base + emu.FLASH_SIZE - 1)
    e.uc.hook_add(UC_HOOK_MEM_READ, r, begin=base, end=base + emu.FLASH_SIZE - 1)
e.run(0, 100_000_000)
print("stop:", e.stop_reason, "flash log entries:", len(log))
for k, clk, pc, a, s, v in log[:80]:
    print(f"{k} clk {clk:8d} pc {pc:08x} {a:08x} s{s} {v:#06x}")
