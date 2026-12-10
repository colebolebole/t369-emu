# t369-emu: low-level Samsung SGH-T369 emulator (work in progress)

Boots the **real T369 firmware** (`downloads/t369fw/T369UVJK3`) on an emulated ARM CPU, and logs
every hardware register access so the undocumented chip can be worked out piece by piece.
This is separate from the LinxUlate app (`../app`), which runs the phone's Java games directly.

## Getting started
Not included in this repository (copyrighted or large; get them yourself):
- **Firmware** T369UVJK3 (`BootGen.cla`, `T369UVJK3.cla`, `.tfs`, `.cfg`), e.g. from the Internet
  Archive item `samsung-sgh-t-series.-7z` → `SGH-T369\T369UVJK3.7z`.
- **Unicorn 2.1.4** static library: put `unicorn.lib` in `third_party/unicorn/lib/` (headers are
  included under `third_party/unicorn/include`).
- The file system image `disk/tfs_a.img` (build it with `tools/make_fat.py`, below).

Then: build with `c\build.bat` (MSVC), build the disk image, and run
`c\t369emu.exe --fw <firmware folder> --steps 1700m --shot home.bmp`.

## Playing it: `T369 Emulator.exe`
A window that runs the emulator continuously, shows the phone's screen at 2× and takes keyboard
input. Build it with `c\build_gui.bat`; it's written to the `t369-emu` folder. It looks for the
firmware in `firmware\` next to the exe, then `..\downloads\t369fw\T369UVJK3` (or pass the folder
as the first argument), and for the file system image in `disk\tfs_a.img`.

| PC key | Phone key |
|---|---|
| Arrow keys | D-pad |
| Enter | OK |
| F1 / F2 | Left soft key (Menu) / right soft key |
| F3 | Call / Send |
| Backspace | Clear / Back |
| 0-9 (top row or numpad) | Number keys |
| `[` or numpad `*` / `]` or numpad `/` | `*` / `#` |
| Page Up / Page Down | Volume up / down |
| P / F12 | Pause / save a screenshot (`screenshot_NNN.bmp` next to the exe) |
| M | Mute / unmute sound |
| T | Turbo: run as fast as the PC can (unpaced) |
| F9 | Reset the phone: forget its saved settings and files (fresh phone on the next start) |
| F5 / F6 / F7 | Network menu: incoming call from any number / the caller hangs up / send the phone a text |

**Calls and texts.** The phone is on a fake T-Mobile network. The **Network** menu (F5, F6, F7)
makes it ring from any number you type (answer with F3 or Accept, or Reject), ends the call from
the caller's side, and delivers text messages from a number or a name (up to 11 letters). On
Android the same is under the **Network** button.

**Screenshots on Android:** the **Screenshot** button saves the phone's screen as a sharp 720x960 PNG
in the gallery (`Pictures/T369 Emulator`).

**The phone remembers its settings.** Everything it keeps between power-ups (theme, wallpaper,
ringtone, other settings, files) is saved to `phone_state.sav` next to the exe: 2 s after the
phone last wrote to its storage, and when the window closes. It's loaded at the next start.

The phone runs **at its real speed**: the window paces the emulated clock to the PC's, so the
home screen (with the T-Mobile start-up melody) appears after about 25 seconds, as on the phone,
games run at their real speed and sound plays without gaps. The panel shows the phone's speed
(100% = real) and how much of one PC core that takes (about 1% on the idle home screen). Press
**T** for turbo (unpaced; boot in a few seconds). Each key press is held for at least 30 M steps
inside the phone, because its keyboard task debounces; a quick tap still registers.

Java games: Menu → Media → Games and Apps → My games → pick one → Start.
- **Holdem**: "Enable Sound?" has *No* on the left (F1) and *Yes* on the right (F2); both work.
- **COLLAPSE!**: ✓ (F1) or ✗ (F2) both work; it plays its jingle, then the menu is silent.
- **Midnight Pool 2**: Gameloft logo, "Do you want sound?" (Yes plays its music), title, menu.

## Progress to a full working emulator on Android

Estimates as of 2026-12-09. "Full" means: the phone boots on an Android device at usable speed,
its UI and Java games show on screen, keys work, and the games are playable with sound.

```
Overall                     ██████████████████░░  ~89%

Boot to home screen         ████████████████████  100%  animation, logo, home screen, no fatal errors
Phone's file system         ████████████████████  100%  FAT image of the TFS package; settings and files saved between runs
Fake SIM card               ██████████████████░░   90%  home screen, menus; no SIM toolkit, phone book is empty
UI display (menus, screens) ██████████████████░░   90%  read from the screen buffer; frame interrupts fixed
Keypad                      ██████████████████░░   90%  whole matrix mapped (Down fixed); End/power key and QWERTY slide missing
Java games running          ███████████████████░   95%  Holdem (with sound), COLLAPSE! and Midnight Pool 2 run
Java games on screen        ██████████████████░░   90%  shown from the composited frame buffer
Speed (real time)           ████████████████████  100%  paced to real time; ~5x headroom in busy games, ~15x overall
Sound                       ██████████████████░░   90%  MIDI, MP3 ringtones (gap-free), key beeps, game music with pause/resume
Clock                       ██████████░░░░░░░░░░   50%  clock chip counts; home screen still shows 12:00
Network (fake GSM)          ████████████░░░░░░░░   60%  registered; incoming calls and texts; no outgoing calls, no signal bars
Android app                 █████████████████░░░   85%  real time with ~2x less CPU; steadier sound; saves the phone state; landscape missing
```

Next milestone: the home-screen clock and the power/End key.

