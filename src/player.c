/* The resident process. One thread, one 64 KB read buffer, one picture.
 * It sleeps in a single wait and does work only when a frame is due AND
 * somebody can see it. */
#include "app.h"
#include "codec.h"
#include <psapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wtsapi32.h>

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

#define SENSE_MS 1000        /* how often to re-check the surroundings */
#define DEEP_SLEEP_MS 20000  /* stopped this long: give the picture memory back */
#define IDLE_MS (5 * 60000)  /* no mouse or keyboard: nobody is watching */
#define MIN_VISIBLE 10       /* percent of the desktop that must be showing */
#define HALF_VISIBLE 40      /* below this, half the updates are enough */

const wchar_t *const reason_text[R_COUNT] = {
    L"Playing", L"Paused by you", L"Stopped: laptop asleep", L"Stopped: screen locked",
    L"Stopped: display off", L"Still picture: using no CPU", L"Stopped: remote session",
    L"Stopped: memory is low", L"Stopped: battery saver", L"Stopped: on battery",
    L"Stopped: screensaver", L"Stopped: nobody at the laptop", L"Stopped: CPU is busy",
    L"Stopped: covered by windows", L"Waiting for the desktop", L"No wallpaper chosen yet"
};

static struct {
    HINSTANCE inst;
    HWND ctl, view, parent;
    UINT taskbar_created;
    HANDLE timer, lowmem;
    RECT screen, work;

    /* wallpaper file and picture */
    HANDLE file;
    ElwHeader hd;
    ElwStream in;
    ElwSpan *spans;
    uint32_t *fb;
    HBITMAP dib;
    HGDIOBJ dib_old;
    HDC mem, dc;
    uint32_t frame;          /* next frame to decode, 1..n (n = loop frame) */
    HRGN visible;            /* view coordinates; NULL = draw everything */
    int visible_pct, blacked;

    /* scheduling, milliseconds */
    ULONGLONG next_frame, next_sense, extra_sense, stopped_at, timer_at;
    Reason reason;
    int step;

    /* surroundings */
    int user_pause, suspended, locked, display_off, console_state_seen, moving;
    int mem_ok_count, busy_count, calm_count, cpu_busy, cpu_load;
    ULONGLONG cpu_idle, cpu_total, cpu_at;
    double cost;             /* smoothed ms spent per update */
    int governor;
    LARGE_INTEGER qpf;

    /* settings */
    DWORD battery_mode, black_out;
} g;

static ULONGLONG now_ms(void) { return GetTickCount64(); }
static void trim_memory(void) { SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); }

/* ------------------------------------------------------------------ */
/* Wallpaper file */

static uint32_t file_read(void *ctx, void *dst, uint32_t n)
{
    DWORD got = 0;
    (void)ctx;
    return ReadFile(g.file, dst, n, &got, NULL) ? got : 0;
}

static void close_wallpaper(void)
{
    if (g.file) CloseHandle(g.file);
    if (g.mem) { SelectObject(g.mem, g.dib_old); DeleteDC(g.mem); }
    if (g.dib) DeleteObject(g.dib);
    free(g.spans);
    if (g.in.buf) VirtualFree(g.in.buf, 0, MEM_RELEASE);
    g.file = NULL; g.mem = NULL; g.dib = NULL; g.fb = NULL; g.spans = NULL; g.in.buf = NULL;
}

/* Opens the file and decodes the first picture. */
static int open_wallpaper(void)
{
    wchar_t path[MAX_PATH];
    BITMAPINFO bi = { 0 };
    LARGE_INTEGER size;
    DWORD got;

    if (g.fb) return 1;
    data_path(L"wallpaper.elw", path);
    g.file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (g.file == INVALID_HANDLE_VALUE) { g.file = NULL; return 0; }
    if (!ReadFile(g.file, &g.hd, sizeof g.hd, &got, NULL) || got != sizeof g.hd ||
        !GetFileSizeEx(g.file, &size) || !elw_header_ok(&g.hd, (uint64_t)size.QuadPart)) goto fail;

    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = (LONG)ELW_ALIGN8(g.hd.width);
    bi.bmiHeader.biHeight = -(LONG)ELW_ALIGN8(g.hd.height);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    g.in.read = file_read;
    g.in.buf = VirtualAlloc(NULL, ELW_BUF, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g.spans = calloc(ELW_ALIGN8(g.hd.height) / 8, sizeof *g.spans);
    g.mem = CreateCompatibleDC(NULL);
    g.dib = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&g.fb, NULL, 0);
    if (!g.in.buf || !g.spans || !g.mem || !g.dib) goto fail;
    g.dib_old = SelectObject(g.mem, g.dib);
    elw_stream_reset(&g.in);
    if (elw_decode_frame(&g.in, g.fb, g.hd.width, g.hd.height, g.spans) < 0) goto fail;
    g.frame = 1;
    return 1;
fail:
    close_wallpaper();
    return 0;
}

