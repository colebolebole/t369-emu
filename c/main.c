/* t369emu: command-line front end for the T369 emulator core.
 *
 * usage: t369emu [options]
 *   --fw DIR              firmware folder (default ..\..\downloads\t369fw\T369UVJK3 relative to the exe)
 *   --steps N             instruction budget (default 200000000; suffixes k/m/g allowed)
 *   --keep-fatal          let firmware fatal errors run their real handler (crash dump + reset)
 *   --stop-on-restart     stop when execution returns to address 0
 *   --pmu RR=VV           preset power-chip register RR (hex) to VV (hex); repeatable
 *   --at STEPS:pmu:RR=VV  at that step count, set power-chip register RR to VV; repeatable
 *   --at STEPS:irq:N      at that step count, raise interrupt source N; repeatable
 *   --pmu-log             print every power-chip register access with its time
 *   --i2c-log             print every I2C transaction on both buses
 *   --faults              print every firmware error report (not just unique ones)
 *   --log FILE            write the most recent 300k peripheral accesses to FILE
 *   --regs-from LO:HI     list registers first touched by code in that address range; repeatable
 *   --disk FILE           FAT image served as drive /a/ (default ../disk/tfs_a.img if present)
 *   --no-disk             no file system image (drive /a/ stays unmounted)
 *   --watch ADDR:LEN      log CPU writes to a memory range (pc, value); from --trace-from on
 *   --shot FILE           save the emulated screen as a BMP at the end of the run
 *   --shot-every N        also save PREFIX_<steps>.bmp every N steps when the screen changed
 *   --shot-prefix P       file prefix for --shot-every (default \"shot\")
 *   --at N:key:K          press key K at step N: a matrix position R,C or a name (0-9 * # clear lsoft rsoft send ok
 *                         up down left right volup voldown);
 *                         --at N:keyup:K releases it. Hold keys ~30M steps: HKBD debounces for ~16M
 *   --no-sim              boot without the fake SIM card (\"Insert SIM\")
 *   --net                 fake GSM network (registration; --at T:call:NUMBER, T:hangup:, T:sms:NUMBER:TEXT)
 *   --sim-log             list the SIM commands the phone sent
 *   --path FN             record every block executed during the first call of FN, with r0-r2
 *   --trace FN            log calls to function FN (hex) with r0-r3, caller, return value; repeatable
 *   --trace-match XX      only print traced calls whose r0 or r1 low byte is XX (hex)
 *   --blocks LO:HI        list code blocks executed in that range with counts; repeatable
 *   --gpio HEX            GPIO input levels at 0x50303070 (default ffffffff: idle high, no microSD card)
 *   --skip FN             make firmware function FN return immediately (r0 = 0); repeatable
 *   --trace-mem N         also record N bytes (<= 64) at r3 for each traced call (e.g. a message)
 *   --profile-from N      count executed blocks per 64 KB region from emulated clock N
 *   --trace-mem-reg R     register whose target --trace-mem records (0-12, default 3), optionally +OFF (hex);
                           13 = backtrace
                           (code addresses found on the stack at each traced call)
 *   --trace-from N        record traced calls only from emulated clock N on (clock ~ half the steps)
 *   --trace-min-r1 HEX    only record traced calls whose r1 >= HEX (e.g. large memset sizes)
 *   --tasks               list RTOS tasks with the code addresses found on their stacks
 *   --page ADDR           print every accessed register of that 4 KB device page; repeatable
 *   --dump ADDR:LEN       hex-dump emulated memory at the end (hex values); repeatable
 *   --dump-file FILE      write the --dump regions as raw binary to FILE instead
 *   --fw-log FILE         write the firmware's own debug trace output to FILE
 *   --msgs P,P,..         also log kernel messages to/from these process ids (hex) in the --fw-log file
 *   --wav FILE            write the sound the phone plays (emulated DSP output) to a WAV file
 *   --load-state FILE     start from a saved phone state (settings, files; see t369_save_state)
 *   --save-state FILE     save the phone state at the end of the run
 *   --exact               exact instruction-counted run slices (about 4x slower; adds hot-block statistics)
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "t369.h"

typedef struct { unsigned long long at; char kind; unsigned a, b; const char *str; } event;

static unsigned long long parse_count(const char *s) {
    char *end; double v = strtod(s, &end);
    if (*end == 'k' || *end == 'K') v *= 1e3;
    else if (*end == 'm' || *end == 'M') v *= 1e6;
    else if (*end == 'g' || *end == 'G') v *= 1e9;
    return (unsigned long long)v;
}
/* Writes the emulated screen as a 24-bit BMP. Returns 1 if it differs from the previous call's frame. */
static int write_shot(t369 *e, const char *path, int only_if_changed) {
    static uint16_t px[T369_SCREEN_W * T369_SCREEN_H], prev[T369_SCREEN_W * T369_SCREEN_H];
    static int have_prev;
    if (!t369_screen(e, px)) return 0;
    int changed = !have_prev || memcmp(px, prev, sizeof px) != 0;
    memcpy(prev, px, sizeof px); have_prev = 1;
    if (only_if_changed && !changed) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    const int w = T369_SCREEN_W, h = T369_SCREEN_H, row = w * 3, size = 54 + row * h;
    unsigned char hdr[54] = {'B', 'M'};
    #define PUT32(o, v) do { hdr[o] = (unsigned char)(v); hdr[o+1] = (unsigned char)((v) >> 8); hdr[o+2] = (unsigned char)((v) >> 16); hdr[o+3] = (unsigned char)((v) >> 24); } while (0)
    PUT32(2, size); PUT32(10, 54); PUT32(14, 40); PUT32(18, w); PUT32(22, h);
    hdr[26] = 1; hdr[28] = 24; PUT32(34, row * h);
    #undef PUT32
    fwrite(hdr, 1, 54, f);
    unsigned char line[T369_SCREEN_W * 3];
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            uint16_t c = px[y * w + x];
            line[x * 3 + 0] = (unsigned char)((c & 0x1F) * 255 / 31);
            line[x * 3 + 1] = (unsigned char)(((c >> 5) & 0x3F) * 255 / 63);
            line[x * 3 + 2] = (unsigned char)(((c >> 11) & 0x1F) * 255 / 31);
        }
        fwrite(line, 1, sizeof line, f);
    }
    fclose(f);
    return 1;
}
/* Keypad matrix positions found by pressing each one on the emulated phone (see README). */
static const struct { const char *name; unsigned row, col; } KEYS[] = {
    {"0", 2, 0}, {"1", 2, 1}, {"2", 2, 2}, {"*", 2, 3}, {"#", 2, 4},
    {"3", 3, 0}, {"4", 3, 1}, {"5", 3, 2}, {"6", 3, 3}, {"9", 3, 4},
    {"7", 4, 0}, {"8", 4, 1},
    {"clear", 1, 4}, {"lsoft", 1, 0}, {"rsoft", 0, 1}, {"send", 1, 2},
    {"ok", 0, 3}, {"left", 0, 2}, {"right", 0, 4}, {"up", 0, 0}, {"down", 1, 3},
    {"volup", 4, 4}, {"voldown", 4, 3},
};
/* "R,C" or a key name -> matrix position */
static int key_pos(const char *s, unsigned *row, unsigned *col) {
    if (sscanf(s, "%u,%u", row, col) == 2) return 1;
    for (size_t i = 0; i < sizeof KEYS / sizeof KEYS[0]; i++)
        if (!strcmp(s, KEYS[i].name)) { *row = KEYS[i].row; *col = KEYS[i].col; return 1; }
    fprintf(stderr, "unknown key %s%c", s, 10);
    exit(2);
}
/* --wav: the emulated DSP's audio output, written as a 16-bit PCM WAV file. */
typedef struct { FILE *f; unsigned long bytes; int channels, rate; } wav_out;
static void put32(FILE *f, unsigned long v) { for (int i = 0; i < 4; i++) fputc((int)(v >> (8 * i)) & 0xFF, f); }
static void put16(FILE *f, unsigned v) { fputc((int)v & 0xFF, f); fputc((int)(v >> 8) & 0xFF, f); }
static void wav_header(wav_out *w) {
    fseek(w->f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, w->f); put32(w->f, 36 + w->bytes); fwrite("WAVEfmt ", 1, 8, w->f);
    put32(w->f, 16); put16(w->f, 1); put16(w->f, (unsigned)w->channels); put32(w->f, (unsigned long)w->rate);
    put32(w->f, (unsigned long)w->rate * 2ul * (unsigned long)w->channels); put16(w->f, 2u * (unsigned)w->channels); put16(w->f, 16);
    fwrite("data", 1, 4, w->f); put32(w->f, w->bytes);
}
static void wav_pcm(void *ud, const int16_t *frames, int nframes, int channels, int rate) {
    wav_out *w = ud;
    if (!w->f) return;
    if (!w->rate) { w->rate = rate; w->channels = channels; wav_header(w); }
    fseek(w->f, 0, SEEK_END);
    w->bytes += (unsigned long)fwrite(frames, 2, (size_t)nframes * (size_t)channels, w->f) * 2ul;
}
static int cmp_event(const void *x, const void *y) {
    const event *a = x, *b = y; return a->at < b->at ? -1 : a->at > b->at;
}