## Status (2026-12-09)
**The firmware boots to the T-Mobile home screen with a fake SIM card, and the phone can be
operated with its keys**: menus, the dialer, settings, and the Games and Apps list, where the
built-in Java games run: **Holdem is playable** (with sound on its menu music plays, but the table
still freezes, so answer *No* for a full game). **Sound works**: start-up melody and game music. Everything on screen is drawn by the phone's own
firmware. No fatal errors in a 5-billion-instruction session.
- Boot: power-on animation → "Samsung SGH-T369" → home screen ("Searching" for a network, which
  doesn't exist) (`shots/sim/sim_sheet.png`). Without the fake SIM (`--no-sim`): "Insert SIM".
- The phone's own files are served from a FAT image of its TFS package.
- Not yet: network (GSM is a stand-in, so "Searching" forever), the power/End key (on the power
  chip), the QWERTY keyboard (slide open). Speed: real time (boot to home ≈ 25 s).

![boot](shots/contact_sheet.png)

| Stage | State |
|---|---|
| BootGen (first-stage bootloader) | runs: memory controller, PLL/clocks, PSRAM, MPU |
| Main firmware reset + C runtime | runs (ARM semihosting emulated: console open/write) |
| CPU checks (TCM size register, TCM regions) | emulated: 32 KB ITCM at 0, DTCM moved to 0x50700000 |
| Debug UART | emulated, prints `IIIIIIII` (sync pattern for a PC service tool) |
| Interrupt controller + IRQ exception entry | **emulated** (edge and level sources, priorities, ack) |
| Timer block 0x50501000 (IRQ 20) | emulated: counter, wrap period, wrap interrupt |
| I2C controllers (NXP style) | **emulated**, interrupt-driven; power chip at 0x09 is a logged register file |
| GPIO inputs (0x50303070) | emulated; idle **high** (pull-ups). Pin 5 = microSD card-detect (active-low): no card |
| Samsung OneNAND (0x44000000) | **emulated** in C: 1 Gbit, IDs, load/program/erase commands; starts erased |
| NOR flash (erase, buffered program) | emulated, 128 KB blocks; the file system is written here |
| Clock/PLL "ready" bits, misc self-clearing bits | emulated |
| Baseband DSP | stand-in: boot handshake, mailbox-free/reply flags, version reply 0x307; **code download skipped** |
| USB device stack | its fatal "no configuration" error **patched** (`PATCHES`) |
| Fatal errors | **logged and suppressed** (`SUPPRESS_FATAL`) |
| User file system (TFS4 drive `/a/`) | **served from a FAT16 image** (`disk/tfs_a.img`, see below) in place of XSR STL vol 0 / part 8 |
| Display engine 0x50220000 (driver 0x1E) | module ID register answers 0x3600; renderer runs; screen read from `LCD_SCR_BUFFER` |
| "Peer ready" status 0x50505018 bit 0 | reads 1 (DSP command handshake at 0x202BB5EC) |
| Keypad controller 0x50507000 (IRQ 16, driver 7) | **emulated**: 8 row registers of column bits at +0x40 (also mirrored at 0x50308040), +0x08 bit 0 = "no new data" |
| SIM card | **faked at the driver-message level** (`c/sim.c`, see below) |
| Slide sensor (GPIO pin 9) | low = closed (portrait UI, default); high = QWERTY slide open (landscape UI) |
| DSP audio output (IRQ 19, 0x5050501C / 0x50505000, 0x60000834/38) | **emulated**: plays the PCM ring, interrupts per 40 ms block (see "Sound") |
| Power/End key, QWERTY keyboard, GSM network | not yet |

### RTOS layout (found with the task inspector, `t369emu --tasks`)
- **Task table** `0x300E12C4`, 0x3C bytes per task: +0x04 saved SP, +0x08/+0x0C stack base/size,
  +0x10/+0x14 message queue head/tail, +0x38 priority, +0x39 task number, +0x3A state
  (3 = ready, 0x13 = waiting). 73 tasks.
- Kernel: `0x208525AE`… generic "wait for message"; `0x20852C88` wait for event (bit 25);
  `0x2085173E` another wait; `0x2085290E` send message (r0 = message id, r1 = process);
  `0x20852A9A` semaphore release; `0x20851F0C` make task ready.
- **Process table** `0x300E23E0` (8 bytes per process) and the firmware's `T369UVJK3.def` give
  every process a name. Task → processes: task 2–10 GSM stack (L2M, RR, MM, CC, SMS…), 11 HKBD
  (keyboard), 15 **MMI**, 17 HBAT/HBACK (battery/backlight), 20 HI2C, 23 FSS (file system
  server), 36 **KVM (Java)**, 43 **HDLFC (memory-card driver)**, 45 VOLMAN (volume manager)…

### How boot got unstuck this session
1. VOLMAN waited forever on HDLFC. HDLFC is the **microSD card** driver ("flash card"), not the
   internal flash: it read card-detect (GPIO pin 5) as low = card inserted, then waited for an SD
   controller that isn't emulated. Fix: GPIO inputs idle high = no card.
2. A high-priority DSP loader (`0x202C0778`) busy-waited for DSP replies, starving every other
   task. The DSP host interface (`0x60100000` flags, `0x60100004` reply) is now answered, and the
   code download is skipped (`DEFAULT_SKIPS` in `c/t369.c`; its callers ignore the result).
3. A loop reading GPIO pin 8 as "event pending" overflowed and crashed the kernel; idle-high
   inputs fixed it too.

### How the screen came up (second session)
1. MMI's blocked request was `MOBI_LCD_INVALID_REQ` (0x2340, "redraw") to process 35 (HSC = LCD
   driver, task 11). The LCD driver locks semaphore 0x130, submits a draw (`0x205950F4`) with
   callback `0x202B91EC` that unlocks it, and the submit failed (3) because its surfaces were null.
2. First cause: the power-on image `/a/images/power/pwron01.ifg` couldn't be opened. No TFS4 volume
   was mounted: TFS4's block driver calls XSR's STL (`STL_Open(0, 8)`), and the OneNAND is blank.
   Fix: `tools/make_fat.py` builds a FAT16 image from `T369UVJK3.cfg` + `.tfs` (4230 files, 152
   folders, VFAT long names), and the C core answers the six STL entry points from it
   (`t369_set_disk_image`). TFS4's own FAT code then reads the real files.
3. Second cause: the display renderer setup (`0x20593730` → `0x208623E4`) checks the module ID of
   the display engine at `0x50220FFC` and wants 0x3600.
4. A DSP command handshake polled `0x50505018` bit 0 forever (fatal 0xEE050F8A on timeout).
5. The screen buffer address comes from the firmware's own screen-capture code (`MCC_LCD_DUMP`,
   `0x2016DDC0`): `LCD_SCR_BUFFER` = `0x30306BF6`, 240×320 RGB565, 153600 bytes. LCD panel:
   Samsung **S6D04H0** (`PROCESS_DDRVS6D04H0_EMBEDDED_TASK`); the panel transfer itself isn't
   emulated, the buffer is read directly.

