"""Run to idle and list every peripheral register written, grouped by page (last value, count)."""
import collections, sys
import emu
e = emu.T369()
e.run(0, int(sys.argv[1]) if len(sys.argv) > 1 else 90_000_000)
pages = collections.defaultdict(list)
for (addr, kind), n in e.periph.access.items():
    pages[addr & ~0xFFF].append((addr, kind, n))
for page in sorted(pages):
    items = sorted(pages[page])
    ws = [f"{a & 0xFFF:03x}{'w' if k == 'w' else 'r'}={e.periph.regs.get(a, 0):x}(x{n})" for a, k, n in items]
    print(f"{page:08x}: " + "  ".join(ws))