/* Advances one frame; a pass over the loop point costs one seek. */
static int decode_next(void)
{
    int r = elw_decode_frame(&g.in, g.fb, g.hd.width, g.hd.height, g.spans);
    if (r < 0) return -1;
    if (g.frame++ == g.hd.frames) { /* that was the loop frame: picture 0 again */
        LARGE_INTEGER o;
        o.QuadPart = g.hd.loop_offset;
        if (!SetFilePointerEx(g.file, o, NULL, FILE_BEGIN)) return -1;
        elw_stream_reset(&g.in);
        g.frame = 1;
    }
    return r;
}

/* ------------------------------------------------------------------ */
/* Drawing */

static void blit(int x0, int y0, int x1, int y1)
{
    int vw = g.screen.right - g.screen.left, vh = g.screen.bottom - g.screen.top;
    int w = (int)g.hd.width, h = (int)g.hd.height;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (vw == w && vh == h) {
        BitBlt(g.dc, x0, y0, x1 - x0, y1 - y0, g.mem, x0, y0, SRCCOPY);
    } else { /* resolution changed since conversion */
        int s = SaveDC(g.dc);
        IntersectClipRect(g.dc, x0 * vw / w, y0 * vh / h, (x1 * vw + w - 1) / w, (y1 * vh + h - 1) / h);
        SetStretchBltMode(g.dc, COLORONCOLOR);
        StretchBlt(g.dc, 0, 0, vw, vh, g.mem, 0, 0, w, h, SRCCOPY);
        RestoreDC(g.dc, s);
    }
}

static void draw_all(void)
{
    if (!g.view || !g.fb) return;
    /* A still picture is drawn whole, once, so it never needs us again. */
    SelectClipRgn(g.dc, g.hd.frames == 1 ? NULL : g.visible);
    blit(0, 0, (int)g.hd.width, (int)g.hd.height);
    GdiFlush();
    memset(g.spans, 0, ELW_ALIGN8(g.hd.height) / 8 * sizeof *g.spans);
    g.blacked = 0;
}

/* Copies only the changed blocks, merging rows of similar width. */
static void draw_changes(void)
{
    uint32_t rows = ELW_ALIGN8(g.hd.height) / 8, y = 0;
    if (!g.view) return;
    SelectClipRgn(g.dc, g.visible);
    while (y < rows) {
        uint32_t x0 = g.spans[y].x0, x1 = g.spans[y].x1, top = y, sum;
        if (x0 >= x1) { y++; continue; }
        sum = x1 - x0;
        for (y++; y < rows && g.spans[y].x0 < g.spans[y].x1; y++) {
            uint32_t a = min(x0, g.spans[y].x0), b = max(x1, g.spans[y].x1);
            uint32_t s = sum + g.spans[y].x1 - g.spans[y].x0;
            if ((b - a) * (y + 1 - top) > s + s / 4 + 8) break;
            x0 = a; x1 = b; sum = s;
        }
        blit((int)x0 * 8, (int)top * 8, (int)x1 * 8, (int)y * 8);
    }
    GdiFlush();
    memset(g.spans, 0, rows * sizeof *g.spans);
}

static void fill_black(void)
{
    RECT r;
    if (!g.view) return;
    SelectClipRgn(g.dc, NULL);
    GetClientRect(g.view, &r);
    FillRect(g.dc, &r, GetStockObject(BLACK_BRUSH));
    g.blacked = 1;
}

