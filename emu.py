"""T369 (Samsung SGH-T369) low-level emulation harness.

Loads the real firmware (BootGen.cla + T369UVJK3.cla) into an emulated ARM9 and runs it,
logging every access to hardware registers so the SoC's peripherals can be identified.

Memory map (inferred from the boot code):
  0x00000000  flash alias at reset (BootGen runs here)
  0x20000000  NOR flash: BootGen at +0, main image at +0x80000
  0x30000000  external PSRAM (CellularRAM config sequence at 0x31FFFFFE)
  0x5xxxxxxx  on-chip peripherals

usage: .venv/Scripts/python.exe -I emu.py [--steps N] [--start bootgen|main] [--trace]
"""
import argparse
import collections
import ctypes
import os
import struct
import sys

from unicorn import (Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_PROT_ALL, UC_HOOK_MEM_UNMAPPED,
                     UC_HOOK_BLOCK, UC_HOOK_INTR, UC_MEM_WRITE_UNMAPPED)
from unicorn.arm_const import *

HERE = os.path.dirname(os.path.abspath(__file__))
FW = os.path.join(HERE, "..", "downloads", "t369fw", "T369UVJK3")

FLASH_BASE = 0x20000000
FLASH_SIZE = 32 << 20
MAIN_OFFSET = 0x80000   # main .cla file offset 0 = flash 0x20080000 (vectors); reset code at +0x20010
RAM_BASE = 0x30000000
RAM_SIZE = 32 << 20
PAGE = 0x1000


def is_mmio(addr):
    return 0x40000000 <= addr < 0x60000000 or addr >= 0x80000000


class Peripherals:
    """Register file for unknown hardware: remembers writes, logs accesses, optional handlers."""

    def __init__(self, emu):
        self.emu = emu
        self.regs = {}
        self.access = collections.Counter()      # (addr, 'r'/'w') -> count
        self.first_pc = {}                       # (addr, kind) -> pc of first access
        self.log = collections.deque(maxlen=300000)   # most recent accesses
        self.read_handlers = {}                  # addr -> fn(addr, stored) -> value
        self.write_handlers = {}                 # addr -> fn(addr, value)

    def read(self, uc, offset, size, base):
        addr = base + offset
        val = self.regs.get(addr, 0)
        h = self.read_handlers.get(addr)
        if h:
            val = h(addr, val)
        self._note(addr, 'r', size, val)
        return val & ((1 << (8 * size)) - 1)

    def write(self, uc, offset, size, value, base):
        addr = base + offset
        self.regs[addr] = value
        self._note(addr, 'w', size, value)
        h = self.write_handlers.get(addr)
        if h:
            h(addr, value)

    def _note(self, addr, kind, size, val):
        key = (addr, kind)
        self.access[key] += 1
        if key not in self.first_pc:
            self.first_pc[key] = self.emu.pc()
        self.log.append((self.emu.clock, self.emu.pc(), kind, addr, size, val))


# Firmware patches (address, original bytes, replacement, reason). Applied to the flash image at load.
# Keep these few and documented: each one hides something the emulator doesn't model yet.
THUMB_NOP2 = b"\xc0\x46\xc0\x46"   # two `mov r8, r8`
PATCHES = [
    (0x204C2A12, None, THUMB_NOP2,
     "USB device stack finds no matching configuration -> fatal 0xF5000440. Skip the fatal call; "
     "USB just stays unavailable."),
]


class Intc:
    """Interrupt controller at 0x50302000 (32 sources), as far as the firmware's use shows:
      +0x00 (byte read)  active source number x4 (the IRQ handler indexes its table with it)
      +0x04              current level, low 3 bits (7 = nothing in service)
      +0x08              write 0x80 = end of interrupt
      +0x10              enable mask, 1 = enabled (sleep code sets 0x7FFFFFFF to allow wake-ups)
      +0x1C              read twice by the handler; constant here so it uses +0x00
      +0x80 + 4n         per-source config: bit 6 = enable, low 3 bits = priority
    Source 31 has mask bit 0 and is served by FIQ, whose handler is an empty stub.
    """
    BASE = 0x50302000

    def __init__(self, emu):
        self.emu = emu
        self.pending = 0
        self.levels = {}
        self.in_service = []
        self.raised = collections.Counter()
        self.delivered = collections.Counter()
        p = emu.periph
        p.read_handlers[self.BASE + 0x00] = self._read_vector
        p.read_handlers[self.BASE + 0x04] = self._read_level
        p.read_handlers[self.BASE + 0x1C] = lambda a, v: 0
        p.write_handlers[self.BASE + 0x08] = self._write_ack

    def cfg(self, n):
        return self.emu.periph.regs.get(self.BASE + 0x80 + 4 * n, 0)

    def raise_irq(self, n):
        """Edge-style source (latched until the CPU reads the vector)."""
        self.pending |= 1 << n
        self.raised[n] += 1

    def set_level(self, n, fn):
        """Level-style source: fn() says whether the device is asserting its line right now."""
        self.levels[n] = fn

    def active_lines(self):
        lines = self.pending
        for n, fn in self.levels.items():
            if fn():
                lines |= 1 << n
        return lines

    def best(self):
        mask = self.emu.periph.regs.get(self.BASE + 0x10, 0)
        lines = self.active_lines() & mask
        cand = [n for n in range(32) if lines >> n & 1 and self.cfg(n) & 0x40]
        if not cand:
            return None
        return min(cand, key=lambda n: (self.cfg(n) & 7, -n))

    def _read_vector(self, a, v):
        n = self.best()
        if n is None:
            return 0
        self.pending &= ~(1 << n)
        self.in_service.append(n)
        self.delivered[n] += 1
        return n * 4

    def _read_level(self, a, v):
        return (v & ~7) | ((self.cfg(self.in_service[-1]) & 7) if self.in_service else 7)

    def _write_ack(self, a, v):
        if v & 0x80 and self.in_service:
            self.in_service.pop()

    def irq_line(self):
        if self.in_service:
            return False
        if not (self.active_lines() & self.emu.periph.regs.get(self.BASE + 0x10, 0)):
            return False          # fast path: nothing asserted and enabled
        return self.best() is not None


