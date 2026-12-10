/* T369 emulator core: C port of ../emu.py. See t369.h and ../README.md. */
#define _CRT_SECURE_NO_WARNINGS
#include "t369.h"
#include "sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <unicorn/unicorn.h>

#ifdef _WIN32
#include <malloc.h>
#define aligned_alloc_4k(n) _aligned_malloc((n), 4096)
#define aligned_free_4k(p) _aligned_free(p)
#else
static void *aligned_alloc_4k(size_t n) { void *p = NULL; return posix_memalign(&p, 4096, n) ? NULL : p; }
#define aligned_free_4k(p) free(p)
#endif

#define FLASH_BASE   0x20000000u
#define FLASH_SIZE   (32u << 20)
#define MAIN_OFFSET  0x80000u       /* main .cla offset 0 = flash 0x20080000 (vectors) */
#define RAM_BASE     0x30000000u
#define RAM_SIZE     (32u << 20)
#define PAGE         0x1000u
#define ITCM_SIZE    0x8000u
#define TCM_SIZE_REG ((6u << 18) | (7u << 6))   /* 32 KB ITCM, 64 KB DTCM */
#define FATAL_HANDLER 0x200A4314u
#define INTC         0x50302000u
#define MAX_PAGES    256
#define LOG_CAP      300000
#define RECENT_CAP   4096
#define BLOCK_HASH   (1u << 21)

static bool is_mmio(uint32_t a) { return (a >= 0x40000000u && a < 0x60000000u) || a >= 0x80000000u; }

/* ------------------------------------------------------------------------------------------- */
typedef struct periph_page {
    struct t369 *emu;
    uint32_t base;
    uint32_t val[PAGE / 4];          /* stored value per 32-bit register (by word offset) */
    uint32_t val_sub[PAGE];          /* stored value for byte/halfword-offset accesses */
    uint32_t nread[PAGE], nwrite[PAGE];
    uint32_t pc_read[PAGE], pc_write[PAGE];
} periph_page;

typedef struct { uint64_t clock; uint32_t pc, addr, val; uint8_t size; char kind; } access_rec;
typedef struct { uint32_t addr; uint64_t count; } block_ent;

typedef struct {
    uint8_t regs[256];
    uint8_t ptr;
    bool first;
} regfile_slave;

typedef struct {
    struct t369 *emu;
    uint32_t base;
    int irq;
    regfile_slave *slaves[128];
    uint8_t rx[64]; int rx_head, rx_len;
    regfile_slave *active; bool active_set;
    bool reading, tdi, nai;
    t369_i2c_txn *txn; size_t ntxn, captxn;
} i2c_bus;

struct t369 {
    uc_engine *uc;
    uint8_t *flash;
    uint8_t *ram;                      /* RAM_BASE..RAM_SIZE, mapped onto this host buffer */
    uint32_t boot_len, main_len;

    periph_page *pages[MAX_PAGES]; int npages;
    uint32_t ram_pages[512]; int nram;
    uint32_t tcm_pages[64]; int ntcm;
    bool itcm_on;
    uint32_t tcm_regions[2];

    uint64_t clock, steps_done, timer_wraps;
    bool irq_wanted, stop_on_restart, suppress_fatal;
    const char *stop_reason; char stop_buf[160];
    uint64_t irqs_taken;

    /* interrupt controller */
    uint64_t pending;               /* 64 sources: 0-31 enabled by INTC+0x10, 32-63 always enabled */
    int in_service[32]; int n_in_service;
    uint64_t raised[64], delivered[64];
    /* display engine 0x50220000 (source 35) and its command DMA 0x502A0000 (source 40) */
    uint32_t de_status, dma_status; uint64_t de_due, dma_due;
    uint32_t sub_pending;
    uint64_t frames_composed;        /* display sequencer runs (frames sent to the panel) */
    uint64_t audio_faked;            /* HAU requests answered by on_audio_send */
    uint64_t prof_from; uint32_t *prof;   /* block counts per 64 KB region from clock prof_from */           /* secondary interrupt controller 0x50290000: line k = handler 32+k */

    /* devices */
    i2c_bus i2c[2];
    regfile_slave pmu;
    uint32_t rtc_base; uint64_t rtc_base_clock;   /* RTC (0x68) seconds at rtc_base_clock */
    regfile_slave i2c_dev[3];       /* other chips on I2C bus 0 (0x68, 0x4D, 0x25), modelled as plain register files */
    t369_pmu_access *pmu_log; size_t npmu, cappmu;
    char *uart[2]; size_t nuart[2];
    uint32_t dsp_reset_level; uint64_t dsp_boots;

    /* Samsung OneNAND at 0x44000000 (holds the TFS file system) */
    uint8_t *nand_main, *nand_spare;           /* NAND array: main 2 KB/page, spare 64 B/page */
    uint8_t nbuf_main[0x1400], nbuf_spare[0xA0]; /* BootRAM + DataRAM0/1, and their spare areas */
    uint16_t nreg[0x1000];                       /* registers 0xF000-0xFFFF (word addresses) */
    uint64_t nand_cmds[256];
    bool trace_filter; uint32_t trace_match; uint32_t trace_min_r1; uint64_t trace_from; uint32_t trace_mem; int trace_mem_reg; uint32_t trace_mem_off;
    bool kp_event;         /* keypad: new scan result not yet read (0x50507008 bit 0 reads 0) */
    uint8_t keys[8];       /* keypad matrix: keys[row] = pressed-column bitmask (0x50308040 + 4*row) */
    uint32_t gpio_in;      /* GPIO input levels (0x50303070); bit 5 = microSD card-detect, low = card in */

    /* NOR flash command model */
    struct { uint32_t addr; uint8_t old[8]; int size; } restore[64]; int nrestore;
    uint32_t pending_erase[32]; int nerase;
    uint16_t cycle[6]; int ncycle;
    bool program_next, buffer_count_next; uint32_t buffer_left;
    uc_hook read_hooks[2]; bool read_hook_on;
    uint64_t erases, programs, cmd_buffer, cmd_erase, cmd_other;

    /* CP15 patch sites */
    struct { uint32_t addr; int rd; } cp15_sites[16]; int ncp15;
    struct { uint32_t addr; int rd, which; bool is_read; } tcm_sites[32]; int ntcmsites;

    /* semihosting / exceptions */
    uint64_t semihost[32], swis;
    char console[4096]; size_t nconsole;

    /* diagnostics */
    t369_fault *faults; size_t nfaults, capfaults;
    access_rec *log; size_t log_pos, log_len;
    uint32_t recent[RECENT_CAP]; size_t recent_pos;
    block_ent *blocks;
    uint64_t restarts;
    /* user file system (TFS4 drive /a/) served from a FAT image in place of XSR STL vol 0 part 8 */
    uint8_t *disk; uint32_t disk_sectors; uint64_t disk_reads, disk_writes, disk_opens;
    /* saved phone state (t369_save_state): 4 KB chunks of the NOR flash and the disk image changed
     * since the firmware/image were loaded (or loaded from a save) */
    uint8_t flash_dirty[FLASH_SIZE / 4096], *disk_dirty;
    uint64_t storage_writes;
    uint32_t disk_id, fw_id;
    /* fake SIM card answering the SIM access process (SAP) in place of the card driver (SMCPROC) */
    sim_card *sim; uint32_t sim_lr, sim_builder;
    struct { uint8_t hdr[5]; uint16_t sw; } sim_log[64]; size_t nsim_log;
    /* fake GSM network at the CAPI interface (see "fake network" below) */
    bool net_on, net_skip; int net_busy;
    uint32_t net_save[4], net_lr, net_resume;
    struct { uint16_t from, to, id, len; uint8_t d[400]; } net_q[16]; int net_qn;
    int net_call;                     /* T369_CALL_* */
    uint8_t net_call_id; char net_number[33];
    uint64_t net_due, net_reg_due;        /* timed events: MO call answered; registration done */
    int net_due_what, net_reg_to;
    uint8_t net_sms_ref;
    FILE *net_log;
    /* path recorder: blocks executed during one call of path_fn (diagnostics) */
    uint32_t path_fn, path_ret, path_sp; int path_state;   /* 0 idle, 1 recording, 2 done */
    struct { uint32_t addr, r0, r1, r2; } *path; size_t npath;
    /* firmware debug log (trace function 0x204B1768) and kernel message log */
    FILE *fwlog; uint8_t msg_procs[32];  /* bitmap of process ids whose messages are logged */
    /* emulated DSP audio output (audio_tick) */
    double rs_phase; int16_t rs_prev[2]; bool rs_have;   /* resampler state (audio_emit) */
    uint64_t tone_next, tone_due; int tone_phase; uint32_t tone_ms, tone_n; double tone_t; uint16_t tone_seg[4];  /* tone_tick */
    bool audio_out, aud_active, aud_armed; uint32_t dsp_irq, dsp_st, aud_target;
    uint64_t aud_next, aud_due, aud_periods, aud_frames, aud_underruns, aud_wait_since, aud_refires, dsp_frame_events;
    uint32_t aud_pos, aud_ring, aud_size, aud_period, aud_rate, aud_ch; uint16_t aud_last_st;
    t369_pcm_fn pcm_fn; void *pcm_ud;
    uint64_t clock_limit;            /* fast mode: stop the current run slice at this clock */
    bool fast, count_blocks, idle_skip, hle_hooked;
    bool irq_valid, irq_cached;        /* irq_line() cache: interrupt state only changes on device access or raise */
    periph_page *page_cache[256];     /* find_page cache */
    uint64_t idle_skips, idle_clock;     /* idle fast-forwards and the clock they skipped */
    uint64_t delay_skips, delay_clock;   /* busy-wait delays skipped (on_delay_loop) */
    uint64_t hle_loops;                 /* firmware inner loops run natively */
    bool map_wanted; uint32_t map_addr; /* unmapped address to map before resuming (on_unmapped) */
    uint32_t dsp_slot0;              /* timer-tick handler saved across the DSP boot tail */
};

/* emulated DSP audio output (see audio_tick) */
enum { AUD_STATE = 0x30013B64, AUD_POS = 0x60000834, AUD_TARGET = 0x60000838, AUD_POLL = 200000, AUD_STEP_MS = 5 };
static const int RD_REGS[13] = {UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4,
                                UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9,
                                UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12};

static uint32_t rreg(t369 *e, int r) { uint32_t v = 0; uc_reg_read(e->uc, r, &v); return v; }
static void wreg(t369 *e, int r, uint32_t v) { uc_reg_write(e->uc, r, &v); }
static uint32_t pc_of(t369 *e) { return rreg(e, UC_ARM_REG_PC); }

static void *grow(void *p, size_t *cap, size_t n, size_t elem) {
    if (n < *cap) return p;
    size_t nc = *cap ? *cap * 2 : 256;
    void *q = realloc(p, nc * elem);
    if (!q) return p;
    *cap = nc;
    return q;
}

/* ---------------------------------- peripheral register file -------------------------------- */
static periph_page *find_page(const t369 *e, uint32_t base) {
    /* direct-mapped cache in front of the page list: register lookups run on every block */
    periph_page **slot = (periph_page **)&e->page_cache[(base >> 12) & 255];
    if (*slot && (*slot)->base == base) return *slot;
    for (int i = 0; i < e->npages; i++)
        if (e->pages[i]->base == base) { *slot = e->pages[i]; return e->pages[i]; }
    return NULL;
}

uint32_t t369_periph_value(const t369 *e, uint32_t addr) {
    periph_page *p = find_page(e, addr & ~(PAGE - 1));
    if (!p) return 0;
    uint32_t off = addr & (PAGE - 1);
    return (off & 3) ? p->val_sub[off] : p->val[off >> 2];
}
static uint32_t stored(t369 *e, uint32_t addr) { return t369_periph_value(e, addr); }
static void set_stored(t369 *e, uint32_t addr, uint32_t v) {
    periph_page *p = find_page(e, addr & ~(PAGE - 1));
    if (!p) return;
    uint32_t off = addr & (PAGE - 1);
    if (off & 3) p->val_sub[off] = v; else p->val[off >> 2] = v;
}

static void note(t369 *e, periph_page *p, uint32_t off, char kind, unsigned size, uint32_t val) {
    uint32_t pc = pc_of(e);
    if (kind == 'r') { if (!p->nread[off]++) p->pc_read[off] = pc; }
    else             { if (!p->nwrite[off]++) p->pc_write[off] = pc; }
    access_rec *r = &e->log[e->log_pos];
    r->clock = e->clock; r->pc = pc; r->addr = p->base + off; r->val = val; r->size = (uint8_t)size; r->kind = kind;
    e->log_pos = (e->log_pos + 1) % LOG_CAP;
    if (e->log_len < LOG_CAP) e->log_len++;
}

/* --------------------------------------- interrupt controller ------------------------------- */
static uint32_t intc_cfg(t369 *e, int n) { return stored(e, INTC + 0x80 + 4 * n); }
static bool i2c_line(i2c_bus *b);

static uint64_t active_lines(t369 *e) {
    uint64_t lines = e->pending;
    for (int i = 0; i < 2; i++) {
        i2c_bus *b = &e->i2c[i];
        if (!b->tdi && !b->nai && !b->active_set && !b->rx_len) continue;   /* no status bit can be set */
        if (i2c_line(b)) lines |= 1ull << b->irq;
    }
    return lines;
}
/* Sources 0-31 are enabled by INTC+0x10; the firmware's enable function ignores sources >= 32
 * (display engine 35, DMA 40, ...), which therefore are always enabled. */
static uint64_t enabled_lines(t369 *e) {
    /* INTC+0x10 is a mask (1 = masked): the firmware writes ~(sources allowed at the current
     * priority level) (0x201491AC). Read as an enable it let IRQs through only in the idle loop's
     * window (where it writes 0x7FFFFFFF), so under load the DSP and timer interrupts starved. */
    return active_lines(e) & (0xFFFFFFFF00000000ull | (uint32_t)~stored(e, INTC + 0x10));
}
static int intc_best(t369 *e) {
    uint64_t lines = enabled_lines(e);
    int best = -1; uint32_t bestp = 99;
    for (int n = 63; n >= 0; n--) {            /* ties go to the higher source number */
        if (!(lines >> n & 1)) continue;          /* enable = INTC+0x10 only (cfg bit 6 is not an enable) */
        uint32_t pr = intc_cfg(e, n) & 7;
        if (pr < bestp) { bestp = pr; best = n; }
    }
    return best;
}
static bool irq_line(t369 *e) {
    if (e->n_in_service) return false;
    if (!enabled_lines(e)) return false;
    return intc_best(e) >= 0;
}
void t369_raise_irq(t369 *e, int n) { if (n < 0 || n > 63) return; e->pending |= 1ull << n; e->raised[n]++; e->irq_valid = false; }

/* ----------------------------------------------- I2C ---------------------------------------- */
static uint32_t i2c_status(i2c_bus *b) {
    uint32_t s = 0x800;
    if (b->tdi) s |= 1;
    if (b->nai) s |= 4;
    if (b->active_set) s |= 0x28;
    if (!b->rx_len) s |= 0x200;
    return s;
}
static bool i2c_line(i2c_bus *b) {
    uint32_t ctrl = stored(b->emu, b->base + 8), s = i2c_status(b);
    return ((s & 1) && (ctrl & 1)) || ((s & 4) && (ctrl & 4)) || ((s & 8) && (ctrl & 8)) ||
           (b->rx_len && (ctrl & 0x40)) || (b->rx_len >= 4 && (ctrl & 0x20));
}
static void pmu_logged(t369 *e, char rw, uint8_t reg, uint8_t v) {
    e->pmu_log = grow(e->pmu_log, &e->cappmu, e->npmu, sizeof *e->pmu_log);
    if (e->npmu < e->cappmu) e->pmu_log[e->npmu++] = (t369_pmu_access){e->clock, rw, reg, v};
}
/* The chip at 0x68 is the real-time clock: registers 0-3 are a 32-bit seconds counter (DS1672
 * style; the firmware sets 0x495C0780 = 2009-01-01 00:00). It now counts with phone time, so the
 * clock on the home screen moves; it used to stay at 12:00 forever. */
static uint32_t rtc_now(t369 *e) {
    return e->rtc_base + (uint32_t)((e->clock - e->rtc_base_clock) / T369_CLOCK_HZ);
}
static void slave_write(t369 *e, regfile_slave *s, uint8_t b) {
    if (s->first) { s->ptr = b; s->first = false; return; }
    if (s == &e->i2c_dev[0] && s->ptr < 4) {               /* setting the clock */
        uint32_t now = rtc_now(e);
        memcpy(s->regs, &now, 4);
        s->regs[s->ptr] = b;
        memcpy(&e->rtc_base, s->regs, 4);
        e->rtc_base_clock = e->clock;
        s->ptr++;
        return;
    }
    s->regs[s->ptr] = b;
    if (s == &e->pmu) pmu_logged(e, 'w', s->ptr, b);
    s->ptr++;
}
static uint8_t slave_read(t369 *e, regfile_slave *s) {
    if (s == &e->i2c_dev[0] && s->ptr < 4) { uint32_t now = rtc_now(e); memcpy(s->regs, &now, 4); }
    uint8_t v = s->regs[s->ptr];

    if (s == &e->pmu) pmu_logged(e, 'r', s->ptr, v);
    s->ptr++;
    return v;
}
static void i2c_tx(i2c_bus *b, uint32_t w) {
    t369 *e = b->emu;
    uint8_t byte = w & 0xFF;
    if (w & 0x100) {
        uint8_t addr = byte >> 1, rd = byte & 1;
        b->active = b->slaves[addr & 0x7F];
        b->active_set = b->active != NULL;
        b->reading = rd;
        b->nai = b->active == NULL;
        b->tdi = false;
        b->txn = grow(b->txn, &b->captxn, b->ntxn, sizeof *b->txn);
        if (b->ntxn < b->captxn) b->txn[b->ntxn++] = (t369_i2c_txn){e->clock, addr, rd ? 'R' : 'W', 0, {0}};
        if (b->active) b->active->first = !rd;
    } else if (b->active) {
        t369_i2c_txn *t = b->ntxn ? &b->txn[b->ntxn - 1] : NULL;
        uint8_t v;
        if (b->reading) {
            v = slave_read(e, b->active);
            if (b->rx_len < 64) { b->rx[(b->rx_head + b->rx_len) % 64] = v; b->rx_len++; }
        } else {
            v = byte;
            slave_write(e, b->active, byte);
        }
        if (t && t->n < sizeof t->data) t->data[t->n++] = v;
    }
    if (w & 0x200) { b->active = NULL; b->active_set = false; b->tdi = true; }
    else if (b->nai) { b->active = NULL; b->active_set = false; b->tdi = true; }
}

