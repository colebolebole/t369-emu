/* T369 emulator window: runs the emulator core continuously, shows the phone's screen and maps the
 * PC keyboard to the phone's keys. Win32 + GDI, no other dependencies.
 *
 * Firmware: first argument, else <exe dir>\firmware, else <exe dir>\..\downloads\t369fw\T369UVJK3.
 * File system image: <exe dir>\disk\tfs_a.img (built by tools\make_fat.py).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "t369.h"

#define SCALE 2
#define PANEL_W 300

#define MIN_HOLD 30000000ULL        /* the phone's keyboard task debounces ~16M instructions */

typedef struct { int vk; int row, col; const char *label; } keymap;
static const keymap KEYS[] = {
    {VK_UP, 0, 0, "Up"}, {VK_DOWN, 1, 3, "Down"}, {VK_LEFT, 0, 2, "Left"}, {VK_RIGHT, 0, 4, "Right"},
    {VK_RETURN, 0, 3, "OK"}, {VK_F1, 1, 0, "Left soft"}, {VK_F2, 0, 1, "Right soft"},
    {VK_F3, 1, 2, "Call / Send"}, {VK_BACK, 1, 4, "Clear / Back"},
    {VK_PRIOR, 4, 4, "Volume up"}, {VK_NEXT, 4, 3, "Volume down"},
    {'0', 2, 0, NULL}, {'1', 2, 1, NULL}, {'2', 2, 2, NULL}, {'3', 3, 0, NULL}, {'4', 3, 1, NULL},
    {'5', 3, 2, NULL}, {'6', 3, 3, NULL}, {'7', 4, 0, NULL}, {'8', 4, 1, NULL}, {'9', 3, 4, NULL},
    {VK_NUMPAD0, 2, 0, NULL}, {VK_NUMPAD1, 2, 1, NULL}, {VK_NUMPAD2, 2, 2, NULL}, {VK_NUMPAD3, 3, 0, NULL},
    {VK_NUMPAD4, 3, 1, NULL}, {VK_NUMPAD5, 3, 2, NULL}, {VK_NUMPAD6, 3, 3, NULL}, {VK_NUMPAD7, 4, 0, NULL},
    {VK_NUMPAD8, 4, 1, NULL}, {VK_NUMPAD9, 3, 4, NULL},
    {VK_MULTIPLY, 2, 3, NULL}, {VK_OEM_4, 2, 3, NULL},        /* * : numpad * or [ */
    {VK_DIVIDE, 2, 4, NULL}, {VK_OEM_6, 2, 4, NULL},          /* # : numpad / or ] */
};
#define NKEYS (sizeof KEYS / sizeof KEYS[0])

static t369 *emu;
static uint16_t screen[T369_SCREEN_W * T369_SCREEN_H];
static struct { int down; int user_up; uint64_t since; } key_state[NKEYS];
static int paused, shots;
static double speed, load;
static int turbo, resync;
static const char *stop_reason;
/* Saved phone state (settings, theme, files): phone_state.sav next to this program. Loaded at
 * start, saved 2 s after the phone stops writing to its storage, and on exit. F9 forgets it. */
static char state_path[MAX_PATH + 32];
static const char *state_msg = "Settings and files are saved.";
static int state_off;                /* F9: no more saving this run */
static uint64_t state_writes;        /* storage write count at the last save */
static void save_state(void) {
    if (state_off || !emu || t369_storage_writes(emu) == state_writes) return;
    if (t369_save_state(emu, state_path)) state_writes = t369_storage_writes(emu);
    else state_msg = "Could not save the phone state!";
}
static char exe_dir[MAX_PATH];

/* ---- sound: the phone's audio output (emulated DSP, t369_set_audio_out) played with waveOut.
 * 20 ms blocks; playback starts (and restarts after running dry) only with a cushion of
 * SND_START_BLOCKS queued, so scheduling jitter doesn't cut holes in the sound. Above SND_MAX_BLOCKS
 * queued, new blocks are dropped (keeps the delay short). The main loop also nudges the emulator's
 * pacing by the queue depth (snd_queued_ms), so the sound card's clock leads and the two never
 * drift apart. M mutes. */