class RegFileSlave:
    """Generic I2C slave: register pointer + auto-increment register file. Used as a stand-in for
    the power-management unit until its real registers are known. Logs every access."""

    def __init__(self, name, init=None):
        self.name = name
        self.regs = dict(init or {})
        self.ptr = 0
        self.first = True
        self.log = []

    def start(self, read):
        self.first = not read

    def write(self, byte):
        if self.first:
            self.ptr = byte
            self.first = False
        else:
            self.regs[self.ptr] = byte
            self.log.append(("w", self.ptr, byte))
            self.ptr = (self.ptr + 1) & 0xFF

    def read(self):
        v = self.regs.get(self.ptr, 0)
        self.log.append(("r", self.ptr, v))
        self.ptr = (self.ptr + 1) & 0xFF
        return v

    def stop(self):
        pass


class I2C:
    """NXP (PNX/LPC32xx-style) I2C master: +0x00 TX (write) / RX (read) FIFO, +0x04 status,
    +0x08 control, +0x0C/+0x10 clock high/low.
    TX word: bits 0-7 data, bit 8 START (byte is address<<1|R), bit 9 STOP after this byte.
    STS: 0 TDI done, 1 AFI, 2 NAI no-ack, 3 DRMI master wants data, 5 active, 8 RFF, 9 RFE, 11 TFE.
    CTRL: 0 TDIE, 1 AFIE, 2 NAIE, 3 DRMIE, 5 RFFIE, 6 RFDAIE, 8 RESET."""

    def __init__(self, emu, base, irq, slaves):
        self.emu, self.base, self.irq, self.slaves = emu, base, irq, slaves
        self.rx = collections.deque()
        self.active = None       # current slave
        self.reading = False
        self.tdi = self.nai = False
        self.transactions = []
        p = emu.periph
        emu.map_mmio_page(base)
        p.read_handlers[base + 0x00] = lambda a, v: self.rx.popleft() if self.rx else 0
        p.write_handlers[base + 0x00] = self._tx
        p.read_handlers[base + 0x04] = lambda a, v: self.status()
        p.write_handlers[base + 0x04] = self._write_sts
        p.write_handlers[base + 0x08] = self._write_ctrl
        emu.intc.set_level(irq, self.line)

    def status(self):
        s = 0x800                                  # TX FIFO always empty (processed at once)
        s |= 1 if self.tdi else 0
        s |= 4 if self.nai else 0
        if self.active is not None:
            s |= 0x20 | 0x08                       # active, and requesting the next byte
        s |= 0x200 if not self.rx else 0           # RX empty
        return s

    def line(self):
        ctrl = self.emu.periph.regs.get(self.base + 0x08, 0)
        s = self.status()
        return bool(((s & 1) and ctrl & 1) or ((s & 4) and ctrl & 4) or ((s & 8) and ctrl & 8) or
                    (self.rx and ctrl & 0x40) or (len(self.rx) >= 4 and ctrl & 0x20))

    def _check_irq(self):
        pass   # level-triggered: the interrupt controller polls line()

    def _tx(self, a, w):
        byte = w & 0xFF
        if w & 0x100:                              # START + address
            addr, rd = byte >> 1, byte & 1
            self.active = self.slaves.get(addr)
            self.reading = bool(rd)
            self.nai = self.active is None
            self.tdi = False
            self.transactions.append([addr, "R" if rd else "W", []])
            if self.active is not None:
                self.active.start(rd)
        elif self.active is not None:
            if self.reading:
                v = self.active.read()
                self.rx.append(v)
                self.transactions[-1][2].append(v)
            else:
                self.active.write(byte)
                self.transactions[-1][2].append(byte)
        if w & 0x200:                              # STOP
            if self.active is not None:
                self.active.stop()
            self.active = None
            self.tdi = True
        elif self.nai:
            self.active = None
            self.tdi = True
        self._check_irq()

    def _write_sts(self, a, v):
        if v & 1:
            self.tdi = False
        if v & 4:
            self.nai = False
        self._check_irq()

    def _write_ctrl(self, a, v):
        if v & 0x100:                              # RESET
            self.rx.clear()
            self.active = None
            self.tdi = self.nai = False
            self.emu.periph.regs[a] = v & ~0x100
        self._check_irq()