/* ----------------------------------------- device read/write -------------------------------- */
/* the firmware keeps 0x1388 as the timer period (0x3001136C) and never writes the register */
enum { TIMER_PERIOD = 0x1388 };
static uint32_t v_period(t369 *e) { return stored(e, 0x5050100C) & 0xFFFF; }   /* timer period as written */
static uint32_t dev_read(t369 *e, uint32_t a, uint32_t v) {
    switch (a) {
    /* OS timer: counts up to 4 x the period in +0x0C (the firmware writes 5000: 20000 counts, one
     * 4.615 ms GSM frame at 13 MHz / 3) and wraps with IRQ 20. The wrap is every 2^18 clock, so the
     * count is scaled to that. (It used to count to 65535 whatever the period, so code that measures
     * time inside a tick, or busy-waits on the counter, saw counts that don't exist on the phone.) */
    case 0x50501000: {
        uint32_t period = (v_period(e) ? v_period(e) : TIMER_PERIOD) * 4u;
        return (uint32_t)((e->clock & 0x3FFFF) * period >> 18);
    }
    case 0x5050100C: return v_period(e) ? v_period(e) : TIMER_PERIOD;
    case 0x50403014: case 0x50404014: return 0x60;                        /* UART LSR: TX empty */
    case 0x5050402C: return v | 0x800;                                    /* sysctl ready handshake */
    case 0x50500000: case 0x50500014: return v | 0x10000;                 /* clock/PLL ready */
    case 0x50500004: return v | ((v & 0x10000) ? 0x02000000 : 0);
    case 0x50230000: return v & ~2u;                                      /* self-clearing reset */
    case 0x5023001C: return 1;                                            /* transfer done */
    case 0x50303070: return e->gpio_in;
    /* keypad scanner (driver 7, IRQ 16): 8 row registers of pressed-column bits. The driver
     * (0x2015641C) accepts one row + one column and computes key index row*8 + col. */
    case 0x50308040: case 0x50308044: case 0x50308048: case 0x5030804C:
    case 0x50308050: case 0x50308054: case 0x50308058: case 0x5030805C:
        return e->keys[(a - 0x50308040) / 4];
    /* keypad controller 0x50507000 (IRQ 16): +0x08 bit 0 = 1 "no new data"; the IRQ handler
     * (0x2015641C) skips when it's set, otherwise scans the rows and writes 1 to acknowledge. */
    case 0x50507008:
        if (e->kp_event) { e->kp_event = false; return v & ~1u; }
        return v | 1;
    case 0x50507040: case 0x50507044: case 0x50507048: case 0x5050704C:
    case 0x50507050: case 0x50507054: case 0x50507058: case 0x5050705C:
        return e->keys[(a - 0x50507040) / 4];                                   /* GPIO input levels */
    /* 0x50505018 bit 0: "peer ready" status (read-only). Polled with a 10000-try timeout after
     * each DSP command at 0x202BB5EC (fatal 0xEE050F8A on timeout); the idle loop reads it too. */
    case 0x50505018: return e->dsp_st | 1;    /* other bits: DSP events (bit 12 = DSP error report) */
    /* 0x5050501C: DSP-to-ARM event flags, read by the DSP interrupt handler (IRQ 19, 0x202C2128);
     * bit 10 (and 8) = "audio buffer played". The handler clears a flag by writing 0 to it. */
    case 0x5050501C: return e->dsp_irq;
    /* 0x50220000: graphics/display engine (driver 0x1E). Its NXP-style module ID register must
     * read 0x3600, or the display renderer setup (0x208623E4) fails and no surface is created. */
    case 0x50220FFC: return 0x3600;
    /* DSP host interface (stand-in DSP): bit 0 = mailbox free, bit 1 = reply ready; the ARM sends
     * command 0x0B through 0x60000654 and expects reply 0x307 (DSP version?) at 0x60100004. */
    case 0x60100000: return v | 3;
    case 0x60100004:
        /* DSP code download (0x202C0F20): each block's reply must equal table[r5], with the table
         * pointer at [sp+0x18]. With no real DSP, answer what the firmware expects. */
        if ((pc_of(e) & ~1u) == 0x202C0F20) {
            uint32_t sp = rreg(e, UC_ARM_REG_SP), tbl = 0, idx = rreg(e, UC_ARM_REG_R5);
            uint16_t want = 0;
            uc_mem_read(e->uc, sp + 0x18, &tbl, 4);
            uc_mem_read(e->uc, tbl + idx * 2, &want, 2);
            return want;
        }
        return 0x0307;                                    /* version reply to command 0x0B */
    case INTC + 0x00: {                                                   /* vector = source*4 */
        int n = intc_best(e);
        if (n < 0) return 0;
        e->pending &= ~(1ull << n);
        if (e->n_in_service < 32) e->in_service[e->n_in_service++] = n;
        e->delivered[n]++;
        return (uint32_t)n * 4;
    }
    case INTC + 0x04:
        return (v & ~7u) | (e->n_in_service ? (intc_cfg(e, e->in_service[e->n_in_service - 1]) & 7) : 7);
    case INTC + 0x1C: return 0;
    /* display engine (driver 0x1E): NXP-style interrupt status at 0xFE0 (ISR 0x205A45FC: bit 1 =
     * job done -> callback 0x65; cleared by writing the bits to 0xFE8) */
    case 0x50220FE0: return e->de_status;
    case 0x502A0010: return e->dma_status;
    /* secondary interrupt controller (driver 0x21; ISR 0x205A4A68 on IRQ 10 and 5): pending lines at
     * +0x00 (IRQ 10) / +0x0C (IRQ 5), ANDed with +0x18 (read as all enabled); each set bit k is
     * dispatched to handler 32+k (display engine = line 3, command DMA = line 8). */
    case 0x50290000: case 0x5029000C: return e->sub_pending;
    case 0x50290018: return 0xFFFFFFFFu;    /* command DMA (driver 0x22) status: bit 0 = done (ISR 0x20149560) */
    }
    for (int i = 0; i < 2; i++) {
        i2c_bus *b = &e->i2c[i];
        if (a == b->base) {
            if (!b->rx_len) return 0;
            uint8_t x = b->rx[b->rx_head]; b->rx_head = (b->rx_head + 1) % 64; b->rx_len--;
            return x;
        }
        if (a == b->base + 4) return i2c_status(b);
    }
    return v;
}

static void dev_write(t369 *e, uint32_t a, uint32_t v) {
    if (a == 0x50403000 || a == 0x50404000) {                             /* UART data */
        int u = a == 0x50404000;
        if (stored(e, a + 0x0C) & 0x80) return;                           /* DLAB: divisor */
        char *q = realloc(e->uart[u], e->nuart[u] + 2);
        if (q) { e->uart[u] = q; q[e->nuart[u]++] = (char)v; q[e->nuart[u]] = 0; }
        return;
    }
    if (a == INTC + 0x08) { if ((v & 0x80) && e->n_in_service) e->n_in_service--; return; }
    if (a == 0x5050501C) { e->dsp_irq &= v; return; }                     /* write 0 to clear */
    if (a == 0x50505018) { e->dsp_st &= v; return; }
    /* DSP time report (command 0x2003, sent by the audio port's position query 0x206995B4 after
     * doorbell bit 4): the DSP answers with its 20 ms frame counter (u16 at 0x60000900) and the
     * position inside the frame in 1/8 ms (high byte of 0x60000654). The port turns the difference
     * between two reports into "milliseconds played" (0x2069973C), which the MP3 player uses to
     * decide how far ahead to decode. With frozen counters the played time hardly moved, so the
     * player only refilled after the buffer ran dry: ringtones played ~25% long, full of gaps. */
    if (a == 0x60100008 && v == 0x2003) {
        uint64_t t8 = (uint64_t)((double)e->clock * 8000.0 / T369_CLOCK_HZ);      /* 1/8 ms */
        uint16_t frame = (uint16_t)(t8 / 160), sub = 0;
        uc_mem_read(e->uc, 0x60000654, &sub, 2);
        sub = (uint16_t)((sub & 0xFF) | (uint16_t)(t8 % 160) << 8);
        uc_mem_write(e->uc, 0x60000900, &frame, 2);
        uc_mem_write(e->uc, 0x60000654, &sub, 2);
        set_stored(e, a, v);
        return;
    }
    /* ARM-to-DSP doorbells: the emulated DSP takes each request at once (reads back 0). Bit 10 of
     * 0x50505000 = "audio buffer queued": interrupt when the ring position reaches [0x60000838]. */
    if (a == 0x50505000 || a == 0x5050500C) {
        if (a == 0x50505000 && (v & 0x400)) {
            uc_mem_read(e->uc, AUD_TARGET, &e->aud_target, 4);
            if (e->aud_size) e->aud_target %= e->aud_size;
            e->aud_armed = true;
        }
        set_stored(e, a, 0);
        return;
    }
    /* Frame completion: without these interrupts every frame ended by a watchdog timeout
     * (timer 0x7E7E00) followed by a 1.25 s panel re-initialisation. */
    if (a == 0x50290004 || a == 0x50290010) { e->sub_pending &= ~v; return; }    /* acknowledge lines */
    if (a == 0x50220000 && (v & 1)) { e->de_due = e->clock + 2000; return; }        /* engine start */
    if (a == 0x50220FE8) { e->de_status &= ~v; return; }                            /* clear status */
    if (a == 0x502A0000 && (v & 2)) { e->dma_status = 0; e->dma_due = e->clock + 1000; return; }  /* DMA start */
    if (a == 0x50503000) {                                                /* DSP reset line */
        uint32_t prev = e->dsp_reset_level;
        e->dsp_reset_level = v & 4;
        if (!prev && (v & 4)) {
            uint32_t booted = 0x0000D5B0;                                 /* stand-in DSP reply */
            uc_mem_write(e->uc, 0x60000000, &booted, 4);
            e->dsp_boots++;
        }
        return;
    }
    for (int i = 0; i < 2; i++) {
        i2c_bus *b = &e->i2c[i];
        if (a == b->base) { i2c_tx(b, v); return; }
        if (a == b->base + 4) { if (v & 1) b->tdi = false; if (v & 4) b->nai = false; return; }
        if (a == b->base + 8 && (v & 0x100)) {                            /* I2C reset */
            b->rx_len = 0; b->active = NULL; b->active_set = false; b->tdi = b->nai = false;
            set_stored(e, a, v & ~0x100u);
            return;
        }
    }
}

/* ------------------------------------------- OneNAND ---------------------------------------
 * Samsung OneNAND, 1 Gbit: 1024 blocks x 64 pages x (2 KB main + 64 B spare), starts erased.
 * Byte offsets from 0x44000000: 0x0000 BootRAM (2 sectors), 0x0400 DataRAM0, 0x0C00 DataRAM1
 * (4 sectors of 512 B each); spare RAM 0x10000 (Boot), 0x10020 (Data0), 0x10060 (Data1),
 * 16 B per sector; registers at 0x1E000 + 2 * (reg - 0xF000). */
#define NAND_BASE   0x44000000u
#define NAND_END    0x44020000u
#define NAND_BLOCKS 1024u
#define NAND_PAGES  64u
#define NAND_PAGESZ 2048u
#define NAND_SPARESZ 64u

static void nand_buf_sector(uint32_t bsa, uint32_t i, uint32_t *main_off, uint32_t *spare_off) {
    uint32_t s = (bsa & 3) + i;               /* sector index within the chosen buffer */
    if (bsa >= 0xC)      { *main_off = 0x0C00 + (s & 3) * 0x200; *spare_off = 0x60 + (s & 3) * 0x10; }
    else if (bsa >= 0x8) { *main_off = 0x0400 + (s & 3) * 0x200; *spare_off = 0x20 + (s & 3) * 0x10; }
    else                 { *main_off = 0x0000 + (s & 1) * 0x200; *spare_off = 0x00 + (s & 1) * 0x10; }
}

static void nand_command(t369 *e, uint16_t cmd) {
    uint16_t *r = e->nreg;
    uint32_t block = r[0x100] & 0x3FF, page = (r[0x107] >> 2) & 0x3F, fsa = r[0x107] & 3;
    uint32_t bsa = (r[0x200] >> 8) & 0xF, bsc = r[0x200] & 3; if (!bsc) bsc = 4;
    uint16_t done = 0x8000;
    e->nand_cmds[cmd & 0xFF]++;
    if (block >= NAND_BLOCKS) block %= NAND_BLOCKS;
    uint64_t pg = (uint64_t)block * NAND_PAGES + page;
    switch (cmd) {
    case 0x0000: case 0x0013:                                   /* load data (+spare) / load spare */
        for (uint32_t i = 0; i < bsc; i++) {
            uint32_t mo, so, sec = (fsa + i) & 3;
            nand_buf_sector(bsa, i, &mo, &so);
            if (cmd == 0x0000) memcpy(e->nbuf_main + mo, e->nand_main + pg * NAND_PAGESZ + sec * 512, 512);
            memcpy(e->nbuf_spare + so, e->nand_spare + pg * NAND_SPARESZ + sec * 16, 16);
        }
        done |= 0x80;
        break;
    case 0x0080: case 0x001A:                                   /* program data (+spare) / spare */
        for (uint32_t i = 0; i < bsc; i++) {
            uint32_t mo, so, sec = (fsa + i) & 3;
            nand_buf_sector(bsa, i, &mo, &so);
            if (cmd == 0x0080) {
                uint8_t *dst = e->nand_main + pg * NAND_PAGESZ + sec * 512;
                for (int k = 0; k < 512; k++) dst[k] &= e->nbuf_main[mo + k];   /* NAND: 1 -> 0 only */
            }
            uint8_t *sp = e->nand_spare + pg * NAND_SPARESZ + sec * 16;
            for (int k = 0; k < 16; k++) sp[k] &= e->nbuf_spare[so + k];
        }
        done |= 0x40;
        break;
    case 0x0094: case 0x0095:                                   /* block erase */
        memset(e->nand_main + (uint64_t)block * NAND_PAGES * NAND_PAGESZ, 0xFF, NAND_PAGES * NAND_PAGESZ);
        memset(e->nand_spare + (uint64_t)block * NAND_PAGES * NAND_SPARESZ, 0xFF, NAND_PAGES * NAND_SPARESZ);
        done |= 0x20;
        break;
    case 0x00F0: case 0x00F3:                                   /* reset NAND core / OneNAND */
        done |= 0x10;
        break;
    default:                                                    /* lock/unlock, erase verify, OTP... */
        break;
    }
    r[0x240] = 0;                                               /* controller status: idle, no error */
    r[0x241] = done;                                            /* interrupt status */
}

static uint32_t nand_read(t369 *e, uint32_t off, unsigned size) {
    uint32_t v = 0;
    if (off < sizeof e->nbuf_main) { memcpy(&v, e->nbuf_main + off, size <= 4 ? size : 4); return v; }
    if (off >= 0x10000 && off < 0x10000 + sizeof e->nbuf_spare) { memcpy(&v, e->nbuf_spare + off - 0x10000, size); return v; }
    if (off >= 0x1E000) {
        uint32_t idx = (off - 0x1E000) / 2;
        v = e->nreg[idx & 0xFFF];
        if (size == 4) v |= (uint32_t)e->nreg[(idx + 1) & 0xFFF] << 16;
        return v;
    }
    return 0xFFFFFFFFu;
}

static void nand_write(t369 *e, uint32_t off, unsigned size, uint32_t v) {
    if (off < sizeof e->nbuf_main) { memcpy(e->nbuf_main + off, &v, size); return; }
    if (off >= 0x10000 && off < 0x10000 + sizeof e->nbuf_spare) { memcpy(e->nbuf_spare + off - 0x10000, &v, size); return; }
    if (off >= 0x1E000) {
        uint32_t idx = (off - 0x1E000) / 2;
        uint16_t lo = (uint16_t)v;
        switch (idx) {
        case 0x000: case 0x001: case 0x002: case 0x003: case 0x004: case 0x005: case 0x006:
            break;                                              /* ID / geometry registers: read-only */
        case 0x220: e->nreg[idx] = lo; nand_command(e, lo); break;
        default: e->nreg[idx & 0xFFF] = lo;
        }
        if (size == 4 && idx + 1 != 0x220) e->nreg[(idx + 1) & 0xFFF] = (uint16_t)(v >> 16);
    }
}

static void nand_init(t369 *e) {
    memset(e->nand_main, 0xFF, (size_t)NAND_BLOCKS * NAND_PAGES * NAND_PAGESZ);
    memset(e->nand_spare, 0xFF, (size_t)NAND_BLOCKS * NAND_PAGES * NAND_SPARESZ);
    memset(e->nbuf_main, 0xFF, sizeof e->nbuf_main);
    memset(e->nbuf_spare, 0xFF, sizeof e->nbuf_spare);
    e->nreg[0x000] = 0x00EC;      /* manufacturer: Samsung */
    e->nreg[0x001] = 0x0030;      /* device: 1 Gbit (density 3), 1.8 V */
    e->nreg[0x002] = 0x0013;      /* version */
    e->nreg[0x003] = 0x0800;      /* data buffer size (bytes) */
    e->nreg[0x004] = 0x0200;      /* boot buffer size */
    e->nreg[0x005] = 0x0201;      /* 2 data buffers, 1 boot buffer */
    e->nreg[0x006] = 0x0000;      /* technology: SLC */
    e->nreg[0x24E] = 0x0004;      /* write protection status: unlocked */
    e->nreg[0x241] = 0x8000;      /* interrupt status: ready */
}

static uint64_t mmio_read(uc_engine *uc, uint64_t offset, unsigned size, void *ud) {
    (void)uc;
    periph_page *p = ud;
    t369 *e = p->emu;
    /* Only reads of the interrupt controller (vector read = acknowledge) and of the I2C data
     * registers (receive FIFO pops) change interrupt state; the rest (13 M timer counter reads in
     * a game session) need not throw away the cached interrupt line. */
    if (p->base == INTC || p->base == e->i2c[0].base || p->base == e->i2c[1].base) e->irq_valid = false;
    uint32_t off = (uint32_t)offset, a = p->base + off;
    uint32_t v = (a >= NAND_BASE && a < NAND_END) ? nand_read(e, a - NAND_BASE, size) : dev_read(e, a, stored(e, a));
    note(e, p, off, 'r', size, v);
    return size >= 4 ? v : (v & ((1u << (8 * size)) - 1));
}
static void mmio_write(uc_engine *uc, uint64_t offset, unsigned size, uint64_t value, void *ud) {
    (void)uc;
    periph_page *p = ud;
    t369 *e = p->emu;
    e->irq_valid = false;
    uint32_t off = (uint32_t)offset, a = p->base + off;
    set_stored(e, a, (uint32_t)value);
    note(e, p, off, 'w', size, (uint32_t)value);
    if (a >= NAND_BASE && a < NAND_END) nand_write(e, a - NAND_BASE, size, (uint32_t)value);
    else dev_write(e, a, (uint32_t)value);
}
static periph_page *map_mmio_page(t369 *e, uint32_t addr) {
    uint32_t base = addr & ~(PAGE - 1);
    periph_page *p = find_page(e, base);
    if (p || e->npages >= MAX_PAGES) return p;
    p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->emu = e; p->base = base;
    if (uc_mmio_map(e->uc, base, PAGE, mmio_read, p, mmio_write, p) != UC_ERR_OK) { free(p); return NULL; }
    e->pages[e->npages++] = p;
    return p;
}

/* ------------------------------------------- NOR flash ------------------------------------- */
static void nor_on_read(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t value, void *ud);
static void nor_arm_read_hook(t369 *e) {
    if (e->read_hook_on) return;
    uc_hook_add(e->uc, &e->read_hooks[0], UC_HOOK_MEM_READ, nor_on_read, e, 0x8000, FLASH_SIZE - 1);
    uc_hook_add(e->uc, &e->read_hooks[1], UC_HOOK_MEM_READ, nor_on_read, e, FLASH_BASE, FLASH_BASE + FLASH_SIZE - 1);
    e->read_hook_on = true;
}
static void nor_drop_restore(t369 *e, uint32_t addr, int size) {
    int k = 0;
    for (int i = 0; i < e->nrestore; i++) {
        uint32_t a = e->restore[i].addr; int n = e->restore[i].size;
        if (a + n <= addr || a >= addr + (uint32_t)size) e->restore[k++] = e->restore[i];
    }
    e->nrestore = k;
}
static void nor_push_cycle(t369 *e, uint16_t v) {
    if (e->ncycle == 6) { memmove(e->cycle, e->cycle + 1, 5 * sizeof e->cycle[0]); e->ncycle = 5; }
    e->cycle[e->ncycle++] = v;
}
static bool nor_seq(t369 *e, const uint16_t *want, int n) {   /* last n cycles BEFORE the current one */
    if (e->ncycle < n + 1) return false;
    for (int i = 0; i < n; i++) if (e->cycle[e->ncycle - 1 - n + i] != want[i]) return false;
    return true;
}
static void nor_on_write(uc_engine *uc, uc_mem_type t, uint64_t addr64, int size, int64_t value, void *ud) {
    (void)t;
    t369 *e = ud;
    uint32_t addr = (uint32_t)addr64, off = addr - FLASH_BASE;
    uint16_t v = (uint16_t)value;
    if (e->program_next) { e->program_next = false; e->programs++; nor_drop_restore(e, addr, size); return; }
    if (e->buffer_left) { e->buffer_left--; nor_drop_restore(e, addr, size); return; }
    if (e->nrestore < 64 && size <= 8) {
        e->restore[e->nrestore].addr = addr; e->restore[e->nrestore].size = size;
        uc_mem_read(uc, addr, e->restore[e->nrestore].old, size);
        e->nrestore++;
    }
    if (e->buffer_count_next) { e->buffer_count_next = false; e->buffer_left = v + 1u; nor_arm_read_hook(e); return; }
    if (v == 0x25 && e->ncycle >= 2 && e->cycle[e->ncycle - 2] == 0xAA && e->cycle[e->ncycle - 1] == 0x55) {
        e->buffer_count_next = true; e->cmd_buffer++; e->ncycle = 0; nor_arm_read_hook(e); return;
    }
    if (v == 0x29) { e->programs++; e->ncycle = 0; nor_arm_read_hook(e); return; }
    nor_push_cycle(e, v);
    static const uint16_t unlock2[2] = {0xAA, 0x55}, erase5[5] = {0xAA, 0x55, 0x80, 0xAA, 0x55};
    if (v == 0xF0 || v == 0xFF) e->ncycle = 0;
    else if (v == 0xA0 && nor_seq(e, unlock2, 2)) e->program_next = true;
    else if (v == 0x30 && nor_seq(e, erase5, 5)) {
        if (e->nerase < 32) e->pending_erase[e->nerase++] = off & ~(0x20000u - 1);
        e->cmd_erase++; e->ncycle = 0;
    } else if (v == 0x10 && nor_seq(e, erase5, 5)) e->ncycle = 0;
    else e->cmd_other++;
    nor_arm_read_hook(e);
}
/* The flash is mapped read-only straight onto e->flash, so a trapped write is stored in that buffer
 * directly (Unicorn won't write a read-only region, and calling it from inside its store path
 * crashes). Restores and erases in the command model use the buffer the same way. */
