import emu
e = emu.T369(); e.run(0, 90_000_000)
open("itcm_dump.bin", "wb").write(bytes(e.uc.mem_read(0, 0x8000)))
print("saved ITCM; vectors:", bytes(e.uc.mem_read(0, 0x40)).hex())
