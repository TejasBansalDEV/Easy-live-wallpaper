/* Occlusion: which part of the desktop is not hidden behind windows? */
#include "app.h"
#include <dwmapi.h>
#include <stdlib.h>

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

typedef struct { HRGN rgn, tmp; RECT area; DWORD pid; } Scan;

static BOOL CALLBACK scan_window(HWND w, LPARAM lp)
{
    Scan *s = (Scan *)lp;
    LONG ex;
    RECT r, x;
    DWORD pid, cloaked = 0;

    if (!IsWindowVisible(w) || IsIconic(w)) return TRUE;
    ex = GetWindowLongW(w, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return TRUE; /* click-through overlays */
    if (ex & WS_EX_LAYERED) {
        /* Only a uniformly opaque layered window hides what is behind it. */
        COLORREF key; BYTE alpha; DWORD fl;
        if (!GetLayeredWindowAttributes(w, &key, &alpha, &fl)) return TRUE;
        if ((fl & LWA_COLORKEY) || ((fl & LWA_ALPHA) && alpha < 255)) return TRUE;
    }
    /* Untitled windows are shell furniture (taskbar, desktop, overlays). */
    if (!GetWindowTextLengthW(w)) return TRUE;
    GetWindowThreadProcessId(w, &pid);
    if (pid == s->pid) return TRUE;
    {
        wchar_t cls[16];
        if (GetClassNameW(w, cls, 16) && !lstrcmpW(cls, L"Progman")) return TRUE;
    }
    /* Store apps leave invisible "cloaked" windows lying around. */
    if (DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked) == S_OK && cloaked) return TRUE;
    /* The plain window rectangle includes invisible resize borders. */
    if (DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r) != S_OK && !GetWindowRect(w, &r))
        return TRUE;
    if (!IntersectRect(&x, &r, &s->area)) return TRUE;
    SetRectRgn(s->tmp, x.left, x.top, x.right, x.bottom);
    return CombineRgn(s->rgn, s->rgn, s->tmp, RGN_DIFF) != NULLREGION; /* stop once all is hidden */
}

HRGN visible_region(const RECT *area)
{
    Scan s;
    s.area = *area;
    s.pid = GetCurrentProcessId();
    s.rgn = CreateRectRgnIndirect(area);
    s.tmp = CreateRectRgn(0, 0, 0, 0);
    EnumWindows(scan_window, (LPARAM)&s);
    DeleteObject(s.tmp);
    return s.rgn;
}

int region_percent(HRGN rgn, const RECT *area)
{
    HRGN part = CreateRectRgnIndirect(area);
    LONGLONG sum = 0, all = (LONGLONG)(area->right - area->left) * (area->bottom - area->top);
    if (CombineRgn(part, part, rgn, RGN_AND) != NULLREGION) {
        DWORD n = GetRegionData(part, 0, NULL), i;
        RGNDATA *d = malloc(n);
        if (d && GetRegionData(part, n, d)) {
            const RECT *r = (const RECT *)d->Buffer;
            for (i = 0; i < d->rdh.nCount; i++)
                sum += (LONGLONG)(r[i].right - r[i].left) * (r[i].bottom - r[i].top);
        }
        free(d);
    }
    DeleteObject(part);
    return all > 0 ? (int)((sum * 100 + all - 1) / all) : 0;
}