static void mark_flash(t369 *e, uint32_t off, uint32_t len) {         /* for t369_save_state */
    if (!len || off >= FLASH_SIZE) return;
    if (len > FLASH_SIZE - off) len = FLASH_SIZE - off;
    for (uint32_t c = off / 4096; c <= (off + len - 1) / 4096; c++) e->flash_dirty[c] = 1;
    e->storage_writes++;
}
static void flash_store(t369 *e, uint32_t addr, const void *src, int size) {
    uint32_t off = addr - FLASH_BASE;
    if (addr >= FLASH_BASE && off + (uint32_t)size <= FLASH_SIZE) { memcpy(e->flash + off, src, (size_t)size); mark_flash(e, off, (uint32_t)size); }
    else uc_mem_write(e->uc, addr, src, (size_t)size);
}
static bool nor_on_write_prot(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t value, void *ud) {
    t369 *e = ud;
    nor_on_write(uc, t, addr, size, value, ud);     /* records the old bytes for the command model */
    flash_store(e, (uint32_t)addr, &value, size);
    return true;
}
static void nor_on_read(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t value, void *ud) {
    (void)t; (void)addr; (void)size; (void)value;
    t369 *e = ud;
    for (int i = e->nrestore - 1; i >= 0; i--) flash_store(e, e->restore[i].addr, e->restore[i].old, e->restore[i].size);
    e->nrestore = 0;
    for (int i = 0; i < e->nerase; i++) { memset(e->flash + e->pending_erase[i], 0xFF, 0x20000); mark_flash(e, e->pending_erase[i], 0x20000); e->erases++; }
    e->nerase = 0;
    if (!e->program_next && e->read_hook_on) {
        uc_hook_del(uc, e->read_hooks[0]); uc_hook_del(uc, e->read_hooks[1]);
        e->read_hook_on = false;
    }
}

/* ---------------------------------- CP15 emulation, TCM ----------------------------------- */
static uint32_t sctlr(t369 *e) {
    uc_arm_cp_reg r = {15, 0, 0, 1, 0, 0, 0, 0};
    uc_reg_read(e->uc, UC_ARM_REG_CP_REG, &r);
    return (uint32_t)r.val;
}
static void map_tcm(t369 *e, uint32_t val) {
    uint32_t code = (val >> 1) & 0x1F;
    if (code < 3) return;
    uint32_t base = val & 0xFFFFF000u, size = 0x1000u << (code - 3);
    for (uint32_t pg = base; pg < base + size; pg += PAGE) {
        if (find_page(e, pg)) continue;
        bool done = false;
        for (int i = 0; i < e->ntcm; i++) if (e->tcm_pages[i] == pg) done = true;
        if (done) continue;
        if (uc_mem_map(e->uc, pg, PAGE, UC_PROT_ALL) == UC_ERR_OK && e->ntcm < 64) e->tcm_pages[e->ntcm++] = pg;
    }
}
static void hook_cp15_site(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)size;
    t369 *e = ud;
    uint32_t a = (uint32_t)addr, a2 = a >= FLASH_BASE ? a - FLASH_BASE : a + FLASH_BASE;
    for (int i = 0; i < e->ncp15; i++)
        if (e->cp15_sites[i].addr == a || e->cp15_sites[i].addr == a2) {
            wreg(e, RD_REGS[e->cp15_sites[i].rd], TCM_SIZE_REG); wreg(e, UC_ARM_REG_PC, a + 4); return;
        }
    for (int i = 0; i < e->ntcmsites; i++)
        if (e->tcm_sites[i].addr == a || e->tcm_sites[i].addr == a2) {
            int w = e->tcm_sites[i].which, rd = e->tcm_sites[i].rd;
            if (e->tcm_sites[i].is_read) wreg(e, RD_REGS[rd], e->tcm_regions[w]);
            else { e->tcm_regions[w] = rreg(e, RD_REGS[rd]); map_tcm(e, e->tcm_regions[w]); }
            wreg(e, UC_ARM_REG_PC, a + 4);
            return;
        }
    (void)uc;
}
static void scan_cp15(t369 *e) {
    struct { uint32_t file_base, len; } imgs[2] = {{0, e->boot_len}, {MAIN_OFFSET, e->main_len}};
    for (int k = 0; k < 2; k++) {
        uint32_t guest = k == 0 ? 0 : FLASH_BASE + MAIN_OFFSET;
        for (uint32_t off = 0; off + 4 <= imgs[k].len; off += 4) {
            uint32_t w; memcpy(&w, e->flash + imgs[k].file_base + off, 4);
            int rd = (w >> 12) & 0xF;
            if (rd > 12) continue;
            if ((w & 0xFFFF0FFFu) == 0xEE100F50u && e->ncp15 < 16) {          /* mrc c0,c0,2 */
                e->cp15_sites[e->ncp15].addr = guest + off; e->cp15_sites[e->ncp15++].rd = rd;
            } else if ((w & 0xFFEF0FDFu) == 0xEE090F11u && e->ntcmsites < 32) {  /* mcr/mrc c9,c1,{0,1} */
                e->tcm_sites[e->ntcmsites].addr = guest + off; e->tcm_sites[e->ntcmsites].rd = rd;
                e->tcm_sites[e->ntcmsites].which = (w >> 5) & 1;
                e->tcm_sites[e->ntcmsites++].is_read = (w & 0x00100000u) != 0;
            } else continue;
            uc_hook h;
            uint32_t a = guest + off, a2 = a >= FLASH_BASE ? a - FLASH_BASE : a + FLASH_BASE;
            uc_hook_add(e->uc, &h, UC_HOOK_CODE, hook_cp15_site, e, a, a + 3);
            uc_hook_add(e->uc, &h, UC_HOOK_CODE, hook_cp15_site, e, a2, a2 + 3);
        }
    }
}

/* -------------------------------------- exceptions, semihosting --------------------------- */
static void take_exception(t369 *e, uint32_t vector, uint32_t mode, uint32_t ret) {
    uint32_t cpsr = rreg(e, UC_ARM_REG_CPSR);
    uint32_t base = (sctlr(e) & (1u << 13)) ? 0xFFFF0000u : 0;
    wreg(e, UC_ARM_REG_CPSR, (cpsr & ~0x3Fu) | mode | 0x80);
    wreg(e, UC_ARM_REG_SPSR, cpsr);
    wreg(e, UC_ARM_REG_LR, ret);
    wreg(e, UC_ARM_REG_PC, base + vector);
}
static uint32_t rd32(t369 *e, uint32_t a) { uint32_t v = 0; uc_mem_read(e->uc, a, &v, 4); return v; }
static void semihost(t369 *e) {
    uint32_t op = rreg(e, UC_ARM_REG_R0), arg = rreg(e, UC_ARM_REG_R1), ret = 0;
    if (op < 32) e->semihost[op]++;
    switch (op) {
    case 0x15: { uint32_t buf = rd32(e, arg), z = 0; uc_mem_write(e->uc, buf, "", 1); uc_mem_write(e->uc, arg + 4, &z, 4); break; }
    case 0x16: { uint32_t blk = rd32(e, arg); uint8_t z[16] = {0}; uc_mem_write(e->uc, blk, z, 16); break; }
    case 0x18: uc_emu_stop(e->uc); snprintf(e->stop_buf, sizeof e->stop_buf, "semihosting exit (%#x)", arg); e->stop_reason = e->stop_buf; break;
    case 0x01: { uint32_t name = rd32(e, arg), len = rd32(e, arg + 8); char s[16] = {0};
                 uc_mem_read(e->uc, name, s, len < 15 ? len : 15); ret = strcmp(s, ":tt") == 0 ? 1 : 0xFFFFFFFFu; break; }
    case 0x05: { uint32_t buf = rd32(e, arg + 4), len = rd32(e, arg + 8); char tmp[256];
                 uint32_t n = len < 255 ? len : 255; uc_mem_read(e->uc, buf, tmp, n);
                 for (uint32_t i = 0; i < n && e->nconsole + 1 < sizeof e->console; i++) e->console[e->nconsole++] = tmp[i];
                 ret = 0; break; }
    case 0x06: ret = rd32(e, arg + 8); break;
    case 0x09: ret = 1; break;
    case 0x02: case 0x0A: case 0x0C: case 0x13: ret = 0; break;
    case 0x10: ret = (uint32_t)(e->clock / 1000000); break;
    case 0x11: ret = 1262304000u; break;
    default: ret = 0xFFFFFFFFu;
    }
    wreg(e, UC_ARM_REG_R0, ret);
}
static void on_intr(uc_engine *uc, uint32_t intno, void *ud) {
    t369 *e = ud;
    uint32_t pc = pc_of(e);
    if (intno == 2) {
        bool thumb = rreg(e, UC_ARM_REG_CPSR) & 0x20, sh;
        if (thumb) { uint16_t i = 0; uc_mem_read(uc, pc - 2, &i, 2); sh = (i & 0xFF) == 0xAB; }
        else { uint32_t i = 0; uc_mem_read(uc, pc - 4, &i, 4); sh = (i & 0xFFFFFF) == 0x123456; }
        if (sh) { semihost(e); return; }
        e->swis++;
        take_exception(e, 0x08, 0x13, pc);
        return;
    }
    uc_emu_stop(uc);
    snprintf(e->stop_buf, sizeof e->stop_buf, "cpu exception %u at %08x", intno, pc);
    e->stop_reason = e->stop_buf;
}

/* Skipped functions: return immediately with r0 = 0. Default list documents each shortcut. */
/* (The DSP boot, 0x202C0778, used to be skipped here; see on_dsp_boot.) */
static const struct { uint32_t addr; const char *why; } DEFAULT_SKIPS[] = {{0, NULL}};
static void on_skip(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size; (void)uc;
    t369 *e = ud;
    wreg(e, UC_ARM_REG_R0, 0);
    wreg(e, UC_ARM_REG_PC, rreg(e, UC_ARM_REG_LR));
}
/* ---- XSR STL replacement: the firmware's TFS4 file system reads drive /a/ through XSR's sector
 * translation layer (STL) on the OneNAND. Instead of emulating XSR's on-flash format, these STL
 * entry points are answered from a plain FAT image (tools/make_fat.py), so TFS4's own FAT code
 * reads the phone's real files. Signatures (from the TFS4 block-driver wrappers at 0x205FAxxx):
 *   STL_Init(vol)                               0x205D0DA0
 *   STL_Open(vol, part, info*)  info+0 = sectors 0x205D0E14
 *   STL_Close(vol, part)                        0x205D0C0C
 *   STL_Read(vol, part, lsn, n, [sp] buf)       0x205D10A4
 *   STL_Write(vol, part, lsn, n, [sp] buf)      0x205D1214
 *   STL_Delete(vol, part, lsn, n)               0x205D0CE4   (all return 0 = ok)  */
enum { STL_INIT = 0x205D0DA0, STL_OPEN = 0x205D0E14, STL_CLOSE = 0x205D0C0C, STL_READ = 0x205D10A4,
       STL_WRITE = 0x205D1214, STL_DELETE = 0x205D0CE4, STL_ERR = 0x80010000u };
static void stl_return(t369 *e, uint32_t r0) {
    wreg(e, UC_ARM_REG_R0, r0);
    wreg(e, UC_ARM_REG_PC, rreg(e, UC_ARM_REG_LR));
}
static void on_stl(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)size;
    t369 *e = ud;
    uint32_t r1 = rreg(e, UC_ARM_REG_R1), r2 = rreg(e, UC_ARM_REG_R2), r3 = rreg(e, UC_ARM_REG_R3);
    uint32_t sp = rreg(e, UC_ARM_REG_SP);
    bool ours = rreg(e, UC_ARM_REG_R0) == 0 && r1 == 8;
    switch ((uint32_t)addr) {
    case STL_INIT: stl_return(e, 0); return;
    case STL_OPEN:
        if (!ours) { stl_return(e, STL_ERR); return; }
        uc_mem_write(uc, r2, &e->disk_sectors, 4);
        e->disk_opens++;
        stl_return(e, 0); return;
    case STL_CLOSE: case STL_DELETE: stl_return(e, 0); return;
    case STL_READ: case STL_WRITE: {
        uint32_t buf = 0;
        uc_mem_read(uc, sp, &buf, 4);
        if (!ours || (uint64_t)r2 + r3 > e->disk_sectors) { stl_return(e, STL_ERR); return; }
        uint8_t *p = e->disk + (size_t)r2 * 512;
        if (addr == STL_READ) { uc_mem_write(uc, buf, p, (size_t)r3 * 512); e->disk_reads += r3; }
        else {
            uc_mem_read(uc, buf, p, (size_t)r3 * 512); e->disk_writes += r3;
            if (r3) for (uint32_t c = r2 / 8; c <= (r2 + r3 - 1) / 8; c++) e->disk_dirty[c] = 1;   /* 4 KB chunks */
            e->storage_writes++;
        }
        stl_return(e, 0); return;
    }
    }
}
static uint32_t fnv1a(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}
/* ---- saved phone state. Everything the phone keeps between power-ups (settings, themes, call
 * logs, files) lives in two places: the NOR flash (its own small file systems / NV data) and drive
 * /a/ (the FAT image). A save file holds just the 4 KB chunks of both that changed since the
 * firmware and image were loaded: header "T369SAVE", version, firmware id, disk image id, disk
 * sectors, chunk count; then per chunk u8 kind (0 = flash, 1 = disk), 3 pad bytes, u32 index,
 * 4096 bytes; then "END!". Loading checks the ids, so a save is only applied to the same firmware
 * and image. */
enum { SAVE_CHUNK = 4096, SAVE_VERSION = 1 };
bool t369_save_state(t369 *e, const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    uint32_t nflash = FLASH_SIZE / SAVE_CHUNK, ndisk = e->disk ? (e->disk_sectors + 7) / 8 : 0, n = 0;
    for (uint32_t i = 0; i < nflash; i++) n += e->flash_dirty[i];
    for (uint32_t i = 0; i < ndisk; i++) n += e->disk_dirty[i];
    uint32_t hdr[6] = {SAVE_VERSION, e->fw_id, e->disk_id, e->disk ? e->disk_sectors : 0, n, 0};
    bool ok = fwrite("T369SAVE", 1, 8, f) == 8 && fwrite(hdr, 4, 5, f) == 5;
    for (int kind = 0; kind < 2 && ok; kind++) {
        uint32_t count = kind ? ndisk : nflash;
        for (uint32_t i = 0; i < count && ok; i++) {
            if (!(kind ? e->disk_dirty[i] : e->flash_dirty[i])) continue;
            uint8_t head[8] = {(uint8_t)kind, 0, 0, 0};
            memcpy(head + 4, &i, 4);
            uint8_t chunk[SAVE_CHUNK];
            const uint8_t *src = kind ? e->disk + (size_t)i * SAVE_CHUNK : e->flash + (size_t)i * SAVE_CHUNK;
            size_t len = SAVE_CHUNK;
            if (kind && ((size_t)i + 1) * SAVE_CHUNK > (size_t)e->disk_sectors * 512) {   /* image tail */
                memset(chunk, 0, sizeof chunk); len = (size_t)e->disk_sectors * 512 - (size_t)i * SAVE_CHUNK;
                memcpy(chunk, src, len); src = chunk;
            }
            ok = fwrite(head, 1, 8, f) == 8 && fwrite(src, 1, SAVE_CHUNK, f) == SAVE_CHUNK;
        }
    }
    ok = ok && fwrite("END!", 1, 4, f) == 4;
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp); return false; }
    remove(path);                                          /* Windows rename won't replace */
    return rename(tmp, path) == 0;
}
int t369_load_state(t369 *e, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;                                      /* no save yet */
    fseek(f, 0, SEEK_END); long size = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = size > 32 ? malloc((size_t)size) : NULL;
    bool rd = b && fread(b, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!rd) { free(b); return -1; }
    uint32_t hdr[5]; memcpy(hdr, b + 8, sizeof hdr);
    size_t need = 8 + 20 + (size_t)hdr[4] * (8 + SAVE_CHUNK) + 4;
    if (memcmp(b, "T369SAVE", 8) || hdr[0] != SAVE_VERSION || (size_t)size != need || memcmp(b + need - 4, "END!", 4) ||
        hdr[1] != e->fw_id || hdr[2] != e->disk_id || hdr[3] != (e->disk ? e->disk_sectors : 0)) { free(b); return -1; }
    const uint8_t *p = b + 28;
    for (uint32_t k = 0; k < hdr[4]; k++, p += 8 + SAVE_CHUNK) {     /* validate before touching anything */
        uint32_t i; memcpy(&i, p + 4, 4);
        if (p[0] > 1 || (p[0] == 0 && i >= FLASH_SIZE / SAVE_CHUNK) || (p[0] == 1 && i >= (e->disk_sectors + 7) / 8)) { free(b); return -1; }
    }
    p = b + 28;
    for (uint32_t k = 0; k < hdr[4]; k++, p += 8 + SAVE_CHUNK) {
        uint32_t i; memcpy(&i, p + 4, 4);
        if (p[0] == 0) { memcpy(e->flash + (size_t)i * SAVE_CHUNK, p + 8, SAVE_CHUNK); e->flash_dirty[i] = 1; }
        else {
            size_t len = SAVE_CHUNK, end = (size_t)e->disk_sectors * 512;
            if ((size_t)i * SAVE_CHUNK + len > end) len = end - (size_t)i * SAVE_CHUNK;
            memcpy(e->disk + (size_t)i * SAVE_CHUNK, p + 8, len); e->disk_dirty[i] = 1;
        }
    }
    free(b);
    return 1;
}
uint64_t t369_storage_writes(const t369 *e) { return e->storage_writes; }
bool t369_set_disk_image(t369 *e, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc((size_t)n);
    if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); fclose(f); return false; }
    fclose(f);
    uint8_t *dirty = calloc((size_t)n / 4096 + 1, 1);
    if (!dirty) { free(d); return false; }
    free(e->disk); free(e->disk_dirty);
    e->disk = d; e->disk_sectors = (uint32_t)(n / 512); e->disk_dirty = dirty;
    e->disk_id = fnv1a(d, n < 0x100000 ? (size_t)n : 0x100000) ^ (uint32_t)n;   /* identifies the image for saves */
    static const uint32_t fns[] = {STL_INIT, STL_OPEN, STL_CLOSE, STL_READ, STL_WRITE, STL_DELETE};
    for (size_t i = 0; i < sizeof fns / sizeof fns[0]; i++) {
        uc_hook h;
        uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_stl, e, fns[i], fns[i] + 1);
    }
    return true;
}
/* ---- write watch (diagnostics): log every CPU write that touches [lo, hi) ---- */
typedef struct { uint64_t clock; uint32_t pc, addr, val; int size; } watch_rec;
static watch_rec g_watch[2048]; static size_t g_nwatch;
static void on_watch(uc_engine *uc, uc_mem_type type, uint64_t addr, int size, int64_t value, void *ud) {
    (void)uc; (void)type;
    t369 *e = ud;
    if (g_nwatch >= sizeof g_watch / sizeof g_watch[0] || e->clock < e->trace_from) return;   /* --trace-from applies too */
    watch_rec *w = &g_watch[g_nwatch++];
    w->clock = e->clock; w->pc = rreg(e, UC_ARM_REG_PC); w->addr = (uint32_t)addr; w->val = (uint32_t)value; w->size = size;
}
void t369_watch_writes(t369 *e, uint32_t lo, uint32_t hi) {
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_MEM_WRITE, on_watch, e, lo, hi - 1);
}
void t369_print_watch(t369 *e, void *fp) {
    FILE *f = fp; (void)e;
    fprintf(f, "== watched writes (%zu):\n", g_nwatch);
    for (size_t i = 0; i < g_nwatch; i++)
        fprintf(f, "  %10llu pc %08x  [%08x] = %08x (%d bytes)\n", (unsigned long long)g_watch[i].clock, g_watch[i].pc,
                g_watch[i].addr, g_watch[i].val, g_watch[i].size);
}
/* ---- screen: the firmware's main-LCD screen buffer (LCD_SCR_BUFFER in its MCC_LCD_DUMP screen
 * capture code at 0x2016DDC0): 240x320 RGB565, row-major, at a fixed PSRAM address. ---- */
