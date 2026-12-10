/* T369 (Samsung SGH-T369) low-level emulator core.
 *
 * Boots the real firmware (BootGen.cla + T369UVJK3.cla) on Unicorn's ARM946 and models the
 * on-chip hardware worked out so far (see ../README.md). C port of ../emu.py, designed to be
 * embedded later in the Android app through the NDK: no globals, no console I/O in the core.
 */
#ifndef T369_H
#define T369_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct t369 t369;

/* Create an emulator and load the firmware from fw_dir (containing BootGen.cla, T369UVJK3.cla).
 * Returns NULL on failure; *err (if given) receives a static message. */
t369 *t369_create(const char *fw_dir, const char **err);
void t369_destroy(t369 *e);

/* Run until `steps` total instructions have executed (cumulative across calls), or a stop. */
const char *t369_run(t369 *e, uint64_t steps);

/* Options (set before t369_run). */
void t369_set_suppress_fatal(t369 *e, bool on);      /* default on */
void t369_set_stop_on_restart(t369 *e, bool on);     /* stop when execution reaches address 0 */
void t369_pmu_preset(t369 *e, uint8_t reg, uint8_t val);
void t369_raise_irq(t369 *e, int n);                 /* edge-style, e.g. for experiments */
/* Make a firmware function return immediately with r0 = 0 (see DEFAULT_SKIPS in t369.c). */
void t369_skip_function(t369 *e, uint32_t fn);
/* GPIO input levels as read from 0x50303070 (bit n = pin n). Default 0xFFFFFDFF (pull-ups): pin 5 high =
 * no microSD card (its card-detect is active-low); pin 9 low = slide closed (portrait UI). */
void t369_set_gpio_inputs(t369 *e, uint32_t levels);

/* Serve the phone's user file system (drive /a/) from a FAT image built by tools/make_fat.py,
 * replacing the XSR flash translation layer for that partition. Call before t369_run. */
bool t369_set_disk_image(t369 *e, const char *path);
/* Saved phone state: the parts of the NOR flash and the disk image the phone has changed (its
 * settings, theme, files...). Load once after t369_set_disk_image and before running: returns 1 if
 * applied, 0 if there is no save file, -1 if it is unreadable or for other firmware / another disk
 * image (nothing applied). Save any time between runs; writes PATH.tmp, then replaces PATH. */
int t369_load_state(t369 *e, const char *path);
bool t369_save_state(t369 *e, const char *path);
/* Counts the phone's storage writes: autosave when it changed and then stayed still for a while. */
uint64_t t369_storage_writes(const t369 *e);

/* Keypad matrix: press or release the key at (row, col), 0-7 each; raises the keypad IRQ. */
void t369_key(t369 *e, int row, int col, bool down);

/* Insert a fake SIM card (GSM 11.11 model in sim.c; PIN disabled). Call before t369_run. */
void t369_set_sim(t369 *e, bool on);
void t369_print_sim_log(t369 *e, void *f);
/* Fake GSM network (registration, incoming calls and texts), answered at the stack's CAPI interface.
 * log (a FILE *, may be NULL) gets the requests and injected messages. Call before t369_run. */
enum { T369_CALL_IDLE, T369_CALL_RINGING, T369_CALL_ACTIVE, T369_CALL_DIALING };
void t369_set_network(t369 *e, bool on, void *log);
bool t369_net_incoming_call(t369 *e, const char *number);   /* false if a call is already up */
bool t369_net_remote_hangup(t369 *e);                       /* the other side ends the call */
bool t369_net_sms(t369 *e, const char *from, const char *text);  /* from: digits or a name; UTF-8 text */
int t369_net_call_state(const t369 *e, char *number, size_t n);  /* T369_CALL_*, number of the call */
/* Answer the audio driver's DSP-dependent requests so sound requests complete (silently). */
void t369_set_fake_audio(t369 *e, bool on);
/* Write the firmware's debug trace lines (and kernel messages to/from the given process ids) to f. */
void t369_set_fw_log(t369 *e, void *f, const uint8_t *procs, int nprocs);
/* Emulated DSP audio output: plays the firmware's PCM stream (interleaved 16-bit), handing each
 * 40 ms period to fn as it is played in emulated time. fn may be NULL (sound runs, nothing heard). */