int main(int argc, char **argv) {
    const char *fw = NULL, *logpath = NULL, *err = NULL;
    unsigned long long steps = 200000000ULL;
    int show_tasks = 0;
    unsigned trace_min = 0; unsigned long long trace_from = 0; unsigned trace_mem = 0; int trace_reg = 3; unsigned long long prof_from = 0; int prof = 0;
    unsigned skips[16]; int nskip = 0;
    unsigned gpio = 0; int set_gpio = 0;
    unsigned blk_lo[16], blk_hi[16]; int nblk = 0;
    unsigned path_fn = 0;
    const char *shot = NULL, *shot_prefix = "shot"; unsigned long long shot_every = 0;
    unsigned watch_lo[8], watch_hi[8]; int nwatch = 0;
    unsigned traces[16]; int ntrace = 0; unsigned trace_match = 0; int trace_filter = 0;
    unsigned range_lo[16], range_hi[16]; int nrange = 0;
    int keep_fatal = 0, stop_restart = 0, pmu_log = 0, i2c_log = 0, all_faults = 0;
    unsigned pre_reg[64], pre_val[64]; int npre = 0;
    event ev[512]; int nev = 0;
    unsigned pages[64]; int npage = 0;
    unsigned dump_addr[16], dump_len[16]; int ndump = 0; const char *dumpfile = NULL;
    static char default_fw[1024], default_disk[1024];
    const char *disk = NULL; int no_disk = 0, no_sim = 0, sim_log = 0;
    const char *fwlog_path = NULL; unsigned char msgp[64]; int nmsgp = 0;
    const char *wav_path = NULL; static wav_out wav; int fast = 1;
    const char *load_state = NULL, *save_state = NULL; int net = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--fw") && i + 1 < argc) fw = argv[++i];
        else if (!strcmp(a, "--steps") && i + 1 < argc) steps = parse_count(argv[++i]);
        else if (!strcmp(a, "--keep-fatal")) keep_fatal = 1;
        else if (!strcmp(a, "--stop-on-restart")) stop_restart = 1;
        else if (!strcmp(a, "--pmu-log")) pmu_log = 1;
        else if (!strcmp(a, "--i2c-log")) i2c_log = 1;
        else if (!strcmp(a, "--faults")) all_faults = 1;
        else if (!strcmp(a, "--tasks")) show_tasks = 1;
        else if (!strcmp(a, "--trace-mem") && i + 1 < argc) trace_mem = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(a, "--trace-mem-reg") && i + 1 < argc) { unsigned r = 3, off = 0; sscanf(argv[++i], "%u+%x", &r, &off); trace_reg = (int)(r | off << 8); }
        else if (!strcmp(a, "--profile-from") && i + 1 < argc) { prof_from = parse_count(argv[++i]); prof = 1; }
        else if (!strcmp(a, "--trace-from") && i + 1 < argc) trace_from = parse_count(argv[++i]);
        else if (!strcmp(a, "--trace-min-r1") && i + 1 < argc) trace_min = (unsigned)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(a, "--skip") && i + 1 < argc && nskip < 16) skips[nskip++] = (unsigned)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(a, "--gpio") && i + 1 < argc) { gpio = (unsigned)strtoul(argv[++i], NULL, 16); set_gpio = 1; }
        else if (!strcmp(a, "--blocks") && i + 1 < argc && nblk < 16) {
            if (sscanf(argv[++i], "%x:%x", &blk_lo[nblk], &blk_hi[nblk]) == 2) nblk++;
        }
        else if (!strcmp(a, "--disk") && i + 1 < argc) disk = argv[++i];
        else if (!strcmp(a, "--no-disk")) no_disk = 1;
        else if (!strcmp(a, "--no-sim")) no_sim = 1;
        else if (!strcmp(a, "--fw-log") && i + 1 < argc) fwlog_path = argv[++i];
        else if (!strcmp(a, "--wav") && i + 1 < argc) wav_path = argv[++i];
        else if (!strcmp(a, "--load-state") && i + 1 < argc) load_state = argv[++i];
        else if (!strcmp(a, "--save-state") && i + 1 < argc) save_state = argv[++i];
        else if (!strcmp(a, "--fast")) fast = 1;
        else if (!strcmp(a, "--exact")) fast = 0;
        else if (!strcmp(a, "--msgs") && i + 1 < argc) {
            char *s = argv[++i];
            while (*s && nmsgp < 64) { msgp[nmsgp++] = (unsigned char)strtoul(s, &s, 16); if (*s == ',') s++; else break; }
        }
        else if (!strcmp(a, "--sim-log")) sim_log = 1;
        else if (!strcmp(a, "--net")) net = 1;
        else if (!strcmp(a, "--watch") && i + 1 < argc && nwatch < 8) {
            if (sscanf(argv[++i], "%x:%x", &watch_lo[nwatch], &watch_hi[nwatch]) == 2) { watch_hi[nwatch] += watch_lo[nwatch]; nwatch++; }
        }
        else if (!strcmp(a, "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!strcmp(a, "--shot-every") && i + 1 < argc) shot_every = parse_count(argv[++i]);
        else if (!strcmp(a, "--shot-prefix") && i + 1 < argc) shot_prefix = argv[++i];
        else if (!strcmp(a, "--path") && i + 1 < argc) path_fn = (unsigned)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(a, "--trace") && i + 1 < argc && ntrace < 16) traces[ntrace++] = (unsigned)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(a, "--trace-match") && i + 1 < argc) { trace_match = (unsigned)strtoul(argv[++i], NULL, 16); trace_filter = 1; }
        else if (!strcmp(a, "--regs-from") && i + 1 < argc && nrange < 16) {
            if (sscanf(argv[++i], "%x:%x", &range_lo[nrange], &range_hi[nrange]) == 2) nrange++;
        }
        else if (!strcmp(a, "--log") && i + 1 < argc) logpath = argv[++i];
        else if (!strcmp(a, "--page") && i + 1 < argc && npage < 64) pages[npage++] = (unsigned)strtoul(argv[++i], NULL, 16);
        else if (!strcmp(a, "--dump") && i + 1 < argc && ndump < 16) {
            if (sscanf(argv[++i], "%x:%x", &dump_addr[ndump], &dump_len[ndump]) == 2) ndump++;
        } else if (!strcmp(a, "--dump-file") && i + 1 < argc) dumpfile = argv[++i];
        else if (!strcmp(a, "--pmu") && i + 1 < argc && npre < 64) {
            if (sscanf(argv[++i], "%x=%x", &pre_reg[npre], &pre_val[npre]) == 2) npre++;
        } else if (!strcmp(a, "--at") && i + 1 < argc && nev < 512) {
            char what[8]; char at[32]; const char *s = argv[++i];
            if (sscanf(s, "%31[^:]:%7[^:]:", at, what) == 2) {
                const char *rest = strchr(strchr(s, ':') + 1, ':') + 1;
                ev[nev].at = parse_count(at);
                if (!strcmp(what, "pmu") && sscanf(rest, "%x=%x", &ev[nev].a, &ev[nev].b) == 2) ev[nev++].kind = 'p';
                else if (!strcmp(what, "irq") && sscanf(rest, "%u", &ev[nev].a) == 1) ev[nev++].kind = 'i';
                else if (!strcmp(what, "gpio") && sscanf(rest, "%x", &ev[nev].a) == 1) ev[nev++].kind = 'g';
                else if ((!strcmp(what, "key") || !strcmp(what, "keyup")) && key_pos(rest, &ev[nev].a, &ev[nev].b))
                    ev[nev++].kind = what[3] ? 'u' : 'k';
                else if (!strcmp(what, "call")) { ev[nev].str = rest; ev[nev++].kind = 'c'; }
                else if (!strcmp(what, "hangup")) ev[nev++].kind = 'h';
                else if (!strcmp(what, "sms")) { ev[nev].str = rest; ev[nev++].kind = 's'; }
            }
        } else { fprintf(stderr, "unknown option %s (see source header for usage)\n", a); return 2; }
    }
    if (!fw) {
        /* default: <exe dir>\..\..\downloads\t369fw\T369UVJK3 */
        snprintf(default_fw, sizeof default_fw, "%s", argv[0]);
        char *slash = strrchr(default_fw, '\\'); if (!slash) slash = strrchr(default_fw, '/');
        if (slash) *slash = 0; else strcpy(default_fw, ".");
        strncat(default_fw, "\\..\\..\\downloads\\t369fw\\T369UVJK3", sizeof default_fw - strlen(default_fw) - 1);
        fw = default_fw;
    }

    t369 *e = t369_create(fw, &err);
    if (!e) { fprintf(stderr, "t369_create: %s (firmware dir %s)\n", err, fw); return 1; }
    if (!disk && !no_disk) {
        /* default: <exe dir>/../disk/tfs_a.img (built by tools/make_fat.py), if present */
        snprintf(default_disk, sizeof default_disk, "%s", argv[0]);
        char *slash = strrchr(default_disk, '\\'); if (!slash) slash = strrchr(default_disk, '/');
        if (slash) *slash = 0; else strcpy(default_disk, ".");
        strncat(default_disk, "/../disk/tfs_a.img", sizeof default_disk - strlen(default_disk) - 1);
        FILE *probe = fopen(default_disk, "rb");
        if (probe) { fclose(probe); disk = default_disk; }
    }
    if (disk && !no_disk && !t369_set_disk_image(e, disk)) { fprintf(stderr, "cannot read disk image %s\n", disk); return 1; }
    if (load_state) {
        int r = t369_load_state(e, load_state);
        printf("== phone state %s: %s%c", load_state, r > 0 ? "loaded" : r == 0 ? "no file" : "NOT loaded (unreadable, or other firmware/image)", 10);
    }
    t369_set_sim(e, !no_sim);
    t369_set_fake_audio(e, true);
    if (wav_path && !(wav.f = fopen(wav_path, "wb"))) { fprintf(stderr, "cannot write %s%c", wav_path, 10); return 1; }
    t369_set_audio_out(e, wav.f ? wav_pcm : NULL, &wav);
    t369_set_fast(e, fast);
    FILE *lf = NULL;
    if (fwlog_path) {
        lf = fopen(fwlog_path, "w");
        if (!lf) { fprintf(stderr, "cannot write %s%c", fwlog_path, 10); return 1; }
        t369_set_fw_log(e, lf, msgp, nmsgp);
    }
    t369_set_network(e, net, lf);
    t369_set_suppress_fatal(e, !keep_fatal);
    t369_set_stop_on_restart(e, stop_restart);
    for (int i = 0; i < nskip; i++) t369_skip_function(e, skips[i]);
    if (set_gpio) t369_set_gpio_inputs(e, gpio);
    for (int i = 0; i < npre; i++) t369_pmu_preset(e, (uint8_t)pre_reg[i], (uint8_t)pre_val[i]);
    qsort(ev, (size_t)nev, sizeof ev[0], cmp_event);
    for (int i = 0; i < ntrace; i++) t369_trace_function(e, traces[i]);
    if (path_fn) t369_record_path(e, path_fn);
    for (int i = 0; i < nwatch; i++) t369_watch_writes(e, watch_lo[i], watch_hi[i]);
    if (trace_filter) t369_trace_filter(e, trace_match);
    if (trace_min) t369_trace_min_r1(e, trace_min);
    if (trace_from) t369_trace_from(e, trace_from);
    if (trace_mem) t369_trace_mem(e, trace_mem, trace_reg);
    if (prof) t369_profile_from(e, prof_from);

    clock_t t0 = clock();
    const char *stop = NULL;
    unsigned long long next_shot = shot_every;
    int nshots = 0;
    for (int i = 0; i <= nev && !stop; i++) {
        unsigned long long until = i < nev ? ev[i].at : steps;
        if (until > steps) until = steps;
        while (shot_every && next_shot < until && !stop) {          /* periodic screenshots */
            stop = t369_run(e, next_shot);
            char name[512];
            snprintf(name, sizeof name, "%s_%04llum.bmp", shot_prefix, next_shot / 1000000ULL);
            if (!stop && write_shot(e, name, 1)) nshots++;
            next_shot += shot_every;
        }
        if (stop) break;
        stop = t369_run(e, until);
        if (stop || i == nev) break;
        if (ev[i].kind == 'k' || ev[i].kind == 'u') {
            t369_key(e, (int)ev[i].a, (int)ev[i].b, ev[i].kind == 'k');
            printf("event @%llu: key row %u col %u %s\n", ev[i].at, ev[i].a, ev[i].b, ev[i].kind == 'k' ? "down" : "up");
        }
        else if (ev[i].kind == 'g') { t369_set_gpio_inputs(e, ev[i].a); printf("event @%llu: gpio inputs = %08x%c", ev[i].at, ev[i].a, 10); }
        else if (ev[i].kind == 'p') { t369_pmu_preset(e, (uint8_t)ev[i].a, (uint8_t)ev[i].b);
                                 printf("event @%llu: pmu reg %#04x = %#04x\n", ev[i].at, ev[i].a, ev[i].b); }
        else if (ev[i].kind == 'c') printf("event @%llu: incoming call from %s: %s\n", ev[i].at, ev[i].str,
                                           t369_net_incoming_call(e, ev[i].str) ? "ok" : "refused");
        else if (ev[i].kind == 'h') printf("event @%llu: other side hangs up: %s\n", ev[i].at, t369_net_remote_hangup(e) ? "ok" : "no call");
        else if (ev[i].kind == 's') {
            char num[64]; const char *colon = strchr(ev[i].str, ':');
            size_t L = colon ? (size_t)(colon - ev[i].str) : strlen(ev[i].str); if (L > 63) L = 63;
            memcpy(num, ev[i].str, L); num[L] = 0;
            printf("event @%llu: text from %s: %s\n", ev[i].at, num, t369_net_sms(e, num, colon ? colon + 1 : "") ? "ok" : "refused");
        }
        else { t369_raise_irq(e, (int)ev[i].a); printf("event @%llu: raise IRQ %u\n", ev[i].at, ev[i].a); }
    }
    if (!stop && t369_steps(e) < steps) stop = t369_run(e, steps);
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;

    t369_report(e, stdout);
    if (shot_every) printf("== screenshots: %d changed frames saved as %s_*.bmp" "\n", nshots, shot_prefix);
    if (shot) { write_shot(e, shot, 0); printf("== screen saved to %s" "\n", shot); }
    printf("\n== speed: %llu instructions in %.1f s (%.1f M instr/s)\n",
           (unsigned long long)t369_steps(e), secs, secs > 0 ? t369_steps(e) / secs / 1e6 : 0.0);

    if (all_faults) {
        const t369_fault *f; size_t n = t369_faults(e, &f);
        printf("\n== all firmware error reports (%zu):\n", n);
        for (size_t i = 0; i < n; i++)
            printf("  clock %llu level %u code %#010x from %08x\n", (unsigned long long)f[i].clock, f[i].level, f[i].code, f[i].caller);
    }
    if (pmu_log) {
        const t369_pmu_access *p; size_t n = t369_pmu_log(e, &p);
        printf("\n== power chip (I2C 0x09) accesses (%zu):\n", n);
        for (size_t i = 0; i < n; i++)
            printf("  %10llu %c reg %#04x = %#04x\n", (unsigned long long)p[i].clock, p[i].rw, p[i].reg, p[i].val);
    }
    if (i2c_log)
        for (int b = 0; b < 2; b++) {
            const t369_i2c_txn *t; size_t n = t369_i2c_log(e, b, &t);
            printf("\n== I2C bus %d transactions (%zu):\n", b, n);
            for (size_t i = 0; i < n; i++) {
                printf("  %10llu %#04x %c", (unsigned long long)t[i].clock, t[i].addr, t[i].rw);
                for (int j = 0; j < t[i].n; j++) printf(" %02x", t[i].data[j]);
                printf("\n");
            }
        }
    for (int i = 0; i < npage; i++) { printf("\n"); t369_print_page(e, pages[i], stdout); }
    if (show_tasks) { printf("\n"); t369_print_tasks(e, stdout, 14); }
    if (nwatch) { printf("%c", 10); t369_print_watch(e, stdout); }
    if (prof) { printf("%c", 10); t369_print_profile(e, stdout); }
    if (sim_log) { printf("%c", 10); t369_print_sim_log(e, stdout); }
    {
        unsigned long long periods = 0, frames = 0;
        t369_audio_stats(e, &periods, &frames);
        if (periods) printf("== sound: %llu periods played (about %.1f s of audio)%c", periods, periods * 0.04, 10);   /* 40 ms periods */
        if (wav.f) { if (wav.rate) wav_header(&wav); fclose(wav.f); }
    }
    if (path_fn) { printf("\n"); t369_print_path(e, stdout); }
    if (ntrace) { printf("\n"); t369_print_traces(e, stdout, trace_match, trace_filter); }
    for (int i = 0; i < nblk; i++) { printf("\n"); t369_print_blocks(e, blk_lo[i], blk_hi[i], stdout); }
    for (int i = 0; i < nrange; i++) { printf("\n"); t369_print_regs_by_pc(e, range_lo[i], range_hi[i], stdout); }
    if (ndump) {
        /* raw memory dumps: binary to --dump-file (appended in order), or hex to stdout */
        FILE *df = dumpfile ? fopen(dumpfile, "wb") : NULL;
        for (int i = 0; i < ndump; i++) {
            unsigned char *buf = malloc(dump_len[i]);
            if (!buf) continue;
            if (!t369_mem_read(e, dump_addr[i], buf, dump_len[i])) memset(buf, 0, dump_len[i]);
            if (df) fwrite(buf, 1, dump_len[i], df);
            else for (unsigned k = 0; k < dump_len[i]; k += 16) {
                printf("%08x:", dump_addr[i] + k);
                for (unsigned j = k; j < k + 16 && j < dump_len[i]; j += 4) {
                    unsigned w = 0; memcpy(&w, buf + j, 4); printf(" %08x", w);
                }
                printf("\n");
            }
            free(buf);
        }
        if (df) fclose(df);
    }
    if (logpath) {
        FILE *f = fopen(logpath, "w");
        if (f) { t369_dump_access_log(e, f); fclose(f); }
    }
    if (save_state) printf("== phone state %s %s%c", save_state, t369_save_state(e, save_state) ? "saved" : "NOT saved", 10);
    t369_destroy(e);
    return 0;
}
