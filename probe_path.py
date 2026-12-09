"""Record the order in which code blocks are first executed (main firmware only) until the first restart."""
import emu
from unicorn import UC_HOOK_BLOCK

e = emu.T369()
e.stop_on_restart = True
order, seen = [], set()
calls = []  # (clock, caller_block, target) for BL/BLX-like transfers: approximated by LR changes

def hook(uc, addr, size, ud):
    if addr >= 0x20080000 and addr not in seen:
        seen.add(addr)
        order.append((e.clock, addr))
e.uc.hook_add(UC_HOOK_BLOCK, hook)
e.run(0, 100_000_000)
print("stop:", e.stop_reason, "clock", e.clock, "unique main blocks:", len(order))
with open("path_order.txt", "w") as f:
    for clk, a in order:
        f.write(f"{clk:9d} {a:08x}\n")