#define SND_BLOCK_MS 20
#define SND_NBUF 32
#define SND_START_BLOCKS 4          /* 80 ms */
#define SND_MAX_BLOCKS 15           /* 300 ms */
static HWAVEOUT wave_out; static int snd_rate, snd_ch, muted, snd_running;
static WAVEHDR snd_hdr[SND_NBUF]; static int16_t *snd_data[SND_NBUF]; static int snd_next;
static int16_t *snd_acc; static int snd_acc_n, snd_acc_cap;
static DWORD snd_last_tick;         /* when sound was last produced */
static DWORD snd_pos, snd_pos_tick; /* device play position and when it last moved */
static int snd_queued(void) {
    int n = 0;
    for (int i = 0; i < SND_NBUF; i++)
        if ((snd_hdr[i].dwFlags & WHDR_PREPARED) && !(snd_hdr[i].dwFlags & WHDR_DONE)) n++;
    return n;
}
static int snd_queued_ms(void) { return wave_out ? snd_queued() * SND_BLOCK_MS : 0; }
static void snd_flush(void) {
    if (!wave_out || !snd_acc_n) return;
    int queued = snd_queued();
    if (snd_running && queued == 0) { waveOutPause(wave_out); snd_running = 0; }   /* ran dry: rebuild the cushion */
    WAVEHDR *h = &snd_hdr[snd_next];
    if (queued >= SND_MAX_BLOCKS || ((h->dwFlags & WHDR_PREPARED) && !(h->dwFlags & WHDR_DONE))) { snd_acc_n = 0; return; }
    if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wave_out, h, sizeof *h);
    memcpy(snd_data[snd_next], snd_acc, (size_t)snd_acc_n * sizeof(int16_t));
    memset(h, 0, sizeof *h);
    h->lpData = (LPSTR)snd_data[snd_next]; h->dwBufferLength = (DWORD)snd_acc_n * sizeof(int16_t);
    waveOutPrepareHeader(wave_out, h, sizeof *h);
    waveOutWrite(wave_out, h, sizeof *h);
    snd_next = (snd_next + 1) % SND_NBUF;
    snd_acc_n = 0;
    if (!snd_running && queued + 1 >= SND_START_BLOCKS) { waveOutRestart(wave_out); snd_running = 1; }
}
static void on_pcm(void *ud, const int16_t *frames, int nframes, int channels, int rate) {
    (void)ud;
    if (!wave_out || rate != snd_rate || channels != snd_ch) {
        if (wave_out) { waveOutReset(wave_out); for (int i = 0; i < SND_NBUF; i++) if (snd_hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wave_out, &snd_hdr[i], sizeof snd_hdr[i]); waveOutClose(wave_out); wave_out = NULL; }
        WAVEFORMATEX f = {0};
        f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = (WORD)channels; f.nSamplesPerSec = (DWORD)rate;
        f.wBitsPerSample = 16; f.nBlockAlign = (WORD)(2 * channels); f.nAvgBytesPerSec = f.nSamplesPerSec * f.nBlockAlign;
        if (waveOutOpen(&wave_out, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { wave_out = NULL; return; }
        waveOutPause(wave_out); snd_running = 0;                         /* starts once the cushion is queued */
        snd_rate = rate; snd_ch = channels;
        snd_acc_cap = rate * channels * SND_BLOCK_MS / 1000;
        snd_acc = realloc(snd_acc, (size_t)snd_acc_cap * sizeof(int16_t)); snd_acc_n = 0;
        for (int i = 0; i < SND_NBUF; i++) { snd_data[i] = realloc(snd_data[i], (size_t)snd_acc_cap * sizeof(int16_t)); memset(&snd_hdr[i], 0, sizeof snd_hdr[i]); }
        snd_next = 0;
    }
    if (muted || !snd_acc) return;
    snd_last_tick = GetTickCount();
    int n = nframes * channels;
    while (n > 0) {
        int room = snd_acc_cap - snd_acc_n, k = n < room ? n : room;
        memcpy(snd_acc + snd_acc_n, frames, (size_t)k * sizeof(int16_t));
        snd_acc_n += k; frames += k; n -= k;
        if (snd_acc_n == snd_acc_cap) snd_flush();
    }
}

static void key_event(int vk, int down) {
    for (size_t i = 0; i < NKEYS; i++) {
        if (KEYS[i].vk != vk) continue;
        if (down && !key_state[i].down) {
            key_state[i].down = 1; key_state[i].user_up = 0; key_state[i].since = t369_steps(emu);
            t369_key(emu, KEYS[i].row, KEYS[i].col, true);
        } else if (!down && key_state[i].down) {
            key_state[i].user_up = 1;           /* released once held long enough (see release_keys) */
        }
    }
}
static void release_keys(void) {
    uint64_t now = t369_steps(emu);
    for (size_t i = 0; i < NKEYS; i++)
        if (key_state[i].down && key_state[i].user_up && now - key_state[i].since >= MIN_HOLD) {
            key_state[i].down = 0;
            t369_key(emu, KEYS[i].row, KEYS[i].col, false);
        }
}

static void save_screenshot(void) {
    char path[MAX_PATH + 64];
    snprintf(path, sizeof path, "%s\\screenshot_%03d.bmp", exe_dir, ++shots);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    const int w = T369_SCREEN_W, h = T369_SCREEN_H, row = w * 3;
    BITMAPFILEHEADER fh = {0}; BITMAPINFOHEADER ih = {0};
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + row * h;
    ih.biSize = sizeof ih; ih.biWidth = w; ih.biHeight = h; ih.biPlanes = 1; ih.biBitCount = 24;
    fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f);
    unsigned char line[T369_SCREEN_W * 3];
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            uint16_t c = screen[y * w + x];
            line[x * 3] = (unsigned char)((c & 0x1F) * 255 / 31);
            line[x * 3 + 1] = (unsigned char)(((c >> 5) & 0x3F) * 255 / 63);
            line[x * 3 + 2] = (unsigned char)((c >> 11) * 255 / 31);
        }
        fwrite(line, 1, sizeof line, f);
    }
    fclose(f);
}