### Keypad (third session)
- Keypad driver = driver 7 (`0x201564C8`…), opened by HKBD (process 34, task 11) at `0x202B4FBA`.
  IRQ 16, controller at `0x50507000`. The IRQ handler `0x2015641C` returns at once if `+0x08` bit 0
  is set; otherwise it reads the 8 row registers at `+0x40 + 4·row` (pressed-column bitmask each),
  posts the event, and writes 1 to `+0x08`. HKBD sends `HKBD_KEY_PRESSED_IND` (0x2209) to itself,
  debounces (~8.5M clock ≈ 16M instructions), then sends `MOBI_HKBD_KEY_PRESSED_IND` (0x2204) to
  process 0x3B. Keys held for less than the debounce time are dropped: hold ~30M steps.
- Fix needed in the interrupt controller model: config bit 6 is **not** an enable bit (IRQ 0, 1
  and 16 have it clear); only `INTC+0x10` enables a source.
- Matrix map (row,col), found by pressing every position on the idle screen, dialer, main menu
  and a list (`shots/keymap/`, `shots/menu2/`, `shots/arrows/`, `shots/down/`):

  | | c0 | c1 | c2 | c3 | c4 | c5 |
  |---|---|---|---|---|---|---|
  | r0 | Up | Right soft | Left | OK | Right | |
  | r1 | Left soft | | Send (call) | Down | Clear (back) | |
  | r2 | 0 | 1 | 2 | * | # | |
  | r3 | 3 | 4 | 5 | 6 | 9 | |
  | r4 | 7 | 8 | | Volume down | Volume up | |

  Every other position up to row 6 does nothing visible. Firmware key codes (from its key-test
  script): digits 0x30-0x39, `*` 0x2A, `#` 0x23, clear 0x08, arrows 0xC1-0xC4, 0xD4/0xD5/0xD6,
  0x4C7/0x4CA/0x4CB/0x4D1, camera, FLIP, and 28 QWERTY codes 0x101-0x11C (the T369 is a QWERTY
  side-slider; its keyboard is probably behind GPIO pin 8 / `HKBD_EXPANDEDKEY_INTERRUPT_IND`).
  End/power is the power chip's ONKEY, not the matrix.
- CLI: `--at 2500m:key:lsoft --at 2530m:keyup:lsoft` (names `0`-`9 * # clear lsoft rsoft send ok
  up down left right volup voldown`, or `R,C`). The home screen is up at ~2500M steps.

### Fake SIM (fourth session)
- SIM stack: SAP (process 0x14, GSM 11.11 logic) ↔ SMCPROC (0x11, smart-card driver) ↔ card
  interface `0x50406000` (driver 0x0C, IRQ 30; activation via `+0x800`). SAP sends raw card
  commands in `TDA_*` messages: `TDA_RESET_CARD_REQ` 0x1118, `TDA_REQ_DATA_FROM_CARD_REQ` 0x1128
  and `TDA_SEND_DATA_TO_CARD_REQ` 0x1130 (payload `+8`: CLA INS P1 P2 P3, `+0x10`: data).
- Without a card SMCPROC answered `TDA_ERROR_IND` and the UI showed "Insert SIM". Now
  `on_sim_send` (`c/t369.c`) catches those three requests at the kernel send function
  (`0x2085290E`), answers them from `c/sim.c` (a GSM 11.11 card: ICCID, IMSI 310260000000001,
  SPN "T-Mobile", empty phone book/SMS, PIN disabled), fills SMCPROC's reply globals, frees the
  request and runs SMCPROC's own reply builder (`0x207650F8` reset/ATR, `0x20765064` response),
  so the reply is a normal firmware message. `TDA_INIT_REQ` still goes to the real SMCPROC.
- `--sim-log` lists the commands; about 215 are exchanged at boot. `--no-sim` removes the card.

### Slide
GPIO pin 9 is the slide sensor: with it high (all inputs idle high) the home screen came up in
landscape. Default inputs are now `0xFFFFFDFF` (slide closed). `--gpio ffffffff` opens it.

### Display pipeline and Java (fifth session)
- **Frame completion fixed.** The renderer arms watchdog timer `0x7E7E00` per frame. Without the
  hardware's completion interrupt every frame timed out and the panel was re-initialised
  (`0x2031BF20`, two busy-waits totalling 1.25 s). Now emulated:
  - Interrupt controller with **64 sources**. Sources 32-63 are the lines of the secondary
    controller `0x50290000` (driver 0x21): its ISR `0x205A4A68` (on IRQ 10/5) reads pending lines
    at `+0x00`/`+0x0C` (masked by `+0x18`, read as all-enabled), acks via `+0x04`/`+0x10`, and calls
    handler 32+k through the kernel's interrupt wrapper. Per-IRQ routine table: `0x30FA23E0`.
  - Command sequencer ("DMA", driver 0x22, `0x502A0000`, line 8 = source 40): started by writing
    bit 1 to `+0x00`; status `+0x10` bit 0 = done. The model completes it at once.
  - Result: no more panel resets; boot to the home screen takes ~1.55 G steps instead of ~2.4 G.
- **Java runs and shows on screen.** The 2D graphics engine `0x50220000` (source 35) doesn't
  draw anything itself: each frame the sequencer's command list (`0x31F01078`, triplets of
  (address, value, mask) register writes plus status waits) starts the 2D engine with a job
  (`+0x0C`) that copies the **composited 240×320 frame at `0x306D47E0`** (UI and Java layers,
  right after the LCD driver's state struct) in 16×16 tiles (linked lists, 75 tiles per 240×80
  band) into on-chip RAM (`0x6027xxxx`/`0x6028xxxx`, a 128 KB allocator at `0x2055B5D4`), then
  starts the **LCD transfer engine** `0x50230000` (`+0x14` job: panel commands 0x2A/0x2B/0x2C
  with data chains) to stream the tiles to the S6D04H0 panel. `t369_screen()` now reads the
  composited frame directly (the old `LCD_SCR_BUFFER` only holds the UI layer).
- Holdem Demo: title, "Enable Sound?", menu, nickname, the poker table with three opponents,
  betting menu and dealing all work with the keypad (`shots/java/nosound_sheet.png`). Answering
  *Yes* to sound freezes the game at its menu (no audio hardware/DSP).
