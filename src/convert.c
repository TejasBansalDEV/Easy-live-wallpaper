/* The heavy part, done once: decode a video, GIF or picture with the codecs
 * Windows already has, shrink it to the size of this screen, thin out the frame
 * rate, and store it in the ELW format. This process then exits and Windows
 * takes back every byte. The DLLs are loaded by hand so that the resident,
 * which shares this exe, never touches them. */
#include "app.h"
#include "codec.h"
#define COBJMACROS
#include <initguid.h>
#include <commdlg.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wincodec.h>

#define MAX_SECONDS 60  /* a loop longer than this only wastes disk */

static const struct { uint32_t fps, bytes_per_sec; } preset[Q_COUNT] = {
    { 10, 600000 }, { 15, 1500000 }, { 24, 3000000 }
};

typedef struct { int first, count; const int16_t *w; } Tap;
typedef struct {
    const uint8_t *px; int stride, w, h;   /* top row first; stride may be negative */
    int fresh;                             /* not scaled yet */
} Frame;

static struct {
    HWND win;
    int percent, cancel;
    HANDLE out;
    uint8_t *obuf; uint32_t olen;
    int sw, sh, st, rows;                  /* target size */
    uint32_t *scaled;
    ElwEncoder *enc;
    uint32_t frame_us, emitted;
    /* resampler for the current source size */
    int rw, rh, kmax_x, kmax_y;
    Tap *tx, *ty;
    int16_t *wx, *wy;
    uint8_t *mid;
    int32_t *acc;
} c;

/* ------------------------------------------------------------------ */
/* Progress window */

static void paint_progress(HWND w)
{
    PAINTSTRUCT ps;
    RECT r, bar;
    wchar_t t[96];
    HDC dc = BeginPaint(w, &ps);
    HBRUSH b;
    GetClientRect(w, &r);
    FillRect(dc, &r, GetSysColorBrush(COLOR_WINDOW));
    SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(dc, TRANSPARENT);
    _snwprintf(t, 96, L"Fitting the wallpaper to your screen (%d x %d)...  %d%%", c.sw, c.sh, c.percent);
    SetRect(&bar, 16, 14, r.right - 16, 34);
    DrawTextW(dc, t, -1, &bar, DT_LEFT | DT_SINGLELINE);
    SetRect(&bar, 16, 34, r.right - 16, 54);
    DrawTextW(dc, L"This happens once. Afterwards it runs in a few MB.", -1, &bar, DT_LEFT | DT_SINGLELINE);
    SetRect(&bar, 16, 64, r.right - 16, 78);
    FillRect(dc, &bar, GetSysColorBrush(COLOR_BTNFACE));
    bar.right = bar.left + (bar.right - bar.left) * c.percent / 100;
    b = CreateSolidBrush(RGB(38, 140, 120));
    FillRect(dc, &bar, b);
    DeleteObject(b);
    EndPaint(w, &ps);
}
static LRESULT CALLBACK progress_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_CLOSE) { c.cancel = 1; return 0; }
    if (m == WM_PAINT) { paint_progress(w); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}
static void progress(double done)
{
    MSG msg;
    int p = done < 0 ? 0 : done > 1 ? 100 : (int)(done * 100);
    if (p != c.percent) { c.percent = p; InvalidateRect(c.win, NULL, FALSE); }
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
}

/* ------------------------------------------------------------------ */
/* Buffered output */