#define SCR_BUFFER 0x30306BF6u
/* The frame that actually goes to the panel: the LCD driver composes the UI and Java layers into
 * this 240x320 RGB565 buffer (right after its state struct at 0x306D47C0); each frame the 2D engine
 * (0x50220000) copies it in 16x16 tiles into on-chip RAM (0x6027xxxx/0x6028xxxx) and the LCD engine
 * (0x50230000) streams the tiles to the S6D04H0 panel. Its address is the source surface of every
 * 2D job (job+0 -> tile -> +8 -> surface descriptor +0). Java games only appear here. */
#define COMPOSED_BUFFER 0x306D47E0u
bool t369_screen(t369 *e, uint16_t *out) {
    uint32_t src = e->frames_composed ? COMPOSED_BUFFER : SCR_BUFFER;   /* before the first frame: boot screens */
    return uc_mem_read(e->uc, src, out, T369_SCREEN_W * T369_SCREEN_H * 2) == UC_ERR_OK;
}
void t369_key(t369 *e, int row, int col, bool down) {
    if (row < 0 || row > 7 || col < 0 || col > 7) return;
    if (down) e->keys[row] |= (uint8_t)(1u << col); else e->keys[row] &= (uint8_t)~(1u << col);
    e->kp_event = true;
    t369_raise_irq(e, 16);
}
/* ---- fake SIM. The SIM access process SAP (process 0x14) sends GSM 11.11 commands to the
 * smart-card driver process SMCPROC (0x11) as TDA_* messages; SMCPROC drives the card interface at
 * 0x50406000 (driver 0x0C, IRQ 30), which isn't emulated. Instead, requests to SMCPROC are caught
 * at the kernel's send function and answered by sim.c; the reply is built and sent by SMCPROC's
 * own reply builders, after its globals are filled in:
 *   TDA_RESET_CARD_REQ 0x1118 (payload +8: voltage class)  -> builder 0x207650F8: TDA_RESET_CARD_CNF,
 *       copies 33 ATR bytes from *[0x30B23C0C]
 *   TDA_REQ_DATA_FROM_CARD_REQ 0x1128 (+8: CLA INS P1 P2 P3)  -> builder 0x20765064:
 *   TDA_SEND_DATA_TO_CARD_REQ  0x1130 (+8: header, +0x10: data)    TDA_ANSWER_FROM_CARD_CNF with
 *       len = [0x30B23BFC] data bytes + SW1 SW2 copied from *[0x30B23C08] (flag [0x30B23BF1] = 1)
 * The request message is freed (0x208537E8) first; a trampoline then enters the builder with the
 * caller's return address, so SAP's send call returns normally. TDA_INIT_REQ still reaches the
 * real SMCPROC, which sets up the buffers and reports the card as present. */
enum { SEND_FN = 0x2085290E, MSG_FREE = 0x208537E8, RESET_BUILDER = 0x207650F8, ANSWER_BUILDER = 0x20765064,
       SIM_TRAMP = 0x6000FF00, PROC_SAP = 0x14, PROC_SMCPROC = 0x11 };
static void on_sim_send(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size;
    t369 *e = ud;
    uint32_t r0 = rreg(e, UC_ARM_REG_R0), r1 = rreg(e, UC_ARM_REG_R1), id = rreg(e, UC_ARM_REG_R2), msg = rreg(e, UC_ARM_REG_R3);
    if (r0 != PROC_SAP || r1 != PROC_SMCPROC || (id != 0x1118 && id != 0x1128 && id != 0x1130)) return;
    uint32_t builder;
    if (id == 0x1118) {
        uint8_t atr[33] = {0}; uint32_t p = 0;
        sim_atr(e->sim, atr, sizeof atr);
        uc_mem_read(uc, 0x30B23C0C, &p, 4);
        if (!p) return;                                         /* SMCPROC not initialised: let it fail */
        uc_mem_write(uc, p, atr, sizeof atr);
        builder = RESET_BUILDER;
    } else {
        uint8_t hdr[5], data[256], out[258]; int n = 0; uint32_t p = 0;
        uc_mem_read(uc, msg + 8, hdr, 5);
        int p3 = hdr[4] ? hdr[4] : 256;
        if (id == 0x1130) uc_mem_read(uc, msg + 0x10, data, (size_t)p3);
        uint16_t sw = sim_command(e->sim, hdr, id == 0x1130 ? data : NULL, out, &n);
        if (e->nsim_log < 64) { memcpy(e->sim_log[e->nsim_log].hdr, hdr, 5); e->sim_log[e->nsim_log++].sw = sw; }
        out[n] = (uint8_t)(sw >> 8); out[n + 1] = (uint8_t)sw;
        uc_mem_read(uc, 0x30B23C08, &p, 4);
        if (!p) return;
        uc_mem_write(uc, p, out, (size_t)n + 2);
        uint16_t len = (uint16_t)n; uint8_t one = 1;
        uc_mem_write(uc, 0x30B23BFC, &len, 2);
        uc_mem_write(uc, 0x30B23BF1, &one, 1);
        builder = ANSWER_BUILDER;
    }
    uint16_t dest = PROC_SAP;                                    /* builders reply to [0x30B23BFA] */
    uc_mem_write(uc, 0x30B23BFA, &dest, 2);
    e->sim_lr = rreg(e, UC_ARM_REG_LR);
    e->sim_builder = builder;
    wreg(e, UC_ARM_REG_R0, msg);                                 /* free(request) ... */
    wreg(e, UC_ARM_REG_LR, SIM_TRAMP | 1);                       /* ... then the trampoline */
    wreg(e, UC_ARM_REG_PC, MSG_FREE | 1);
}
static void on_sim_tramp(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    if (!e->sim_builder) return;
    wreg(e, UC_ARM_REG_LR, e->sim_lr);                           /* builder returns to SAP's caller */
    wreg(e, UC_ARM_REG_PC, e->sim_builder | 1);
    e->sim_builder = 0;
}
void t369_set_sim(t369 *e, bool on) {
    if (!on || e->sim) return;
    e->sim = sim_create();
    static const uint8_t bx_lr[2] = {0x70, 0x47};
    uc_mem_write(e->uc, SIM_TRAMP, bx_lr, 2);
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_sim_send, e, SEND_FN, SEND_FN + 1);
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_sim_tramp, e, SIM_TRAMP, SIM_TRAMP + 1);
}
void t369_print_sim_log(t369 *e, void *fp) {
    FILE *f = fp;
    if (!e->sim) return;
    fprintf(f, "== SIM: %u commands; first %zu:\n", sim_count(e->sim), e->nsim_log);
    for (size_t i = 0; i < e->nsim_log; i++)
        fprintf(f, "  %02X %02X %02X %02X %02X -> %04X%s", e->sim_log[i].hdr[0], e->sim_log[i].hdr[1], e->sim_log[i].hdr[2],
                e->sim_log[i].hdr[3], e->sim_log[i].hdr[4], e->sim_log[i].sw, (i % 4 == 3) ? "\n" : "   ");
    fprintf(f, "\n");
}
void t369_profile_from(t369 *e, uint64_t clock) {
    e->prof_from = clock;
    if (!e->prof) e->prof = calloc(65536, sizeof *e->prof);
}
void t369_print_profile(t369 *e, void *fp) {
    FILE *f = fp;
    if (!e->prof) return;
    uint64_t total = 0;
    for (int i = 0; i < 65536; i++) total += e->prof[i];
    fprintf(f, "== profile from clock %llu: %llu blocks; top 64 KB regions:%c", (unsigned long long)e->prof_from, (unsigned long long)total, 10);
    for (int k = 0; k < 20; k++) {
        int best = -1; uint32_t bv = 0;
        for (int i = 0; i < 65536; i++) if (e->prof[i] > bv) { bv = e->prof[i]; best = i; }
        if (best < 0) break;
        fprintf(f, "  %08x  %5.1f%%  %u%c", (uint32_t)best << 16, total ? 100.0 * bv / (double)total : 0.0, bv, 10);
        e->prof[best] = 0;
    }
}
/* ---- silent audio: the audio driver HAU (process 0x68, task 40) powers the audio hardware via
 * the power chip and then needs the DSP to set up its audio path before it confirms
 * MOBI_HAU_OPEN_REQ. The DSP is only a stand-in, so without help the open never completed: the
 * general audio process GAUDIO and the melody service MEL (blocked since the boot melody) waited
 * forever, and any Java game with sound on froze when it played its first sound.
 * Requests that need the DSP are answered here, at the kernel's send function, by turning the
 * request into HAU's success reply in place (sender 0x68, back to the requester, id + 1); HAU's own
 * success replies are header-only messages (reply builder 0x202A7270). INIT and volume requests
 * still go to the real HAU, which handles them without the DSP. Nothing is heard yet. */
static bool hau_fake(uint32_t id) {
    switch (id) {
    case 0x6800: case 0x6828: case 0x6830: return false;     /* INIT, SET/GET_VOLUME: real HAU */
    default: return (id & 0xFF00) == 0x6800 && (id & 7) == 0;  /* other HAU requests (â€¦0 / â€¦8) */
    }
}
static void on_audio_send(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    uint32_t from = rreg(e, UC_ARM_REG_R0), to = rreg(e, UC_ARM_REG_R1), id = rreg(e, UC_ARM_REG_R2);
    if (to != 0x68 || from == 0x68 || !hau_fake(id)) return;
    wreg(e, UC_ARM_REG_R0, 0x68);
    wreg(e, UC_ARM_REG_R1, from);
    wreg(e, UC_ARM_REG_R2, id + 1);
    e->audio_faked++;
}
void t369_set_fake_audio(t369 *e, bool on) {
    if (!on) return;
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_audio_send, e, SEND_FN, SEND_FN + 1);
}
/* ---- firmware debug log. Most modules print through the trace function 0x204B1768
 * (r0 = module id, r1 = printf format, r2.. = arguments); it is normally disabled
 * (flag [0x30005225] != 1). Formatted here and written with the clock. */
enum { FW_TRACE_FN = 0x204B1768 };
static void read_cstr(t369 *e, uint32_t a, char *out, size_t cap) {
    size_t i = 0;
    for (; i + 1 < cap; i++) { uint8_t c = 0; if (uc_mem_read(e->uc, a + (uint32_t)i, &c, 1) != UC_ERR_OK || !c) break; out[i] = (char)c; }
    out[i] = 0;
}
static void fw_format(t369 *e, const char *fmt, uint32_t r2, uint32_t r3, uint32_t sp, char *out, size_t cap) {
    uint32_t regs[2] = {r2, r3}; int argi = 0; size_t n = 0;
    for (const char *p = fmt; *p && n + 1 < cap; p++) {
        if (*p != '%') { out[n++] = *p; continue; }
        char spec[16]; size_t k = 0; spec[k++] = '%'; p++;
        while (*p && strchr("-+ #0123456789.", *p) && k < 10) spec[k++] = *p++;
        while (*p == 'l' || *p == 'h') p++;
        if (!*p) break;
        char c = *p; char tmp[256];
        if (c == '%') { out[n++] = '%'; continue; }
        uint32_t v = 0;
        if (argi < 2) v = regs[argi]; else uc_mem_read(e->uc, sp + 4u * (uint32_t)(argi - 2), &v, 4);
        argi++;
        if (c == 's') { char s[200]; read_cstr(e, v, s, sizeof s); spec[k++] = 's'; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, s); }
        else if (c == 'd' || c == 'i') { spec[k++] = 'd'; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, (int32_t)v); }
        else if (c == 'p') { snprintf(tmp, sizeof tmp, "0x%x", v); }
        else if (strchr("uxXoc", c)) { spec[k++] = c; spec[k] = 0; snprintf(tmp, sizeof tmp, spec, v); }
        else { snprintf(tmp, sizeof tmp, "%%%c", c); }
        for (char *q = tmp; *q && n + 1 < cap; q++) out[n++] = *q;
    }
    out[n] = 0;
}
static void on_fw_trace(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    if (!e->fwlog) return;
    char fmt[512], line[1024];
    read_cstr(e, rreg(e, UC_ARM_REG_R1), fmt, sizeof fmt);
    fw_format(e, fmt, rreg(e, UC_ARM_REG_R2), rreg(e, UC_ARM_REG_R3), rreg(e, UC_ARM_REG_SP), line, sizeof line);
    size_t L = strlen(line);
    while (L && (line[L - 1] == 10 || line[L - 1] == 13)) line[--L] = 0;
    fprintf(e->fwlog, "%12llu [%02x] %s%c", (unsigned long long)e->clock, rreg(e, UC_ARM_REG_R0) & 0xFF, line, 10);
}
static void on_msg_log(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size;
    t369 *e = ud;
    if (!e->fwlog) return;
    uint32_t from = rreg(e, UC_ARM_REG_R0) & 0xFF, to = rreg(e, UC_ARM_REG_R1) & 0xFF, id = rreg(e, UC_ARM_REG_R2), m = rreg(e, UC_ARM_REG_R3);
    if (!((e->msg_procs[from >> 3] >> (from & 7)) & 1) && !((e->msg_procs[to >> 3] >> (to & 7)) & 1)) return;
    uint32_t w[6] = {0};
    if (m) uc_mem_read(uc, m, w, sizeof w);
    fprintf(e->fwlog, "%12llu MSG %02x -> %02x id %04x  [%08x %08x %08x %08x %08x %08x]%c", (unsigned long long)e->clock,
            from, to, id & 0xFFFF, w[0], w[1], w[2], w[3], w[4], w[5], 10);
}
void t369_set_fw_log(t369 *e, void *fp, const uint8_t *procs, int nprocs) {
    e->fwlog = fp;
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_fw_trace, e, FW_TRACE_FN, FW_TRACE_FN + 1);
    for (int i = 0; i < nprocs; i++) e->msg_procs[procs[i] >> 3] |= (uint8_t)(1u << (procs[i] & 7));
    if (nprocs) uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_msg_log, e, SEND_FN, SEND_FN + 1);
}
/* ---- fake network. The service processes (SPN 0x31 network, SPC 0x32 calls, SPM 0x2C SMS)
 * talk to the GSM stack through "CAPI" messages: SPN -> MMM (0x10) for registration, SPC/SPM ->
 * CMR (0x19) for calls and SMS. CAPI payloads (at message +8) are packed fields, described per
 * message id by tables the firmware builds at boot (decoder 0x202A3BE0): u8, u16 / u32 big-endian,
 * or variable (length byte, or 0xFF + 16-bit length, then the bytes; length 0 = absent).
 * Field lists (b = u8, h = u16, w = u32, v = variable):
 *   CAPI_REG_REGISTRATION_CNF 0x1039  b bbbbbbb h b w h bb  (SPN reads them through the slot table
 *       at 0x2123B7AC: f1 CS state, f2/f3 service, f10 PLMN (3 bytes, 24.008 order), f11 LAC)
 *   CAPI_CALL_SETUP_IND 0x1A13  b vvvvvvvvvvvvv  f0 call id, f1 bearer capabilities (count, len, BC1
 *       contents[, len, BC2]), f3 calling
 *       party BCD number (24.008 10.5.4.9 contents), f5 called number, ...
 *   incoming call: SETUP_IND -> phone: SETUP_RSP (call confirmed), ALERT_REQ (ringing), CONNECT_RSP
 *       (answered) -> CONNECT_ACTIVE_IND 0x1A3B (b vv);  CAPI_CALL_DISCONNECT_IND/CNF 0x1A43/0x1A41  bbb v
 *   CAPI_SMS_RECEIVE_IND 0x1C0B  b v  f1 = SMSC address + SMS-DELIVER TPDU (as stored on a SIM)
 * Requests from the phone to MMM/CMR are caught at the kernel send function and answered; the request
 * is dropped through a stub (free it, return 0) so this works even while an injection is under way.
 * Messages are injected from the same hook: at any send, the message is allocated (0x208537E0),
 * filled and sent from the stack process, then the interrupted send carries on. When the phone is
 * idle (nothing sends), the idle task's loop (0x200A0BC8) does the same. */
enum { ALLOC_FN = 0x208537E0, NET_IDLE = 0x200A0BC8, NET_T2 = 0x6000FF14, NET_T3 = 0x6000FF18, NET_FREE_STUB = 0x6000FF20,
       P_MMM = 0x10, P_CMR = 0x19, P_SPM = 0x2C, P_SPN = 0x31, P_SPC = 0x32 };