- New diagnostics: `--profile-from CLOCK` (CPU time per 64 KB code region), `--trace-mem-reg R`.

### Games and sound (sixth session)
- **COLLAPSE!** runs: sound prompt (answer ✗, right soft key), loading bar, main menu, dialogs.
  **Midnight Pool 2** shows the Java splash, then a white screen with its VM busy (probably
  waiting on sound like the others; untested since the audio work below).
- **Sound chain** (Java game → melody service MEL, process 0x0B, task 5 → general audio GAUDIO,
  process 0x53 → audio driver HAU, process 0x68, task 40 → power chip via HECI, process 0x4E, and
  the DSP). Found and fixed:
  - I2C devices 0x68 (the **real-time clock**), 0x4D (likely the audio amplifier) and 0x25 never
    acknowledged; they're now plain register files. The RTC now reads back the time it's set to.
  - HAU's `MOBI_HAU_OPEN_REQ` needs the DSP, so it never completed: MEL blocked at the boot melody
    and every later sound request (Java's `MOBI_MEL_MULTIPOLY_MELODY_REQ`) queued behind it.
    `on_audio_send` (`c/t369.c`) now answers HAU's DSP-dependent requests (OPEN, CLOSE, UPDATE…)
    with HAU's success reply in place; INIT and volume still go to the real HAU. MEL now runs.
  - Still blocking: a game that plays a sound waits for the Yamaha sequencer's playback callbacks
    (`MOBI_MEL_CBFUNC_IND`), which depend on the audio output (DSP) consuming the sound data. The
    DSP interrupt (IRQ 19) callback is an empty stub because the DSP start-up is skipped.
- Firmware chip: build tag `SYSOL_5210_PNX6511_EUROPE_LAB_MM` and a chip table (PCF5212/5213,
  PNX5221/5230, PNX6511/6711…): NXP Nexperia "Sysol 5210" platform. The DSP core is not identified.

### Sound (seventh session)
**The phone now plays its own music**: the T-Mobile start-up melody and Holdem's menu music come
out of the emulator (`--wav FILE` in the CLI, speakers in `T369 Emulator.exe`).
- The firmware's own debug log was the key: `--fw-log FILE` captures every line printed through
  the trace function `0x204B1768` (normally disabled), and `--msgs 6c,70,...` adds the kernel
  messages to/from chosen processes.
- **How sound works on this phone**: melodies are rendered **on the ARM** by a software MIDI synth
  (COMIDI, process 0x6C, `Wrap_Process`). The audio port (process 0x70) mixes the PCM into a ring
  buffer (32 kHz stereo 16-bit, 0x5A00 bytes = 180 ms, in 40 ms blocks) that the DSP plays. For each
  block the ARM writes the ring position it wants an interrupt at to `0x60000838` and rings bit 10
  of `0x50505000`; the DSP stores its position at `0x60000834`, sets bit 10 of `0x5050501C` and raises
  **IRQ 19**. The handler (`0x2069A6F4`) pops the next buffer descriptor, whose callback (message
  0x7060) makes the port refill and COMIDI render the next block.
- `audio_tick` (`c/t369.c`) is that DSP: it plays the ring in 5 ms steps of emulated time up to the
  requested position, hands the samples to a callback (WAV writer or waveOut), and interrupts. It
  waits rather than replaying stale data when the ARM is late, and repeats the interrupt after one
  block with nothing queued (the real DSP free-runs and hits the old target again).
- Fixes found on the way:
  - The DSP boot (`0x202C0778`, skipped) ends by installing the DSP interrupt handlers; that tail
    (`0x202C1BF8`) now runs (`on_dsp_boot`). It also installs a DSP-synchronised timer tick that
    reported "tick late" (0xE7020201) on every tick, so the previous tick handler is put back.
  - `0x50505018` / `0x5050501C` are write-0-to-clear flag registers, `0x50505000` / `0x5050500C`
    doorbells the DSP takes at once. Reading back stored "clear" masks had raised fake DSP errors.
  - **The interrupt controller's `INTC+0x10` is a mask (1 = masked)**, not an enable: the firmware
    writes `~(sources allowed at the current priority)`. Read the wrong way round, interrupts only
    got through during the idle loop's brief all-open window, so under load the DSP and timer
    interrupts starved. Boot is faster since (home at ~2.0 G steps).
- **Speed**: Unicorn's instruction-count limit instruments every instruction. Run slices now end
  on the emulated clock instead (`t369_set_fast`, default; `--exact` for the old mode): ~15 to ~55-70 M
  steps/s, about half the real phone's speed. Live sound therefore has gaps.
- Still missing: key tones (`GAUDIO_TONES`, generated by the DSP), and pause/resume of a stream:
  Holdem pauses and resumes its music when the table opens, the port's buffer queue ends up empty
  and the game waits for it. Midnight Pool 2's white screen is unrelated to sound.

### Speed (eighth session)
**The emulator now runs the phone at its real speed with room to spare.** A Holdem session (boot,
menus, a hand of poker; 7 G steps, ~54 s of phone time) went from 128 s to 8.5 s of PC time:
about 6x faster than the real phone overall and ~2x in busy game scenes. Behaviour is unchanged
(same screens frame for frame, except a frame of dealing animation). What made the difference,
found with a sampling profiler (symbolised from a linker map):
- **Idle skipping** (9x on idle stretches). The idle task loops at `0x200A0BC8` (watchdog kick, then
  the sleep routine `0x2024D7C0`, which on the phone stops the CPU until an interrupt). It only runs
  when every task is blocked, so the clock jumps straight to the next event (timer tick, display or
  DMA completion, audio step). The phone is idle ~70-80% of the time.
- **Read-only flash mapping** (1.5x). A write hook on the NOR flash range made Unicorn send every
  load and store of the whole system through its slow path. The flash is now mapped read-only onto
  its host buffer; the rare NOR command writes trap (`UC_HOOK_MEM_WRITE_PROT`) and are stored in the
  buffer directly.
- **Native inner loops** (1.2x in games). The screen copy/rotate loop (`0x208544C0`) and a 16-bit
  fill (`0x20853E90`) ran one 4-instruction block per pixel; they now run in C on the RAM buffer
  (RAM is mapped onto a host buffer too), leaving registers, flags and the emulated clock as the
  loop would.
- Smaller: a lookup cache for device registers read on every block, an I2C early-out, and the
  interrupt check cached until interrupt state changes; run slices end on the clock (earlier).
- **Real-time pacing** in the window (`t369_run_until_clock`, `T369_CLOCK_HZ` = 2^18 clock per
  4.615 ms GSM frame), with a 200 ms catch-up limit; **T** toggles turbo.
- What's left in the profile is mostly Unicorn's store path: this Unicorn build keeps RAM pages on
  its slow "may contain code" write path. Fixing that means patching and rebuilding Unicorn.
- One new level-2 error at boot (`0xC1013700`, a state check in the network stack, processes
  0x3F/0x40) comes from the changed timing; it is suppressed like the others and boot is unaffected.

### More sound (ninth session)
- **Down** works (keypad matrix (1,3); it was mapped to (1,5)).
- **Every stream is converted to 48 kHz stereo** (`audio_emit`, `T369_AUDIO_RATE`): MP3 ringtones
  stream at 44.1 kHz, MIDI at 32 kHz; before, MP3s played slow and low on the PC window, the WAV
  writer and Android.
- **Key beeps**: the settings/menu beeps use the DSP's tone generator, which plays a list of 8-byte
  segments: the ARM's tone driver (state `0x3061D514`) copies one to `0x60000062`, and the DSP
  reports it played with bits 5+6 of `0x50505018` and IRQ 19 (handler `0x202D0E68`). `tone_tick`
  now plays each segment (a sine beep; halfwords 1-2 are Q14 `cos(2*pi*f/8000)` oscillator
  coefficients, 0x217D = 1300 Hz; halfword 3 = ms) and reports it. Before, every beep hung until
  the melody service gave up after ~5 s, so a ringtone preview started 5 s late.
- **MP3 ringtones** (Settings > Personalize > Sound settings > Incoming call > Ringtone) are
  decoded on the ARM by the media player (process 0x75, `GAUDIO_PCM_PLAYBACK`) and play through the
  same audio port. They still run ~25% long with gaps: the player refills only after the port's
  buffer has run dry (a request from the port, polled every 14 ticks, says "no data needed" until
  then). The exact cause is not found yet (not CPU: 75% idle; not the tick length).
- **Clock chip**: the RTC at I2C 0x68 is a 32-bit seconds counter (DS1672 style; the firmware sets
  2009-01-01) and now counts. The home screen still shows 12:00 because the firmware reads it only
  at boot; what updates the display is not found yet. Power-chip interrupt status bit 6 (register
  0x01, IRQ 0) is the power key: it shuts the phone down ("Goodbye!").
- **OS timer** counter (`0x50501000`) counts to 4 x the period the firmware uses (0x1388: 20000
  counts per 4.615 ms tick) instead of 65535.

### Sound and speed (tenth session)
- **MP3 ringtones play at their real length, without gaps.** The media player decodes ahead of what
  the audio port says has been played (500 ms + a frame). The port asks the DSP for its clock
  (command 0x2003 to `0x60100008`, after doorbell bit 4): a 20 ms frame counter at `0x60000900` and
  the position inside the frame in 1/8 ms (high byte of `0x60000654`). Frozen counters meant
  "played" barely moved, so the player only refilled after the buffer had run dry; the emulated DSP
  now answers with its clock.
- **Music comes back after a pause.** Games pause their music for every key tone; the restart is a
  DSP manager request (`0x202B9E04`) whose completion callback waits in a 5-slot table at
  `0x3060D098`, run by the DSP's periodic frame event (bit 10 of `0x50505018` + IRQ 19 ->
  `0x202BBA68`). The emulated DSP raises that event whenever a callback waits. Holdem with sound now
  plays hands, and **Midnight Pool 2** starts (Gameloft logo, sound question, title, menu, music).