static int flush_out(void)
{
    DWORD n = 0;
    int ok = !c.olen || (WriteFile(c.out, c.obuf, c.olen, &n, NULL) && n == c.olen);
    c.olen = 0;
    return ok;
}
static int out_write(void *ctx, const void *src, uint32_t n)
{
    const uint8_t *p = src;
    (void)ctx;
    while (n) {
        uint32_t k = 1u << 18, room = k - c.olen;
        if (room > n) room = n;
        memcpy(c.obuf + c.olen, p, room);
        c.olen += room; p += room; n -= room;
        if (c.olen == k && !flush_out()) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Resampler: fills the screen, crops what sticks out, averages when shrinking */

static int make_taps(Tap **taps, int16_t **weights, int *kmax, int src, int dst, double scale)
{
    double support = scale > 1 ? scale : 1, start = (src - dst * scale) / 2;
    int n = (int)(support * 2) + 3, i, k;
    free(*taps); free(*weights);
    *taps = malloc(sizeof(Tap) * (size_t)dst);
    *weights = malloc(sizeof(int16_t) * (size_t)dst * (size_t)n);
    *kmax = n;
    if (!*taps || !*weights) return 0;
    for (i = 0; i < dst; i++) {
        double mid = start + (i + 0.5) * scale - 0.5, sum = 0;
        int a = (int)(mid - support) + 1, b = (int)(mid + support), total = 0, big = 0;
        int16_t *w = *weights + (size_t)i * (size_t)n;
        if (mid - support < 0) a = 0;
        if (b > src - 1) b = src - 1;
        if (a > src - 1) a = src - 1;
        if (b < a) b = a;
        if (b - a + 1 > n) b = a + n - 1;
        for (k = a; k <= b; k++) { double d = 1 - (k > mid ? k - mid : mid - k) / support; sum += d > 0 ? d : 0; }
        for (k = a; k <= b; k++) {
            double d = 1 - (k > mid ? k - mid : mid - k) / support;
            w[k - a] = (int16_t)(sum > 0 ? (d > 0 ? d : 0) / sum * 16384 + 0.5 : k == a ? 16384 : 0);
            total += w[k - a];
            if (w[k - a] > w[big]) big = k - a;
        }
        w[big] = (int16_t)(w[big] + 16384 - total); /* weights sum to exactly 1 */
        (*taps)[i].first = a; (*taps)[i].count = b - a + 1; (*taps)[i].w = w;
    }
    return 1;
}

static int scale_frame(const Frame *f)
{
    int x, y, k, y0, y1;
    size_t row = (size_t)c.sw * 4;
    if (f->w != c.rw || f->h != c.rh) {
        double sx = (double)f->w / c.sw, sy = (double)f->h / c.sh, s = sx < sy ? sx : sy;
        if (!make_taps(&c.tx, &c.wx, &c.kmax_x, f->w, c.sw, s) || !make_taps(&c.ty, &c.wy, &c.kmax_y, f->h, c.sh, s)) return 0;
        free(c.mid); free(c.acc);
        c.mid = malloc(row * (size_t)c.kmax_y); /* a ring of horizontally scaled rows */
        c.acc = malloc(row * sizeof(int32_t));
        if (!c.mid || !c.acc) return 0;
        c.rw = f->w; c.rh = f->h;
    }
    y1 = -1;
    for (y = 0; y < c.sh; y++) {
        const Tap *t = &c.ty[y];
        uint32_t *d = c.scaled + (size_t)y * (size_t)c.st;
        y0 = t->first;
        for (k = y1 < y0 ? y0 : y1; k < y0 + t->count; k++) { /* rows not yet scaled */
            const uint8_t *s = f->px + (ptrdiff_t)k * f->stride;
            uint8_t *m = c.mid + (size_t)(k % c.kmax_y) * row;
            for (x = 0; x < c.sw; x++, m += 4) {
                const Tap *h = &c.tx[x];
                const uint8_t *p = s + h->first * 4;
                int j, b = 8192, g = 8192, r = 8192;
                for (j = 0; j < h->count; j++, p += 4) { b += p[0] * h->w[j]; g += p[1] * h->w[j]; r += p[2] * h->w[j]; }
                m[0] = (uint8_t)(b >> 14); m[1] = (uint8_t)(g >> 14); m[2] = (uint8_t)(r >> 14); m[3] = 0;
            }
        }
        y1 = y0 + t->count;
        for (x = 0; x < (int)row; x++) c.acc[x] = 8192;
        for (k = 0; k < t->count; k++) {
            const uint8_t *m = c.mid + (size_t)((y0 + k) % c.kmax_y) * row;
            int w = t->w[k];
            for (x = 0; x < (int)row; x++) c.acc[x] += m[x] * w;
        }
        for (x = 0; x < (int)row; x++) ((uint8_t *)d)[x] = (uint8_t)(c.acc[x] >> 14);
    }
    return 1;
}
/* The codec wants whole 8x8 blocks; repeat the edge pixels. */
static void pad_edges(void)
{
    int x, y;
    for (y = 0; y < c.sh; y++)
        for (x = c.sw; x < c.st; x++) c.scaled[y * c.st + x] = c.scaled[y * c.st + c.sw - 1];
    for (; y < c.rows; y++) memcpy(c.scaled + y * c.st, c.scaled + (c.sh - 1) * c.st, (size_t)c.st * 4);
}

/* ------------------------------------------------------------------ */
/* Frame rate: show frame `f` until time `end` (microseconds) */

static int begin(double source_fps)
{
    DWORD q = cfg_get(L"Quality", Q_BALANCED);
    double fps = preset[q].fps;
    if (source_fps > 0.5 && source_fps < fps) fps = source_fps; /* never invent frames */
    c.frame_us = (uint32_t)(1e6 / fps + 0.5);
    c.enc = elw_enc_new((uint32_t)c.sw, (uint32_t)c.sh, c.frame_us, preset[q].bytes_per_sec, out_write, NULL);
    return c.enc != NULL;
}
static int emit_until(Frame *f, double end, double total)
{
    while (!c.cancel && (double)c.emitted * c.frame_us < end - 1000 && c.emitted * (double)c.frame_us < MAX_SECONDS * 1e6) {
        if (f->fresh) { if (!scale_frame(f)) return 0; pad_edges(); f->fresh = 0; }
        if (!elw_enc_frame(c.enc, c.scaled)) return 0;
        c.emitted++;
        if (total > MAX_SECONDS * 1e6) total = MAX_SECONDS * 1e6;
        progress(total > 0 ? c.emitted * (double)c.frame_us / total : 0);
    }
    return !c.cancel;
}
static int time_is_up(void) { return c.emitted * (double)c.frame_us >= MAX_SECONDS * 1e6; }

/* ------------------------------------------------------------------ */
/* Sources. Each returns NULL or the reason it failed. */

static const wchar_t *from_demo(void)
{
    uint32_t i, n;
    if (!begin(0)) return L"Not enough memory.";
    n = (uint32_t)(12e6 / c.frame_us);
    for (i = 0; i < n && !c.cancel; i++) {
        demo_frame(c.scaled, c.st, c.sw, c.sh, (float)i / (float)n);
        pad_edges();
        if (!elw_enc_frame(c.enc, c.scaled)) return L"Could not write the wallpaper file. Is the disk full?";
        progress((double)(i + 1) / n);
    }
    return NULL;
}

#define PROC(lib, name) name##_fn p##name = (name##_fn)(void *)GetProcAddress(lib, #name)
typedef HRESULT(WINAPI *CoInitializeEx_fn)(void *, DWORD);
typedef HRESULT(WINAPI *CoCreateInstance_fn)(REFCLSID, IUnknown *, DWORD, REFIID, void **);
typedef HRESULT(WINAPI *MFStartup_fn)(ULONG, DWORD);
typedef HRESULT(WINAPI *MFCreateAttributes_fn)(IMFAttributes **, UINT32);
typedef HRESULT(WINAPI *MFCreateMediaType_fn)(IMFMediaType **);
typedef HRESULT(WINAPI *MFCreateSourceReaderFromURL_fn)(LPCWSTR, IMFAttributes *, IMFSourceReader **);

static UINT meta_uint(IWICMetadataQueryReader *q, const wchar_t *name, UINT def)
{
    PROPVARIANT v;
    memset(&v, 0, sizeof v);
    if (!q || FAILED(IWICMetadataQueryReader_GetMetadataByName(q, name, &v))) return def;
    if (v.vt == VT_UI2) return v.uiVal;
    if (v.vt == VT_UI1) return v.bVal;
    return def;
}

/* Pictures and GIFs. GIF frames are patches that must be composed by hand. */
static const wchar_t *from_picture(const wchar_t *file, int *not_mine)
{
    static const wchar_t bad[] = L"Windows could not read this picture.", mem[] = L"Not enough memory for this picture.";
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    PROC(ole, CoCreateInstance);
    IWICImagingFactory *fac = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICMetadataQueryReader *q = NULL;
    GUID fmt;
    UINT count = 0, i, w = 0, h = 0;
    uint32_t *canvas = NULL, *patch = NULL, *saved = NULL;
    double t = 0, total = 0, *delay = NULL;
    Frame f;
    int gif;

    if (FAILED(pCoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&fac)) ||
        FAILED(IWICImagingFactory_CreateDecoderFromFilename(fac, file, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) {
        *not_mine = 1;
        return bad;
    }
    IWICBitmapDecoder_GetContainerFormat(dec, &fmt);
    IWICBitmapDecoder_GetFrameCount(dec, &count);
    gif = !memcmp(&fmt, &GUID_ContainerFormatGif, sizeof fmt);
    if (!count) return bad;
    if (!gif) count = 1;
    if (gif && SUCCEEDED(IWICBitmapDecoder_GetMetadataQueryReader(dec, &q))) {
        w = meta_uint(q, L"/logscrdesc/Width", 0);
        h = meta_uint(q, L"/logscrdesc/Height", 0);
        IWICMetadataQueryReader_Release(q);
    }
    if (!(delay = calloc(count, sizeof *delay))) return mem;
    for (i = 0; i < count; i++) {
        IWICBitmapFrameDecode *fr = NULL;
        UINT d = 10;
        if (FAILED(IWICBitmapDecoder_GetFrame(dec, i, &fr))) { count = i; break; }
        if (!w || !h) IWICBitmapFrameDecode_GetSize(fr, &w, &h);
        q = NULL;
        if (gif && SUCCEEDED(IWICBitmapFrameDecode_GetMetadataQueryReader(fr, &q))) {
            d = meta_uint(q, L"/grctlext/Delay", 10);
            IWICMetadataQueryReader_Release(q);
        }
        if (d < 2) d = 10; /* what browsers do */
        delay[i] = d * 10000.0;
        total += delay[i];
        IWICBitmapFrameDecode_Release(fr);
    }
    if (!count || !w || !h || w > 30000 || h > 30000) return bad;
    if (!begin(count > 1 ? 1e6 * count / total : 0)) return mem;
    canvas = calloc((size_t)w * h, 4);
    if (!canvas) return mem;

    f.px = (uint8_t *)canvas; f.stride = (int)w * 4; f.w = (int)w; f.h = (int)h;
    for (i = 0; i < count && !c.cancel && !time_is_up(); i++) {
        IWICBitmapFrameDecode *fr = NULL;
        IWICFormatConverter *cv = NULL;
        UINT fw, fh, left = 0, top = 0, disposal = 0, x, y;
        if (FAILED(IWICBitmapDecoder_GetFrame(dec, i, &fr)) || FAILED(IWICImagingFactory_CreateFormatConverter(fac, &cv)) ||
            FAILED(IWICFormatConverter_Initialize(cv, (IWICBitmapSource *)fr, &GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0, WICBitmapPaletteTypeCustom)))
            return bad;
        IWICBitmapFrameDecode_GetSize(fr, &fw, &fh);
        q = NULL;
        if (gif && SUCCEEDED(IWICBitmapFrameDecode_GetMetadataQueryReader(fr, &q))) {
            left = meta_uint(q, L"/imgdesc/Left", 0);
            top = meta_uint(q, L"/imgdesc/Top", 0);
            disposal = meta_uint(q, L"/grctlext/Disposal", 0);
            IWICMetadataQueryReader_Release(q);
        }
        free(patch);
        if (!fw || !fh || !(patch = malloc((size_t)fw * fh * 4))) return mem;
        if (FAILED(IWICFormatConverter_CopyPixels(cv, NULL, fw * 4, fw * fh * 4, (BYTE *)patch))) return bad;
        IWICFormatConverter_Release(cv);
        IWICBitmapFrameDecode_Release(fr);
        if (disposal == 3) { /* restore afterwards */
            if (!saved && !(saved = malloc((size_t)w * h * 4))) return mem;
            memcpy(saved, canvas, (size_t)w * h * 4);
        }
        for (y = 0; y < fh && y + top < h; y++)
            for (x = 0; x < fw && x + left < w; x++) {
                uint32_t p = patch[(size_t)y * fw + x], a = p >> 24, *d = &canvas[(size_t)(y + top) * w + x + left];
                if (a == 255) *d = p;
                else if (a) {
                    uint32_t rb = ((p & 0xFF00FF) * a + (*d & 0xFF00FF) * (255 - a)) >> 8 & 0xFF00FF;
                    uint32_t g = ((p >> 8 & 255) * a + (*d >> 8 & 255) * (255 - a)) & 0xFF00;
                    *d = rb | g;
                }
            }
        t += delay[i];
        f.fresh = 1;
        if (count == 1) t = 5000; /* exactly one frame */
        if (!emit_until(&f, t, total)) return c.cancel ? NULL : L"Could not write the wallpaper file. Is the disk full?";
        if (disposal == 2)
            for (y = top; y < top + fh && y < h; y++)
                for (x = left; x < left + fw && x < w; x++) canvas[(size_t)y * w + x] = 0;
        if (disposal == 3) memcpy(canvas, saved, (size_t)w * h * 4);
    }
    return NULL;
}

typedef struct { int w, h, stride, x, y, cw, ch; } Layout;
static int read_layout(IMFSourceReader *rd, Layout *l, double *fps)
{
    IMFMediaType *mt = NULL;
    UINT64 v = 0;
    UINT32 u = 0, n = 0;
    MFVideoArea a;
    if (FAILED(IMFSourceReader_GetCurrentMediaType(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &mt))) return 0;
    IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_SIZE, &v);
    l->w = (int)(v >> 32); l->h = (int)(uint32_t)v;
    l->stride = SUCCEEDED(IMFMediaType_GetUINT32(mt, &MF_MT_DEFAULT_STRIDE, &u)) && u ? (int)(INT32)u : l->w * 4;
    l->x = l->y = 0; l->cw = l->w; l->ch = l->h;
    /* 1080p H.264 is really 1088 rows; the aperture says which ones count */
    if (SUCCEEDED(IMFMediaType_GetBlob(mt, &MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&a, sizeof a, &n)) && n == sizeof a &&
        a.Area.cx > 0 && a.Area.cy > 0 && a.OffsetX.value >= 0 && a.OffsetY.value >= 0 &&
        a.OffsetX.value + a.Area.cx <= l->w && a.OffsetY.value + a.Area.cy <= l->h) {
        l->x = a.OffsetX.value; l->y = a.OffsetY.value; l->cw = a.Area.cx; l->ch = a.Area.cy;
    }
    v = 0;
    IMFMediaType_GetUINT64(mt, &MF_MT_FRAME_RATE, &v);
    if ((uint32_t)v) *fps = (double)(uint32_t)(v >> 32) / (uint32_t)v;
    IMFMediaType_Release(mt);
    return l->w > 0 && l->h > 0 && abs(l->stride) >= l->w * 4;
}

static const wchar_t *from_video(const wchar_t *file)
{
    static const wchar_t bad[] =
        L"Windows has no decoder for this video.\n\nMP4 (H.264) works on every Windows version from 7 on. "
        L"\"N\" editions of Windows need Microsoft's free Media Feature Pack.";
    HMODULE plat = LoadLibraryW(L"mfplat.dll"), rw = LoadLibraryW(L"mfreadwrite.dll");
    IMFAttributes *at = NULL;
    IMFMediaType *mt = NULL;
    IMFSourceReader *rd = NULL;
    IMFMediaBuffer *held = NULL;
    PROPVARIANT pv;
    Frame f = { 0 };
    Layout l;
    double fps = 0, total = 0, base = -1, last = 0;
    if (!plat || !rw) return bad;
    {
        PROC(plat, MFStartup); PROC(plat, MFCreateAttributes); PROC(plat, MFCreateMediaType);
        PROC(rw, MFCreateSourceReaderFromURL);
        if (!pMFStartup || !pMFCreateAttributes || !pMFCreateMediaType || !pMFCreateSourceReaderFromURL ||
            FAILED(pMFStartup(MF_VERSION, MFSTARTUP_LITE)) || FAILED(pMFCreateAttributes(&at, 1))) return bad;
        IMFAttributes_SetUINT32(at, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (FAILED(pMFCreateSourceReaderFromURL(file, at, &rd)) || FAILED(pMFCreateMediaType(&mt))) return bad;
    }
    IMFSourceReader_SetStreamSelection(rd, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
    if (FAILED(IMFSourceReader_SetCurrentMediaType(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt)) ||
        !read_layout(rd, &l, &fps)) return bad;
    memset(&pv, 0, sizeof pv);
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(rd, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &pv)))
        total = (double)pv.uhVal.QuadPart / 10;
    if (!begin(fps)) return L"Not enough memory.";

    while (!c.cancel && !time_is_up()) {
        DWORD flags = 0, len = 0;
        LONGLONG ts = 0;
        IMFSample *smp = NULL;
        IMFMediaBuffer *buf = NULL;
        BYTE *px = NULL;
        double t;
        if (FAILED(IMFSourceReader_ReadSample(rd, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &ts, &smp)) ||
            (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) { if (smp) IMFSample_Release(smp); break; }
        if (smp) {
            t = (double)ts / 10;
            if (base < 0) base = t;
            t -= base;
            /* The previous picture stays up until this one's time. Pictures the
             * thinner frame rate skips are never scaled or encoded. */
            if (held && !emit_until(&f, t, total)) { IMFSample_Release(smp); break; }
            if (held) { IMFMediaBuffer_Unlock(held); IMFMediaBuffer_Release(held); held = NULL; }
        }
        if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !read_layout(rd, &l, &fps)) { if (smp) IMFSample_Release(smp); break; }
        if (!smp) { progress(total > 0 ? last / total : 0); continue; }
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(smp, &buf)) && SUCCEEDED(IMFMediaBuffer_Lock(buf, &px, NULL, &len))) {
            int s = l.stride < 0 ? -l.stride : l.stride;
            if ((size_t)len >= (size_t)s * (size_t)(l.h - 1) + (size_t)l.w * 4) {
                held = buf;
                f.px = (l.stride < 0 ? px + (size_t)s * (size_t)(l.h - 1) : px) + (ptrdiff_t)l.y * l.stride + l.x * 4;
                f.stride = l.stride; f.w = l.cw; f.h = l.ch; f.fresh = 1;
                last = t;
            } else { IMFMediaBuffer_Unlock(buf); IMFMediaBuffer_Release(buf); }
        } else if (buf) IMFMediaBuffer_Release(buf);
        IMFSample_Release(smp);
    }
    if (held && !c.cancel) emit_until(&f, last + (fps > 1 ? 1e6 / fps : c.frame_us), total);
    if (!c.emitted && !c.cancel) return bad;
    return NULL; /* the process exits next; Windows cleans up faster than we can */
}