/* ------------------------------------------------------------------ */
/* Getting behind the desktop icons */

static BOOL CALLBACK find_icons(HWND w, LPARAM out)
{
    if (!FindWindowExW(w, NULL, L"SHELLDLL_DefView", NULL)) return TRUE;
    *(HWND *)out = w;
    return FALSE;
}

static void read_screen(void)
{
    MONITORINFO mi;
    POINT zero = { 0, 0 };
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY), &mi)) {
        g.screen = mi.rcMonitor;
        g.work = mi.rcWork;
    }
}

static int attach_view(void)
{
    HWND progman = FindWindowW(L"Progman", NULL), icons_top = NULL, icons, parent = NULL, after = HWND_BOTTOM;
    DWORD style = WS_CHILD, ex = WS_EX_NOPARENTNOTIFY;
    POINT o;
    DWORD_PTR res;

    if (g.view) return 1;
    read_screen();
    o.x = g.screen.left; o.y = g.screen.top;
    if (progman) {
        /* Ask Explorer to split the wallpaper from the icons. */
        SendMessageTimeoutW(progman, 0x052C, 0xD, 0, SMTO_NORMAL, 1000, &res);
        SendMessageTimeoutW(progman, 0x052C, 0xD, 1, SMTO_NORMAL, 1000, &res);
        icons = FindWindowExW(progman, NULL, L"SHELLDLL_DefView", NULL);
        if (icons) {
            /* Windows 11 24H2+: everything lives in Progman, which has no
             * surface of its own, so the child must be layered to be seen. */
            parent = progman;
            after = icons;
            if (GetWindowLongW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) ex |= WS_EX_LAYERED;
        } else {
            /* Windows 7 - 11 23H2: a WorkerW sits right behind the icons. */
            EnumWindows(find_icons, (LPARAM)&icons_top);
            if (icons_top) parent = FindWindowExW(NULL, icons_top, L"WorkerW", NULL);
        }
        if (!parent) return 0; /* Explorer is still starting; try again later */
        ScreenToClient(parent, &o);
    } else if (GetShellWindow()) {
        return 0;
    } else { /* no Explorer at all: an ordinary window below everything */
        style = WS_POPUP;
        ex = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    }
    g.view = CreateWindowExW(ex, VIEW_CLASS, L"", style, o.x, o.y, g.screen.right - g.screen.left,
                             g.screen.bottom - g.screen.top, parent, NULL, g.inst, NULL);
    if (!g.view) return 0;
    if (ex & WS_EX_LAYERED) SetLayeredWindowAttributes(g.view, 0, 255, LWA_ALPHA);
    g.parent = parent;
    g.dc = GetDC(g.view); /* CS_OWNDC: kept for the life of the window */
    SetWindowPos(g.view, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return 1;
}

static void place_view(void)
{
    POINT o;
    read_screen();
    if (!g.view) return;
    o.x = g.screen.left; o.y = g.screen.top;
    if (g.parent) ScreenToClient(g.parent, &o);
    SetWindowPos(g.view, NULL, o.x, o.y, g.screen.right - g.screen.left, g.screen.bottom - g.screen.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    if (g.visible) { DeleteObject(g.visible); g.visible = NULL; }
    InvalidateRect(g.view, NULL, FALSE);
}

/* ------------------------------------------------------------------ */
/* Should we be playing at all? */

static void sample_cpu(ULONGLONG t)
{
    FILETIME i, k, u;
    ULONGLONG idle, total;
    if (t - g.cpu_at < SENSE_MS * 9 / 10 || !GetSystemTimes(&i, &k, &u)) return;
    idle = (ULONGLONG)i.dwHighDateTime << 32 | i.dwLowDateTime;
    total = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
    if (g.cpu_at && total > g.cpu_total) {
        g.cpu_load = (int)(100 - (idle - g.cpu_idle) * 100 / (total - g.cpu_total));
        g.busy_count = g.cpu_load >= 90 ? g.busy_count + 1 : 0;
        g.calm_count = g.cpu_load < 70 ? g.calm_count + 1 : 0;
        if (g.busy_count >= 3) g.cpu_busy = 1;
        if (g.calm_count >= 2) g.cpu_busy = 0;
    }
    g.cpu_idle = idle; g.cpu_total = total; g.cpu_at = t;
}

/* Returns 1 if the visible area changed. */
static int update_visible(void)
{
    HRGN r = g.moving ? CreateRectRgnIndirect(&g.screen) : visible_region(&g.screen);
    int changed;
    g.visible_pct = region_percent(r, &g.work);
    OffsetRgn(r, -g.screen.left, -g.screen.top);
    changed = !g.visible || !EqualRgn(r, g.visible);
    if (g.visible) DeleteObject(g.visible);
    g.visible = r;
    return changed;
}

static Reason judge(ULONGLONG t, int *visible_changed)
{
    SYSTEM_POWER_STATUS ps;
    LASTINPUTINFO li;
    BOOL b = FALSE;
    int slow = 0, on_battery;

    if (g.user_pause) return R_MANUAL;
    if (g.suspended) return R_SUSPEND;
    if (g.locked) return R_LOCKED;
    if (g.display_off) return R_DISPLAY_OFF;
    if (GetSystemMetrics(SM_REMOTESESSION)) return R_REMOTE;

    /* Resume only after memory has been fine for five checks in a row. */
    if (g.lowmem && WaitForSingleObject(g.lowmem, 0) == WAIT_OBJECT_0) g.mem_ok_count = 0;
    else if (g.mem_ok_count < 5) g.mem_ok_count++;
    if (g.mem_ok_count < 5) return R_LOW_MEMORY;

    if (GetSystemPowerStatus(&ps)) {
        on_battery = ps.ACLineStatus == 0;
        if (((BYTE *)&ps)[3] == 1) return R_BATTERY_SAVER; /* SystemStatusFlag, Windows 10+ */
        if (on_battery && (g.battery_mode == BAT_STOP || (ps.BatteryLifePercent <= 20))) return R_BATTERY;
        if (on_battery && g.battery_mode == BAT_HALF) slow++;
    }
    if (SystemParametersInfoW(SPI_GETSCREENSAVERRUNNING, 0, &b, 0) && b) return R_SCREENSAVER;
    li.cbSize = sizeof li;
    if (GetLastInputInfo(&li) && GetTickCount() - li.dwTime > IDLE_MS) return R_IDLE;
    sample_cpu(t);
    if (g.cpu_busy) return R_CPU_BUSY;
    if (g.cpu_load >= 70) slow++;

    if (!g.view) {
        wchar_t path[MAX_PATH]; /* never cover the normal wallpaper with nothing */
        data_path(L"wallpaper.elw", path);
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return R_NO_FILE;
        if (!attach_view()) return R_NO_DESKTOP;
    }
    *visible_changed = update_visible();
    if (g.visible_pct < MIN_VISIBLE) return R_COVERED;
    if (g.visible_pct < HALF_VISIBLE) slow++;
    if (g.governor) slow++;
    g.step = slow >= 2 ? 4 : slow ? 2 : 1;
    return R_PLAYING;
}

static void sense(ULONGLONG t)
{
    int changed = 0;
    Reason r, was = g.reason;

    g.next_sense = t + SENSE_MS;
    /* If Explorer was killed, our window died with it, without a WM_DESTROY. */
    if (g.view && !IsWindow(g.view)) { g.view = NULL; g.dc = NULL; g.parent = NULL; }
    if (was == R_STILL && g.view && !g.user_pause) r = R_STILL; /* already on screen, nothing to judge */
    else r = judge(t, &changed);

    if (r == R_PLAYING) {
        int fresh = !g.fb;
        if (!open_wallpaper()) {
            r = R_NO_FILE;
            ShowWindow(g.view, SW_HIDE);
        } else {
            if (!IsWindowVisible(g.view)) ShowWindow(g.view, SW_SHOWNA);
            if (fresh || changed || g.blacked) draw_all();
            if (g.hd.frames == 1) r = R_STILL;
        }
    }
    g.reason = r;
    if (r == R_PLAYING) {
        if (was != R_PLAYING) g.next_frame = t;
        g.stopped_at = 0;
        return;
    }
    if (was == R_PLAYING || !g.stopped_at) {
        g.stopped_at = t;
        if (g.black_out && r != R_STILL) fill_black();
        trim_memory(); /* unused pages go back to other programs right away */
    }
    if (g.fb && (r == R_LOW_MEMORY || t - g.stopped_at >= DEEP_SLEEP_MS)) {
        close_wallpaper();
        trim_memory();
    }
    if (r == R_NO_FILE) g.next_sense = t + 10000;
}

/* ------------------------------------------------------------------ */
/* The clock: exactly one timer, armed only when there is a reason. */

static void arm_timer(void)
{
    ULONGLONG t = now_ms(), due;
    LARGE_INTEGER rel;
    ULONG tolerance;

    if (g.reason == R_PLAYING) {
        due = g.next_frame;
        tolerance = g.hd.frame_us / 8000; /* let Windows batch our wake-up with others */
    } else if (g.reason <= R_STILL) {
        /* Nothing can change without an event, so after the one-time memory
         * release there is no timer at all: zero wake-ups. */
        due = g.fb ? g.stopped_at + DEEP_SLEEP_MS : 0;
        tolerance = 2000;
    } else {
        due = g.next_sense;
        tolerance = 250;
    }
    if (g.extra_sense && (!due || g.extra_sense < due)) { due = g.extra_sense; tolerance = 10; }
    if (due == g.timer_at && due) return;
    g.timer_at = due;
    if (!due) { CancelWaitableTimer(g.timer); return; }
    rel.QuadPart = due > t ? -(LONGLONG)(due - t) * 10000 : -1;
    SetWaitableTimerEx(g.timer, &rel, 0, NULL, NULL, NULL, tolerance);
}

/* Something happened: look now, and once more when animations have settled. */
static void look_again(void)
{
    g.next_sense = 0;
    g.extra_sense = now_ms() + 350;
}

static void tick(void)
{
    ULONGLONG t = now_ms();
    g.timer_at = 0;
    if (g.extra_sense && t >= g.extra_sense) { g.extra_sense = 0; g.next_sense = 0; }
    if (t >= g.next_sense) sense(t);

    if (g.reason == R_PLAYING && t >= g.next_frame) {
        LARGE_INTEGER a, b;
        int i, r = 0, changed = 0;
        double ms, frame_ms = g.hd.frame_us / 1000.0;
        QueryPerformanceCounter(&a);
        for (i = 0; i < g.step && r >= 0; i++) changed |= (r = decode_next()) > 0;
        if (r >= 0 && changed) draw_changes();
        QueryPerformanceCounter(&b);
        if (r < 0) { close_wallpaper(); g.reason = R_NO_FILE; g.stopped_at = t; g.next_sense = t + 10000; return; }

        /* Governor: if even this is too much for the machine, do half. */
        ms = (double)(b.QuadPart - a.QuadPart) * 1000 / (double)g.qpf.QuadPart;
        g.cost += (ms - g.cost) * 0.05;
        if (g.cost > frame_ms * g.step * 0.12) g.governor = 1;
        else if (g.cost < frame_ms * g.step * 0.03) g.governor = 0;

        {   /* 66.667 ms frames on a millisecond clock: carry the remainder */
            static uint32_t frac;
            uint32_t us = g.hd.frame_us * (uint32_t)g.step + frac;
            g.next_frame += us / 1000;
            frac = us % 1000;
        }
        if (g.next_frame < t) g.next_frame = t + (ULONGLONG)frame_ms; /* late: drop, never catch up */
    }
}

static void CALLBACK on_win_event(HWINEVENTHOOK h, DWORD ev, HWND w, LONG obj, LONG child, DWORD th, DWORD tm)
{
    (void)h; (void)w; (void)obj; (void)child; (void)th; (void)tm;
    /* While a window is dragged, paint everything so nothing stale shows. */
    if (ev == EVENT_SYSTEM_MOVESIZESTART) g.moving = 1;
    if (ev == EVENT_SYSTEM_MOVESIZEEND) g.moving = 0;
    look_again();
}

/* ------------------------------------------------------------------ */
/* Tray icon */

enum { M_PICK = 1, M_DEMO, M_PAUSE, M_BLACK, M_AUTOSTART, M_EXIT, M_Q0 = 20, M_B0 = 30 };

static void tray(DWORD op)
{
    NOTIFYICONDATAW n;
    memset(&n, 0, sizeof n);
    n.cbSize = sizeof n;
    n.hWnd = g.ctl;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = LoadIconW(g.inst, MAKEINTRESOURCEW(1));
    lstrcpyW(n.szTip, APP_NAME);
    Shell_NotifyIconW(op, &n);
}

static int autostart(int set, int on)
{
    HKEY k;
    LONG r;
    wchar_t v[MAX_PATH + 16];
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ | KEY_WRITE, &k)) return 0;
    if (set && on) {
        DWORD n;
        v[0] = L'"';
        n = GetModuleFileNameW(NULL, v + 1, MAX_PATH);
        lstrcpyW(v + 1 + n, L"\" --run");
        RegSetValueExW(k, L"EasyLiveWallpaper", 0, REG_SZ, (BYTE *)v, (DWORD)(lstrlenW(v) + 1) * 2);
    } else if (set) RegDeleteValueW(k, L"EasyLiveWallpaper");
    r = RegQueryValueExW(k, L"EasyLiveWallpaper", NULL, NULL, NULL, NULL);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static void show_menu(void)
{
    HMENU m = CreatePopupMenu(), q = CreatePopupMenu(), b = CreatePopupMenu();
    PROCESS_MEMORY_COUNTERS mc;
    FILETIME c, e, k, u;
    wchar_t line[160], src[MAX_PATH];
    POINT p;
    UINT cmd;
    double cpu = 0;

    GetProcessMemoryInfo(GetCurrentProcess(), &mc, sizeof mc);
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
        FILETIME nowft;
        ULONGLONG used, wall;
        GetSystemTimeAsFileTime(&nowft);
        used = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
        wall = ((ULONGLONG)nowft.dwHighDateTime << 32 | nowft.dwLowDateTime) - ((ULONGLONG)c.dwHighDateTime << 32 | c.dwLowDateTime);
        if (wall) cpu = 100.0 * (double)used / (double)wall;
    }
    _snwprintf(line, 159, L"%ls   |   %.1f MB RAM   |   %.2f%% of one core", reason_text[g.reason],
               (double)mc.WorkingSetSize / 1048576, cpu);
    line[159] = 0;
    AppendMenuW(m, MF_STRING | MF_DISABLED, 0, line);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, M_PICK, L"Choose video, GIF or picture...");
    AppendMenuW(m, MF_STRING, M_DEMO, L"Use the built-in night lake");
    AppendMenuW(q, MF_STRING, M_Q0 + Q_ECO, L"Eco (10 fps, smallest)");
    AppendMenuW(q, MF_STRING, M_Q0 + Q_BALANCED, L"Balanced (15 fps)");
    AppendMenuW(q, MF_STRING, M_Q0 + Q_SMOOTH, L"Smooth (24 fps)");
    CheckMenuRadioItem(q, M_Q0, M_Q0 + 2, M_Q0 + cfg_get(L"Quality", Q_BALANCED), MF_BYCOMMAND);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)q, L"Quality (converts again)");
    AppendMenuW(b, MF_STRING, M_B0 + BAT_FULL, L"Full speed");
    AppendMenuW(b, MF_STRING, M_B0 + BAT_HALF, L"Half the updates");
    AppendMenuW(b, MF_STRING, M_B0 + BAT_STOP, L"Stop");
    CheckMenuRadioItem(b, M_B0, M_B0 + 2, M_B0 + g.battery_mode, MF_BYCOMMAND);
    AppendMenuW(m, MF_POPUP, (UINT_PTR)b, L"On battery");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (g.user_pause ? MF_CHECKED : 0), M_PAUSE, L"Pause");
    AppendMenuW(m, MF_STRING | (g.black_out ? MF_CHECKED : 0), M_BLACK, L"Black screen instead of a frozen picture when stopped");
    AppendMenuW(m, MF_STRING | (autostart(0, 0) ? MF_CHECKED : 0), M_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, M_EXIT, L"Exit");

    GetCursorPos(&p);
    SetForegroundWindow(g.ctl);
    cmd = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, g.ctl, NULL);
    PostMessageW(g.ctl, WM_NULL, 0, 0);
    DestroyMenu(m);

    switch (cmd) {
    case M_PICK: spawn_self(L"--pick"); break; /* dialogs load dozens of DLLs: not in here */
    case M_DEMO: spawn_self(L"--convert demo"); break;
    case M_PAUSE: SendMessageW(g.ctl, WM_SET_PAUSE, 2, 0); break;
    case M_BLACK: g.black_out = !g.black_out; cfg_set(L"BlackOut", g.black_out); break;
    case M_AUTOSTART: autostart(1, !autostart(0, 0)); break;
    case M_EXIT: DestroyWindow(g.ctl); return;
    case M_Q0: case M_Q0 + 1: case M_Q0 + 2:
        cfg_set(L"Quality", cmd - M_Q0);
        cfg_get_str(L"Source", src, MAX_PATH);
        if (src[0]) spawn_self(L"--again");
        break;
    case M_B0: case M_B0 + 1: case M_B0 + 2:
        g.battery_mode = cmd - M_B0;
        cfg_set(L"Battery", g.battery_mode);
        break;
    }
    look_again();
    trim_memory(); /* the menu theme pulled in pages we will not need again */
}

