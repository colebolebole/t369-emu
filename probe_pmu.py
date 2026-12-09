"""Baseline: full PMU register traffic (with emulated time) and restarts. Optional initial PMU values:
probe_pmu.py <steps> [reg=val ...]"""
import sys
import emu
steps = int(sys.argv[1]) if len(sys.argv) > 1 else 200_000_000
e = emu.T369()
for kv in sys.argv[2:]:
    r, v = kv.split("=")
    e.pmu.regs[int(r, 16)] = int(v, 16)
orig_w, orig_r = e.pmu.write, e.pmu.read
log = []
def w(b):
    if not e.pmu.first:
        log.append((e.clock, "w", e.pmu.ptr, b))
    orig_w(b)
def r():
    v = orig_r(); log.append((e.clock, "r", (e.pmu.ptr - 1) & 0xFF, v)); return v
e.pmu.write, e.pmu.read = w, r
e.run(0, steps)
print("restarts:", [c for c, *_ in e.restarts])
for clk, k, reg, v in log:
    print(f"{clk:10d} {k} reg {reg:#04x} = {v:#04x}")