static void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    struct { BITMAPINFOHEADER h; DWORD masks[3]; } bi = {0};
    bi.h.biSize = sizeof bi.h; bi.h.biWidth = T369_SCREEN_W; bi.h.biHeight = -T369_SCREEN_H;
    bi.h.biPlanes = 1; bi.h.biBitCount = 16; bi.h.biCompression = BI_BITFIELDS;
    bi.masks[0] = 0xF800; bi.masks[1] = 0x07E0; bi.masks[2] = 0x001F;
    StretchDIBits(dc, 0, 0, T369_SCREEN_W * SCALE, T369_SCREEN_H * SCALE, 0, 0, T369_SCREEN_W, T369_SCREEN_H,
                  screen, (BITMAPINFO *)&bi, DIB_RGB_COLORS, SRCCOPY);

    RECT panel = {T369_SCREEN_W * SCALE, 0, T369_SCREEN_W * SCALE + PANEL_W, T369_SCREEN_H * SCALE};
    FillRect(dc, &panel, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(230, 230, 230));
    HFONT font = CreateFontA(16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
    HFONT old = SelectObject(dc, font);
    char text[2048];
    double g = t369_steps(emu) / 1e9;
    snprintf(text, sizeof text,
             "Samsung SGH-T369 emulator\n\n"
             "%s\n"
             "Phone speed %.0f%% of real%s\n"
             "PC load %.0f%% (%.2f G steps)\n"
             "%s\n\n"
             "KEYS\n"
             "Arrows\tD-pad\n"
             "Enter\tOK\n"
             "F1\tLeft soft key (Menu)\n"
             "F2\tRight soft key\n"
             "F3\tCall / Send\n"
             "Backspace\tClear / Back\n"
             "0-9\tNumber keys\n"
             "[  or  num *\t*\n"
             "]  or  num /\t#\n"
             "PgUp / PgDn\tVolume\n\n"
             "P\tPause\n"
             "M\tMute sound\n"
             "T\tTurbo (run unpaced)\n"
             "F12\tScreenshot\n"
             "F9\tReset phone (forget saved state)\n\n"
             "%s\n"
             "Java games: Menu > Media >\n"
             "Games and Apps > My games.\n"
             "Sound %s.",
             stop_reason ? stop_reason : paused ? "PAUSED (P to resume)" : "Running",
             speed * 100, turbo ? " (TURBO)" : "", load * 100, g,
             g < 2.0 ? "Booting: home screen in ~25 s\n(T = turbo, much faster)" : "",
             state_msg,
             muted ? "is muted (M)" : "is on");
    RECT r = {panel.left + 14, 14, panel.right - 10, panel.bottom - 10};
    DRAWTEXTPARAMS dtp = {sizeof dtp, 12, 0, 0, 0};
    DrawTextExA(dc, text, -1, &r, DT_LEFT | DT_EXPANDTABS | DT_TABSTOP, &dtp);
    SelectObject(dc, old); DeleteObject(font);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (lp & (1 << 30)) return 0;                                   /* auto-repeat */
        if (wp == 'P') { paused = !paused; InvalidateRect(hwnd, NULL, FALSE); return 0; }
        if (wp == 'T') { turbo = !turbo; resync = 1; InvalidateRect(hwnd, NULL, FALSE); return 0; }
        if (wp == VK_F12) { save_screenshot(); return 0; }
        if (wp == VK_F9) {
            if (MessageBoxA(hwnd, "Forget the saved phone state (settings, theme, files)?\n\nThe phone keeps running as it is; "
                            "the next start is a fresh phone.", "T369 emulator", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                remove(state_path); state_off = 1; state_msg = "Saved state forgotten: restart\nfor a fresh phone.";
                InvalidateRect(hwnd, NULL, FALSE);
            }
            return 0;
        }
        if (wp == 'M') { muted = !muted; if (muted && wave_out) { waveOutReset(wave_out); waveOutPause(wave_out); snd_running = 0; } InvalidateRect(hwnd, NULL, FALSE); return 0; }
        key_event((int)wp, 1);
        return 0;
    case WM_KEYUP: case WM_SYSKEYUP:
        key_event((int)wp, 0);
        return 0;
    case WM_PAINT: paint(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static int dir_exists_file(const char *dir, const char *file) {
    char p[MAX_PATH * 2];
    snprintf(p, sizeof p, "%s\\%s", dir, file);
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show) {
    (void)prev;
    GetModuleFileNameA(NULL, exe_dir, MAX_PATH);
    char *slash = strrchr(exe_dir, '\\'); if (slash) *slash = 0;

    char fw[MAX_PATH * 2] = {0};
    if (cmd && *cmd) { snprintf(fw, sizeof fw, "%s", cmd); size_t n = strlen(fw); if (n && fw[0] == '"') { memmove(fw, fw + 1, n); n--; } if (n && fw[n - 1] == '"') fw[n - 1] = 0; }
    if (!fw[0] || !dir_exists_file(fw, "T369UVJK3.cla")) snprintf(fw, sizeof fw, "%s\\firmware", exe_dir);
    if (!dir_exists_file(fw, "T369UVJK3.cla")) snprintf(fw, sizeof fw, "%s\\..\\downloads\\t369fw\\T369UVJK3", exe_dir);
    if (!dir_exists_file(fw, "T369UVJK3.cla")) {
        MessageBoxA(NULL, "Firmware not found.\n\nPut BootGen.cla and T369UVJK3.cla in a 'firmware' folder next to "
                    "this program, or pass the firmware folder as the first argument.", "T369 emulator", MB_ICONERROR);
        return 1;
    }
    const char *err = NULL;
    emu = t369_create(fw, &err);
    if (!emu) { MessageBoxA(NULL, err ? err : "cannot start", "T369 emulator", MB_ICONERROR); return 1; }
    char disk[MAX_PATH * 2];
    snprintf(disk, sizeof disk, "%s\\disk\\tfs_a.img", exe_dir);
    if (!t369_set_disk_image(emu, disk))
        MessageBoxA(NULL, "disk\\tfs_a.img not found next to this program: the phone will boot without its files "
                    "(no images, games or fonts). Build it with tools\\make_fat.py.", "T369 emulator", MB_ICONWARNING);
    snprintf(state_path, sizeof state_path, "%s\\phone_state.sav", exe_dir);
    int ls = t369_load_state(emu, state_path);
    if (ls < 0) { state_msg = "Saved state not used (other\nfirmware or disk image); not saving."; state_off = 1; }
    t369_set_sim(emu, true);
    t369_set_fake_audio(emu, true);
    t369_set_audio_out(emu, on_pcm, NULL);
    t369_set_fast(emu, true);

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.lpszClassName = "T369Emu";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);
    RECT r = {0, 0, T369_SCREEN_W * SCALE + PANEL_W, T369_SCREEN_H * SCALE};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    HWND hwnd = CreateWindowA("T369Emu", "Samsung SGH-T369 emulator", style, CW_USEDEFAULT, CW_USEDEFAULT,
                              r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    ShowWindow(hwnd, show);

    /* Real-time pacing: the phone's clock follows the PC's (T369_CLOCK_HZ per second), so games run
     * at their real speed and sound plays without gaps. When the emulator falls more than 200 ms
     * behind (heavy scenes) it catches up gradually instead of rushing. T toggles turbo (unpaced). */
    timeBeginPeriod(1);
    LARGE_INTEGER freq, now, base_t, stat_t; QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&base_t); stat_t = base_t; LARGE_INTEGER paint_t = base_t, nudge_t = base_t;
    uint64_t base_clock = t369_clock(emu), stat_clock = base_clock; double busy = 0;
    MSG m;
    for (;;) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { save_state(); timeEndPeriod(1); t369_destroy(emu); return 0; }
            TranslateMessage(&m); DispatchMessageA(&m);
        }
        QueryPerformanceCounter(&now);
        if (paused || stop_reason || resync) {
            base_t = now; base_clock = t369_clock(emu); resync = 0;
            if (paused || stop_reason) { Sleep(30); continue; }
        }
        if (wave_out && !muted) {
            DWORD idle_ms = GetTickCount() - snd_last_tick;
            if (idle_ms > 30 && snd_acc_n) snd_flush();                  /* end of a sound: play the tail */
            if (idle_ms > 30 && !snd_running && snd_queued()) { waveOutRestart(wave_out); snd_running = 1; }   /* short sounds */
            /* Let the sound card's clock lead: keep 50-200 ms queued by running the phone up to
             * 2 ms ahead of / behind the PC clock every 50 ms (at most 4% off real speed) - only
             * while the device is actually playing (its position moved lately). */
            MMTIME pos = {0}; pos.wType = TIME_SAMPLES;
            if (waveOutGetPosition(wave_out, &pos, sizeof pos) == MMSYSERR_NOERROR && pos.u.sample != snd_pos) { snd_pos = pos.u.sample; snd_pos_tick = GetTickCount(); }
            if (!turbo && snd_running && idle_ms < 200 && GetTickCount() - snd_pos_tick < 200 &&
                (double)(now.QuadPart - nudge_t.QuadPart) / freq.QuadPart >= 0.05) {
                int q = snd_queued_ms();
                if (q < 50) base_t.QuadPart -= freq.QuadPart / 500;
                else if (q > 200) base_t.QuadPart += freq.QuadPart / 500;
                nudge_t = now;
            }
        }
        double real = (double)(now.QuadPart - base_t.QuadPart) / freq.QuadPart;
        uint64_t target = base_clock + (uint64_t)(real * T369_CLOCK_HZ), clk = t369_clock(emu);
        if (turbo) target = clk + (uint64_t)(0.05 * T369_CLOCK_HZ);
        else if (target > clk + (uint64_t)(0.2 * T369_CLOCK_HZ)) {          /* too far behind: drop the backlog */
            base_t = now; base_clock = clk; target = clk + (uint64_t)(0.02 * T369_CLOCK_HZ);
        }
        if (target > clk) {
            LARGE_INTEGER r0, r1; QueryPerformanceCounter(&r0);
            stop_reason = t369_run_until_clock(emu, target);
            QueryPerformanceCounter(&r1); busy += (double)(r1.QuadPart - r0.QuadPart) / freq.QuadPart;
            release_keys();
        } else Sleep(2);
        if ((double)(now.QuadPart - paint_t.QuadPart) / freq.QuadPart >= 1.0 / 60) {   /* repaint at 60 Hz */
            paint_t = now;
            t369_screen(emu, screen);
            InvalidateRect(hwnd, NULL, FALSE);
            UpdateWindow(hwnd);
        }
        {   /* autosave: the phone wrote to its storage and has been quiet for 2 s since */
            static uint64_t seen; static DWORD seen_tick;
            uint64_t w = t369_storage_writes(emu);
            if (w != seen) { seen = w; seen_tick = GetTickCount(); }
            else if (w != state_writes && GetTickCount() - seen_tick > 2000) save_state();
        }
        double span = (double)(now.QuadPart - stat_t.QuadPart) / freq.QuadPart;
        if (span > 0.5) {
            speed = (double)(t369_clock(emu) - stat_clock) / T369_CLOCK_HZ / span;   /* phone s per real s */
            load = busy / span;                                                    /* share of PC time used */
            stat_t = now; stat_clock = t369_clock(emu); busy = 0;
        }
    }
}