class NorFlash:
    """AMD/Spansion command-set NOR flash on top of the plain flash buffer.

    Code runs from flash, so it stays ordinary memory. Writes (rare) are hooked: command cycles are
    recorded and the bytes they leave in memory are put back before the next flash read. Erase is
    carried out lazily at that same point, so the firmware's status polling sees the erased data.
    """
    SECTOR = 0x20000          # 128 KB blocks (erase addresses are 128 KB apart)

    def __init__(self, emu):
        self.emu = emu
        self.uc = emu.uc
        self.cycle = []           # recent (offset, value) command cycles
        self.restore = []         # (abs addr, old bytes) to put back
        self.pending_erase = []   # sector base offsets
        self.program_next = False
        self.buffer_count_next = False
        self.buffer_left = 0
        self.read_hook = None
        self.erases = 0
        self.programs = 0
        self.commands = collections.Counter()
        from unicorn import UC_HOOK_MEM_WRITE
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self._on_write, begin=FLASH_BASE, end=FLASH_BASE + FLASH_SIZE - 1)

    def _drop_restore(self, addr, size):
        """Data just landed here, so a pending command-undo for these bytes must not clobber it."""
        self.restore = [(a, o) for a, o in self.restore if a + len(o) <= addr or a >= addr + size]

    def _off(self, addr):
        return addr - FLASH_BASE if addr >= FLASH_BASE else addr

    def _arm_read_hook(self):
        if self.read_hook is None:
            from unicorn import UC_HOOK_MEM_READ
            self.read_hook = [self.uc.hook_add(UC_HOOK_MEM_READ, self._on_read, begin=b, end=b + FLASH_SIZE - 1)
                              for b in (0x8000, FLASH_BASE)]

    def _on_write(self, uc, access, addr, size, value, ud):
        off = self._off(addr)
        v = value & 0xFFFF
        if self.program_next:      # word program: let the data land (approximation: no AND with old)
            self.program_next = False
            self.programs += 1
            self._drop_restore(addr, size)
            return
        if self.buffer_left > 0:   # write-buffer data words land directly
            self.buffer_left -= 1
            self._drop_restore(addr, size)
            return
        old = bytes(uc.mem_read(addr, size))
        self.restore.append((addr, old))
        if self.buffer_count_next:   # word count (N-1) follows the 0x25 command
            self.buffer_count_next = False
            self.buffer_left = v + 1
            self._arm_read_hook()
            return
        if v == 0x25 and [c[1] for c in self.cycle[-2:]] == [0xAA, 0x55]:   # write to buffer
            self.buffer_count_next = True
            self.commands["buffer-program"] += 1
            self.cycle = []
            self._arm_read_hook()
            return
        if v == 0x29:                # program buffer to flash (data already landed)
            self.programs += 1
            self.cycle = []
            self._arm_read_hook()
            return
        a = (off >> 1) & 0x7FF    # command address in word units, low bits only
        self.cycle = (self.cycle + [(a, v)])[-6:]
        seq = [c[1] for c in self.cycle]
        if v == 0xF0 or v == 0xFF:                       # reset / read array
            self.cycle = []
        elif v == 0xA0 and seq[-3:-1] == [0xAA, 0x55]:   # program setup
            self.program_next = True
            self.commands["program"] += 1
        elif v == 0x30 and seq[-6:-1] == [0xAA, 0x55, 0x80, 0xAA, 0x55]:   # sector erase
            self.pending_erase.append(off & ~(self.SECTOR - 1))
            self.commands["sector-erase"] += 1
            self.cycle = []
        elif v == 0x10 and seq[-6:-1] == [0xAA, 0x55, 0x80, 0xAA, 0x55]:   # chip erase
            self.commands["chip-erase"] += 1
            self.cycle = []
        else:
            self.commands[f"cmd {v:#x}"] += 1
        self._arm_read_hook()

    def _on_read(self, uc, access, addr, size, value, ud):
        for a, old in reversed(self.restore):
            uc.mem_write(a, old)
        self.restore = []
        for sec in self.pending_erase:
            ctypes.memset(ctypes.addressof(self.emu.flash) + sec, 0xFF, self.SECTOR)
            self.erases += 1
        self.pending_erase = []
        if not self.program_next:
            for h in self.read_hook:
                uc.hook_del(h)
            self.read_hook = None


