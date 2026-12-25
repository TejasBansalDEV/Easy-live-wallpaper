/* Stands in for Explorer so desktop attachment can be tested under Wine.
 * fake_shell classic|24h2   builds that desktop, prints where the wallpaper
 * window ends up once a second, and quits after N seconds (default 6). */
#define UNICODE
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int modern, split;
static HWND progman, defview, w1, w2;
static HWND mk(const wchar_t *cls, HWND parent, DWORD ex)
{
    return CreateWindowExW(ex, cls, parent ? L"" : L"Program Manager", (parent ? WS_CHILD : WS_POPUP) | WS_VISIBLE, 0, 0,
                           GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), parent, NULL, GetModuleHandleW(NULL), NULL);
}
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == 0x052C && w == progman && !split) {
        split = 1;
        if (modern) { w2 = mk(L"WorkerW", progman, 0); SetWindowPos(w2, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); }
        else {
            w2 = mk(L"WorkerW", NULL, WS_EX_TOOLWINDOW); w1 = mk(L"WorkerW", NULL, WS_EX_TOOLWINDOW);
            SetWindowTextW(w1, L""); SetWindowTextW(w2, L"");
            SetWindowPos(w1, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); /* icons in front ... */
            SetWindowPos(w2, w1, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);       /* ... wallpaper right behind */
            SetParent(defview, w1);
        }
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}
static const char *name(HWND h) { return h == progman ? "Progman" : h == defview ? "Icons" : h == w1 ? "WorkerW(icons)" : h == w2 ? "WorkerW(behind)" : "?"; }
int main(int argc, char **argv)
{
    static const wchar_t *cls[] = { L"Progman", L"WorkerW", L"SHELLDLL_DefView" };
    WNDCLASSW wc = { 0 }; MSG m; int i, secs = argc > 2 ? atoi(argv[2]) : 6; DWORD end = GetTickCount() + secs * 1000, next = 0;
    modern = argc > 1 && !strcmp(argv[1], "24h2");
    wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandleW(NULL);
    for (i = 0; i < 3; i++) { wc.lpszClassName = cls[i]; RegisterClassW(&wc); }
    progman = mk(cls[0], NULL, WS_EX_TOOLWINDOW | (modern ? 0x00200000 : 0));
    defview = mk(cls[2], progman, 0);
    PostMessageW(HWND_BROADCAST, RegisterWindowMessageW(L"TaskbarCreated"), 0, 0);
    while (GetTickCount() < end) {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        if (GetTickCount() >= next) {
            HWND parents[2] = { progman, w2 }, v = NULL; next = GetTickCount() + 1000;
            for (i = 0; i < 2 && !v; i++) if (parents[i] && (v = FindWindowExW(parents[i], NULL, L"EasyLiveWallpaperView", NULL))) {
                HWND a = GetWindow(v, GW_HWNDPREV), b = GetWindow(v, GW_HWNDNEXT); RECT r; GetWindowRect(v, &r);
                printf("wallpaper is in %s, above it: %s, below it: %s, layered=%d, %ldx%ld at %ld,%ld\n", name(parents[i]), a ? name(a) : "-",
                       b ? name(b) : "-", !!(GetWindowLongW(v, GWL_EXSTYLE) & WS_EX_LAYERED), r.right - r.left, r.bottom - r.top, r.left, r.top);
            }
            if (!v) printf("not attached\n");
            fflush(stdout);
        }
        Sleep(20);
    }
    return 0;
}