#define T369_AUDIO_RATE 48000   /* every stream is converted to this rate, stereo */
typedef void (*t369_pcm_fn)(void *ud, const int16_t *frames, int nframes, int channels, int rate);
void t369_set_audio_out(t369 *e, t369_pcm_fn fn, void *ud);
/* Fast mode: run slices end on the emulated clock instead of Unicorn's per-instruction count, and
 * the hot-block statistics are off. Same behaviour, different step accounting (~7/16 clock per step). */
void t369_set_fast(t369 *e, bool on);
/* Emulated clock units per second of phone time (OS tick: 2^18 clock = one 4.615 ms GSM frame). */
#define T369_CLOCK_HZ (262144.0 / 0.004615)
const char *t369_run_until_clock(t369 *e, uint64_t target);
uint64_t t369_clock(const t369 *e);
void t369_audio_stats(const t369 *e, uint64_t *periods, uint64_t *frames);

/* Profiling: count executed blocks per 64 KB region from emulated clock `clock` on. */
void t369_profile_from(t369 *e, uint64_t clock);
void t369_print_profile(t369 *e, void *f);

/* ---- screen ---- */
#define T369_SCREEN_W 240
#define T369_SCREEN_H 320
/* Copies the main LCD's screen buffer (240x320 RGB565, row-major) into out[240*320]. */
bool t369_screen(t369 *e, uint16_t *out);

/* ---- inspection (for reports, tools and the future Android UI) ---- */
uint64_t t369_clock(const t369 *e);                  /* emulated time (≈ instructions) */
uint64_t t369_steps(const t369 *e);
uint32_t t369_reg(const t369 *e, int unicorn_reg_id);
bool t369_mem_read(t369 *e, uint32_t addr, void *buf, size_t len);
uint32_t t369_periph_value(const t369 *e, uint32_t addr);   /* last written / stored value */

typedef struct { uint64_t clock; uint32_t level, code, caller; } t369_fault;
size_t t369_faults(const t369 *e, const t369_fault **out);

typedef struct { uint64_t clock; char rw; uint8_t reg, val; } t369_pmu_access;
size_t t369_pmu_log(const t369 *e, const t369_pmu_access **out);

typedef struct { uint64_t clock; uint8_t addr; char rw; uint8_t n; uint8_t data[24]; } t369_i2c_txn;
size_t t369_i2c_log(const t369 *e, int bus, const t369_i2c_txn **out);

/* Prints the same report as emu.py to `f` (a FILE*). */
void t369_report(t369 *e, void *f);
/* Prints the RTOS task table with each task's saved stack scanned for code addresses
 * (call chain where it's blocked; 'a' suffix = even address, i.e. ARM code or data). */
void t369_print_tasks(t369 *e, void *f, int max_frames);
/* Call tracing (diagnostics): log calls to fn with r0-r3, caller and return value.
 * print: if filter, only calls whose r0 or r1 low byte equals `match`. */
void t369_trace_function(t369 *e, uint32_t fn);
void t369_trace_filter(t369 *e, uint32_t match);    /* record only calls whose r0/r1 low byte == match */
void t369_trace_min_r1(t369 *e, uint32_t min);
void t369_trace_from(t369 *e, uint64_t clock);
void t369_trace_mem(t369 *e, uint32_t n, int reg); /* also record n bytes (<= 64) at r(reg & 0xFF) (0-12) + (reg >> 8); reg 13 = backtrace (code addresses on the stack) */    /* record only calls at emulated clock >= this */      /* record only calls with r1 >= min (e.g. sizes) */
void t369_print_traces(t369 *e, void *f, uint32_t match, bool filter);
/* Logs CPU writes to [lo, hi) with pc and value (diagnostics). */
void t369_watch_writes(t369 *e, uint32_t lo, uint32_t hi);
void t369_print_watch(t369 *e, void *f);
/* Records every block executed during the first call of fn (until it returns), with r0-r2. */
void t369_record_path(t369 *e, uint32_t fn);
void t369_print_path(t369 *e, void *f);
/* Prints every code block executed in [lo, hi) with its execution count. */
void t369_print_blocks(t369 *e, uint32_t lo, uint32_t hi, void *f);
/* Prints every register whose first read or write came from code in [lo, hi). */
void t369_print_regs_by_pc(t369 *e, uint32_t lo, uint32_t hi, void *f);
/* Prints every accessed register of one 4 KB device page with counts, value and first PCs. */
void t369_print_page(t369 *e, uint32_t base, void *f);
/* Writes the most recent peripheral accesses (up to 300k) as text lines to `f`. */
void t369_dump_access_log(t369 *e, void *f);

#ifdef __cplusplus
}
#endif
#endif