class T369:
    def __init__(self, cpu_model=None):
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        try:
            from unicorn.arm_const import UC_CPU_ARM_946
            self.uc.ctl_set_cpu_model(UC_CPU_ARM_946)
        except Exception as e:  # older unicorn: default model
            print("note: could not select ARM946:", e)
        self.steps_done = 0
        self.periph = Peripherals(self)
        self.mapped_mmio = set()
        self.mapped_ram = set()
        self.mapped_tcm = set()
        self.itcm_on = False
        self.tcm_log = []
        self.blocks = collections.Counter()
        self.clock = 0
        self.recent = collections.deque(maxlen=4000)
        self.restarts = []
        self.stop_on_restart = False
        self.timer_wraps = 0
        self.irq_wanted = False
        self.irqs_taken = 0
        self._map_memory()
        self._load_firmware()
        self.uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._on_unmapped)
        self.uc.hook_add(UC_HOOK_BLOCK, self._on_block)
        self.uc.hook_add(UC_HOOK_INTR, self._on_intr)
        self.interrupts = collections.Counter()
        self.swis = collections.Counter()
        self.semihost_calls = collections.Counter()
        self.console = []
        self.semihost_files = []
        self.semihost_unknown = collections.Counter()
        self.nor = NorFlash(self)
        self._install_devices()

    # ---- known devices (filled in as they're identified) ----
    def _install_devices(self):
        p = self.periph
        for a in (0x50501000,):
            self.map_mmio_page(a)
        # 0x50501000: free-running 16-bit timer; BootGen reads it with ldrh and >>2 for delays.
        p.read_handlers[0x50501000] = lambda a, v: (self.clock // 4) & 0xFFFF
        # +0x0C: wrap period in units of 4 ticks; delay loops subtract period*4 after a rollover.
        p.read_handlers[0x5050100C] = lambda a, v: 0x4000
        # 0x50403000 / 0x50404000: 16550-style UARTs (LCR at +0x0C, LSR at +0x14, data at +0x00).
        self.uart_out = {0x50403000: [], 0x50404000: []}
        for base in self.uart_out:
            self.map_mmio_page(base)
            p.read_handlers[base + 0x14] = lambda a, v: 0x60          # THR empty + transmitter idle
            p.write_handlers[base + 0x00] = (lambda b: lambda a, v: self._uart_tx(b, v))(base)
        # 0x5050402C: system control. A task pulses bit 9, waits for bit 11 ("ready"), pulses bit 10.
        p.read_handlers[0x5050402C] = lambda a, v: v | 0x800
        # 0x50302000: interrupt controller (see Intc).
        self.map_mmio_page(0x50302000)
        self.intc = Intc(self)
        # 0x50500000 clock control: "PLL locked / clock ready" status bits read as ready.
        self.map_mmio_page(0x50500000)
        p.read_handlers[0x50500000] = lambda a, v: v | 0x10000
        p.read_handlers[0x50500014] = lambda a, v: v | 0x10000
        p.read_handlers[0x50500004] = lambda a, v: v | (0x02000000 if v & 0x10000 else 0)
        # 0x44000000: USB device controller (endpoint register sets from +0x1E440). The USB stack waits
        # up to 25M loop iterations for status bits 0x8080 in each endpoint's +2 halfword; report ready.
        self.map_mmio_page(0x4401E000)
        for off in range(0x400, 0x600, 4):
            p.read_handlers[0x4401E000 + off + 2] = lambda a, v: v | 0x8080
        # 0x50230000: display-interface-like block. Bit 1 of +0x00 is a self-clearing reset.
        self.map_mmio_page(0x50230000)
        p.read_handlers[0x50230000] = lambda a, v: v & ~2
        # +0x1C status: bit 0 done, bits 1-2 error. Transfers (start = write 1 to +0x00) finish at once.
        p.read_handlers[0x5023001C] = lambda a, v: 1
        # I2C buses. Device 0x09 on 0x50405000 is most likely the power-management unit.
        self.pmu = RegFileSlave("pmu@0x09")
        self.i2c = [I2C(self, 0x50405000, 28, {0x09: self.pmu}),
                    I2C(self, 0x5040F000, 6, {})]
        # 0x50503000 bit 2: DSP reset line. The ARM leaves 0x90012411 in the shared-memory mailbox at
        # 0x60000000, pulses reset, and waits for the DSP to overwrite it. Stand-in DSP: overwrite it.
        self.map_mmio_page(0x50503000)
        self.dsp_boots = 0
        def dsp_reset(a, v):
            prev = self.dsp_reset_level
            self.dsp_reset_level = v & 4
            if not prev and (v & 4):
                self.dsp_boots += 1
                self.uc.mem_write(0x60000000, struct.pack("<I", 0x0000D5B0))  # "DSP booted"
        self.dsp_reset_level = 4
        p.write_handlers[0x50503000] = dsp_reset
        if 0x60000000 not in self.mapped_ram:          # DSP shared memory window
            self.uc.mem_map(0x60000000, 0x10000, UC_PROT_ALL)
            self.mapped_ram.add(0x60000000)
        self._patch_cp15_reads()
        self._hook_fatal()

    # The firmware's error reporter: fatal(level, code, extra). Level 1 dumps RAM to flash and
    # resets. Subsystems that talk to the (absent) DSP time out and land here, so by default log
    # and return instead, letting boot continue. Set T369.SUPPRESS_FATAL = False to see real resets.
    FATAL_HANDLER = 0x200A4314
    SUPPRESS_FATAL = True

    def _hook_fatal(self):
        from unicorn import UC_HOOK_CODE
        self.fatal_log = []

        def hook(uc, addr, size, ud):
            r0, r1, lr = (uc.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_LR))
            self.fatal_log.append((self.clock, r0, r1, lr & ~1))
            if self.SUPPRESS_FATAL and r0 == 1:
                uc.reg_write(UC_ARM_REG_R0, 0)
                uc.reg_write(UC_ARM_REG_PC, lr)   # return to caller (keeps Thumb bit)
        self.uc.hook_add(UC_HOOK_CODE, hook, begin=self.FATAL_HANDLER, end=self.FATAL_HANDLER + 1)

    def _uart_tx(self, base, value):
        lcr = self.periph.regs.get(base + 0x0C, 0)
        if lcr & 0x80:        # DLAB set: this is the baud divisor, not data
            return
        self.uart_out[base].append(chr(value & 0xFF))

    # CP15 c0,c0,2 is the ARM946 TCM size register. Unicorn's model returns 0 (no TCM), which
    # fails the firmware's sanity check. Report 32 KB ITCM + 64 KB DTCM (DTCM lives at 0x1C000000).
    TCM_SIZE = (6 << 18) | (7 << 6)

    def _patch_cp15_reads(self):
        from unicorn import UC_HOOK_CODE
        self.tcm_reads = 0
        image = bytes(self.uc.mem_read(FLASH_BASE, self.boot_len)) , bytes(self.uc.mem_read(FLASH_BASE + MAIN_OFFSET, self.main_len))
        sites = []
        for base, data in ((0, image[0]), (FLASH_BASE + MAIN_OFFSET, image[1])):
            for off in range(0, len(data) - 3, 4):
                w = struct.unpack_from("<I", data, off)[0]
                # mrc p15, 0, Rd, c0, c0, 2  (any condition = always here)
                if (w & 0xFFFF0FFF) == 0xEE100F50:
                    sites.append((base + off, (w >> 12) & 0xF))
        self.cp15_sites = sites
        rd_regs = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5,
                   UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10,
                   UC_ARM_REG_R11, UC_ARM_REG_R12]

        def make(rd):
            def hook(uc, addr, size, ud):
                uc.reg_write(rd_regs[rd], self.TCM_SIZE)
                uc.reg_write(UC_ARM_REG_PC, addr + 4)
                self.tcm_reads += 1
            return hook
        for addr, rd in sites:
            for a in {addr, addr % FLASH_SIZE if addr >= FLASH_BASE else addr + FLASH_BASE}:
                self.uc.hook_add(UC_HOOK_CODE, make(rd), begin=a, end=a + 3)

        # CP15 c9,c1,{0,1}: TCM region registers (base[31:12], size code [5:1], 4KB << (code-3)).
        # Unicorn's ARM946 rejects these, so emulate them and map RAM where the firmware puts TCM.
        self.tcm_regions = {0: 0, 1: 0}
        tcm_sites = []
        for base, data in ((0, image[0]), (FLASH_BASE + MAIN_OFFSET, image[1])):
            for off in range(0, len(data) - 3, 4):
                w = struct.unpack_from("<I", data, off)[0]
                if (w & 0xFFEF0FDF) == 0xEE090F11:      # mcr/mrc p15, 0, Rd, c9, c1, {0|1}
                    tcm_sites.append((base + off, (w >> 12) & 0xF, (w >> 5) & 1, bool(w & 0x00100000)))
        self.tcm_sites = tcm_sites

        def make_tcm(rd, which, is_read):
            def hook(uc, addr, size, ud):
                if is_read:
                    uc.reg_write(rd_regs[rd], self.tcm_regions[which])
                else:
                    val = uc.reg_read(rd_regs[rd])
                    self.tcm_regions[which] = val
                    self._map_tcm(val)
                uc.reg_write(UC_ARM_REG_PC, addr + 4)
            return hook
        for addr, rd, which, is_read in tcm_sites:
            for a in {addr, addr % FLASH_SIZE if addr >= FLASH_BASE else addr + FLASH_BASE}:
                self.uc.hook_add(UC_HOOK_CODE, make_tcm(rd, which, is_read), begin=a, end=a + 3)

    def _map_tcm(self, val):
        code = (val >> 1) & 0x1F
        if code < 3:
            return
        base = val & 0xFFFFF000
        size = max(0x1000, 0x1000 << (code - 3))
        for page in range(base, base + size, PAGE):
            if page in self.mapped_mmio or page in self.mapped_tcm:
                continue
            try:
                self.uc.mem_map(page, PAGE, UC_PROT_ALL)
                self.mapped_tcm.add(page)
            except UcError:
                pass  # already backed by RAM
        self.tcm_log.append((self.clock, base, size))

    # ---- memory ----
    def _map_memory(self):
        # Flash: one host buffer mapped twice (reset alias at 0 and real address).
        self.flash = ctypes.create_string_buffer(FLASH_SIZE)
        ctypes.memset(self.flash, 0xFF, FLASH_SIZE)
        ptr = ctypes.addressof(self.flash)
        self.uc.mem_map_ptr(FLASH_BASE, FLASH_SIZE, UC_PROT_ALL, ptr)
        self.uc.mem_map_ptr(0, FLASH_SIZE, UC_PROT_ALL, ptr)
        self.uc.mem_map(RAM_BASE, RAM_SIZE, UC_PROT_ALL)

    def _load_firmware(self):
        boot = open(os.path.join(FW, "BootGen.cla"), "rb").read()
        main = open(os.path.join(FW, "T369UVJK3.cla"), "rb").read()
        ctypes.memmove(ctypes.addressof(self.flash), boot, len(boot))
        ctypes.memmove(ctypes.addressof(self.flash) + MAIN_OFFSET, main, len(main))
        self.boot_len, self.main_len = len(boot), len(main)
        self.applied_patches = []
        for addr, orig, new, why in PATCHES:
            off = addr - FLASH_BASE
            cur = bytes(self.flash[off:off + len(new)])
            if orig is not None and cur != orig:
                print(f"patch {addr:#x} skipped: bytes differ ({cur.hex()})")
                continue
            ctypes.memmove(ctypes.addressof(self.flash) + off, new, len(new))
            self.applied_patches.append((addr, cur, why))

    def map_mmio_page(self, addr):
        base = addr & ~(PAGE - 1)
        if base in self.mapped_mmio:
            return
        p = self.periph
        self.uc.mmio_map(base, PAGE,
                         lambda uc, off, size, ud: p.read(uc, off, size, ud), base,
                         lambda uc, off, size, val, ud: p.write(uc, off, size, val, ud), base)
        self.mapped_mmio.add(base)

    def _on_unmapped(self, uc, access, addr, size, value, ud):
        if is_mmio(addr):
            self.map_mmio_page(addr)
        else:
            base = addr & ~0xFFFF
            uc.mem_map(base, 0x10000, UC_PROT_ALL)
            self.mapped_ram.add(base)
        return True

    ITCM_SIZE = 0x8000   # matches TCM_SIZE (ITCM field 6 = 32 KB)

    def _enable_itcm(self):
        """Instruction TCM at address 0, enabled by the main firmware (BootGen runs from the flash
        mirror there). Replace the bottom of the mirror with RAM, starting from the flash contents."""
        if self.itcm_on:
            return
        data = bytes(self.uc.mem_read(0, self.ITCM_SIZE))
        self.uc.mem_unmap(0, self.ITCM_SIZE)
        self.uc.mem_map(0, self.ITCM_SIZE, UC_PROT_ALL)
        self.uc.mem_write(0, data)
        self.itcm_on = True

    def _on_block(self, uc, addr, size, ud):
        if addr == FLASH_BASE + MAIN_OFFSET and not self.itcm_on:
            self._enable_itcm()
        self.blocks[addr] += 1
        if addr == 0 and self.recent:
            self.restarts.append((self.clock, list(self.recent)[-30:],
                                  uc.reg_read(UC_ARM_REG_LR), uc.reg_read(UC_ARM_REG_CPSR)))
            if self.stop_on_restart:
                uc.emu_stop()
                self.stop_reason = "jumped back to reset vector"
        self.recent.append(addr)
        self.clock += max(1, size // 4)   # rough instruction count, used as emulated time
        # Timer block 0x50501000: with interrupt enable (+0x08 bit 5), IRQ 20 on each 16-bit wrap.
        wraps = self.clock >> 18
        if wraps != self.timer_wraps:
            self.timer_wraps = wraps
            if self.periph.regs.get(0x50501008, 0) & 0x20:
                self.intc.raise_irq(20)
        # Stop at the end of this block so run() can take a pending IRQ.
        if not (uc.reg_read(UC_ARM_REG_CPSR) & 0x80) and self.intc.irq_line():
            uc.emu_stop()
            self.irq_wanted = True

    def _on_intr(self, uc, intno, ud):
        self.interrupts[intno] += 1
        pc = self.pc()   # already points past the SWI instruction
        if intno == 2:
            if self.thumb():
                num = struct.unpack("<H", bytes(uc.mem_read(pc - 2, 2)))[0] & 0xFF
                semihost = num == 0xAB
            else:
                num = struct.unpack("<I", bytes(uc.mem_read(pc - 4, 4)))[0] & 0xFFFFFF
                semihost = num == 0x123456
            if semihost:
                self._semihost()
                return
            self.swis[num] += 1
            self._take_exception(0x08, 0x13, pc)   # SWI -> SVC mode, LR = next instruction
            return
        uc.emu_stop()
        self.stop_reason = f"cpu exception {intno} at {pc:08x}"

    def _semihost(self):
        """ARM semihosting as seen with no debugger attached."""
        uc = self.uc
        op = uc.reg_read(UC_ARM_REG_R0)
        arg = uc.reg_read(UC_ARM_REG_R1)
        self.semihost_calls[op] += 1
        ret = 0
        if op == 0x15:      # SYS_GETCMDLINE: {char *buf, int len} -> empty string
            buf = struct.unpack("<I", bytes(uc.mem_read(arg, 4)))[0]
            uc.mem_write(buf, b"\0")
            uc.mem_write(arg + 4, struct.pack("<I", 0))
        elif op == 0x16:    # SYS_HEAPINFO: zeros = "use the linker's defaults"
            block = struct.unpack("<I", bytes(uc.mem_read(arg, 4)))[0]
            uc.mem_write(block, b"\0" * 16)
        elif op == 0x18:    # SYS_EXIT
            uc.emu_stop()
            self.stop_reason = f"semihosting exit ({arg:#x})"
        elif op in (0x03, 0x04):   # SYS_WRITEC / SYS_WRITE0: debug text
            if op == 0x03:
                self.console.append(chr(uc.mem_read(arg, 1)[0]))
            else:
                s = bytes(uc.mem_read(arg, 256)).split(b"\0")[0]
                self.console.append(s.decode("latin-1"))
        elif op == 0x01:    # SYS_OPEN {name, mode, len}: only the console ":tt" exists
            name_p, mode, ln = struct.unpack("<III", bytes(uc.mem_read(arg, 12)))
            name = bytes(uc.mem_read(name_p, ln)).decode("latin-1")
            ret = 1 if name == ":tt" else 0xFFFFFFFF
            self.semihost_files.append(name)
        elif op == 0x05:    # SYS_WRITE {fh, buf, len} -> bytes NOT written
            fh, buf, ln = struct.unpack("<III", bytes(uc.mem_read(arg, 12)))
            self.console.append(bytes(uc.mem_read(buf, min(ln, 4096))).decode("latin-1"))
            ret = 0
        elif op == 0x06:    # SYS_READ {fh, buf, len} -> bytes NOT read (all = EOF)
            ret = struct.unpack("<III", bytes(uc.mem_read(arg, 12)))[2]
        elif op == 0x09:    # SYS_ISTTY
            ret = 1
        elif op in (0x02, 0x0A):   # SYS_CLOSE, SYS_SEEK
            ret = 0
        elif op == 0x0C:    # SYS_FLEN
            ret = 0
        elif op == 0x10:    # SYS_CLOCK (centiseconds)
            ret = self.clock // 1000000
        elif op == 0x11:    # SYS_TIME
            ret = 1262304000
        elif op == 0x13:    # SYS_ERRNO
            ret = 0
        else:
            ret = 0xFFFFFFFF  # unsupported: report failure
            self.semihost_unknown[op] += 1
        uc.reg_write(UC_ARM_REG_R0, ret)

    def _take_exception(self, vector, mode, return_addr):
        """Architectural ARM exception entry (Unicorn hands SWIs to us instead)."""
        uc = self.uc
        cpsr = uc.reg_read(UC_ARM_REG_CPSR)
        sctlr = uc.reg_read(UC_ARM_REG_CP_REG, (15, 0, 0, 1, 0, 0, 0))  # CP15 c1 control
        base = 0xFFFF0000 if sctlr & (1 << 13) else 0
        new = (cpsr & ~0x3F) | mode | 0x80          # ARM state, IRQs masked, new mode
        uc.reg_write(UC_ARM_REG_CPSR, new)
        uc.reg_write(UC_ARM_REG_SPSR, cpsr)
        uc.reg_write(UC_ARM_REG_LR, return_addr)
        uc.reg_write(UC_ARM_REG_PC, base + vector)

    # ---- run ----
    def pc(self):
        return self.uc.reg_read(UC_ARM_REG_PC)

    def thumb(self):
        return bool(self.uc.reg_read(UC_ARM_REG_CPSR) & 0x20)

    def run(self, start, steps, chunk=200000):
        self.stop_reason = None
        pc = start
        while self.steps_done < steps and not self.stop_reason:
            n = min(chunk, steps - self.steps_done)
            try:
                self.uc.emu_start(pc | (1 if self.thumb() and pc == self.pc() else 0), 0xFFFFFFFF, count=n)
            except UcError as e:
                self.stop_reason = f"{e} at pc={self.pc():08x}"
                break
            self.steps_done += n
            if self.irq_wanted:
                self.irq_wanted = False
                if self.intc.irq_line() and not (self.uc.reg_read(UC_ARM_REG_CPSR) & 0x80):
                    # IRQ entry: LR_irq = address of next instruction + 4 (handler does `sub lr, #4`)
                    self._take_exception(0x18, 0x12, self.pc() + 4)
                    self.irqs_taken += 1
            pc = self.pc() | (1 if self.thumb() else 0)
        return self.stop_reason

    def regs_str(self):
        names = ["R0", "R1", "R2", "R3", "R4", "R5", "R6", "R7", "R8", "R9", "R10", "R11", "R12", "SP", "LR", "PC", "CPSR"]
        ids = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5,
               UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
               UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR]
        return " ".join(f"{n}={self.uc.reg_read(i):08x}" for n, i in zip(names, ids))


