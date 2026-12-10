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

/* ---- fake network: Network menu (and F5 / F6 / F7) to make the phone ring from any number, end the
 * call from the other side, or deliver a text message. Small input windows built from plain
 * controls; the phone keeps running while they are open. */
enum { ID_NET_CALL = 100, ID_NET_HANGUP, ID_NET_SMS, ID_DLG_NUMBER = 200, ID_DLG_TEXT, ID_DLG_INFO };
static HWND main_wnd, net_dlg;
static int net_dlg_sms;                         /* the open window: 0 = call, 1 = text */
static wchar_t last_call[64] = L"+15551234567", last_sms_from[64] = L"+15551234567", last_sms_text[400];
static char net_msg[160] = "";
static void utf8_of(const wchar_t *w, char *out, int n) {
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL)) out[0] = 0;
}
static LRESULT CALLBACK net_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            wchar_t num[64], text[400]; char unum[256], utext[1600];
            GetDlgItemTextW(hwnd, ID_DLG_NUMBER, num, 64);
            utf8_of(num, unum, sizeof unum);
            if (!unum[0]) { MessageBeep(MB_ICONWARNING); return 0; }
            if (!net_dlg_sms) {
                for (const char *c = unum; *c; c++)
                    if (!strchr("+0123456789*# -()", *c)) {
                        MessageBoxA(hwnd, "A caller number can only have digits (and + * #).", "Incoming call", MB_ICONWARNING);
                        return 0;
                    }
                char digits[64]; int k = 0;                 /* drop spaces, dashes, brackets */
                for (const char *c = unum; *c && k < 40; c++) if (!strchr(" -()", *c)) digits[k++] = *c;
                digits[k] = 0;
                lstrcpynW(last_call, num, 64);
                if (t369_net_incoming_call(emu, digits)) snprintf(net_msg, sizeof net_msg, "Calling the phone from %s.", digits);
                else snprintf(net_msg, sizeof net_msg, "A call is already up: hang it up first.");
            } else {
                GetDlgItemTextW(hwnd, ID_DLG_TEXT, text, 400);
                utf8_of(text, utext, sizeof utext);
                lstrcpynW(last_sms_from, num, 64); lstrcpynW(last_sms_text, text, 400);
                snprintf(net_msg, sizeof net_msg, t369_net_sms(emu, unum, utext) ? "Text sent from %.60s." : "Could not send the text.", unum);
            }
            InvalidateRect(main_wnd, NULL, FALSE);
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL) { DestroyWindow(hwnd); return 0; }
        break;
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: net_dlg = NULL; SetForegroundWindow(main_wnd); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void open_net_dlg(int sms) {
    if (net_dlg) DestroyWindow(net_dlg);
    static int registered;
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!registered) {
        WNDCLASSW wc = {0};
        wc.lpfnWndProc = net_dlg_proc; wc.hInstance = inst; wc.lpszClassName = L"T369NetDlg";
        wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        RegisterClassW(&wc); registered = 1;
    }
    net_dlg_sms = sms;
    int w = 380, h = sms ? 300 : 190;
    RECT mr; GetWindowRect(main_wnd, &mr);
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT r = {0, 0, w, h}; AdjustWindowRect(&r, style, FALSE);
    net_dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"T369NetDlg", sms ? L"Send a text message to the phone" : L"Incoming call",
                              style, mr.left + 60, mr.top + 80, r.right - r.left, r.bottom - r.top, main_wnd, NULL, inst, NULL);
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    int y = 12;
    HWND c;
#define CTL(cls, text, st, x, yy, ww, hh, id) \
    (c = CreateWindowExW(!wcscmp(cls, L"EDIT") ? WS_EX_CLIENTEDGE : 0, cls, text, WS_CHILD | WS_VISIBLE | (st), x, yy, ww, hh, net_dlg, (HMENU)(INT_PTR)(id), inst, NULL), \
     SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE), c)
    CTL(L"STATIC", sms ? L"From (a phone number, or a name of up to 11 letters):" : L"Caller's phone number:", 0, 12, y, w - 24, 16, -1);
    y += 20;
    HWND num = CTL(L"EDIT", sms ? last_sms_from : last_call, WS_TABSTOP | ES_AUTOHSCROLL, 12, y, w - 24, 22, ID_DLG_NUMBER);
    SendMessageW(num, EM_LIMITTEXT, 40, 0);
    y += 32;
    if (sms) {
        CTL(L"STATIC", L"Message (up to 160 characters; 70 if it has letters outside the basic set):", 0, 12, y, w - 24, 16, -1);
        y += 20;
        HWND t = CTL(L"EDIT", last_sms_text, WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN, 12, y, w - 24, 110, ID_DLG_TEXT);
        SendMessageW(t, EM_LIMITTEXT, 160, 0);
        y += 120;
    } else {
        CTL(L"STATIC", L"The phone rings: answer or reject it on the phone. Network > Caller hangs up (F6) "
                       L"ends the call from the other side.", 0, 12, y, w - 24, 44, ID_DLG_INFO);
        y += 50;
    }
    CTL(L"BUTTON", sms ? L"Send" : L"Call", WS_TABSTOP | BS_DEFPUSHBUTTON, w - 196, y, 88, 26, IDOK);
    CTL(L"BUTTON", L"Cancel", WS_TABSTOP, w - 100, y, 88, 26, IDCANCEL);