/* ------------------------------------------------------------------ */
/* Windows */

static LRESULT CALLBACK view_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    PAINTSTRUCT ps;
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_PAINT:
        BeginPaint(w, &ps);
        EndPaint(w, &ps);
        if (g.blacked) fill_black();
        else if (open_wallpaper()) {
            HRGN keep = g.visible;
            g.visible = NULL;
            draw_all();
            g.visible = keep;
            if (g.stopped_at) g.stopped_at = now_ms();
        } else { fill_black(); g.blacked = 0; }
        return 0;
    case WM_DESTROY: /* Explorer restarted or rebuilt the desktop */
        g.view = NULL; g.dc = NULL; g.parent = NULL;
        look_again();
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static void on_power(WPARAM wp, LPARAM lp)
{
    static const GUID console_display = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
    if (wp == PBT_APMSUSPEND) g.suspended = 1;
    if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND) g.suspended = 0;
    if (wp == PBT_POWERSETTINGCHANGE && lp) {
        const POWERBROADCAST_SETTING *s = (const POWERBROADCAST_SETTING *)lp;
        int console = !memcmp(&s->PowerSetting, &console_display, sizeof(GUID));
        if (console) { g.console_state_seen = 1; g.display_off = s->Data[0] != 1; } /* off or dimmed */
        else if (!g.console_state_seen) g.display_off = s->Data[0] == 0;            /* Windows 7 */
    }
}

