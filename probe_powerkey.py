"""Experiment: after boot settles, pretend the PMU raised an interrupt (all INT status bits set) on
IRQ 0, and see what new hardware the firmware touches."""
import sys
import emu

T = int(sys.argv[1]) if len(sys.argv) > 1 else 150_000_000
e = emu.T369()
e.run(0, T)
before = {a for a, _ in e.periph.access}
pages_before = set(e.mapped_mmio)
i2c_before = len(e.i2c[0].transactions)
# PMU interrupt status registers -> "something happened" (incl. on-key)
BITS = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x80
e.pmu.regs[0x01] = BITS
restarts_before = len(e.restarts)
orig_best = e.intc.best
def best():
    if e.intc.pending & 1 and not e.intc.in_service:
        return 0           # IRQ 0 regardless of its config bits
    return orig_best()
e.intc.best = best
e.intc.raise_irq(0)
e.run(0, T + 150_000_000)
print("restarts during experiment:", len(e.restarts) - restarts_before, "pmu log tail:", e.pmu.log[-12:])
print("IRQ 0 delivered:", e.intc.delivered.get(0, 0), " errors:", [(hex(c), hex(l)) for _, lv, c, l in e.fatal_log[-5:]])
print("new I2C transactions:")
for addr, rw, data in e.i2c[0].transactions[i2c_before:i2c_before + 30]:
    print(f"   {addr:#04x} {rw} {' '.join(f'{b:02x}' for b in data)}")
new = sorted({a for a, _ in e.periph.access} - before)
print("new registers touched:", len(new), [hex(a) for a in new[:60]])
print("new pages:", [hex(p) for p in sorted(set(e.mapped_mmio) - pages_before)])