typedef struct { uint8_t d[400]; int n; } netbuf;
static void nb_b(netbuf *b, unsigned v) { if (b->n < 400) b->d[b->n++] = (uint8_t)v; }
static void nb_h(netbuf *b, unsigned v) { nb_b(b, v >> 8); nb_b(b, v); }
static void nb_w(netbuf *b, uint32_t v) { nb_h(b, v >> 16); nb_h(b, v & 0xFFFF); }
static void nb_v(netbuf *b, const uint8_t *p, int n) {
    if (n < 255) nb_b(b, (unsigned)n); else { nb_b(b, 0xFF); nb_h(b, (unsigned)n); }
    for (int i = 0; i < n; i++) nb_b(b, p[i]);
}
static void net_queue(t369 *e, int from, int to, int id, const netbuf *b) {
    if (e->net_qn >= 16) return;
    e->net_q[e->net_qn].from = (uint16_t)from; e->net_q[e->net_qn].to = (uint16_t)to;
    e->net_q[e->net_qn].id = (uint16_t)id; e->net_q[e->net_qn].len = (uint16_t)b->n;
    memcpy(e->net_q[e->net_qn].d, b->d, (size_t)b->n);
    e->net_qn++;
    if (e->net_log) fprintf(e->net_log, "%12llu NET queue %02x -> %02x id %04x (%d bytes)\n",
                            (unsigned long long)e->clock, from, to, id, b->n);
}
/* digits ("+1555...") -> 24.008 BCD number contents: type octet [, 3a octet], swapped digits */
static int bcd_number(const char *s, uint8_t *out, bool octet3a) {
    int n = 0, nd = 0; bool intl = (*s == '+');
    out[n++] = (uint8_t)((intl ? 0x11 : 0x01) | (octet3a ? 0 : 0x80));
    if (octet3a) out[n++] = 0x83;                       /* presentation allowed, network provided */
    for (const char *p = s; *p && nd < 40; p++) {
        int d = (*p >= '0' && *p <= '9') ? *p - '0' : *p == '*' ? 10 : *p == '#' ? 11 : -1;
        if (d < 0) continue;
        if (nd & 1) out[n - 1] = (uint8_t)((out[n - 1] & 0x0F) | (d << 4)); else out[n++] = (uint8_t)(0xF0 | d);
        nd++;
    }
    return n;
}
static void reg_cnf(t369 *e, int to) {
    netbuf b = {0};
    /* f0 result, f1 CS state, f2, f3, f4 PS state, f5, f6, f7, f8 (h), f9, f10 PLMN, f11 LAC, f12, f13 */
    static const uint8_t f[10] = {0, 2, 0, 0, 2, 0, 0, 0, 0, 0};
    for (int i = 0; i < 8; i++) nb_b(&b, f[i]);
    nb_h(&b, 0);                                         /* f8 */
    nb_b(&b, 0);                                         /* f9 */
    nb_w(&b, 0x13006200);                                /* f10 PLMN 310-260 (T-Mobile US) */
    nb_h(&b, 0x1234);                                    /* f11 LAC */
    nb_b(&b, 0); nb_b(&b, 0);                            /* f12, f13 */
    net_queue(e, P_MMM, to, 0x1039, &b);
}
/* Read field i (0-based) of a CAPI message in emulated memory; types as in the tables above. */
static int capi_field(t369 *e, uint32_t msg, const char *types, int i, uint8_t *out, int max) {
    uint32_t p = msg + 8;
    for (int k = 0; types[k]; k++) {
        uint8_t hd[3] = {0}; int len, skip;
        uc_mem_read(e->uc, p, hd, 3);
        switch (types[k]) {
        case 'b': len = 1; skip = 0; break;
        case 'h': len = 2; skip = 0; break;
        case 'w': len = 4; skip = 0; break;
        default:  if (hd[0] == 0xFF) { len = (hd[1] << 8) | hd[2]; skip = 3; } else { len = hd[0]; skip = 1; }
        }
        if (k == i) {
            int n = len < max ? len : max;
            uc_mem_read(e->uc, p + (uint32_t)skip, out, (size_t)n);
            return n;
        }
        p += (uint32_t)(skip + len);
    }
    return -1;
}
static void call_connect(t369 *e) {
    netbuf b = {0};
    nb_b(&b, e->net_call_id); nb_v(&b, NULL, 0); nb_v(&b, NULL, 0);
    net_queue(e, P_CMR, P_SPC, 0x1A3B, &b);
    e->net_call = T369_CALL_ACTIVE;
}
/* A request from a service process to the stack: answer it. Returns true if handled (dropped). */
static bool net_observe(t369 *e, uint32_t from, uint32_t to, uint32_t id, uint32_t msg) {
    if (to != P_MMM && to != P_CMR) return false;
    if (e->net_log) {
        uint8_t raw[48] = {0}; uc_mem_read(e->uc, msg + 8, raw, sizeof raw);
        fprintf(e->net_log, "%12llu NET request %02x -> %02x id %04x:", (unsigned long long)e->clock, from, to, id);
        for (int i = 0; i < 48; i++) fprintf(e->net_log, " %02x", raw[i]);
        fprintf(e->net_log, "\n");
    }
    netbuf b = {0};
    switch (id) {
    case 0x1038:                                         /* registration: "started" now, "registered" in
                                                            ~3 s (the SIM start-up controller ACC waits for
                                                            the start before it initialises SMS, contacts..) */
        net_queue(e, P_MMM, (int)from, 0x1063, &b);
        e->net_reg_due = e->clock + (uint64_t)(3 * T369_CLOCK_HZ); e->net_reg_to = (int)from;
        return true;
    case 0x1050: case 0x1078:                            /* SIM refresh, switch service */
        {
            reg_cnf(e, (int)from);
            e->net_q[e->net_qn - 1].id = (uint16_t)(id + 1);
            if (id != 0x1078) {                          /* REFRESH_CNF has no leading result byte */
                memmove(e->net_q[e->net_qn - 1].d, e->net_q[e->net_qn - 1].d + 1, --e->net_q[e->net_qn - 1].len);
            }
        }
        return true;
    case 0x1040:                                         /* set PLMN mode -> same fields as STATE_IND */
        reg_cnf(e, (int)from);
        e->net_q[e->net_qn - 1].id = 0x1041;
        memmove(e->net_q[e->net_qn - 1].d, e->net_q[e->net_qn - 1].d + 1, --e->net_q[e->net_qn - 1].len);
        return true;
    case 0x1018:                                         /* deregistration */
        net_queue(e, P_MMM, (int)from, 0x1019, &b);
        return true;
    case 0x1A00:                                         /* alerting: the phone is ringing */
    case 0x1C0C:                                         /* SMS received: acknowledged */
    case 0x1A48: case 0x1A50:                            /* DTMF start/stop */
        return true;
    case 0x1A14:                                         /* SETUP_RSP: call confirmed (not answered yet) */
        return true;
    case 0x1A34:                                         /* CONNECT_RSP: the user answered */
        if (e->net_call == T369_CALL_RINGING) call_connect(e);
        return true;
    case 0x1A40: {                                       /* DISCONNECT_REQ: the user hung up */
        uint8_t f[3] = {0};
        for (int i = 0; i < 3; i++) capi_field(e, msg, "bbbv", i, &f[i], 1);
        nb_b(&b, f[0]); nb_b(&b, f[1]); nb_b(&b, f[2]); nb_v(&b, NULL, 0);
        net_queue(e, P_CMR, (int)from, 0x1A41, &b);
        e->net_call = T369_CALL_IDLE; e->net_due_what = 0;
        return true;
    }
    case 0x1C00: {                                       /* SMS sent by the user: accepted */
        nb_b(&b, 0); nb_b(&b, 0); nb_b(&b, ++e->net_sms_ref); nb_v(&b, NULL, 0);
        net_queue(e, P_CMR, (int)from, 0x1C01, &b);
        return true;
    }
    }
    return false;
}
static void net_timers(t369 *e) {
    if (e->net_reg_due && e->clock >= e->net_reg_due) { e->net_reg_due = 0; reg_cnf(e, e->net_reg_to); }
    if (e->net_due_what && e->clock >= e->net_due) {
        if (e->net_due_what == 1 && e->net_call == T369_CALL_DIALING) call_connect(e);
        e->net_due_what = 0;
    }
}
static void net_next(t369 *e);
/* From the idle loop's block hook: deliver queued messages now. True if it took over the CPU. */
static bool net_idle_inject(t369 *e) {
    if (!e->net_on || e->net_busy) return false;
    net_timers(e);
    if (!e->net_qn) return false;
    e->net_busy = 1; e->net_resume = NET_IDLE | 1;
    e->net_save[0] = rreg(e, UC_ARM_REG_R0); e->net_save[1] = rreg(e, UC_ARM_REG_R1);
    e->net_save[2] = rreg(e, UC_ARM_REG_R2); e->net_save[3] = rreg(e, UC_ARM_REG_R3);
    e->net_lr = rreg(e, UC_ARM_REG_LR);
    net_next(e);
    return true;
}
static void net_next(t369 *e) {
    if (e->net_qn) {
        wreg(e, UC_ARM_REG_R0, 8u + e->net_q[0].len + 16u);
        wreg(e, UC_ARM_REG_LR, NET_T2 | 1);
        wreg(e, UC_ARM_REG_PC, ALLOC_FN | 1);
        return;
    }
    e->net_busy = 0;
    wreg(e, UC_ARM_REG_R0, e->net_save[0]); wreg(e, UC_ARM_REG_R1, e->net_save[1]);
    wreg(e, UC_ARM_REG_R2, e->net_save[2]); wreg(e, UC_ARM_REG_R3, e->net_save[3]);
    wreg(e, UC_ARM_REG_LR, e->net_lr);
    if (e->net_resume) {                                 /* injected from the idle loop: back to it */
        wreg(e, UC_ARM_REG_PC, e->net_resume);
        e->net_resume = 0;
    } else {                                             /* carry on with the interrupted send */
        e->net_skip = true;
        wreg(e, UC_ARM_REG_PC, SEND_FN | 1);
    }
}
static void on_net_send(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    if (e->net_skip) { e->net_skip = false; return; }
    uint32_t from = rreg(e, UC_ARM_REG_R0) & 0xFF, to = rreg(e, UC_ARM_REG_R1) & 0xFF;
    uint32_t id = rreg(e, UC_ARM_REG_R2) & 0xFFFF, msg = rreg(e, UC_ARM_REG_R3);
    if (from == PROC_SAP && to == PROC_SMCPROC) return;  /* the fake SIM's */
    net_timers(e);
    if (msg && net_observe(e, from, to, id, msg)) {      /* answered: free the request, send() returns 0 */
        wreg(e, UC_ARM_REG_R0, msg);
        wreg(e, UC_ARM_REG_PC, NET_FREE_STUB | 1);
        return;
    }
    if (e->net_busy || !e->net_qn) return;
    e->net_busy = 1; e->net_resume = 0;                  /* deliver the queue first, then this send */
    e->net_save[0] = rreg(e, UC_ARM_REG_R0); e->net_save[1] = rreg(e, UC_ARM_REG_R1);
    e->net_save[2] = rreg(e, UC_ARM_REG_R2); e->net_save[3] = msg;
    e->net_lr = rreg(e, UC_ARM_REG_LR);
    net_next(e);
}
static void on_net_tramp(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)size;
    t369 *e = ud;
    if (!e->net_busy) return;
    if (addr == NET_T2) {                                /* message allocated: fill and send it */
        uint32_t m = rreg(e, UC_ARM_REG_R0);
        if (!m) { memmove(&e->net_q[0], &e->net_q[1], sizeof e->net_q[0] * (size_t)--e->net_qn); net_next(e); return; }
        uc_mem_write(uc, m + 8, e->net_q[0].d, e->net_q[0].len);
        wreg(e, UC_ARM_REG_R0, e->net_q[0].from); wreg(e, UC_ARM_REG_R1, e->net_q[0].to);
        wreg(e, UC_ARM_REG_R2, e->net_q[0].id); wreg(e, UC_ARM_REG_R3, m);
        wreg(e, UC_ARM_REG_LR, NET_T3 | 1);
        e->net_skip = true;                              /* our own send: don't look at it again */
        wreg(e, UC_ARM_REG_PC, SEND_FN | 1);
        return;
    }
    if (addr == NET_T3) {                                /* sent */
        memmove(&e->net_q[0], &e->net_q[1], sizeof e->net_q[0] * (size_t)--e->net_qn);
        net_next(e);
    }
}
void t369_set_network(t369 *e, bool on, void *log) {
    e->net_log = log;
    if (!on || e->net_on) return;
    e->net_on = true;
    static const uint8_t bx_lr[2] = {0x70, 0x47};
    for (uint32_t a = NET_T2; a <= NET_T3; a += 4) uc_mem_write(e->uc, a, bx_lr, 2);
    /* Thumb stub: push {lr}; ldr r1, =MSG_FREE|1; blx r1; movs r0, #0; pop {pc} */
    static const uint8_t stub[16] = {0x00, 0xB5, 0x02, 0x49, 0x88, 0x47, 0x00, 0x20, 0x00, 0xBD, 0x00, 0x00,
                                     (MSG_FREE | 1) & 0xFF, (MSG_FREE >> 8) & 0xFF, (MSG_FREE >> 16) & 0xFF, MSG_FREE >> 24};
    uc_mem_write(e->uc, NET_FREE_STUB, stub, sizeof stub);
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_net_send, e, SEND_FN, SEND_FN + 1);
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_net_tramp, e, NET_T2, NET_T3 + 1);
}
bool t369_net_incoming_call(t369 *e, const char *number) {
    if (!e->net_on || e->net_call != T369_CALL_IDLE || !number || !*number) return false;
    netbuf b = {0}; uint8_t num[24];
    /* bearer capability field: 1 (one BC), length, BC octet 3 = speech, full rate (SPC 0x20473CEC) */
    static const uint8_t bc[3] = {0x01, 0x01, 0xA0};
    e->net_call_id = (uint8_t)(e->net_call_id % 6 + 1);
    nb_b(&b, e->net_call_id);
    nb_v(&b, bc, 3);
    static const uint8_t signal[1] = {0x40};            /* f2 signal "alerting on": without it SPC
                                                            waits instead of ringing (0x204715A0) */
    nb_v(&b, signal, 1);
    nb_v(&b, num, bcd_number(number, num, true));        /* f3 calling party */
    for (int i = 4; i < 14; i++) nb_v(&b, NULL, 0);
    net_queue(e, P_CMR, P_SPC, 0x1A13, &b);
    snprintf(e->net_number, sizeof e->net_number, "%s", number);
    e->net_call = T369_CALL_RINGING;
    return true;
}
bool t369_net_remote_hangup(t369 *e) {
    if (!e->net_on || e->net_call == T369_CALL_IDLE) return false;
    netbuf b = {0};
    static const uint8_t cause[2] = {0xE0, 0x90};        /* public network, normal call clearing (16) */
    nb_b(&b, e->net_call_id); nb_b(&b, 0); nb_b(&b, 16); nb_v(&b, cause, 2);
    net_queue(e, P_CMR, P_SPC, 0x1A43, &b);
    e->net_call = T369_CALL_IDLE; e->net_due_what = 0;
    return true;
}
/* GSM 03.38 default alphabet (and its extension table, escape 0x1B): septets for code point c into
 * out[]; returns 1 or 2, or 0 if the character isn't in it. */
