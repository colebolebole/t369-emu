"""Show likely call chains (Thumb return addresses on the stack) when the firmware erases flash."""
import struct
import emu
from unicorn.arm_const import UC_ARM_REG_SP, UC_ARM_REG_LR

orig = emu.NorFlash._on_write
shots = []
def w(self, uc, access, addr, size, value, ud):
    n = len(self.pending_erase)
    orig(self, uc, access, addr, size, value, ud)
    if len(self.pending_erase) > n and len(shots) < 8:
        sp = uc.reg_read(UC_ARM_REG_SP)
        st = bytes(uc.mem_read(sp, 0x300))
        rets = [hex(v - 1) for v in struct.unpack(f"<{len(st)//4}I", st) if 0x200a0000 <= v < 0x21800000 and v & 1]
        shots.append((self.emu.clock, hex(addr), hex(uc.reg_read(UC_ARM_REG_LR)), rets[:14]))
emu.NorFlash._on_write = w
e = emu.T369()
e.run(0, 60_000_000)
for s in shots:
    print(s)
