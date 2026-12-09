"""Chronological accesses to given device pages: probe_dev.py 0x50405000 0x5040f000 ... [--steps N]"""
import sys
import emu
args = [a for a in sys.argv[1:] if not a.startswith("--")]
steps = 90_000_000
if "--steps" in sys.argv:
    steps = int(sys.argv[sys.argv.index("--steps") + 1]); args = [a for a in args if a != str(steps)]
pages = {int(a, 16) & ~0xFFF for a in args}
e = emu.T369()
out = []
orig = e.periph._note
def note(addr, kind, size, val):
    orig(addr, kind, size, val)
    if addr & ~0xFFF in pages and len(out) < 400:
        out.append((e.clock, e.pc(), kind, addr, val))
e.periph._note = note
e.run(0, steps)
for clk, pc, kind, addr, val in out:
    print(f"{clk:9d} pc {pc:08x} {kind} {addr:08x} = {val:#x}")
