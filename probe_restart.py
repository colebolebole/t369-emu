"""Run until the firmware jumps back to the reset vector and show how it got there."""
import emu

e = emu.T369()
e.stop_on_restart = True
e.run(0, 100_000_000)
print("stop:", e.stop_reason, "clock", e.clock)
print("regs:", e.regs_str())
for clk, hist, lr, cpsr in e.restarts:
    print(f"restart at clock {clk}: LR={lr:08x} CPSR={cpsr:08x}")
    print("  path:", " ".join(f"{a:08x}" for a in hist))
print("semihost:", dict(e.semihost_calls), "files:", e.semihost_files[:5])
print("console:", repr("".join(e.console))[:500])
