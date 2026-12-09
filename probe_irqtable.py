"""Run to idle, then dump the IRQ handler table and interrupt controller state."""
import struct
import emu
e = emu.T369()
import sys
e.run(0, int(sys.argv[1]) if len(sys.argv) > 1 else 90_000_000)
tbl = bytes(e.uc.mem_read(0x30FD42A8, 32 * 8))
mask = e.periph.regs.get(0x50302010, 0xFFFFFFFF)
print(f"pc {e.pc():08x}  mask(+0x10) {mask:#010x}  -> unmasked sources:", [n for n in range(32) if not mask >> n & 1])
for n in range(32):
    h, ctx = struct.unpack_from("<II", tbl, n * 8)
    pri = e.periph.regs.get(0x50302080 + 4 * n)
    if h or pri is not None:
        print(f"  irq {n:2d}: handler {h:08x} ctx {ctx:08x}  cfg(+0x80+4n) {pri if pri is None else hex(pri)}")
print("contexts:")
for n in [k for k in range(32) if struct.unpack_from("<I", tbl, k * 8)[0]]:
    ctx = struct.unpack_from("<I", tbl, n * 8 + 4)[0]
    w = struct.unpack("<4I", bytes(e.uc.mem_read(ctx, 16)))
    print(f"  irq {n:2d} ctx {ctx:08x}: {[hex(x) for x in w]}")