/* ------------------------------------------------------------------ */

int pick_file(wchar_t *out, DWORD cch)
{
    typedef BOOL(WINAPI * Open)(OPENFILENAMEW *);
    HMODULE lib = LoadLibraryW(L"comdlg32.dll");
    Open open = lib ? (Open)(void *)GetProcAddress(lib, "GetOpenFileNameW") : NULL;
    OPENFILENAMEW o;
    memset(&o, 0, sizeof o);
    out[0] = 0;
    o.lStructSize = sizeof o;
    o.lpstrFile = out;
    o.nMaxFile = cch;
    o.lpstrTitle = L"Choose a video, GIF or picture for your desktop";
    o.lpstrFilter = L"Videos, GIFs and pictures\0*.mp4;*.m4v;*.mov;*.wmv;*.avi;*.mkv;*.webm;*.mpg;*.gif;*.jpg;*.jpeg;*.png;*.bmp\0All files\0*.*\0";
    o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    return open && open(&o);
}

static HWND resident(void) { return FindWindowW(CTL_CLASS, NULL); }

/* Swap the finished file in under the resident's feet, or start one. */
static int install(const wchar_t *tmp)
{
    wchar_t dst[MAX_PATH];
    int i, ok = 0;
    HWND r = resident();
    DWORD_PTR res;
    data_path(L"wallpaper.elw", dst);
    for (i = 0; i < 20 && !ok; i++) {
        if (i) Sleep(100);
        if (r) SendMessageTimeoutW(r, WM_RELEASE_FILE, 0, 0, SMTO_NORMAL, 2000, &res);
        ok = MoveFileExW(tmp, dst, MOVEFILE_REPLACE_EXISTING);
    }
    if (r) SendMessageTimeoutW(r, WM_RELOAD_FILE, 0, 0, SMTO_NORMAL, 2000, &res);
    else if (ok) spawn_self(L"--run");
    return ok;
}