static LRESULT CALLBACK ctl_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == g.taskbar_created && m) { /* Explorer (re)started */
        tray(NIM_ADD);
        if (g.view && !g.parent) DestroyWindow(g.view); /* stopgap window from while it was gone */
        look_again();
        return 0;
    }
    switch (m) {
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) show_menu();
        return 0;
    case WM_RELEASE_FILE:
        close_wallpaper();
        g.reason = R_NO_FILE; g.extra_sense = 0; g.next_sense = now_ms() + 5000;
        return 1;
    case WM_RELOAD_FILE: close_wallpaper(); g.reason = R_NO_FILE; look_again(); return 1;
    case WM_GET_STATUS: return (LRESULT)(g.reason | g.step << 8 | g.visible_pct << 16);
    case WM_SET_PAUSE: g.user_pause = wp == 2 ? !g.user_pause : (int)wp; look_again(); return 1;
    case WM_WTSSESSION_CHANGE:
        if (wp == WTS_SESSION_LOCK) g.locked |= 1;
        if (wp == WTS_SESSION_UNLOCK) g.locked &= ~1;
        if (wp == WTS_CONSOLE_DISCONNECT) g.locked |= 2; /* switched to another user */
        if (wp == WTS_CONSOLE_CONNECT) g.locked &= ~2;
        look_again();
        return 0;
    case WM_POWERBROADCAST: on_power(wp, lp); look_again(); return TRUE;
    case WM_DISPLAYCHANGE: place_view(); look_again(); return 0;
    case WM_SETTINGCHANGE: read_screen(); look_again(); return 0;
    case WM_ENDSESSION: if (wp) DestroyWindow(w); return 0;
    case WM_CLOSE: DestroyWindow(w); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