#undef CTL
    ShowWindow(net_dlg, SW_SHOW);
    SetFocus(num);
    SendMessageW(num, EM_SETSEL, 0, -1);
}
static void net_hangup(void) {
    snprintf(net_msg, sizeof net_msg, t369_net_remote_hangup(emu) ? "The caller hung up." : "There is no call to hang up.");
    InvalidateRect(main_wnd, NULL, FALSE);
}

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
    char text[2600], call[96], num[40];
    double g = t369_steps(emu) / 1e9;
    int cs = t369_net_call_state(emu, num, sizeof num);
    if (cs == T369_CALL_RINGING) snprintf(call, sizeof call, "Ringing: %s", num);
    else if (cs == T369_CALL_ACTIVE) snprintf(call, sizeof call, "In a call with %s", num);
    else snprintf(call, sizeof call, "No call");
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
             "NETWORK (menu above)\n"
             "F5\tIncoming call from a number\n"
             "F6\tCaller hangs up\n"
             "F7\tSend a text to the phone\n"
             "%s.%s%s\n\n"
             "%s\n"
             "Java games: Menu > Media >\n"
             "Games and Apps > My games.\n"
             "Sound %s.",
             stop_reason ? stop_reason : paused ? "PAUSED (P to resume)" : "Running",
             speed * 100, turbo ? " (TURBO)" : "", load * 100, g,
             g < 2.0 ? "Booting: home screen in ~25 s\n(T = turbo, much faster)" : "",
             call, net_msg[0] ? "\n" : "", net_msg,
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
        if (msg == WM_SYSKEYDOWN && (lp & (1 << 29))) break;           /* Alt+key: menu, Alt+F4 */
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
        if (wp == VK_F5) { open_net_dlg(0); return 0; }
        if (wp == VK_F6) { net_hangup(); return 0; }
        if (wp == VK_F7) { open_net_dlg(1); return 0; }
        if (wp == 'M') { muted = !muted; if (muted && wave_out) { waveOutReset(wave_out); waveOutPause(wave_out); snd_running = 0; } InvalidateRect(hwnd, NULL, FALSE); return 0; }
        key_event((int)wp, 1);
        return 0;
    case WM_KEYUP: case WM_SYSKEYUP:
        key_event((int)wp, 0);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == ID_NET_CALL) open_net_dlg(0);
        else if (LOWORD(wp) == ID_NET_HANGUP) net_hangup();
        else if (LOWORD(wp) == ID_NET_SMS) open_net_dlg(1);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) for (size_t i = 0; i < NKEYS; i++) if (key_state[i].down) key_state[i].user_up = 1;
        break;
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
    t369_set_network(emu, true, NULL);

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.lpszClassName = "T369Emu";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);
    RECT r = {0, 0, T369_SCREEN_W * SCALE + PANEL_W, T369_SCREEN_H * SCALE};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    HMENU bar = CreateMenu(), netm = CreatePopupMenu();
    AppendMenuA(netm, MF_STRING, ID_NET_CALL, "&Incoming call...\tF5");
    AppendMenuA(netm, MF_STRING, ID_NET_HANGUP, "Caller &hangs up\tF6");
    AppendMenuA(netm, MF_SEPARATOR, 0, NULL);
    AppendMenuA(netm, MF_STRING, ID_NET_SMS, "Send a &text message...\tF7");
    AppendMenuA(bar, MF_POPUP, (UINT_PTR)netm, "&Network");
    AdjustWindowRect(&r, style, TRUE);
    HWND hwnd = CreateWindowA("T369Emu", "Samsung SGH-T369 emulator", style, CW_USEDEFAULT, CW_USEDEFAULT,
                              r.right - r.left, r.bottom - r.top, NULL, bar, inst, NULL);
    main_wnd = hwnd;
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
            if (net_dlg && IsDialogMessageW(net_dlg, &m)) continue;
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