def report(emu, top=40):
    print("\n== stop:", emu.stop_reason or f"step budget used ({emu.steps_done})")
    print("regs:", emu.regs_str())
    print("== semihosting calls:", dict(emu.semihost_calls), " SWIs:", dict(emu.swis))
    if emu.console:
        print("== debug console:", repr("".join(emu.console))[:2000])
    lvl1 = [f for f in emu.fatal_log if f[1] == 1]
    print(f"== firmware errors: {len(emu.fatal_log)} reported, {len(lvl1)} fatal (suppressed={emu.SUPPRESS_FATAL})")
    seen = set()
    for clk, lvl, code, lr in emu.fatal_log:
        if (code, lr) not in seen:
            seen.add((code, lr))
            print(f"     level {lvl} code {code:#010x} from {lr:08x} (first at clock {clk})")
    print(f"== IRQs: taken {emu.irqs_taken}, raised {dict(emu.intc.raised)}, delivered {dict(emu.intc.delivered)}")
    for bus in emu.i2c:
        if bus.transactions:
            print(f"== I2C {bus.base:08x}: {len(bus.transactions)} transactions; first 30:")
            for addr, rw, data in bus.transactions[:30]:
                print(f"     {addr:#04x} {rw} {' '.join(f'{b:02x}' for b in data)}")
    print(f"== NOR flash: commands {dict(emu.nor.commands)}, erases {emu.nor.erases}, programs {emu.nor.programs}")
    for base, chars in emu.uart_out.items():
        if chars:
            print(f"== UART {base:08x} output ({len(chars)} chars):")
            print("".join(chars)[-3000:])
    print("== last blocks before stop:", " ".join(f"{a:08x}" for a in list(emu.recent)[-60:]))
    print("\n== hottest code blocks (polling loops show up here):")
    for addr, n in emu.blocks.most_common(12):
        print(f"  {addr:08x}  x{n}")
    print("\n== peripheral pages touched:", " ".join(f"{b:08x}" for b in sorted(emu.mapped_mmio)))
    print("== extra RAM pages auto-mapped:", " ".join(f"{b:08x}" for b in sorted(emu.mapped_ram)) or "none")
    print(f"\n== registers ({len({a for a, _ in emu.periph.access})} distinct), most used:")
    for (addr, kind), n in emu.periph.access.most_common(top):
        print(f"  {kind} {addr:08x}  x{n:<7} first pc {emu.periph.first_pc[(addr, kind)]:08x}  "
              f"last value {emu.periph.regs.get(addr, 0):08x}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--steps", type=int, default=2_000_000)
    ap.add_argument("--start", choices=["bootgen", "main"], default="bootgen")
    ap.add_argument("--log", help="write chronological register log here")
    args = ap.parse_args()

    emu = T369()
    start = 0x0 if args.start == "bootgen" else FLASH_BASE + MAIN_OFFSET
    print(f"BootGen {emu.boot_len} bytes, main {emu.main_len} bytes; start {start:08x}")
    emu.run(start, args.steps)
    report(emu)
    if args.log:
        with open(args.log, "w") as f:
            for step, pc, kind, addr, size, val in emu.periph.log:
                f.write(f"{step:9d} {pc:08x} {kind} {addr:08x} {size} {val:08x}\n")


if __name__ == "__main__":
    main()