/* Tell Windows we are the least important thing on this machine. */
static void be_humble(void)
{
    typedef BOOL(WINAPI * SetInfo)(HANDLE, int, void *, DWORD);
    SetInfo set = (SetInfo)(void *)GetProcAddress(GetModuleHandleW(L"kernel32"), "SetProcessInformation");
    /* Not IDLE class: our window is a child of Explorer's, and starving it
     * under load could make the desktop itself sluggish. */
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    if (set) {
        ULONG mem_low = 2 /* MEMORY_PRIORITY_LOW */;
        struct { ULONG version, control, state; } eco = { 1, 1, 1 }; /* EcoQoS */
        set(GetCurrentProcess(), 0 /* ProcessMemoryPriority */, &mem_low, sizeof mem_low);
        set(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &eco, sizeof eco);
    }
}

int player_main(HINSTANCE inst, int offer_picker)
{
    static const GUID console_display = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };
    static const GUID monitor_power = { 0x02731015, 0x4510, 0x4526, { 0x99, 0xe6, 0xe5, 0xa1, 0x7e, 0xbd, 0x1a, 0xea } };
    HANDLE once = CreateMutexW(NULL, FALSE, L"EasyLiveWallpaperResident");
    HWINEVENTHOOK hooks[3];
    WNDCLASSW wc;
    MSG msg;
    wchar_t path[MAX_PATH];
    int i, quit = 0;

    if (!once || GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    be_humble();
    g.inst = inst;
    g.step = 1;
    g.mem_ok_count = 5;
    g.battery_mode = cfg_get(L"Battery", BAT_HALF);
    g.black_out = cfg_get(L"BlackOut", 0);
    QueryPerformanceFrequency(&g.qpf);
    g.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    memset(&wc, 0, sizeof wc);
    wc.hInstance = inst;
    wc.lpfnWndProc = ctl_proc;
    wc.lpszClassName = CTL_CLASS;
    RegisterClassW(&wc);
    wc.lpfnWndProc = view_proc;
    wc.lpszClassName = VIEW_CLASS;
    wc.style = CS_OWNDC;
    RegisterClassW(&wc);

    /* A hidden top-level window: message-only ones miss broadcasts. */
    g.ctl = CreateWindowExW(WS_EX_TOOLWINDOW, CTL_CLASS, NULL, WS_POPUP, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (!g.ctl) return 1;
    g.timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    g.lowmem = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    WTSRegisterSessionNotification(g.ctl, NOTIFY_FOR_THIS_SESSION);
    RegisterPowerSettingNotification(g.ctl, &console_display, DEVICE_NOTIFY_WINDOW_HANDLE);
    RegisterPowerSettingNotification(g.ctl, &monitor_power, DEVICE_NOTIFY_WINDOW_HANDLE);
    hooks[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL, on_win_event, 0, 0, WINEVENT_OUTOFCONTEXT);
    hooks[1] = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, NULL, on_win_event, 0, 0, WINEVENT_OUTOFCONTEXT);
    hooks[2] = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, NULL, on_win_event, 0, 0, WINEVENT_OUTOFCONTEXT);
    tray(NIM_ADD);

    data_path(L"wallpaper.elw", path);
    if (offer_picker && GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) spawn_self(L"--pick");

    look_again();
    tick();
    trim_memory(); /* drop everything only start-up needed */
    while (!quit) {
        DWORD r;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { quit = 1; break; }
            DispatchMessageW(&msg);
        }
        if (quit) break;
        if (!g.next_sense) tick();
        arm_timer();
        r = MsgWaitForMultipleObjectsEx(1, &g.timer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0) tick();
    }

    tray(NIM_DELETE);
    for (i = 0; i < 3; i++) if (hooks[i]) UnhookWinEvent(hooks[i]);
    WTSUnRegisterSessionNotification(g.ctl);
    close_wallpaper();
    if (g.view) DestroyWindow(g.view);
    /* Have Windows repaint the user's normal wallpaper. */
    if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, path, 0))
        SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, path, 0);
    return 0;
}