static const uint16_t GSM7[128] = {
    '@', 0xA3, '$', 0xA5, 0xE8, 0xE9, 0xF9, 0xEC, 0xF2, 0xC7, '\n', 0xD8, 0xF8, '\r', 0xC5, 0xE5,
    0x394, '_', 0x3A6, 0x393, 0x39B, 0x3A9, 0x3A0, 0x3A8, 0x3A3, 0x398, 0x39E, 0xFFFF, 0xC6, 0xE6, 0xDF, 0xC9,
    ' ', '!', '"', '#', 0xA4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>', '?',
    0xA1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
    'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 0xC4, 0xD6, 0xD1, 0xDC, 0xA7,
    0xBF, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
    'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 0xE4, 0xF6, 0xF1, 0xFC, 0xE0 };
static int gsm7_seq(unsigned c, uint8_t out[2]) {
    for (int i = 0; i < 128; i++) if (GSM7[i] == c) { out[0] = (uint8_t)i; return 1; }
    static const struct { uint16_t c; uint8_t e; } ext[] = {
        {'^', 0x14}, {'{', 0x28}, {'}', 0x29}, {'\\', 0x2F}, {'[', 0x3C}, {'~', 0x3D}, {']', 0x3E}, {'|', 0x40}, {0x20AC, 0x65} };
    for (size_t i = 0; i < sizeof ext / sizeof ext[0]; i++)
        if (ext[i].c == c) { out[0] = 0x1B; out[1] = ext[i].e; return 2; }
    return 0;
}
static int gsm7_char(unsigned c) { uint8_t o[2]; return gsm7_seq(c, o) == 1 ? o[0] : -1; }
static int utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s; int c = *p++, n = 0;
    if (c >= 0xF0) { c &= 7; n = 3; } else if (c >= 0xE0) { c &= 15; n = 2; } else if (c >= 0xC0) { c &= 31; n = 1; }
    while (n-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
    *s = (const char *)p;
    return c;
}
bool t369_net_sms(t369 *e, const char *from, const char *text) {
    if (!e->net_on || !from || !*from || !text) return false;
    uint8_t pdu[200]; int n = 0;
    static const uint8_t smsc[8] = {7, 0x91, 0x21, 0x60, 0x13, 0x03, 0x00, 0xF4};   /* +12063130004 */
    memcpy(pdu, smsc, 8); n = 8;
    pdu[n++] = 0x04;                                     /* SMS-DELIVER, no more messages */
    bool digits = true;
    for (const char *p = from; *p; p++) if (!strchr("+0123456789*#", *p)) digits = false;
    if (digits) {
        uint8_t num[24]; int nb = bcd_number(from, num, false), nd = 0;
        for (const char *p = from; *p; p++) if (*p != '+') nd++;
        if (nd > 20) nd = 20, nb = 11;
        pdu[n++] = (uint8_t)nd; pdu[n++] = (uint8_t)(num[0] | 0x80);
        memcpy(pdu + n, num + 1, (size_t)(nb - 1)); n += nb - 1;
    } else {                                             /* alphanumeric sender (up to 11 chars) */
        uint8_t sep[11]; int ns = 0;
        for (const char *p = from; *p && ns < 11; ) { int c = gsm7_char((unsigned)utf8_next(&p)); sep[ns++] = (uint8_t)(c < 0 ? '?' : c); }
        int nbytes = (ns * 7 + 7) / 8;
        pdu[n++] = (uint8_t)((ns * 7 + 3) / 4); pdu[n++] = 0xD0;
        memset(pdu + n, 0, (size_t)nbytes);
        for (int i = 0; i < ns; i++) for (int k = 0; k < 7; k++) if ((sep[i] >> k) & 1) pdu[n + (i * 7 + k) / 8] |= (uint8_t)(1 << ((i * 7 + k) % 8));
        n += nbytes;
    }
    pdu[n++] = 0x00;                                     /* PID */
    /* text: GSM 7-bit if every character fits (160 septets), else UCS-2 (70 characters) */
    int cp[161], ncp = 0, nsep = 0; bool gsm = true; uint8_t sep[160];
    for (const char *p = text; *p && ncp < 160; ) cp[ncp++] = utf8_next(&p);
    for (int i = 0; i < ncp; i++) {
        uint8_t o[2]; int k = gsm7_seq((unsigned)cp[i], o);
        if (!k) { gsm = false; break; }
        if (nsep + k > 160) break;
        memcpy(sep + nsep, o, (size_t)k); nsep += k;
    }
    if (!gsm && ncp > 70) ncp = 70;
    pdu[n++] = gsm ? 0x00 : 0x08;                        /* DCS */
    time_t t = time(NULL); struct tm *tm = localtime(&t);
    int f[6] = {tm->tm_year % 100, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec};
    for (int i = 0; i < 6; i++) pdu[n++] = (uint8_t)((f[i] % 10) << 4 | f[i] / 10);
    pdu[n++] = 0x00;                                     /* time zone */
    if (gsm) {
        int nbytes = (nsep * 7 + 7) / 8;
        pdu[n++] = (uint8_t)nsep;
        memset(pdu + n, 0, (size_t)nbytes);
        for (int i = 0; i < nsep; i++)
            for (int k = 0; k < 7; k++) if ((sep[i] >> k) & 1) pdu[n + (i * 7 + k) / 8] |= (uint8_t)(1 << ((i * 7 + k) % 8));
        n += nbytes;
    } else {
        pdu[n++] = (uint8_t)(ncp * 2);
        for (int i = 0; i < ncp; i++) { int c = cp[i] > 0xFFFF ? '?' : cp[i]; pdu[n++] = (uint8_t)(c >> 8); pdu[n++] = (uint8_t)c; }
    }
    /* SPM only takes incoming SMS in state a_spm_InitWithSmsPpMtAndIdle (0x21239ECC); without a real
     * network its start-up ends in a_spm_InitWithoutSmsPpMt (0x21239D28). The kernel keeps a process's
     * (current, previous) state at +4 of its block (pointer at 0x3003FF38 for SPM) and a copy at
     * 0x3003FF30: move both over. */
    uint32_t st[2] = {0}, blk = 0;
    uc_mem_read(e->uc, 0x3003FF38, &blk, 4);
    if (blk >= RAM_BASE && blk < RAM_BASE + RAM_SIZE - 12) {
        uc_mem_read(e->uc, blk + 4, st, sizeof st);
        if (st[0] == 0x21239D28) {
            st[0] = st[1] = 0x21239ECC;
            uc_mem_write(e->uc, blk + 4, st, sizeof st);
            uc_mem_write(e->uc, 0x3003FF30, st, sizeof st);
        }
    }
    netbuf b = {0};
    nb_b(&b, 0); nb_v(&b, pdu, n);
    net_queue(e, P_CMR, P_SPM, 0x1C0B, &b);
    return true;
}
int t369_net_call_state(const t369 *e, char *number, size_t n) {
    if (number && n) snprintf(number, n, "%s", e->net_number);
    return e->net_call;
}
/* ---- emulated DSP audio output. The phone renders MIDI on the ARM (COMIDI, process 0x6C) and
 * the audio port (process 0x70) streams the PCM through a ring buffer that the DSP plays:
 *   stream state 0x30013B64: u16 +0 = 4 while playing; +0x10 = queue of buffer descriptors;
 *   +0x14 = config: u16 +0 sample-rate index, u16 +2 = channels - 1, +4 ring address,
 *   +8 period bytes (40 ms), +0x10 ring size.
 * For each queued buffer the ARM writes the ring position at which it wants an interrupt to
 * 0x60000838 and rings the doorbell (bit 10 of 0x50505000; it waits for the DSP to clear it). When
 * the DSP's play position reaches that point it stores the position at 0x60000834, sets bit 10 of
 * 0x5050501C and raises IRQ 19; the handler (0x2069A6F4) then pops the descriptor, whose callback
 * tells the audio port to refill (message 0x7060), and COMIDI renders the next block. Without
 * these interrupts every melody stopped after its first blocks, and a Java game that waited for its
 * sound froze. Here the ring is played in 5 ms steps of emulated time (handed to pcm_fn); the OS
 * tick (IRQ 20, every 2^18 clock) is taken to be the 4.615 ms GSM frame. */
#define CLOCK_PER_MS (262144.0 / 4.615)
static const uint32_t AUD_RATES[9] = {8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000};
/* Streams come at their own rates (MIDI 32 kHz, MP3 44.1 kHz, ...); everything is converted to one
 * output format, T369_AUDIO_RATE Hz stereo, by linear interpolation, so consumers never reconfigure. */
static void audio_emit(t369 *e, const int16_t *in, int frames) {
    int16_t out[2 * 512]; int no = 0;
    double step = (double)e->aud_rate / T369_AUDIO_RATE;
    for (int i = 0; i < frames; i++) {
        int16_t l = in[i * e->aud_ch], r = in[i * e->aud_ch + (e->aud_ch > 1)];
        if (!e->rs_have) { e->rs_prev[0] = l; e->rs_prev[1] = r; e->rs_have = true; e->rs_phase = 0; }
        while (e->rs_phase < 1.0) {                       /* output samples between prev and this input */
            double f = e->rs_phase;
            out[no++] = (int16_t)(e->rs_prev[0] + (l - e->rs_prev[0]) * f);
            out[no++] = (int16_t)(e->rs_prev[1] + (r - e->rs_prev[1]) * f);
            e->rs_phase += step;
            if (no == 2 * 512) { if (e->pcm_fn) e->pcm_fn(e->pcm_ud, out, no / 2, 2, T369_AUDIO_RATE); no = 0; }
        }
        e->rs_phase -= 1.0;
        e->rs_prev[0] = l; e->rs_prev[1] = r;
    }
    if (no && e->pcm_fn) e->pcm_fn(e->pcm_ud, out, no / 2, 2, T369_AUDIO_RATE);
}
static void audio_tick(t369 *e) {
    uint16_t st = 0; uint32_t cfg = 0;
    uc_mem_read(e->uc, AUD_STATE, &st, 2);
    uc_mem_read(e->uc, AUD_STATE + 0x14, &cfg, 4);
    if (st != e->aud_last_st && e->fwlog)
        fprintf(e->fwlog, "%12llu DSP audio state %u -> %u (pos %x target %x)%c", (unsigned long long)e->clock, e->aud_last_st, st, e->aud_pos, e->aud_target, 10);
    e->aud_last_st = st;
    if (st != 4 || !cfg) { e->aud_active = false; e->aud_armed = false; e->aud_wait_since = 0; e->aud_next = e->clock + AUD_POLL; return; }
    uint64_t step_clock = (uint64_t)(AUD_STEP_MS * CLOCK_PER_MS);
    if (!e->aud_active) {
        uint16_t idx = 0, ch = 0;
        uc_mem_read(e->uc, cfg, &idx, 2); uc_mem_read(e->uc, cfg + 2, &ch, 2);
        uc_mem_read(e->uc, cfg + 4, &e->aud_ring, 4);
        uc_mem_read(e->uc, cfg + 8, &e->aud_period, 4);
        uc_mem_read(e->uc, cfg + 0x10, &e->aud_size, 4);
        e->aud_rate = AUD_RATES[idx < 9 ? idx : 6]; e->aud_ch = ch ? 2 : 1;
        if (!e->aud_period || e->aud_size < e->aud_period || e->aud_size > 0x100000) { e->aud_next = e->clock + AUD_POLL; return; }
        e->aud_active = true; e->aud_pos = 0; e->rs_have = false;
        if (e->fwlog) fprintf(e->fwlog, "%12llu DSP audio stream: %u Hz, %u ch, ring %08x size %x, period %x%c", (unsigned long long)e->clock,
                              e->aud_rate, e->aud_ch, e->aud_ring, e->aud_size, e->aud_period, 10);
        e->aud_due = e->clock + step_clock;
    }
    if (e->clock < e->aud_due) { e->aud_next = e->aud_due; return; }
    if (!e->aud_armed) {
        /* Nothing queued: wait for the ARM instead of replaying stale ring data. The real DSP keeps
         * playing and, a ring cycle later, passes the old target and interrupts again; that is how
         * the firmware recovers when its refill came after the last interrupt (it re-arms only from
         * the interrupt handler). Here the interrupt is repeated after one period of waiting. */
        uint64_t period_clock = (uint64_t)(1000.0 * (e->aud_period / (2 * e->aud_ch)) / e->aud_rate * CLOCK_PER_MS);
        if (!e->aud_wait_since) e->aud_wait_since = e->clock;
        else if (e->clock - e->aud_wait_since >= period_clock) {
            e->aud_wait_since = e->clock; e->aud_refires++;
            uc_mem_write(e->uc, AUD_POS, &e->aud_pos, 4);
            e->dsp_irq |= 0x400;
            t369_raise_irq(e, 19);
        }
        e->aud_due = e->clock + step_clock / 4; e->aud_next = e->aud_due; e->aud_underruns++;
        return;
    }
    e->aud_wait_since = 0;
    uint32_t frame_bytes = 2 * e->aud_ch, n = e->aud_rate * AUD_STEP_MS / 1000 * frame_bytes, done = 0;
    uint32_t left = (e->aud_target + e->aud_size - e->aud_pos) % e->aud_size;
    int16_t buf[48 * AUD_STEP_MS * 2];
    if (n > sizeof buf) n = sizeof buf;
    if (left < n) n = left;                   /* play up to the requested position, no further */
    while (done < n) {
        uint32_t chunk = n - done, room = e->aud_size - e->aud_pos;
        if (chunk > room) chunk = room;
        uc_mem_read(e->uc, e->aud_ring + e->aud_pos, (uint8_t *)buf + done, chunk);
        done += chunk; e->aud_pos = (e->aud_pos + chunk) % e->aud_size;
    }
    if (n) audio_emit(e, buf, (int)(n / frame_bytes));
    e->aud_frames += n / frame_bytes;
    if (n == left) {
        e->aud_armed = false;
        e->aud_periods++;
        uc_mem_write(e->uc, AUD_POS, &e->aud_pos, 4);
        e->dsp_irq |= 0x400;
        t369_raise_irq(e, 19);
    }
    /* charge the time of the samples actually played (a period isn't always whole 5 ms steps) */
    e->aud_due += n ? (uint64_t)((double)(n / frame_bytes) * 1000.0 / e->aud_rate * CLOCK_PER_MS) : step_clock / 4;
    e->aud_next = e->aud_due;
}
/* ---- emulated DSP tone generator. Key beeps and other short tones are sequences of 8-byte
 * segments played by the DSP: the ARM's tone driver (state at 0x3061D514: +0 sequence, +5 state)
 * copies one segment to 0x60000062 and waits; when the DSP has played it, it sets bits 5 and 6 of
 * 0x50505018 and raises IRQ 19, and the driver (0x202D0E68) loads the next segment or ends the tone.
 * Without that event every tone hung until the melody service gave up after ~5 s, holding back the
 * next sound. Here each segment is played (a beep for tone segments: first halfword 7) for its
 * duration (last halfword, ms) and then reported done. */
enum { TONE_STATE = 0x3061D519, TONE_SEG = 0x60000062 };
/* Segment halfwords 1 and 2 are oscillator coefficients, Q14 cos(2*pi*f/8000) (0 = unused), as for a
 * DSP running its tone generator at 8 kHz; 0x217D is ~1300 Hz (the key beep). */
static double tone_freq(uint16_t c) {
    if (!c || c >= 16384) return 0;
    return acos(c / 16384.0) / (2 * 3.14159265358979) * 8000.0;
}
static void tone_beep(t369 *e, uint32_t ms, double f1, double f2) {
    if (!e->pcm_fn || e->aud_active) return;            /* a stream is playing: don't interleave */
    int16_t out[2 * 480];
    uint32_t total = T369_AUDIO_RATE * ms / 1000;
    for (uint32_t done = 0; done < total; ) {
        uint32_t n = total - done < 480 ? total - done : 480;
        for (uint32_t i = 0; i < n; i++) {
            double t = (double)(done + i) / T369_AUDIO_RATE, env = 1.0;
            double left = (double)(total - done - i) / T369_AUDIO_RATE;
            if (t < 0.003) env = t / 0.003;
            if (left < 0.005) env = left / 0.005;
            double w = 2 * 3.14159265358979 * t, a = f2 > 0 ? 0.5 : 1.0;
            int16_t v = (int16_t)(9000 * env * a * (sin(w * f1) + (f2 > 0 ? sin(w * f2) : 0)));
            out[2 * i] = out[2 * i + 1] = v;
        }
        e->pcm_fn(e->pcm_ud, out, (int)n, 2, T369_AUDIO_RATE);
        done += n;
    }
}
static void tone_tick(t369 *e) {
    uint8_t st = 0;
    uc_mem_read(e->uc, TONE_STATE, &st, 1);
    if (st < 1 || st > 3) { e->tone_phase = 0; e->tone_next = e->clock + 262144; return; }   /* states 1-3 = playing; poll once per OS tick */
    if (e->tone_phase == 0) { e->tone_phase = 2; e->tone_due = e->clock + (uint64_t)(2 * CLOCK_PER_MS); }
    if (e->clock < e->tone_due) { e->tone_next = e->tone_due; return; }
    if (e->tone_phase == 1) {                              /* segment played: report it */
        e->dsp_st |= 0x60;
        t369_raise_irq(e, 19);
        e->tone_phase = 2;
        e->tone_due = e->clock + (uint64_t)(CLOCK_PER_MS / 2);   /* let the driver load the next one */
    } else {                                               /* play the segment now in place */
        uc_mem_read(e->uc, TONE_SEG, e->tone_seg, sizeof e->tone_seg);
        uint32_t ms = e->tone_seg[3];
        if (ms > 3000) ms = 3000;
        double f1 = tone_freq(e->tone_seg[1]), f2 = tone_freq(e->tone_seg[2]);
        if (e->tone_seg[0] == 7 && ms && (f1 > 0 || f2 > 0)) tone_beep(e, ms, f1 > 0 ? f1 : f2, f1 > 0 ? f2 : 0);
        e->tone_n++;
        if (e->fwlog) fprintf(e->fwlog, "%12llu DSP tone segment %04x %04x %04x %04x (state %u)%c", (unsigned long long)e->clock,
                              e->tone_seg[0], e->tone_seg[1], e->tone_seg[2], e->tone_seg[3], st, 10);
        e->tone_phase = 1;
        e->tone_due = e->clock + (uint64_t)((ms ? ms : 2) * CLOCK_PER_MS);
    }
    e->tone_next = e->tone_due;
}
/* The DSP boot (0x202C0778) is skipped: there is no DSP core, and its busy-wait retries starved
 * every lower-priority task. Its last step installs the DSP interrupt handlers (IRQ 19: event
 * flags 0x202C2128; 20 and 21) and enables those sources; that tail (0x202C1BF8) still runs: the
 * function's prologue (push {r4-r7, lr}; sub sp, #0x2C) is done here and execution enters the tail,
 * which ends with the function's own epilogue. */
enum { DSP_BOOT = 0x202C0778, DSP_BOOT_TAIL = 0x202C1BF8, DSP_BOOT_RET = 0x202C1C12, DSP_SLOT0 = 0x30FA2324 };
static void on_dsp_boot(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size;
    t369 *e = ud;
    uint32_t sp = rreg(e, UC_ARM_REG_SP) - 20;
    uint32_t saved[5] = {rreg(e, UC_ARM_REG_R4), rreg(e, UC_ARM_REG_R5), rreg(e, UC_ARM_REG_R6),
                         rreg(e, UC_ARM_REG_R7), rreg(e, UC_ARM_REG_LR)};
    uc_mem_write(uc, sp, saved, sizeof saved);
    wreg(e, UC_ARM_REG_SP, sp - 0x2C);
    wreg(e, UC_ARM_REG_PC, DSP_BOOT_TAIL | 1);
    uc_mem_read(uc, DSP_SLOT0, &e->dsp_slot0, 4);
}
/* The tail also makes 0x202C1D34 the timer-tick handler (slot 0x30FA2324): the DSP-synchronised
 * tick, which checks the timer against the DSP frame and reported 0xE7020201 ("tick late") on every
 * tick here. The handler that was there before (0x202B13E0) is put back. */
static void on_dsp_boot_ret(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)addr; (void)size;
    t369 *e = ud;
    if (e->dsp_slot0) { uc_mem_write(uc, DSP_SLOT0, &e->dsp_slot0, 4); e->dsp_slot0 = 0; }
}
void t369_set_audio_out(t369 *e, t369_pcm_fn fn, void *ud) {
    e->audio_out = true; e->pcm_fn = fn; e->pcm_ud = ud;
}
void t369_audio_stats(const t369 *e, uint64_t *periods, uint64_t *frames) {
    if (periods) *periods = e->aud_periods;
    if (frames) *frames = e->aud_frames;
}
void t369_skip_function(t369 *e, uint32_t fn) {
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_skip, e, fn & ~1u, (fn & ~1u) + 1);
}

static void on_fatal(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    uint32_t r0 = rreg(e, UC_ARM_REG_R0), r1 = rreg(e, UC_ARM_REG_R1), lr = rreg(e, UC_ARM_REG_LR);
    e->faults = grow(e->faults, &e->capfaults, e->nfaults, sizeof *e->faults);
    if (e->nfaults < e->capfaults) e->faults[e->nfaults++] = (t369_fault){e->clock, r0, r1, lr & ~1u};
    if (e->suppress_fatal && r0 == 1) { wreg(e, UC_ARM_REG_R0, 0); wreg(e, UC_ARM_REG_PC, lr); }
}

/* ------------------------------------------ memory, blocks -------------------------------- */
/* First touch of an unmapped address: a device page (MMIO) or a 64 KB block of plain RAM gets
 * mapped. Never from inside this hook: mapping flushes and reallocates Unicorn's TLB while the
 * load/store helper that called us still holds a pointer into the old table, which crashed the
 * emulator at random (a host access violation in load_helper). The hook only notes the address and
 * declines; Unicorn then stops at the faulting instruction, and t369_run maps the page and resumes
 * there (map_pending). */
static bool on_unmapped(uc_engine *uc, uc_mem_type t, uint64_t addr, int size, int64_t v, void *ud) {
    (void)uc; (void)t; (void)size; (void)v;
    t369 *e = ud;
    if (e->map_wanted) return false;                       /* a second miss in the same access */
    e->map_wanted = true;
    e->map_addr = (uint32_t)addr;
    return false;
}
static bool map_pending(t369 *e) {
    uint32_t a = e->map_addr;
    e->map_wanted = false;
    if (is_mmio(a)) return map_mmio_page(e, a) != NULL;
    uint32_t base = a & ~0xFFFFu;
    if (uc_mem_map(e->uc, base, 0x10000, UC_PROT_ALL) != UC_ERR_OK) return false;
    if (e->nram < 512) e->ram_pages[e->nram++] = base;
    return true;
}
static void enable_itcm(t369 *e) {
    if (e->itcm_on) return;
    uint8_t *tmp = malloc(ITCM_SIZE);
    if (!tmp) return;
    uc_mem_read(e->uc, 0, tmp, ITCM_SIZE);
    uc_mem_unmap(e->uc, 0, ITCM_SIZE);
    uc_mem_map(e->uc, 0, ITCM_SIZE, UC_PROT_ALL);
    uc_mem_write(e->uc, 0, tmp, ITCM_SIZE);
    free(tmp);
    e->itcm_on = true;
}
static void count_block(t369 *e, uint32_t addr) {
    uint32_t h = (addr * 2654435761u) >> 11 & (BLOCK_HASH - 1);
    for (uint32_t i = 0; i < BLOCK_HASH; i++) {
        block_ent *b = &e->blocks[(h + i) & (BLOCK_HASH - 1)];
        if (b->count == 0) { b->addr = addr; b->count = 1; return; }
        if (b->addr == addr) { b->count++; return; }
    }
}
/* ---- native inner loops. Two firmware loops run one tiny block per pixel, so the per-block hook
 * dominated busy scenes (48 M and 14 M runs in a Holdem game): the screen copy/rotate inner loop
 * (0x208544C0: ldrh r0,[r4],#2; strh r0,[r5]; r5 += r8*2; while r4 < r6) and a 16-bit fill
 * (0x20853E90: strh r5,[r0],#2 while r0 < r1). When their buffers are in RAM they run here in C,
 * leave the registers and flags as the loop would, and charge the emulated clock its cycles. */
enum { LOOP_COPY = 0x208544C0, LOOP_COPY_END = 0x208544D4, LOOP_FILL = 0x20853E90, LOOP_FILL_END = 0x20853E9C };
static uint8_t *ram_ptr(t369 *e, uint32_t addr, uint32_t len) {
    if (addr < RAM_BASE || len > RAM_SIZE || addr - RAM_BASE > RAM_SIZE - len) return NULL;
    return e->ram + (addr - RAM_BASE);
}
static void set_cmp_flags(t369 *e, uint32_t a, uint32_t b) {           /* flags of "cmp a, b" */
    uint32_t cpsr = rreg(e, UC_ARM_REG_CPSR) & 0x0FFFFFFFu, r = a - b;
    if (r & 0x80000000u) cpsr |= 1u << 31;
    if (!r) cpsr |= 1u << 30;
    if (a >= b) cpsr |= 1u << 29;
    if (((a ^ b) & (a ^ r)) & 0x80000000u) cpsr |= 1u << 28;
    wreg(e, UC_ARM_REG_CPSR, cpsr);
}
static void on_loop_copy(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    uint32_t r4 = rreg(e, UC_ARM_REG_R4), r5 = rreg(e, UC_ARM_REG_R5), r6 = rreg(e, UC_ARM_REG_R6), r8 = rreg(e, UC_ARM_REG_R8);
    if (r4 >= r6 || (r4 & 1) || (r5 & 1)) return;
    uint32_t n = (r6 - r4 + 1) / 2, step = r8 * 2;
    if (n > 0x100000 || step > 0x10000) return;
    uint8_t *src = ram_ptr(e, r4, n * 2), *dst = ram_ptr(e, r5, (n - 1) * step + 2);
    if (!src || !dst) return;
    uint16_t v = 0;
    for (uint32_t i = 0; i < n; i++) { memcpy(&v, src + 2 * i, 2); memcpy(dst + (size_t)i * step, &v, 2); }
    r4 += 2 * n; r5 += n * step;
    wreg(e, UC_ARM_REG_R0, v); wreg(e, UC_ARM_REG_R4, r4); wreg(e, UC_ARM_REG_R5, r5);
    set_cmp_flags(e, r4, r6);
    e->clock += (uint64_t)(n - 1) * 5;
    e->hle_loops++;
    wreg(e, UC_ARM_REG_PC, LOOP_COPY_END);
}
static void on_loop_fill(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    uint32_t r0 = rreg(e, UC_ARM_REG_R0), r1 = rreg(e, UC_ARM_REG_R1);
    uint16_t v = (uint16_t)rreg(e, UC_ARM_REG_R5);
    if (r1 <= r0 || (r0 & 1)) return;
    uint32_t n = (r1 - r0 + 1) / 2;
    uint8_t *dst = n <= 0x100000 ? ram_ptr(e, r0, n * 2) : NULL;
    if (!dst) return;
    for (uint32_t i = 0; i < n; i++) memcpy(dst + 2 * i, &v, 2);
    r0 += 2 * n;
    wreg(e, UC_ARM_REG_R0, r0);
    set_cmp_flags(e, r1, r0);
    e->clock += (uint64_t)(n - 1) * 3;
    e->hle_loops++;
    wreg(e, UC_ARM_REG_PC, LOOP_FILL_END);
}
/* memset's inner loop (0x20868B8C: subs r1,#32; loop: stmhs r0!,{r2,r3,r12,lr} x2; subshs r1,#32;
 * bhs loop) was the hottest code on the phone: ~17% of all instructions in a game. Run natively
 * for RAM destinations; exits at 0x20868BA0 with r1 = n % 32 - 32 and the flags of that subs. */
enum { LOOP_MEMSET = 0x20868B8C, LOOP_MEMSET_END = 0x20868BA0 };
static void on_loop_memset(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    uint32_t r0 = rreg(e, UC_ARM_REG_R0), n = rreg(e, UC_ARM_REG_R1);
    if ((r0 & 3) || n < 32 || n > RAM_SIZE) return;
    uint32_t k = n / 32;
    uint8_t *dst = ram_ptr(e, r0, k * 32);
    if (!dst) return;
    uint32_t pat[8];
    pat[0] = pat[4] = rreg(e, UC_ARM_REG_R2); pat[1] = pat[5] = rreg(e, UC_ARM_REG_R3);
    pat[2] = pat[6] = rreg(e, UC_ARM_REG_R12); pat[3] = pat[7] = rreg(e, UC_ARM_REG_LR);
    if (pat[0] == pat[1] && pat[0] == pat[2] && pat[0] == pat[3] && (pat[0] & 0xFF) * 0x01010101u == pat[0])
        memset(dst, (int)(pat[0] & 0xFF), (size_t)k * 32);
    else
        for (uint32_t i = 0; i < k; i++) memcpy(dst + (size_t)i * 32, pat, 32);
    wreg(e, UC_ARM_REG_R0, r0 + k * 32);
    wreg(e, UC_ARM_REG_R1, (n % 32) - 32);
    wreg(e, UC_ARM_REG_CPSR, (rreg(e, UC_ARM_REG_CPSR) & 0x0FFFFFFFu) | 0x80000000u);   /* N: negative, no carry */
    e->clock += (uint64_t)k * 4;
    e->hle_loops++;
    wreg(e, UC_ARM_REG_PC, LOOP_MEMSET_END);
}
/* A 16-bit copy loop (0x202B92DA, Thumb: lsls r3,r0,#1; ldrh r7,[r4,r3]; strh r7,[r2,r3]; adds r0,#1;
 * cmp r5,r0; bhi) copying rows of a picture: 50 M passes in a game session. Hooked on its compare. */