- **~2.5x faster** (Holdem session: 12.4 s -> 5 s for 10 G steps; identical screens and sound for the
  first two steps):
  - Unicorn kept every RAM store on its slow path: its `notdirty_write` never marks an executable
    page clean, and any memory hook covering an address (our unmapped-access hook covered all of
    them) has the same effect. `third_party/unicorn-2.1.4-fast-stores.patch` restores QEMU's rule
    (a page stays protected only while it holds translated code); `c/build_unicorn.bat` builds a
    patched ARM-only `unicorn.lib` for Windows (used by `build.bat`/`build_gui.bat` when present) and
    `android/build_native.bat` applies the patch too. The unmapped hook now covers only unmapped ranges.
  - memset's inner loop (`0x20868B8C`, ~17% of all instructions in a game) and a 16-bit picture copy
    (`0x202B92E2`) run natively; the drivers' busy-wait delay (`0x20187F2A`) is skipped like the idle
    loop; timer reads no longer throw away the cached interrupt line.
- **Crash fix**: first touches of unmapped pages were mapped from inside Unicorn's load/store helper,
  which then used a freed TLB table (a random host access violation, seen once timing changed). The
  hook now only records the address; `t369_run` maps the page between runs and retries.
- **Smoother sound** in the window and on Android: 20 ms blocks with an 80 ms cushion before a sound
  starts, at most 300 ms queued, and the emulator's pacing follows the sound device's clock (up to
  4% faster/slower) so they never drift apart; Android no longer loses samples when the AudioTrack is full.
- Tools: `--trace-mem-reg 13` records a backtrace (code addresses on the stack) for each traced call,
  `--trace-mem-reg R+OFF` records memory at a register plus an offset, `--watch` honours
  `--trace-from`, the fw-log shows DSP stream state changes, `ringtone_keys.txt` opens the ringtone
  preview.

### Saved phone state (eleventh session)
- **Settings, theme and files survive a restart** on the PC and on Android. The phone keeps them
  in two places: its NOR flash (a boot writes ~17,000 programs there; settings such as Display
  settings > Themes > Black are written at once) and drive `/a/` (the FAT image, ~4,300 sectors at
  boot). The OneNAND is unused. The core marks the 4 KB chunks of both that change
  (`mark_flash`, `STL_WRITE`); `t369_save_state` writes just those (~3 MB) and `t369_load_state`
  applies them before the phone starts, if the save is for the same firmware and image (ids in the
  header). A second boot from a save writes much less: the phone finds its storage set up.
- PC window: `phone_state.sav` next to the exe, saved 2 s after the last storage write and on
  exit; F9 forgets it. Android: `phone_state.sav` in the app's files, saved the same way, when the
  app goes to the background and when it stops; **long-press "Import files"** to reset the phone.
  CLI: `--load-state FILE`, `--save-state FILE`.

