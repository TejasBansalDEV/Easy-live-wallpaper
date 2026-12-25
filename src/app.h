#ifndef ELW_APP_H
#define ELW_APP_H
#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define APP_NAME L"Easy Live Wallpaper"
#define CTL_CLASS L"EasyLiveWallpaperCtl"
#define VIEW_CLASS L"EasyLiveWallpaperView"
#define REG_KEY L"Software\\EasyLiveWallpaper"
#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"

/* Messages understood by the resident's hidden control window */
#define WM_TRAY (WM_APP + 1)
#define WM_RELEASE_FILE (WM_APP + 2) /* converter is about to replace the file */
#define WM_RELOAD_FILE (WM_APP + 3)
#define WM_GET_STATUS (WM_APP + 4)   /* -> reason | step << 8 | visible% << 16 */
#define WM_SET_PAUSE (WM_APP + 5)    /* wParam: 0 play, 1 pause, 2 toggle */

enum { Q_ECO, Q_BALANCED, Q_SMOOTH, Q_COUNT };
enum { BAT_FULL, BAT_HALF, BAT_STOP };

/* Why the wallpaper is standing still; 0 = it is playing. */
typedef enum {
    R_PLAYING, R_MANUAL, R_SUSPEND, R_LOCKED, R_DISPLAY_OFF, R_STILL,
    /* above: woken by events only.  below: also re-checked once a second */
    R_REMOTE, R_LOW_MEMORY, R_BATTERY_SAVER, R_BATTERY, R_SCREENSAVER,
    R_IDLE, R_CPU_BUSY, R_COVERED, R_NO_DESKTOP, R_NO_FILE, R_COUNT
} Reason;
extern const wchar_t *const reason_text[R_COUNT];

/* main.c */
DWORD cfg_get(const wchar_t *name, DWORD def);
void cfg_set(const wchar_t *name, DWORD v);
void cfg_get_str(const wchar_t *name, wchar_t *out, DWORD cch);
void cfg_set_str(const wchar_t *name, const wchar_t *v);
void data_path(const wchar_t *file, wchar_t out[MAX_PATH]);
void spawn_self(const wchar_t *args);
/* Exact CPU time of a process. The usual GetProcessTimes only samples at clock
 * ticks and mostly misses bursts as short as ours, reporting a flattering 0. */
typedef struct { ULONGLONG tsc; LARGE_INTEGER qpc; } CpuClock;
void cpu_clock(CpuClock *c);
double cpu_ms(HANDLE process, const CpuClock *since); /* since: a while ago */

/* player.c - the resident */
int player_main(HINSTANCE inst, int offer_picker);

/* watch.c - what can the user actually see? */
/* Region of `area` (screen coordinates) not hidden by windows. */
HRGN visible_region(const RECT *area);
/* Percentage of `area` inside the region. */
int region_percent(HRGN rgn, const RECT *area);

/* convert.c - short-lived helper process */
int convert_main(HINSTANCE inst, const wchar_t *file); /* L"demo" = built-in */
int pick_file(wchar_t *out, DWORD cch);

/* demo.c: draw the built-in scene, t in [0,1), loops seamlessly */
#include <stdint.h>
void demo_frame(uint32_t *px, int stride, int w, int h, float t);
#endif