enum { LOOP_COPY16 = 0x202B92E2, LOOP_COPY16_END = 0x202B92E6 };
static void on_loop_copy16(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    uint32_t r0 = rreg(e, UC_ARM_REG_R0), r5 = rreg(e, UC_ARM_REG_R5), r2 = rreg(e, UC_ARM_REG_R2), r4 = rreg(e, UC_ARM_REG_R4);
    if (r5 <= r0 || r5 - r0 < 2 || r5 - r0 > 0x100000 || (r2 & 1) || (r4 & 1)) return;
    uint32_t n = r5 - r0;
    uint8_t *src = ram_ptr(e, r4 + 2 * r0, n * 2), *dst = ram_ptr(e, r2 + 2 * r0, n * 2);
    if (!src || !dst) return;
    uint16_t v = 0;
    for (uint32_t i = 0; i < n; i++) { memcpy(&v, src + 2 * i, 2); memcpy(dst + 2 * i, &v, 2); }
    wreg(e, UC_ARM_REG_R0, r5); wreg(e, UC_ARM_REG_R3, (r5 - 1) * 2); wreg(e, UC_ARM_REG_R7, v);
    set_cmp_flags(e, r5, r5);
    e->clock += (uint64_t)n * 3;
    e->hle_loops++;
    wreg(e, UC_ARM_REG_PC, LOOP_COPY16_END | 1);
}
/* ---- idle skipping. The idle task (lowest priority) loops at 0x200A0BC8: watchdog kick, then the
 * sleep routine 0x2024D7C0, which on the phone stops the CPU until the next interrupt. It only runs
 * when every other task is blocked, so nothing can happen before the next interrupt source fires:
 * the clock jumps straight to the next scheduled event (timer wrap, display/DMA completion, audio
 * step) instead of spinning through millions of idle instructions. */
enum { IDLE_LOOP = 0x200A0BC8 };
static uint64_t next_event_clock(t369 *e) {
    uint64_t next = ((e->clock >> 18) + 1) << 18;          /* next timer wrap (IRQ 20) */
    if (e->dma_due && e->dma_due < next) next = e->dma_due;
    if (e->de_due && e->de_due < next) next = e->de_due;
    if (e->audio_out && e->aud_next < next) next = e->aud_next;
    if (e->audio_out && e->tone_next < next) next = e->tone_next;
    if (e->clock_limit && e->clock_limit < next) next = e->clock_limit;
    return next;
}
static void idle_skip(t369 *e) {
    if (enabled_lines(e)) return;                         /* an interrupt is already waiting */
    uint64_t next = next_event_clock(e);
    if (next <= e->clock + 1) return;
    e->idle_clock += next - 1 - e->clock;
    e->idle_skips++;
    e->clock = next - 1;                                   /* the block's own +1 lands on the event */
}
/* ---- busy-wait skipping. The firmware's short delays (0x20187F2A, called all the time by drivers)
 * spin on the OS timer counter until (count >> 2) reaches r1: one 4-instruction block and a device
 * read per pass, ~13 M passes in a minute of phone time. Nothing else can happen during the wait, so
 * on entering the loop the clock jumps to the moment the counter gets there (or to the next
 * scheduled event, if that comes first; the loop then simply continues). */
enum { DELAY_LOOP = 0x20187F2A };
static void on_delay_loop(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    if (!e->idle_skip || rreg(e, UC_ARM_REG_R4) != 0x50501000) return;
    uint64_t counts = (uint64_t)(v_period(e) ? v_period(e) : TIMER_PERIOD) * 4u;   /* per 2^18 clock */
    uint64_t need = (((uint64_t)rreg(e, UC_ARM_REG_R1) * 4u << 18) + counts - 1) / counts;
    if (need > 0x3FFFF) return;                            /* not before the wrap: let it spin */
    uint64_t target = (e->clock & ~0x3FFFFull) + need, next = next_event_clock(e);
    if (next - 1 < target) target = next - 1;
    if (target <= e->clock) return;
    e->delay_clock += target - e->clock;
    e->delay_skips++;
    e->clock = target;
}
/* ---- DSP frame event. DSP manager requests (0x202B9E04; e.g. "stream restarted" after a pause, from
 * 0x206999D0) are completed by one-shot callbacks queued in a 5-entry table at 0x3060D098, which the
 * handler of the DSP's periodic frame event (bit 10 of 0x50505018 + IRQ 19 -> 0x202BBA68) runs and
 * clears. The emulated DSP raises that event on the next OS tick whenever a callback is waiting.
 * Without it a game that paused its music (e.g. for a key tone) never got it back: the audio port
 * stayed in "resuming" and the game froze waiting for its sound. */
enum { DSP_EVENT_CBS = 0x3060D098 };
static void dsp_frame_event(t369 *e) {
    uint32_t cb[5] = {0};
    if (e->dsp_st & 0x400) return;                         /* already raised, not yet handled */
    uc_mem_read(e->uc, DSP_EVENT_CBS, cb, sizeof cb);
    if (!(cb[0] | cb[1] | cb[2] | cb[3] | cb[4])) return;
    e->dsp_st |= 0x400;
    e->dsp_frame_events++;
    t369_raise_irq(e, 19);
}
static void on_block(uc_engine *uc, uint64_t addr64, uint32_t size, void *ud) {
    t369 *e = ud;
    uint32_t addr = (uint32_t)addr64;
    if (addr == FLASH_BASE + MAIN_OFFSET && !e->itcm_on) enable_itcm(e);
    if (e->count_blocks) count_block(e, addr);
    if (addr == IDLE_LOOP && !net_idle_inject(e) && e->idle_skip) idle_skip(e);
    if (addr == 0 && e->clock > 0) {
        e->restarts++;
        if (e->stop_on_restart) { uc_emu_stop(uc); e->stop_reason = "jumped back to reset vector"; }
    }
    e->recent[e->recent_pos++ % RECENT_CAP] = addr;
    if (e->prof && e->clock >= e->prof_from) e->prof[addr >> 16]++;
    if (e->dma_due && e->clock >= e->dma_due) { e->dma_due = 0; e->dma_status |= 1; e->frames_composed++; e->sub_pending |= 1u << 8; t369_raise_irq(e, 10); }
    if (e->de_due && e->clock >= e->de_due) { e->de_due = 0; e->de_status |= 2; e->sub_pending |= 1u << 3; t369_raise_irq(e, 10); }
    if (e->audio_out && e->clock >= e->aud_next) audio_tick(e);
    if (e->audio_out && e->clock >= e->tone_next) tone_tick(e);
    if (e->path_state == 1) {
        if (addr == e->path_ret && rreg(e, UC_ARM_REG_SP) >= e->path_sp) e->path_state = 2;
        else if (e->npath < 200000) {
            e->path[e->npath].addr = addr; e->path[e->npath].r0 = rreg(e, UC_ARM_REG_R0);
            e->path[e->npath].r1 = rreg(e, UC_ARM_REG_R1); e->path[e->npath].r2 = rreg(e, UC_ARM_REG_R2);
            e->npath++;
        }
    }
    e->clock += size >= 4 ? size / 4 : 1;
    uint64_t wraps = e->clock >> 18;                      /* timer: IRQ 20 on each 16-bit wrap */
    if (wraps != e->timer_wraps) {
        e->timer_wraps = wraps;
        if (stored(e, 0x50501008) & 0x20) t369_raise_irq(e, 20);
        if (e->audio_out) dsp_frame_event(e);
    }
    if (!e->irq_valid) { e->irq_cached = irq_line(e); e->irq_valid = true; }
    if (e->irq_cached && !(rreg(e, UC_ARM_REG_CPSR) & 0x80)) { uc_emu_stop(uc); e->irq_wanted = true; }
    else if (e->clock_limit && e->clock >= e->clock_limit) uc_emu_stop(uc);
}

/* --------------------------------------------- setup -------------------------------------- */
static uint8_t *read_file(const char *dir, const char *name, uint32_t *len) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    *len = (uint32_t)n;
    return b;
}

t369 *t369_create(const char *fw_dir, const char **err) {
    const char *dummy; if (!err) err = &dummy;
    t369 *e = calloc(1, sizeof *e);
    if (!e) { *err = "out of memory"; return NULL; }
    e->suppress_fatal = true;
    e->dsp_reset_level = 4;
    e->gpio_in = 0xFFFFFDFFu;         /* inputs idle high (pull-ups): no microSD card (pin 5, active-low),
                                         no pending event on pin 8; pin 9 low = slide closed (high =
                                         QWERTY slide open: the UI turns to landscape) */
    e->log = calloc(LOG_CAP, sizeof *e->log);
    e->blocks = calloc(BLOCK_HASH, sizeof *e->blocks);
    e->count_blocks = true;
    e->flash = aligned_alloc_4k(FLASH_SIZE);
    e->nand_main = malloc((size_t)NAND_BLOCKS * NAND_PAGES * NAND_PAGESZ);
    e->nand_spare = malloc((size_t)NAND_BLOCKS * NAND_PAGES * NAND_SPARESZ);
    if (!e->log || !e->blocks || !e->flash || !e->nand_main || !e->nand_spare) { *err = "out of memory"; t369_destroy(e); return NULL; }
    nand_init(e);
    memset(e->flash, 0xFF, FLASH_SIZE);

    uint32_t blen, mlen;
    uint8_t *boot = read_file(fw_dir, "BootGen.cla", &blen), *mainimg = read_file(fw_dir, "T369UVJK3.cla", &mlen);
    if (!boot || !mainimg || MAIN_OFFSET + mlen > FLASH_SIZE) { free(boot); free(mainimg); *err = "cannot read firmware"; t369_destroy(e); return NULL; }
    memcpy(e->flash, boot, blen); memcpy(e->flash + MAIN_OFFSET, mainimg, mlen);
    e->boot_len = blen; e->main_len = mlen;
    e->fw_id = fnv1a(e->flash + MAIN_OFFSET, mlen < 0x100000 ? mlen : 0x100000) ^ mlen;   /* identifies the firmware for saves */
    free(boot); free(mainimg);
    /* Patch: USB stack's "no matching configuration" fatal call -> two Thumb NOPs. */
    static const uint8_t nop2[4] = {0xC0, 0x46, 0xC0, 0x46};
    memcpy(e->flash + (0x204C2A12u - FLASH_BASE), nop2, 4);

    if (uc_open(UC_ARCH_ARM, UC_MODE_ARM, &e->uc) != UC_ERR_OK) { *err = "uc_open failed"; t369_destroy(e); return NULL; }
    uc_ctl_set_cpu_model(e->uc, UC_CPU_ARM_946);
    /* Read-only, so the rare NOR command writes trap (nor_on_write_prot). A plain write hook on this
     * range made Unicorn send every load and store of the whole system through its slow path. */
    uc_mem_map_ptr(e->uc, FLASH_BASE, FLASH_SIZE, UC_PROT_READ | UC_PROT_EXEC, e->flash);
    uc_mem_map_ptr(e->uc, 0, FLASH_SIZE, UC_PROT_ALL, e->flash);
    e->ram = aligned_alloc_4k(RAM_SIZE);
    if (!e->ram) { *err = "out of memory"; t369_destroy(e); return NULL; }
    memset(e->ram, 0, RAM_SIZE);
    uc_mem_map_ptr(e->uc, RAM_BASE, RAM_SIZE, UC_PROT_ALL, e->ram);
    uc_mem_map(e->uc, 0x60000000, 0x10000, UC_PROT_ALL);                 /* DSP shared memory */
    e->ram_pages[e->nram++] = 0x60000000;

    uc_hook h;
    /* Unmapped accesses (lazily mapped device pages) are hooked only outside the regions that are
     * always mapped: Unicorn keeps every page covered by any memory hook - unmapped ones included -
     * on its slow store path, so a hook over the whole address space made every RAM and stack
     * store slow. DTCM (0x50700000, 32 KB; mapped by map_tcm before use) is left out too. */
    static const uint32_t unmapped_ranges[][2] = {
        {FLASH_SIZE, FLASH_BASE - 1}, {FLASH_BASE + FLASH_SIZE, RAM_BASE - 1},
        {RAM_BASE + RAM_SIZE, 0x506FFFFFu}, {0x50708000u, 0x5FFFFFFFu}, {0x60010000u, 0xFFFFFFFFu},
    };
    for (size_t i = 0; i < sizeof unmapped_ranges / sizeof unmapped_ranges[0]; i++)
        uc_hook_add(e->uc, &h, UC_HOOK_MEM_UNMAPPED, on_unmapped, e, unmapped_ranges[i][0], unmapped_ranges[i][1]);
    uc_hook_add(e->uc, &h, UC_HOOK_BLOCK, on_block, e, 1, 0);
    uc_hook_add(e->uc, &h, UC_HOOK_INTR, on_intr, e, 1, 0);
    uc_hook_add(e->uc, &h, UC_HOOK_MEM_WRITE_PROT, nor_on_write_prot, e, FLASH_BASE, FLASH_BASE + FLASH_SIZE - 1);
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_fatal, e, FATAL_HANDLER, FATAL_HANDLER + 1);

    static const uint32_t pages[] = {0x50501000, 0x50403000, 0x50404000, 0x50504000, INTC, 0x50500000,
                                     0x4401E000, 0x50230000, 0x50405000, 0x5040F000, 0x50503000};
    for (size_t i = 0; i < sizeof pages / sizeof pages[0]; i++) map_mmio_page(e, pages[i]);
    for (uint32_t pg = NAND_BASE; pg < NAND_END; pg += PAGE) map_mmio_page(e, pg);   /* OneNAND window */
    map_mmio_page(e, 0x60100000);                                                    /* DSP host status */
    e->i2c[0] = (i2c_bus){.emu = e, .base = 0x50405000, .irq = 28};
    e->i2c[1] = (i2c_bus){.emu = e, .base = 0x5040F000, .irq = 6};
    e->i2c[0].slaves[0x09] = &e->pmu;                                     /* power-management unit */
    /* Without an ACK the firmware retried 0x68 forever and the audio driver (HAU, task 40) never
     * finished MOBI_HAU_OPEN_REQ: its request to HECI (external-chip interface, process 78) stayed
     * unanswered, MEL blocked behind it at the boot melody and every later sound request (Java's
     * MOBI_MEL_MULTIPOLY_MELODY_REQ) froze its caller. Probably the audio codec/amplifier. */
    e->i2c[0].slaves[0x68] = &e->i2c_dev[0];
    e->i2c[0].slaves[0x4D] = &e->i2c_dev[1];
    e->i2c[0].slaves[0x25] = &e->i2c_dev[2];
    scan_cp15(e);
    for (size_t i = 0; i < sizeof DEFAULT_SKIPS / sizeof DEFAULT_SKIPS[0]; i++)
        if (DEFAULT_SKIPS[i].addr) t369_skip_function(e, DEFAULT_SKIPS[i].addr);
    { uc_hook h; uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_dsp_boot, e, DSP_BOOT, DSP_BOOT + 1);
      uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_dsp_boot_ret, e, DSP_BOOT_RET, DSP_BOOT_RET + 1); }
    return e;
}

void t369_destroy(t369 *e) {
    if (!e) return;
    if (e->uc) uc_close(e->uc);
    for (int i = 0; i < e->npages; i++) free(e->pages[i]);
    for (int i = 0; i < 2; i++) { free(e->i2c[i].txn); free(e->uart[i]); }
    if (e->flash) aligned_free_4k(e->flash);
    if (e->ram) aligned_free_4k(e->ram);
    free(e->log); free(e->blocks); free(e->faults); free(e->pmu_log);
    free(e->nand_main); free(e->nand_spare); free(e->disk); free(e->disk_dirty); free(e->path); free(e->prof); sim_destroy(e->sim);
    free(e);
}

const char *t369_run(t369 *e, uint64_t steps) {
    e->stop_reason = NULL;
    while (e->steps_done < steps && !e->stop_reason) {
        uint64_t n = steps - e->steps_done, cap = e->fast ? 20000 : 200000; if (n > cap) n = cap;
        uint32_t pc = pc_of(e);
        if (rreg(e, UC_ARM_REG_CPSR) & 0x20) pc |= 1;
        uc_err err;
        uint64_t c0 = e->clock;
        if (e->fast) {
            /* Unicorn's instruction count limit instruments every instruction; instead the slice
             * ends on the emulated clock (block hook). One step ~ 7/16 clock, as measured with
             * counted slices, so step-based schedules (key presses) keep their timing. */
            e->clock_limit = c0 + (n * 7 + 15) / 16;
            err = uc_emu_start(e->uc, pc, 0xFFFFFFFFu, 0, 0);
            e->clock_limit = 0;
            uint64_t used = (e->clock - c0) * 16 / 7;
            if (!e->irq_wanted && !e->stop_reason && err == UC_ERR_OK) used = n;
            n = used < n ? used : n;
            if (!n) n = 1;
        } else err = uc_emu_start(e->uc, pc, 0xFFFFFFFFu, 0, n);
        if (e->map_wanted && (err == UC_ERR_READ_UNMAPPED || err == UC_ERR_WRITE_UNMAPPED || err == UC_ERR_FETCH_UNMAPPED)) {
            /* first touch of an unmapped page (on_unmapped): map it, then retry the instruction */
            if (!e->fast) { uint64_t used = (e->clock - c0) * 16 / 7; n = used < n ? used : n; }
            if (map_pending(e)) { e->steps_done += n; continue; }
        }
        e->map_wanted = false;
        if (err != UC_ERR_OK) {
            snprintf(e->stop_buf, sizeof e->stop_buf, "%s at pc=%08x", uc_strerror(err), pc_of(e));
            e->stop_reason = e->stop_buf;
            break;
        }
        e->steps_done += n;
        if (e->irq_wanted) {
            e->irq_wanted = false;
            if (irq_line(e) && !(rreg(e, UC_ARM_REG_CPSR) & 0x80)) {
                take_exception(e, 0x18, 0x12, pc_of(e) + 4);              /* IRQ: LR = next + 4 */
                e->irqs_taken++;
            }
        }
    }
    return e->stop_reason;
}

void t369_set_suppress_fatal(t369 *e, bool on) { e->suppress_fatal = on; }
/* Run until the emulated clock reaches `target` (real-time pacing: T369_CLOCK_HZ per phone second). */
const char *t369_run_until_clock(t369 *e, uint64_t target) {
    const char *r = NULL;
    while (e->clock < target && !r) r = t369_run(e, e->steps_done + (target - e->clock) * 16 / 7 + 1);
    return r;
}
void t369_set_fast(t369 *e, bool on) {
    e->fast = on; e->count_blocks = !on; e->idle_skip = on;
    if (on && !e->hle_hooked) {
        uc_hook h;
        uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_loop_copy, e, LOOP_COPY, LOOP_COPY);
        uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_loop_fill, e, LOOP_FILL, LOOP_FILL);
        uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_delay_loop, e, DELAY_LOOP, DELAY_LOOP);
        uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_loop_memset, e, LOOP_MEMSET, LOOP_MEMSET);
        uc_hook_add(e->uc, &h, UC_HOOK_CODE, on_loop_copy16, e, LOOP_COPY16, LOOP_COPY16);
        e->hle_hooked = true;
    }
}
void t369_set_gpio_inputs(t369 *e, uint32_t levels) { e->gpio_in = levels; }
void t369_set_stop_on_restart(t369 *e, bool on) { e->stop_on_restart = on; }
void t369_pmu_preset(t369 *e, uint8_t reg, uint8_t val) { e->pmu.regs[reg] = val; }
uint64_t t369_clock(const t369 *e) { return e->clock; }
uint64_t t369_steps(const t369 *e) { return e->steps_done; }
uint32_t t369_reg(const t369 *e, int id) { uint32_t v = 0; uc_reg_read(e->uc, id, &v); return v; }
bool t369_mem_read(t369 *e, uint32_t addr, void *buf, size_t len) { return uc_mem_read(e->uc, addr, buf, len) == UC_ERR_OK; }
size_t t369_faults(const t369 *e, const t369_fault **out) { *out = e->faults; return e->nfaults; }
size_t t369_pmu_log(const t369 *e, const t369_pmu_access **out) { *out = e->pmu_log; return e->npmu; }
size_t t369_i2c_log(const t369 *e, int bus, const t369_i2c_txn **out) { *out = e->i2c[bus].txn; return e->i2c[bus].ntxn; }

/* --------------------------------------------- report ------------------------------------- */
static int cmp_u32(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }

