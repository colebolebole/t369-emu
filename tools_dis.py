"""Disassemble part of a firmware file. usage: tools_dis.py <file> <base> <offset> <count> [t]
count is in 32-bit words; with t, decode Thumb. Undecodable data is shown as .word/.hword."""
import sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB

f, base, off, n = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16), int(sys.argv[4])
thumb = len(sys.argv) > 5
d = open(f, "rb").read()
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB if thumb else CS_MODE_ARM)
pos, end = off, min(len(d), off + n * 4)
step = 2 if thumb else 4
while pos < end:
    insn = next(md.disasm(d[pos:pos + 4], base + pos, count=1), None)
    if insn is None:
        w = d[pos:pos + step]
        print(f"{base + pos:08x}: {w.hex():10s} {'.hword' if thumb else '.word'} 0x{int.from_bytes(w, 'little'):x}")
        pos += step
        continue
    print(f"{insn.address:08x}: {insn.bytes.hex():10s} {insn.mnemonic} {insn.op_str}")
    pos += insn.size