### Fake network: incoming calls and texts (twelfth session)
- **The phone registers on a fake T-Mobile network** (home screen shows "T-Mobile", not
  "Searching") and can be **called from any number** and **sent texts**, from the PC window's
  Network menu (F5/F6/F7), the Android app's Network button, or the CLI (`--net` with
  `--at T:call:NUMBER`, `--at T:hangup:`, `--at T:sms:FROM:TEXT`).
- How: the service processes (SPN 0x31 network, SPC 0x32 calls, SPM 0x2C SMS) talk to the GSM
  stack in "CAPI" messages, sent to MMM (0x10) and CMR (0x19). Their fields are packed (u8, u16/u32
  big-endian, or length-prefixed), laid out by tables the firmware builds at boot (decoder
  `0x202A3BE0`; found with the `.def` file's message names and the state tables `{handler, next
  state, message}`). The core (`t369.c`, "fake network") catches requests to MMM/CMR at the kernel
  send function, drops them through a small stub (free, return 0), and answers; it injects its own
  messages by allocating (`0x208537E0`) and sending them from the same hook, or from the idle loop
  when nothing is sending.
- Registration: `CAPI_REG_START_IND` at once, `CAPI_REG_REGISTRATION_CNF` (CS state 2, PLMN
  310-260, LAC) 3 s later. Answering "registered" at once stalled the SIM start-up controller (ACC
  waits for "started"), so SMS and contacts were never initialised ("Initializing" in Messages).
- Incoming call: `CAPI_CALL_SETUP_IND` with the caller's number (24.008 BCD), a bearer capability
  field (count, length, speech) and a "signal" field (without it SPC doesn't ring). The phone
  answers SETUP_RSP (confirmed), ALERT_REQ (ringing); Accept sends CONNECT_RSP and gets
  CONNECT_ACTIVE_IND; Reject or End sends DISCONNECT_REQ and gets DISCONNECT_CNF; "caller hangs up"
  sends DISCONNECT_IND. The call screen, ringtone, in-call timer, "Call ended", missed calls and
  call log all come from the phone itself.
- Text: `CAPI_SMS_RECEIVE_IND` with an SMSC address + SMS-DELIVER PDU (GSM 7-bit with the
  extension table, or UCS-2; alphanumeric senders; the PC's time as the timestamp). It is stored
  in the inbox, with the popup, icon and tone.
- Not yet: outgoing calls (dialling goes nowhere), signal bars, network time. Accented letters
  (é, à, €) are sent correctly but don't show: the phone's fonts on this disk image don't seem to
  have them.

### Next
The home-screen clock, the power/End key, QWERTY keyboard, outgoing calls.

## Phone specifications (what we've found so far)
Everything here was read from the firmware package or found while emulating it; "probably"
marks guesses.

**The phone**
| | |
|---|---|
| Model | Samsung **SGH-T369** (T-Mobile USA), a portrait phone with a side-sliding QWERTY keyboard |
| Firmware | **T369UVJK3** (main image built Nov 2010): `BootGen.cla` (105 KB, first-stage loader), `T369UVJK3.cla` (24.7 MB, main image), `T369UVJK3.tfs` (36.4 MB file system package) + `.cfg` (its index), `T369UVJK3.def` (process/message names), `bpexec.bin` (64 KB) |
| Platform | NXP (Philips) Nexperia **"Sysol 5210"** baseband, build tag `SYSOL_5210_PNX6511_EUROPE_LAB_MM`; chip table lists PCF5212/5213, PNX5221/5230, PNX6511/6711. USB vendor ID 0x04CC (Philips/NXP) |
| CPU | **ARM946E-S** (ARMv5TE, ARM + Thumb, MPU, no MMU), 32 KB ITCM, 32 KB DTCM |
| DSP | separate baseband DSP (core not identified): plays audio, generates tones, keeps the 20 ms audio clock; its code is downloaded at boot (skipped in the emulator) |
| RAM | 32 MB external PSRAM / CellularRAM at `0x30000000`, plus on-chip RAM at `0x1C000000` (early-boot stack; size unknown) and 128 KB of on-chip graphics RAM at `0x60270000` |
| Storage | 32 MB NOR flash at `0x20000000` (128 KB blocks; code + file system), and a **Samsung OneNAND** (1 Gbit) at `0x44000000` |
| Memory card | microSD slot (driver HDLFC; card-detect on GPIO pin 5, active-low) |
| Display | **240 × 320** portrait LCD, RGB565 (16-bit), Samsung **S6D04H0** driver chip; turns to landscape when the slide opens |
| Keypad | 5 × 5 matrix (see "Keypad"): 2 soft keys, Send, Clear/Back, 4-way D-pad + OK, 0-9, `*`, `#`, volume up/down. End/power is a separate key on the power chip. 28-key QWERTY slide keyboard (codes 0x101-0x11C) |
| Slide sensor | GPIO pin 9: low = closed (portrait), high = open (landscape UI) |
| Power chip | I2C address **0x09** (PMU: power rails, charger, power key = interrupt status register 0x01 bit 6, IRQ 0) |
| Clock chip | I2C **0x68**, DS1672-style 32-bit seconds counter (the firmware sets 2009-01-01 when it's empty) |
| Other I2C devices | 0x4D (probably the audio amplifier), 0x25 (unknown) |
| SIM | 1 SIM card interface at `0x50406000` (IRQ 30), GSM 11.11 |
| Radio | GSM (network stack processes L2M, RR, MM, CC, SMS...). Bluetooth (EDR strings in the firmware) |
| Camera | yes (camera key code, shutter/zoom/camera start sounds); sensor not identified |
| Debug ports | two 16550-style UARTs; the debug one prints `IIIIIIII` (sync for Samsung's PC tool) |

**Timing**
- OS tick: one GSM frame, **4.615 ms**, from the timer block at `0x50501000` (IRQ 20); the
  firmware sets the period to 5000, and the counter runs to 20000 per tick (4 × the period).
- Audio is paced by the DSP: 40 ms buffer periods; its position clock counts 20 ms frames plus
  1/8 ms steps.
- In the emulator one phone second is `T369_CLOCK_HZ` = 2^18 clock units per 4.615 ms (~56.8 M);
  the real CPU clock is not known.

**Software**
- RTOS with **73 tasks** and named processes (task table `0x300E12C4`, process table
  `0x300E23E0`): GSM stack, MMI (user interface), HKBD (keyboard), HSC (LCD), HBAT (battery), FSS
  (file system server), KVM (Java), MEL (melodies), GAUDIO (audio manager), HAU (audio driver),
  COMIDI (MIDI synth), audio port, media player, SAP/SMCPROC (SIM)...
- File system: Samsung **TFS4** (FAT-based) on XSR's STL; drive `/a/` holds **4230 files** (45 MB):
  3751 `.ifg` images, 82 Mobile XMF and 31 MIDI sounds, 17 MP3s, 3 TrueType fonts
  (Helvesegoe), web/MMS/Bluetooth data.
- **Java ME**: MIDP 2.0 / CLDC 1.1 with JSR 75 (files, PIM), 82 (Bluetooth), 120 (messaging),
  135 (media), 184 (3D). Bundled games: Holdem Demo (CyberHULL), COLLAPSE! Demo (RealArcade),
  Midnight Pool 2 (Gameloft), plus T-Mobile MyAccount.
- **Sound**: no hardware synth. MIDI and Mobile XMF are rendered on the ARM by a software
  synthesizer (COMIDI, at 32 kHz stereo); MP3 is decoded on the ARM (44.1 kHz). Both go through the
  audio port's ring buffer (0x5A00 bytes, 40 ms periods) to the DSP. Key beeps are DSP tone
  segments (an 8 kHz oscillator; the default beep is ~1300 Hz). The firmware also carries Yamaha
  MA-3/MA-5 (SMAF) names. Ringtones: 12 MP3s and a MIDI in `/a/sounds/default`; key tones (beep,
  xylophone, voice...) and system sounds (alarm, SMS, power on/off, camera...) are MIDI/Mobile XMF.
- Default UI: T-Mobile theme ("stick together" start-up animation, web2go), 12-hour clock.

## Hardware worked out so far
| Address | What |
|---|---|
| `0x00000000` | flash mirror at reset; later **ITCM** (32 KB RAM, holds vectors + fast handlers) |
| `0x1C000000` | on-chip RAM (stack during early boot) |
| `0x20000000` | NOR flash, 128 KB blocks. BootGen at +0, main `.cla` at **+0x80000**; crash-dump area `0x21F60000–0x21FDFFFF` |
| `0x30000000` | external PSRAM / CellularRAM, 32 MB window |
| `0x50000000` | memory controller (chip-select banks at +0x20 steps) |
| `0x44000000` | **Samsung OneNAND**: buffers at +0x0000/+0x0400/+0x0C00, spare RAM +0x10000, registers +0x1E000 (word 0xF000) |
| `0x50100000` | device, IRQ 29 |
| `0x50210000` / `0x50211000` | image/display pipeline ("GI"?): loads 32-entry tables via +0x83C (mode at +0x840) |
| `0x50407000` | configured once at boot (0x4F, 0x10C, 0x400, 0xC5), possibly SPI |
| `0x50220000` | NXP-convention block (power-down 0xFF4, interrupt regs 0xFD8-0xFEC, module ID 0xFFC) |
| `0x50230000` | command/transfer engine: +0x00 start/reset, +0x14 address, +0x28 length, +0x1C status |
| `0x50303000` | GPIO / external interrupts (IRQ 0): pin config bytes +0x00…, input levels +0x70 |
| `0x50405000` / `0x5040F000` | **I2C masters** (IRQ 28 / 6), NXP PNX/LPC32xx register layout |
| `0x50290000` | device, IRQ 10 |
| `0x50302000` | **interrupt controller** (64 sources; 32-63 via the secondary controller `0x50290000`): +0x00 active source ×4 (read = acknowledge), +0x04 current level (7 = idle), +0x08 write 0x80 = end of interrupt, +0x10 **mask** (1 = masked), +0x80+4n per-source config (low bits priority), +0x800 power/sleep |
| `0x50403000` / `0x50404000` | **16550-style UARTs** (IRQ 23 / 22); debug output on 0x50403000 |
| `0x50405000` | device, IRQ 28 |
| `0x50409000` / `0x5040A000` | twin devices, IRQ 18 / 17 |
| `0x5040F000` | device, IRQ 6 |
| `0x50500000` | clock / PLL control |
| `0x50501000` | timer block: free-running 16-bit counter at +0x00, wrap period at +0x0C (IRQ 20) |
| `0x50502000` | timer, routed to FIQ (IRQ 31; FIQ handler is an empty stub) |
| `0x50503000` | reset control; bit 2 = DSP reset |
| `0x50504000` | system control (boot mode bits, ready handshake at +0x2C) |
| `0x50406000` | SIM card interface (driver 0x0C, IRQ 30; activation via +0x800) |
| `0x50505000` | DSP doorbells and flags: +0x00 / +0x0C ARM-to-DSP doorbells (bit 10 = audio buffer queued, bit 4 = clock query), +0x18 DSP status (bit 0 peer ready, bit 10 frame event, bits 5+6 tone segment done), +0x1C DSP events (bit 10/8 audio buffer played); +0x18/+0x1C are write-0-to-clear (IRQ 19) |
| `0x50507000` | keypad controller (IRQ 16): 8 row registers at +0x40 (pressed-column bits), +0x08 bit 0 = no new data |
| `0x50700000` | DTCM (32 KB) after the firmware moves it there |
| `0x60000000` | DSP shared memory: boot mailbox `0x90012411`; commands at +0x654; tone segment at +0x62; audio position +0x834, interrupt target +0x838; audio clock +0x900 (20 ms frames) and high byte of +0x654 (1/8 ms) |
| `0x60100000` | DSP host interface: +0x00 bit 0 mailbox free, bit 1 reply ready; +0x04 reply; +0x08 command (0x2003 = report clock) |
| `0x60270000` | on-chip graphics RAM (128 KB, tiles for the LCD transfer) |

CPU: **ARM946E-S**. Chip vendor: almost certainly **NXP** (Philips). The I2C controllers use NXP's PNX/LPC32xx register layout, peripherals use NXP's 0xFxx register convention, and the USB device descriptor uses vendor ID
`0x04CC` (Philips/NXP Semiconductors), which points at an NXP baseband platform.
The IRQ handler is `0x20110920`; the handler table lives at `0x30FD42A8` (8 bytes per source:
handler, context; the context's second word is the device base address).

## C core (`c/`) — use this for long runs
`c/t369.c` + `c/t369.h` are a C port of `emu.py`'s core: same device models, same report. They're
far faster than Python (a 7 G-step session in ~4 s with the default fast mode and the patched Unicorn: idle skipping, native loops)
and are written to be embedded in the Android app later (no globals, no console I/O in the core).
It reproduces the Python runs exactly (same interrupts, errors, I2C traffic and final state).

Build: `c\build.bat` (MSVC Build Tools 2026, links Unicorn 2.1.4 statically from
`third_party/unicorn`, so `t369emu.exe` needs no DLL). For ~2x speed, first run `c\build_unicorn.bat`
once: it builds a patched ARM-only Unicorn from the release source in `third_party/unicorn-src-dl`
into `third_party/unicorn-build-win`, which `build.bat` and `build_gui.bat` then use. Run it with the real `C:\Windows\System32\cmd.exe`
(on this PC a bare `cmd` resolves to an msys2 script) from a path without spaces (`subst M: ...`).

Build the file system image once (it's served as drive `/a/`; found automatically at `disk/tfs_a.img`):
```
py -I tools\make_fat.py <fw>\T369UVJK3.cfg <fw>\T369UVJK3.tfs disk\tfs_a.img 64
```
(`<fw>` = the firmware folder; pass it to the emulator with `--fw <fw>`.)
Boot to the idle screen and save screenshots:
```
c\t369emu.exe --steps 2500m --shot-every 50m --shot-prefix boot --shot final.bmp
```
Other commands:
```
c\t369emu.exe --steps 500m                  # full report (same sections as emu.py)
c\t369emu.exe --steps 300m --pmu 01=80       # preset a power-chip register at power-on
c\t369emu.exe --at 150m:pmu:01=80 --at 150m:irq:0   # change things mid-run (experiments)
c\t369emu.exe --pmu-log --i2c-log --faults   # extra logs; --log FILE dumps register accesses
c\t369emu.exe --keep-fatal --stop-on-restart # let fatal errors reset the phone; stop at reset
c\t369emu.exe --tasks                        # RTOS tasks + call chains where each is blocked
c\t369emu.exe --trace 2085290e --trace-match 6b   # log calls (args, caller, return); filter by r0/r1
c\t369emu.exe --trace 20868b78 --trace-min-r1 4000 # ... or by r1 >= value (e.g. big memsets)
c\t369emu.exe --blocks 20696000:20698000     # which code in a range ran, and how often
c\t369emu.exe --regs-from 20590000:205a0000  # registers first touched by code in a range
c\t369emu.exe --page 4401e000 --dump 300e12c4:3c0   # one device's registers; hex-dump memory
c\t369emu.exe --gpio ffffffdf                # GPIO inputs (here: microSD card inserted)
c\t369emu.exe --skip 202c0778                # make a firmware function return at once
c\t369emu.exe --path 20593730                # every block run during one call, with r0-r2 (why did it fail?)
c\t369emu.exe --watch 306d47c0:40            # who writes this memory, when, and what value
c\t369emu.exe --no-disk                      # boot without the file system image
c\t369emu.exe --steps 1700m --at 1510m:key:5 --at 1540m:keyup:5 --shot k.bmp   # press 5 at the idle screen
c\t369emu.exe --trace 2085290e --trace-from 800m   # trace only after boot (clock units)
c\t369emu.exe --steps 3g --wav boot.wav      # record the phone's sound (start-up melody)
c\t369emu.exe --fw-log fw.txt --msgs 6c,70   # the firmware's own debug log + kernel messages
c\t369emu.exe --exact --blocks 2069a000:2069b000   # exact step counting + hot-block statistics
```
Key scripts (`java_keys_fast.txt`, `mygames_keys.txt`) are timed for the default (fast) mode.
`find_fb.py` scans a RAM dump for frame-buffer-like data (it was only partly useful; the real
screen buffer address came from the firmware's screen-capture code).
`c/sweep.sh` boots once per single power-chip status bit and summarises each run.
The Python harness and probe scripts are still useful for one-off investigations (they're
easier to hack), but new device models should go into both, or only into C from now on.

## Running (Python harness)
```
cd t369-emu
.venv\Scripts\python.exe emu.py --steps 100000000 --log trace.txt   # full report + register log
.venv\Scripts\python.exe probe_fatal.py 150000000                   # every firmware fatal error, with caller
.venv\Scripts\python.exe probe_restart.py                            # stop at first jump to address 0
.venv\Scripts\python.exe probe_irqtable.py [steps]                   # IRQ handlers + devices
.venv\Scripts\python.exe probe_pmu.py [steps] [reg=val ...]           # power-chip I2C traffic, optional preset values
.venv\Scripts\python.exe probe_dev.py <page> ... --steps N            # chronological accesses to devices
.venv\Scripts\python.exe probe_powerkey.py [steps] [bits]             # experiment: fake a power-chip interrupt
.venv\Scripts\python.exe probe_window.py <func> [calls] [steps]      # register accesses inside a function
.venv\Scripts\python.exe probe_calls.py <func> [steps]               # code path inside one call
.venv\Scripts\python.exe tools_dis.py <file> <base> <offset> <count> [t]   # disassemble (t = Thumb)
```
`emu.py` reports the stop reason, debug UART text, flash activity, the hottest code blocks
(polling loops), which hardware pages were touched, and per-register access counts.

## Android app (`android/`)
**The emulator runs on Android** (`android/README.md`): a small app with the phone's screen, an
on-screen keypad, sound through AudioTrack and the same real-time pacing as the PC window. Unicorn
2.1.4 is built for Android with the NDK (ARM target only) together with the C core into
`libt369.so` (`android/build_native.bat`); the Java UI calls it through `native/jni.c`. The
firmware and `tfs_a.img` are imported once from the phone's storage ("Import files").
On the Android 16 x86_64 emulator it boots to the home screen at 100% speed using ~40% of one PC
core, and Holdem runs with sound. Not yet tried on a real arm64 phone.
Next: try it on a phone, build the file system image on the device (port `make_fat.py`) so only
the firmware package is needed, save the phone's file system between runs, and a landscape layout.