void t369_report(t369 *e, void *fp) {
    FILE *f = fp;
    static const char *names[] = {"R0","R1","R2","R3","R4","R5","R6","R7","R8","R9","R10","R11","R12","SP","LR","PC","CPSR"};
    static const int ids[] = {UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5,
                              UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
                              UC_ARM_REG_R12, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR};
    fprintf(f, "\n== stop: %s (steps %llu, clock %llu)\nregs:", e->stop_reason ? e->stop_reason : "step budget used",
            (unsigned long long)e->steps_done, (unsigned long long)e->clock);
    for (int i = 0; i < 17; i++) fprintf(f, " %s=%08x", names[i], rreg(e, ids[i]));
    fprintf(f, "\n== semihosting calls:");
    for (int i = 0; i < 32; i++) if (e->semihost[i]) fprintf(f, " %#x:%llu", i, (unsigned long long)e->semihost[i]);
    fprintf(f, "  SWIs: %llu  restarts: %llu\n", (unsigned long long)e->swis, (unsigned long long)e->restarts);
    size_t lvl1 = 0; for (size_t i = 0; i < e->nfaults; i++) lvl1 += e->faults[i].level == 1;
    fprintf(f, "== firmware errors: %zu reported, %zu fatal (suppressed=%s)\n", e->nfaults, lvl1, e->suppress_fatal ? "yes" : "no");
    for (size_t i = 0; i < e->nfaults; i++) {
        bool dup = false;
        for (size_t j = 0; j < i; j++) if (e->faults[j].code == e->faults[i].code && e->faults[j].caller == e->faults[i].caller) dup = true;
        if (!dup) fprintf(f, "     level %u code %#010x from %08x (first at clock %llu)\n", e->faults[i].level,
                          e->faults[i].code, e->faults[i].caller, (unsigned long long)e->faults[i].clock);
    }
    fprintf(f, "== IRQs: taken %llu; raised:", (unsigned long long)e->irqs_taken);
    for (int n = 0; n < 64; n++) if (e->raised[n]) fprintf(f, " %d:%llu", n, (unsigned long long)e->raised[n]);
    fprintf(f, "; delivered:");
    for (int n = 0; n < 64; n++) if (e->delivered[n]) fprintf(f, " %d:%llu", n, (unsigned long long)e->delivered[n]);
    fprintf(f, "\n");
    for (int i = 0; i < 2; i++) {
        i2c_bus *b = &e->i2c[i];
        if (!b->ntxn) continue;
        fprintf(f, "== I2C %08x: %zu transactions; first 30:\n", b->base, b->ntxn);
        for (size_t k = 0; k < b->ntxn && k < 30; k++) {
            fprintf(f, "     %#04x %c", b->txn[k].addr, b->txn[k].rw);
            for (int j = 0; j < b->txn[k].n; j++) fprintf(f, " %02x", b->txn[k].data[j]);
            fprintf(f, "\n");
        }
    }
    if (e->audio_faked) fprintf(f, "== audio: %llu HAU requests answered (silent)%c", (unsigned long long)e->audio_faked, 10);
    if (e->hle_loops) fprintf(f, "== native loops: %llu%c", (unsigned long long)e->hle_loops, 10);
    if (e->idle_skips) fprintf(f, "== idle: skipped %llu times, %.1f%% of emulated time (%.1f s)%c", (unsigned long long)e->idle_skips,
                               e->clock ? 100.0 * (double)e->idle_clock / (double)e->clock : 0.0, (double)e->idle_clock / 262144.0 * 0.004615, 10);
    if (e->delay_skips) fprintf(f, "== busy-wait delays: skipped %llu times, %.1f%% of emulated time%c", (unsigned long long)e->delay_skips,
                                e->clock ? 100.0 * (double)e->delay_clock / (double)e->clock : 0.0, 10);
    if (e->audio_out) fprintf(f, "== DSP audio: %s, %s, pos %x target %x, ring %08x size %x, %llu waits, %llu repeated interrupts%c",
                              e->aud_active ? "streaming" : "idle", e->aud_armed ? "armed" : "not armed", e->aud_pos,
                              e->aud_target, e->aud_ring, e->aud_size, (unsigned long long)e->aud_underruns,
                              (unsigned long long)e->aud_refires, 10);
    if (e->audio_out && e->dsp_frame_events) fprintf(f, "== DSP frame events (manager callbacks): %llu%c", (unsigned long long)e->dsp_frame_events, 10);
    if (e->audio_out) fprintf(f, "   IRQ 19: pending %d, enabled %d, in service %d (top %d), CPSR %08x%c", (int)(e->pending >> 19 & 1),
                              (int)(~stored(e, INTC + 0x10) >> 19 & 1), e->n_in_service,
                              e->n_in_service ? e->in_service[e->n_in_service - 1] : -1, rreg(e, UC_ARM_REG_CPSR), 10);
    if (e->disk)
        fprintf(f, "== disk /a/ (FAT image, %u sectors): opens %llu, sectors read %llu, written %llu\n", e->disk_sectors,
                (unsigned long long)e->disk_opens, (unsigned long long)e->disk_reads, (unsigned long long)e->disk_writes);
    fprintf(f, "== NOR flash: buffer-program cmds %llu, sector-erase cmds %llu, other %llu; erases %llu, programs %llu\n",
            (unsigned long long)e->cmd_buffer, (unsigned long long)e->cmd_erase, (unsigned long long)e->cmd_other,
            (unsigned long long)e->erases, (unsigned long long)e->programs);
    fprintf(f, "== OneNAND commands:");
    for (int c = 0; c < 256; c++) if (e->nand_cmds[c]) fprintf(f, " %#04x:%llu", c, (unsigned long long)e->nand_cmds[c]);
    fprintf(f, "\n");
    for (int u = 0; u < 2; u++)
        if (e->nuart[u]) {
            fprintf(f, "== UART %08x output (%zu chars): ", u ? 0x50404000 : 0x50403000, e->nuart[u]);
            for (size_t k = 0; k < e->nuart[u] && k < 3000; k++) { unsigned char c = (unsigned char)e->uart[u][k];
                if (c >= 32 && c < 127) fputc(c, f); else fprintf(f, "\\x%02x", c); }
            fprintf(f, "\n");
        }
    if (e->nconsole) fprintf(f, "== debug console: %.*s\n", (int)e->nconsole, e->console);
    fprintf(f, "== last blocks before stop:");
    for (size_t k = 0; k < 40; k++) {
        size_t idx = (e->recent_pos - 40 + k) % RECENT_CAP;
        if (e->recent_pos >= 40) fprintf(f, " %08x", e->recent[idx]);
    }
    fprintf(f, "\n\n== hottest code blocks (polling loops show up here):\n");
    block_ent top[12] = {{0}};
    for (uint32_t i = 0; i < BLOCK_HASH; i++) {
        block_ent b = e->blocks[i];
        if (!b.count) continue;
        for (int k = 0; k < 12; k++) if (b.count > top[k].count) { memmove(&top[k + 1], &top[k], (11 - k) * sizeof top[0]); top[k] = b; break; }
    }
    for (int k = 0; k < 12 && top[k].count; k++) fprintf(f, "  %08x  x%llu\n", top[k].addr, (unsigned long long)top[k].count);
    uint32_t bases[MAX_PAGES]; for (int i = 0; i < e->npages; i++) bases[i] = e->pages[i]->base;
    qsort(bases, (size_t)e->npages, sizeof bases[0], cmp_u32);
    fprintf(f, "\n== peripheral pages touched:");
    for (int i = 0; i < e->npages; i++) fprintf(f, " %08x", bases[i]);
    fprintf(f, "\n== extra RAM pages auto-mapped:");
    for (int i = 0; i < e->nram; i++) fprintf(f, " %08x", e->ram_pages[i]);
    fprintf(f, "\n== TCM pages mapped:");
    for (int i = 0; i < e->ntcm; i++) fprintf(f, " %08x", e->tcm_pages[i]);
    fprintf(f, "\n\n== registers, most used (top 40):\n");
    typedef struct { uint32_t addr, n, pc; char kind; } regstat;
    regstat rtop[40] = {{0}};
    size_t distinct = 0;
    for (int i = 0; i < e->npages; i++) {
        periph_page *p = e->pages[i];
        for (uint32_t off = 0; off < PAGE; off++)
            for (int k2 = 0; k2 < 2; k2++) {
                uint32_t n = k2 ? p->nwrite[off] : p->nread[off];
                if (!n) continue;
                distinct++;
                regstat r = {p->base + off, n, k2 ? p->pc_write[off] : p->pc_read[off], k2 ? 'w' : 'r'};
                for (int k = 0; k < 40; k++) if (r.n > rtop[k].n) { memmove(&rtop[k + 1], &rtop[k], (39 - k) * sizeof rtop[0]); rtop[k] = r; break; }
            }
    }
    for (int k = 0; k < 40 && rtop[k].n; k++)
        fprintf(f, "  %c %08x  x%-8u first pc %08x  last value %08x\n", rtop[k].kind, rtop[k].addr, rtop[k].n,
                rtop[k].pc, t369_periph_value(e, rtop[k].addr));
    fprintf(f, "  (%zu distinct register accesses)\n", distinct);
}

/* RTOS task table (found from the kernel's "make ready" routine at 0x20851F0C):
 *   0x300E12C4 + id*0x3C:  +0x00 list link, +0x04 saved SP, +0x08 stack base, +0x0C stack size,
 *   +0x10/+0x14 list head/tail (message queue?), +0x38 priority, +0x39 task number, +0x3A state
 *   (3 = ready; 0x13 seen on blocked tasks). */
#define TASK_TABLE 0x300E12C4u
#define TASK_SIZE  0x3Cu
static bool in_code(uint32_t v) { return v >= 0x200A0000u && v < FLASH_BASE + MAIN_OFFSET + 0x1800000u; }

void t369_print_tasks(t369 *e, void *fp, int max_frames) {
    FILE *f = fp;
    uint32_t cur = 0;
    fprintf(f, "== RTOS tasks (table %08x, %u bytes each)\n", TASK_TABLE, TASK_SIZE);
    for (int i = 0; i < 256; i++) {
        uint8_t t[TASK_SIZE];
        if (!t369_mem_read(e, TASK_TABLE + i * TASK_SIZE, t, TASK_SIZE)) break;
        uint32_t link, sp, sbase, ssize, q0, q1;
        memcpy(&link, t, 4); memcpy(&sp, t + 4, 4); memcpy(&sbase, t + 8, 4); memcpy(&ssize, t + 12, 4);
        memcpy(&q0, t + 16, 4); memcpy(&q1, t + 20, 4);
        if (ssize == 0 || ssize > 0x100000 || sbase < RAM_BASE || sbase >= RAM_BASE + RAM_SIZE) {
            if (i > 0 && ssize == 0 && sbase == 0) break;
            continue;
        }
        uint8_t prio = t[0x38], num = t[0x39], state = t[0x3A];
        uint32_t used = sbase + ssize > sp ? sbase + ssize - sp : 0;
        fprintf(f, "task %3d (#%3u) prio %3u state %02x  sp %08x  stack %08x+%-5u used %-5u queue %08x/%08x\n  ",
                i, num, prio, state, sp, sbase, ssize, used, q0, q1);
        int frames = 0;
        for (uint32_t a = sp; a + 4 <= sbase + ssize && frames < max_frames; a += 4) {
            uint32_t v = 0;
            if (!t369_mem_read(e, a, &v, 4)) break;
            if (in_code(v & ~1u)) { fprintf(f, " %08x%s", v & ~1u, (v & 1) ? "" : "a"); frames++; }
        }
        fprintf(f, "\n");
        (void)cur; (void)link;
    }
}

/* ---- call tracing: log calls to chosen functions with args, caller and return value ---- */
typedef struct { uint32_t fn, r0, r1, r2, r3, lr, ret; uint64_t clock; bool returned; uint8_t mem[64]; } call_rec;
typedef struct { t369 *e; uint32_t fn; } trace_ctx;
static call_rec g_calls[4096]; static size_t g_ncalls;   /* diagnostics only */

static void trace_ret(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)size;
    t369 *e = ud;
    for (size_t i = g_ncalls; i-- > 0;)
        if (!g_calls[i].returned && g_calls[i].lr == (uint32_t)addr) {
            g_calls[i].returned = true; g_calls[i].ret = rreg(e, UC_ARM_REG_R0); break;
        }
    (void)uc;
}
static void trace_entry(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)size;
    trace_ctx *c = ud;
    t369 *e = c->e;
    if (g_ncalls >= sizeof g_calls / sizeof g_calls[0]) return;
    if (e->clock < e->trace_from) return;
    if (e->trace_filter && (rreg(e, UC_ARM_REG_R0) & 0xFF) != e->trace_match &&
        (rreg(e, UC_ARM_REG_R1) & 0xFF) != e->trace_match) return;      /* keep the log for matches */
    if (e->trace_min_r1 && rreg(e, UC_ARM_REG_R1) < e->trace_min_r1) return;
    call_rec *r = &g_calls[g_ncalls++];
    r->fn = (uint32_t)addr; r->clock = e->clock; r->returned = false;
    r->r0 = rreg(e, UC_ARM_REG_R0); r->r1 = rreg(e, UC_ARM_REG_R1);
    r->r2 = rreg(e, UC_ARM_REG_R2); r->r3 = rreg(e, UC_ARM_REG_R3);
    r->lr = rreg(e, UC_ARM_REG_LR) & ~1u;
    if (e->trace_mem && e->trace_mem_reg == 13) {        /* backtrace: code addresses found on the stack */
        uint32_t st[256] = {0}, *bt = (uint32_t *)r->mem; int nb = 0;
        uc_mem_read(uc, rreg(e, UC_ARM_REG_SP), st, sizeof st);
        memset(r->mem, 0, sizeof r->mem);
        for (int i = 0; i < 256 && nb < 16; i++)
            if (st[i] >= FLASH_BASE + MAIN_OFFSET && st[i] < FLASH_BASE + MAIN_OFFSET + e->main_len) bt[nb++] = st[i];
    } else if (e->trace_mem) uc_mem_read(uc, rreg(e, UC_ARM_REG_R0 + e->trace_mem_reg) + e->trace_mem_off, r->mem, e->trace_mem);
    static uint32_t ret_sites[1024]; static size_t nret;      /* one return hook per call site */
    for (size_t i = 0; i < nret; i++) if (ret_sites[i] == r->lr) return;
    if (nret < 1024) {
        ret_sites[nret++] = r->lr;
        uc_hook h;
        uc_hook_add(uc, &h, UC_HOOK_CODE, trace_ret, e, r->lr, r->lr + 1);
    }
}
void t369_trace_filter(t369 *e, uint32_t match) { e->trace_filter = true; e->trace_match = match; }
void t369_trace_min_r1(t369 *e, uint32_t min) { e->trace_min_r1 = min; }
void t369_trace_from(t369 *e, uint64_t clock) { e->trace_from = clock; }
void t369_trace_mem(t369 *e, uint32_t n, int reg) { e->trace_mem = n > 64 ? 64 : n; e->trace_mem_reg = reg & 0xFF; e->trace_mem_off = (uint32_t)reg >> 8; }
void t369_trace_function(t369 *e, uint32_t fn) {
    trace_ctx *c = malloc(sizeof *c);
    if (!c) return;
    c->e = e; c->fn = fn & ~1u;
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, trace_entry, c, c->fn, c->fn + 1);
}
static void path_entry(uc_engine *uc, uint64_t addr, uint32_t size, void *ud) {
    (void)uc; (void)addr; (void)size;
    t369 *e = ud;
    if (e->path_state != 0 || e->clock < e->trace_from) return;   /* first call from --trace-from on */
    e->path_state = 1;
    e->path_ret = rreg(e, UC_ARM_REG_LR) & ~1u;
    e->path_sp = rreg(e, UC_ARM_REG_SP);
}
void t369_record_path(t369 *e, uint32_t fn) {
    e->path_fn = fn & ~1u;
    e->path = calloc(200000, sizeof *e->path);
    uc_hook h;
    uc_hook_add(e->uc, &h, UC_HOOK_CODE, path_entry, e, e->path_fn, e->path_fn + 1);
}
void t369_print_path(t369 *e, void *fp) {
    FILE *f = fp;
    fprintf(f, "== path through %08x (%zu blocks, %s):\n", e->path_fn, e->npath,
            e->path_state == 2 ? "returned" : e->path_state == 1 ? "still inside" : "never called");
    for (size_t i = 0; i < e->npath; i++)
        fprintf(f, "  %08x r0=%08x r1=%08x r2=%08x\n", e->path[i].addr, e->path[i].r0, e->path[i].r1, e->path[i].r2);
}
void t369_print_traces(t369 *e, void *fp, uint32_t only_r0_low8, bool filter) {
    FILE *f = fp;
    fprintf(f, "== traced calls (%zu):\n", g_ncalls);
    for (size_t i = 0; i < g_ncalls; i++) {
        call_rec *r = &g_calls[i];
        if (filter && (r->r0 & 0xFF) != only_r0_low8 && (r->r1 & 0xFF) != only_r0_low8) continue;
        fprintf(f, "  %10llu %08x(r0=%08x r1=%08x r2=%08x r3=%08x) from %08x -> %s%08x\n",
                (unsigned long long)r->clock, r->fn, r->r0, r->r1, r->r2, r->r3, r->lr,
                r->returned ? "" : "(no return yet) ", r->returned ? r->ret : 0);
        if (e->trace_mem && e->trace_mem_reg == 13) {
            fprintf(f, "             stack:");
            for (int k = 0; k < 16 && ((uint32_t *)r->mem)[k]; k++) fprintf(f, " %08x", ((uint32_t *)r->mem)[k]);
            fputc(10, f);
        } else if (e->trace_mem) {
            fprintf(f, "             [r%d+%x]", e->trace_mem_reg, e->trace_mem_off);
            for (uint32_t k = 0; k < e->trace_mem; k++) fprintf(f, " %02x", r->mem[k]);
            fputc(10, f);
        }
    }
}

void t369_print_blocks(t369 *e, uint32_t lo, uint32_t hi, void *fp) {
    FILE *f = fp;
    uint32_t *addrs = malloc(sizeof(uint32_t) * 65536); size_t n = 0;
    if (!addrs) return;
    for (uint32_t i = 0; i < BLOCK_HASH && n < 65536; i++)
        if (e->blocks[i].count && e->blocks[i].addr >= lo && e->blocks[i].addr < hi) addrs[n++] = e->blocks[i].addr;
    qsort(addrs, n, sizeof addrs[0], cmp_u32);
    fprintf(f, "== code blocks executed in %08x-%08x (%zu):\n", lo, hi, n);
    for (size_t k = 0; k < n; k++) {
        uint32_t h = (addrs[k] * 2654435761u) >> 11 & (BLOCK_HASH - 1);
        for (uint32_t i = 0; i < BLOCK_HASH; i++) {
            block_ent *b = &e->blocks[(h + i) & (BLOCK_HASH - 1)];
            if (b->addr == addrs[k] && b->count) { fprintf(f, "  %08x x%llu\n", b->addr, (unsigned long long)b->count); break; }
        }
    }
    free(addrs);
}

void t369_print_regs_by_pc(t369 *e, uint32_t lo, uint32_t hi, void *fp) {
    FILE *f = fp;
    fprintf(f, "== registers first touched by code in %08x-%08x:\n", lo, hi);
    for (int i = 0; i < e->npages; i++) {
        periph_page *p = e->pages[i];
        for (uint32_t off = 0; off < PAGE; off++) {
            bool r = p->nread[off] && p->pc_read[off] >= lo && p->pc_read[off] < hi;
            bool w = p->nwrite[off] && p->pc_write[off] >= lo && p->pc_write[off] < hi;
            if (r || w)
                fprintf(f, "  %08x reads %-7u (first pc %08x) writes %-7u (first pc %08x) value %08x\n", p->base + off,
                        p->nread[off], p->pc_read[off], p->nwrite[off], p->pc_write[off], t369_periph_value(e, p->base + off));
        }
    }
}

void t369_print_page(t369 *e, uint32_t base, void *fp) {
    FILE *f = fp;
    periph_page *p = find_page(e, base & ~(PAGE - 1));
    if (!p) { fprintf(f, "== page %08x: never touched\n", base); return; }
    fprintf(f, "== page %08x:\n", p->base);
    for (uint32_t off = 0; off < PAGE; off++) {
        if (!p->nread[off] && !p->nwrite[off]) continue;
        fprintf(f, "  +%03x  reads %-8u writes %-8u value %08x  first read pc %08x  first write pc %08x\n", off,
                p->nread[off], p->nwrite[off], t369_periph_value(e, p->base + off), p->pc_read[off], p->pc_write[off]);
    }
}

void t369_dump_access_log(t369 *e, void *fp) {
    FILE *f = fp;
    size_t start = (e->log_pos + LOG_CAP - e->log_len) % LOG_CAP;
    for (size_t i = 0; i < e->log_len; i++) {
        access_rec *r = &e->log[(start + i) % LOG_CAP];
        fprintf(f, "%10llu %08x %c %08x %u %08x\n", (unsigned long long)r->clock, r->pc, r->kind, r->addr, r->size, r->val);
    }
}