int convert_main(HINSTANCE inst, const wchar_t *arg)
{
    wchar_t file[MAX_PATH], tmp[MAX_PATH];
    const wchar_t *err = NULL;
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    PROC(ole, CoInitializeEx);
    WNDCLASSW wc;
    ElwHeader hd;
    LARGE_INTEGER zero;
    RECT r = { 0, 0, 440, 94 };
    DWORD n, style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    int demo = !lstrcmpiW(arg, L"demo"), not_mine = 0;

    CreateMutexW(NULL, FALSE, L"EasyLiveWallpaperConvert");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"A wallpaper is already being prepared. Please wait for it to finish.", APP_NAME, MB_ICONINFORMATION);
        return 1;
    }
    if (demo) lstrcpyW(file, L"demo");
    else if (!GetFullPathNameW(arg, MAX_PATH, file, NULL)) return 1;

    /* The laptop's own resolution is all the detail it can ever show. */
    c.sw = GetSystemMetrics(SM_CXSCREEN);
    c.sh = GetSystemMetrics(SM_CYSCREEN);
    if (c.sw > 1920) { c.sh = c.sh * 1920 / c.sw; c.sw = 1920; }
    if (c.sh > 1920) { c.sw = c.sw * 1920 / c.sh; c.sh = 1920; }
    c.st = (int)ELW_ALIGN8((uint32_t)c.sw);
    c.rows = (int)ELW_ALIGN8((uint32_t)c.sh);
    c.scaled = malloc((size_t)c.st * (size_t)c.rows * 4);
    c.obuf = malloc(1u << 18);
    data_path(L"wallpaper.tmp", tmp);
    c.out = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (!c.scaled || !c.obuf || c.out == INVALID_HANDLE_VALUE) {
        MessageBoxW(NULL, L"Not enough memory or disk space.", APP_NAME, MB_ICONERROR);
        return 1;
    }

    memset(&wc, 0, sizeof wc);
    wc.hInstance = inst;
    wc.lpfnWndProc = progress_proc;
    wc.lpszClassName = L"EasyLiveWallpaperProgress";
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);
    AdjustWindowRect(&r, style, FALSE);
    c.win = CreateWindowExW(0, wc.lpszClassName, APP_NAME, style | WS_VISIBLE,
                            (GetSystemMetrics(SM_CXSCREEN) - r.right + r.left) / 2, (GetSystemMetrics(SM_CYSCREEN) - r.bottom + r.top) / 2,
                            r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    progress(0);
    /* Keep the laptop usable while this runs. */
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    if (pCoInitializeEx) pCoInitializeEx(NULL, 0 /* COINIT_MULTITHREADED */);

    if (demo) err = from_demo();
    else {
        if (GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES) err = L"This file does not exist.";
        else {
            err = from_picture(file, &not_mine);
            if (not_mine) err = from_video(file);
        }
    }
    if (!err && !c.cancel) {
        zero.QuadPart = 0;
        if (!elw_enc_finish(c.enc, &hd) || !flush_out() || !SetFilePointerEx(c.out, zero, NULL, FILE_BEGIN) ||
            !WriteFile(c.out, &hd, sizeof hd, &n, NULL))
            err = L"Could not write the wallpaper file. Is the disk full?";
    }
    CloseHandle(c.out);
    if (!err && !c.cancel && !install(tmp)) err = L"Could not replace the old wallpaper file.";
    if (err || c.cancel) DeleteFileW(tmp);
    else cfg_set_str(L"Source", file);
    ShowWindow(c.win, SW_HIDE);
    if (err) MessageBoxW(NULL, err, APP_NAME, MB_ICONERROR);
    return err ? 1 : 0;
}
