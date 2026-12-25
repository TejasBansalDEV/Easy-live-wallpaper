#include "codec.h"
#include <stdlib.h>
#include <string.h>

/* Block codes */
enum {
    OP_SKIP = 0x00,      /* 0x00-0x7F: skip (op)+1 blocks */
    OP_SKIP_LONG = 0x80, /* 0x80-0xBF + byte: skip ((op&63)<<8|b)+1 blocks */
    OP_SOLID = 0xC0,     /* bgr                              3 bytes */
    OP_GRAD = 0xC1,      /* bgr * 4 corners                 12 bytes */
    OP_HALF = 0xC2,      /* bgr * 2 + 4x4 2-bit indices     10 bytes */
    OP_FULL = 0xC3,      /* bgr * 2 + 8x8 2-bit indices     22 bytes */
    OP_QUAD = 0xC4,      /* 4 * (565 * 2 + 4x4 2-bit)       32 bytes */
    OP_MOVE = 0xC5       /* count, dx, dy: copy already-decoded pixels */
};
#define MAX_CODE 33

int elw_header_ok(const ElwHeader *h, uint64_t size)
{
    return h->magic == ELW_MAGIC && h->width >= 8 && h->height >= 8 &&
           h->width <= ELW_MAX_DIM && h->height <= ELW_MAX_DIM &&
           h->frame_us >= 5000 && h->frame_us <= 10000000 && h->frames >= 1 &&
           h->data_end <= size && h->loop_offset > sizeof *h &&
           h->loop_offset <= h->data_end;
}

/* ------------------------------------------------------------------ */
/* Shared pixel reconstruction: encoder and decoder must agree exactly. */

static inline uint32_t rd24(const uint8_t *p) { return p[0] | p[1] << 8 | (uint32_t)p[2] << 16; }
static inline uint32_t from565(uint32_t c)
{
    uint32_t r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}
static inline uint32_t mix(uint32_t a, uint32_t b) /* (2a+b)/3 per channel */
{
    uint32_t rb = (a & 0xFF00FF) * 171 + (b & 0xFF00FF) * 85;
    uint32_t g = ((a >> 8) & 0xFF) * 171 + ((b >> 8) & 0xFF) * 85;
    return ((rb >> 8) & 0xFF00FF) | (g & 0xFF00);
}
static inline void palette(uint32_t *p, uint32_t a, uint32_t b)
{
    p[0] = a; p[1] = b; p[2] = mix(a, b); p[3] = mix(b, a);
}

/* Paint one block from its code (not SKIP/MOVE). c points past the opcode. */
static void paint(int op, const uint8_t *c, uint32_t *d, uint32_t st)
{
    uint32_t pal[4];
    int x, y;
    switch (op) {
    case OP_SOLID: {
        uint32_t v = rd24(c);
        for (y = 0; y < 8; y++, d += st)
            for (x = 0; x < 8; x++) d[x] = v;
        break;
    }
    case OP_GRAD: {
        /* corners: TL TR BL BR, sampled at pixel centres (weights in 1/16) */
        int ch, l[3], r[3], dl[3], dr[3];
        for (ch = 0; ch < 3; ch++) {
            l[ch] = c[ch] * 15 + c[6 + ch];      dl[ch] = 2 * (c[6 + ch] - c[ch]);
            r[ch] = c[3 + ch] * 15 + c[9 + ch];  dr[ch] = 2 * (c[9 + ch] - c[3 + ch]);
        }
        for (y = 0; y < 8; y++, d += st) {
            int v0 = l[0] * 15 + r[0] + 128, s0 = 2 * (r[0] - l[0]);
            int v1 = l[1] * 15 + r[1] + 128, s1 = 2 * (r[1] - l[1]);
            int v2 = l[2] * 15 + r[2] + 128, s2 = 2 * (r[2] - l[2]);
            for (x = 0; x < 8; x++) {
                d[x] = (uint32_t)(v0 >> 8) | (uint32_t)(v1 >> 8) << 8 | (uint32_t)(v2 >> 8) << 16;
                v0 += s0; v1 += s1; v2 += s2;
            }
            for (ch = 0; ch < 3; ch++) { l[ch] += dl[ch]; r[ch] += dr[ch]; }
        }
        break;
    }
    case OP_HALF:
        palette(pal, rd24(c), rd24(c + 3));
        c += 6;
        for (y = 0; y < 4; y++, d += 2 * st) {
            uint32_t bits = c[y];
            for (x = 0; x < 8; x += 2, bits >>= 2) {
                uint32_t v = pal[bits & 3];
                d[x] = d[x + 1] = d[x + st] = d[x + st + 1] = v;
            }
        }
        break;
    case OP_FULL:
        palette(pal, rd24(c), rd24(c + 3));
        c += 6;
        for (y = 0; y < 8; y++, d += st, c += 2) {
            uint32_t bits = c[0] | c[1] << 8;
            for (x = 0; x < 8; x++, bits >>= 2) d[x] = pal[bits & 3];
        }
        break;
    case OP_QUAD: {
        int q;
        for (q = 0; q < 4; q++, c += 8) {
            uint32_t *t = d + (q & 1) * 4 + (q >> 1) * 4 * st;
            palette(pal, from565(c[0] | c[1] << 8), from565(c[2] | c[3] << 8));
            for (y = 0; y < 4; y++, t += st) {
                uint32_t bits = c[4 + y];
                t[0] = pal[bits & 3]; t[1] = pal[bits >> 2 & 3];
                t[2] = pal[bits >> 4 & 3]; t[3] = pal[bits >> 6];
            }
        }
        break;
    }
    }
}

/* The source may overlap the block being written, hence the bounce buffer. */
static inline void move_block(uint32_t *d, const uint32_t *s, uint32_t st)
{
    uint32_t t[64];
    int y;
    for (y = 0; y < 8; y++) memcpy(t + y * 8, s + y * st, 32);
    for (y = 0; y < 8; y++) memcpy(d + y * st, t + y * 8, 32);
}

/* ------------------------------------------------------------------ */
/* Decoder */

void elw_stream_reset(ElwStream *s) { s->pos = s->len = 0; }

static void refill(ElwStream *s)
{
    uint32_t left = s->len - s->pos;
    memmove(s->buf, s->buf + s->pos, left);
    s->pos = 0;
    s->len = left;
    while (s->len < MAX_CODE) {
        uint32_t n = s->read(s->ctx, s->buf + s->len, ELW_BUF - s->len);
        if (!n) break;
        s->len += n;
    }
}
static inline int need(ElwStream *s, uint32_t n)
{
    if (s->len - s->pos < n) refill(s);
    return s->len - s->pos >= n;
}

int elw_decode_frame(ElwStream *s, uint32_t *fb, uint32_t w, uint32_t h, ElwSpan *spans)
{
    static const uint8_t size[5] = { 3, 12, 10, 22, 32 };
    uint32_t st = ELW_ALIGN8(w), bw = st / 8, bh = ELW_ALIGN8(h) / 8;
    uint32_t bx = 0, by = 0, left = bw * bh, payload;

    if (!need(s, 4)) return -1;
    memcpy(&payload, s->buf + s->pos, 4);
    s->pos += 4;
    if (!payload) return 0;

    while (left) {
        uint32_t op, n;
        if (!need(s, 1)) return -1;
        op = s->buf[s->pos];
        if (op < OP_SOLID) {
            if (op < OP_SKIP_LONG) { n = op + 1; s->pos++; }
            else {
                if (!need(s, 2)) return -1;
                n = ((op & 63) << 8 | s->buf[s->pos + 1]) + 1;
                s->pos += 2;
            }
            if (n > left) return -1;
            left -= n;
            bx += n;
            while (bx >= bw) { bx -= bw; by++; }
            continue;
        }
        if (op <= OP_QUAD) {
            uint32_t sz = 1 + size[op - OP_SOLID];
            if (!need(s, sz)) return -1;
            paint((int)op, s->buf + s->pos + 1, fb + by * 8 * st + bx * 8, st);
            s->pos += sz;
            n = 1;
        } else if (op == OP_MOVE) {
            int dx, dy;
            uint32_t i, x = bx, y = by;
            if (!need(s, 4)) return -1;
            n = s->buf[s->pos + 1];
            dx = (int8_t)s->buf[s->pos + 2];
            dy = (int8_t)s->buf[s->pos + 3];
            s->pos += 4;
            if (!n || n > left) return -1;
            for (i = 0; i < n; i++) {
                int sx = (int)x * 8 + dx, sy = (int)y * 8 + dy;
                if (sx < 0 || sy < 0 || sx + 8 > (int)st || sy + 8 > (int)(bh * 8)) return -1;
                move_block(fb + y * 8 * st + x * 8, fb + (uint32_t)sy * st + sx, st);
                if (spans[y].x0 >= spans[y].x1) { spans[y].x0 = (uint16_t)x; spans[y].x1 = (uint16_t)(x + 1); }
                else {
                    if (x < spans[y].x0) spans[y].x0 = (uint16_t)x;
                    if (x >= spans[y].x1) spans[y].x1 = (uint16_t)(x + 1);
                }
                if (++x == bw) { x = 0; y++; }
            }
            left -= n;
            bx = x; by = y;
            continue;
        } else return -1;

        if (spans[by].x0 >= spans[by].x1) { spans[by].x0 = (uint16_t)bx; spans[by].x1 = (uint16_t)(bx + 1); }
        else {
            if (bx < spans[by].x0) spans[by].x0 = (uint16_t)bx;
            if (bx >= spans[by].x1) spans[by].x1 = (uint16_t)(bx + 1);
        }
        left--;
        if (++bx == bw) { bx = 0; by++; }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Encoder */

struct ElwEncoder {
    uint32_t w, h, st, rows, bw, bh, blocks, frame_us;
    uint32_t *pic;                 /* exactly what the decoder holds */
    uint32_t *first;               /* picture after frame 0 */
    uint8_t *code0; uint32_t *off0; uint32_t len0; /* frame 0 codes, per block */
    int8_t *mv;                    /* last motion vector per block */
    uint8_t *out; uint32_t len;    /* frame being built */
    uint32_t skip, mrun;           /* pending skip run; 1 + offset of open MOVE */
    uint32_t frames, offset, loop_offset;
    double budget, debt, lambda;   /* rate control */
    float pinv[2][8];              /* least-squares gradient fit */
    ElwWrite write; void *ctx; int failed;
};

static void put(ElwEncoder *e, const void *p, uint32_t n)
{
    if (!e->write(e->ctx, p, n)) e->failed = 1;
    if (e->offset > 0xF0000000u - n) e->failed = 1; /* offsets are 32-bit */
    e->offset += n;
}

ElwEncoder *elw_enc_new(uint32_t w, uint32_t h, uint32_t frame_us,
                        uint32_t bytes_per_sec, ElwWrite write, void *ctx)
{
    ElwEncoder *e;
    ElwHeader zero = { 0 };
    double a00 = 0, a01 = 0, a11 = 0, det;
    size_t px;
    int i;
    if (w < 8 || h < 8 || w > ELW_MAX_DIM || h > ELW_MAX_DIM) return NULL;
    if (!(e = calloc(1, sizeof *e))) return NULL;
    e->w = w; e->h = h; e->st = ELW_ALIGN8(w); e->rows = ELW_ALIGN8(h);
    e->bw = e->st / 8; e->bh = e->rows / 8; e->blocks = e->bw * e->bh;
    e->frame_us = frame_us; e->write = write; e->ctx = ctx;
    px = (size_t)e->st * e->rows;
    e->pic = calloc(px, 4);
    e->first = malloc(px * 4);
    e->mv = calloc(e->blocks, 2);
    e->out = malloc((size_t)e->blocks * (MAX_CODE + 2) + 16);
    e->code0 = malloc((size_t)e->blocks * MAX_CODE);
    e->off0 = malloc((size_t)(e->blocks + 1) * 4);
    if (!e->pic || !e->first || !e->mv || !e->out || !e->code0 || !e->off0) { elw_enc_free(e); return NULL; }
    e->budget = (double)bytes_per_sec * frame_us / 1e6;
    e->lambda = 20;
    for (i = 0; i < 8; i++) {
        double u = (2 * i + 1) / 16.0;
        a00 += (1 - u) * (1 - u); a01 += u * (1 - u); a11 += u * u;
    }
    det = a00 * a11 - a01 * a01;
    for (i = 0; i < 8; i++) {
        double u = (2 * i + 1) / 16.0;
        e->pinv[0][i] = (float)((a11 * (1 - u) - a01 * u) / det);
        e->pinv[1][i] = (float)((a00 * u - a01 * (1 - u)) / det);
    }
    put(e, &zero, sizeof zero);
    return e;
}

void elw_enc_free(ElwEncoder *e)
{
    if (!e) return;
    free(e->pic); free(e->first); free(e->mv); free(e->out);
    free(e->code0); free(e->off0); free(e);
}
const uint32_t *elw_enc_picture(const ElwEncoder *e) { return e->pic; }

/* Perceptually weighted squared error (green counts most, blue least). */
static inline uint32_t px_err(uint32_t a, uint32_t b)
{
    int db = (int)(a & 255) - (int)(b & 255);
    int dg = (int)(a >> 8 & 255) - (int)(b >> 8 & 255);
    int dr = (int)(a >> 16 & 255) - (int)(b >> 16 & 255);
    return (uint32_t)(db * db + 4 * dg * dg + 2 * dr * dr);
}
static uint32_t block_err(const uint32_t *a, uint32_t sa, const uint32_t *b, uint32_t sb)
{
    uint32_t e = 0;
    int x, y;
    for (y = 0; y < 8; y++, a += sa, b += sb)
        for (x = 0; x < 8; x++) e += px_err(a[x], b[x]);
    return e;
}
/* For "keep the old pixels" decisions, judge a block by its worst quarter so a
 * small moving detail (rain, a star) is not averaged away. */
static uint32_t block_err_worst(const uint32_t *a, uint32_t sa, const uint32_t *b, uint32_t sb)
{
    uint32_t q[4] = { 0 }, m = 0;
    int x, y;
    for (y = 0; y < 8; y++, a += sa, b += sb)
        for (x = 0; x < 8; x++) q[(y >> 2) * 2 + (x >> 2)] += px_err(a[x], b[x]);
    for (x = 0; x < 4; x++) if (q[x] > m) m = q[x];
    return m * 4;
}

static inline int clamp8(float v) { return v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f); }

/* Endpoints along the principal axis of n pixels; returns 0 if all equal. */
static int fit_line(const uint32_t *p, int n, uint8_t *lo, uint8_t *hi)
{
    float m[3] = { 0 }, c[6] = { 0 }, v[3], tmin = 1e9f, tmax = -1e9f, len, pad;
    int i, k;
    for (i = 0; i < n; i++) { m[0] += p[i] & 255; m[1] += p[i] >> 8 & 255; m[2] += p[i] >> 16 & 255; }
    for (k = 0; k < 3; k++) m[k] /= n;
    for (i = 0; i < n; i++) {
        float b = (p[i] & 255) - m[0], g = (p[i] >> 8 & 255) - m[1], r = (p[i] >> 16 & 255) - m[2];
        c[0] += b * b; c[1] += b * g; c[2] += b * r; c[3] += g * g; c[4] += g * r; c[5] += r * r;
    }
    if (c[0] + c[3] + c[5] < 0.5f) {
        for (k = 0; k < 3; k++) lo[k] = hi[k] = (uint8_t)clamp8(m[k]);
        return 0;
    }
    /* start from the channel with most variance, then power-iterate */
    if (c[3] >= c[0] && c[3] >= c[5]) { v[0] = c[1]; v[1] = c[3]; v[2] = c[4]; }
    else if (c[0] >= c[5]) { v[0] = c[0]; v[1] = c[1]; v[2] = c[2]; }
    else { v[0] = c[2]; v[1] = c[4]; v[2] = c[5]; }
    for (i = 0; i < 3; i++) {
        float a = c[0] * v[0] + c[1] * v[1] + c[2] * v[2];
        float b = c[1] * v[0] + c[3] * v[1] + c[4] * v[2];
        float d = c[2] * v[0] + c[4] * v[1] + c[5] * v[2];
        float s = a < 0 ? -a : a, t = b < 0 ? -b : b, u = d < 0 ? -d : d;
        if (t > s) s = t;
        if (u > s) s = u;
        if (s < 1e-6f) break;
        v[0] = a / s; v[1] = b / s; v[2] = d / s;
    }
    len = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    if (len < 1e-9f) len = 1;
    for (i = 0; i < n; i++) {
        float t = (((p[i] & 255) - m[0]) * v[0] + ((p[i] >> 8 & 255) - m[1]) * v[1] +
                   ((p[i] >> 16 & 255) - m[2]) * v[2]) / len;
        if (t < tmin) tmin = t;
        if (t > tmax) tmax = t;
    }
    pad = (tmax - tmin) / 24; /* outliers rarely deserve the exact endpoint */
    tmin += pad; tmax -= pad;
    for (k = 0; k < 3; k++) {
        lo[k] = (uint8_t)clamp8(m[k] + v[k] * tmin);
        hi[k] = (uint8_t)clamp8(m[k] + v[k] * tmax);
    }
    return 1;
}
static inline uint32_t nearest(const uint32_t *pal, uint32_t p)
{
    uint32_t best = 0, be = px_err(p, pal[0]), i;
    for (i = 1; i < 4; i++) { uint32_t e = px_err(p, pal[i]); if (e < be) { be = e; best = i; } }
    return best;
}
static uint32_t to565(const uint8_t *c)
{
    return (uint32_t)((c[2] * 31 + 127) / 255) << 11 | (uint32_t)((c[1] * 63 + 127) / 255) << 5 |
           (uint32_t)((c[0] * 31 + 127) / 255);
}

/* Build candidate `op` for block s (8x8, tight). Returns its byte count. */
static uint32_t make_code(const ElwEncoder *e, int op, const uint32_t *s, uint8_t *c)
{
    uint32_t pal[4], i;
    int x, y, q, k;
    *c++ = (uint8_t)op;
    switch (op) {
    case OP_SOLID: {
        uint32_t t[3] = { 32, 32, 32 };
        for (i = 0; i < 64; i++) { t[0] += s[i] & 255; t[1] += s[i] >> 8 & 255; t[2] += s[i] >> 16 & 255; }
        for (k = 0; k < 3; k++) c[k] = (uint8_t)(t[k] >> 6);
        return 4;
    }
    case OP_GRAD: {
        float row[2][8][3] = { { { 0 } } };
        for (y = 0; y < 8; y++)
            for (x = 0; x < 8; x++)
                for (k = 0; k < 3; k++) {
                    float v = (float)(s[y * 8 + x] >> (8 * k) & 255);
                    row[0][y][k] += v * e->pinv[0][x];
                    row[1][y][k] += v * e->pinv[1][x];
                }
        for (q = 0; q < 4; q++)
            for (k = 0; k < 3; k++) {
                float v = 0;
                for (y = 0; y < 8; y++) v += row[q & 1][y][k] * e->pinv[q >> 1][y];
                c[q * 3 + k] = (uint8_t)clamp8(v);
            }
        return 13;
    }
    case OP_HALF: {
        uint32_t t[16];
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++) {
                const uint32_t *p = s + y * 16 + x * 2;
                uint32_t rb = (p[0] & 0xFF00FF) + (p[1] & 0xFF00FF) + (p[8] & 0xFF00FF) + (p[9] & 0xFF00FF) + 0x20002;
                uint32_t g = (p[0] & 0xFF00) + (p[1] & 0xFF00) + (p[8] & 0xFF00) + (p[9] & 0xFF00) + 0x200;
                t[y * 4 + x] = (rb >> 2 & 0xFF00FF) | (g >> 2 & 0xFF00);
            }
        fit_line(t, 16, c, c + 3);
        palette(pal, rd24(c), rd24(c + 3));
        for (y = 0; y < 4; y++) {
            uint32_t b = 0;
            for (x = 0; x < 4; x++) b |= nearest(pal, t[y * 4 + x]) << (2 * x);
            c[6 + y] = (uint8_t)b;
        }
        return 11;
    }
    case OP_FULL:
        fit_line(s, 64, c, c + 3);
        palette(pal, rd24(c), rd24(c + 3));
        for (y = 0; y < 8; y++) {
            uint32_t b = 0;
            for (x = 0; x < 8; x++) b |= nearest(pal, s[y * 8 + x]) << (2 * x);
            c[6 + y * 2] = (uint8_t)b; c[7 + y * 2] = (uint8_t)(b >> 8);
        }
        return 23;
    default: /* OP_QUAD */
        for (q = 0; q < 4; q++, c += 8) {
            uint32_t t[16], a, b;
            uint8_t lo[3], hi[3];
            const uint32_t *p = s + (q & 1) * 4 + (q >> 1) * 32;
            for (y = 0; y < 4; y++) memcpy(t + y * 4, p + y * 8, 16);
            fit_line(t, 16, lo, hi);
            a = to565(lo); b = to565(hi);
            c[0] = (uint8_t)a; c[1] = (uint8_t)(a >> 8); c[2] = (uint8_t)b; c[3] = (uint8_t)(b >> 8);
            palette(pal, from565(a), from565(b));
            for (y = 0; y < 4; y++) {
                uint32_t bits = 0;
                for (x = 0; x < 4; x++) bits |= nearest(pal, t[y * 4 + x]) << (2 * x);
                c[4 + y] = (uint8_t)bits;
            }
        }
        return 33;
    }
}

static void flush_skip(ElwEncoder *e)
{
    while (e->skip) {
        uint32_t n = e->skip > 16384 ? 16384 : e->skip;
        if (n <= 128) e->out[e->len++] = (uint8_t)(n - 1);
        else {
            e->out[e->len++] = (uint8_t)(OP_SKIP_LONG | (n - 1) >> 8);
            e->out[e->len++] = (uint8_t)(n - 1);
        }
        e->skip -= n;
    }
}
static void emit_skip(ElwEncoder *e) { e->skip++; e->mrun = 0; }
static void emit_code(ElwEncoder *e, const uint8_t *c, uint32_t n)
{
    flush_skip(e);
    e->mrun = 0;
    memcpy(e->out + e->len, c, n);
    e->len += n;
}
static void emit_move(ElwEncoder *e, int dx, int dy)
{
    if (e->mrun) {
        uint8_t *m = e->out + e->mrun - 1;
        if (m[1] < 255 && (int8_t)m[2] == dx && (int8_t)m[3] == dy) { m[1]++; return; }
    }
    flush_skip(e);
    e->mrun = e->len + 1;
    e->out[e->len++] = OP_MOVE;
    e->out[e->len++] = 1;
    e->out[e->len++] = (uint8_t)dx;
    e->out[e->len++] = (uint8_t)dy;
}
static int end_frame(ElwEncoder *e, int changed)
{
    uint32_t n;
    flush_skip(e);
    n = changed ? e->len : 0;
    put(e, &n, 4);
    if (n) put(e, e->out, n);
    e->len = 0; e->mrun = 0;
    return !e->failed;
}

typedef struct { int dx, dy; uint32_t err; } Mv;
static void try_mv(const ElwEncoder *e, const uint32_t *s, int px, int py, int dx, int dy, Mv *best)
{
    uint32_t err;
    int x = px + dx, y = py + dy;
    if (dx < -127 || dx > 127 || dy < -127 || dy > 127 || (!dx && !dy)) return;
    if (x < 0 || y < 0 || x + 8 > (int)e->st || y + 8 > (int)e->rows) return;
    err = block_err(s, 8, e->pic + (uint32_t)y * e->st + x, e->st);
    if (err < best->err) { best->err = err; best->dx = dx; best->dy = dy; }
}

int elw_enc_frame(ElwEncoder *e, const uint32_t *src)
{
    static const int ops[5] = { OP_SOLID, OP_GRAD, OP_HALF, OP_FULL, OP_QUAD };
    uint32_t i = 0, bx, by, changed = 0;
    int intra = e->frames == 0;
    float lam = intra ? 6.0f : (float)e->lambda;

    for (by = 0; by < e->bh; by++)
        for (bx = 0; bx < e->bw; bx++, i++) {
            uint32_t *d = e->pic + by * 8 * e->st + bx * 8, s[64], t[64];
            uint8_t code[MAX_CODE], best[MAX_CODE];
            uint32_t n, bestn = 0, k;
            float cost, bestc = 1e30f;
            Mv mv = { 0, 0, 0xFFFFFFFFu };
            int y;

            for (y = 0; y < 8; y++) memcpy(s + y * 8, src + (by * 8 + y) * e->st + bx * 8, 32);
            for (y = 0; y < 64; y++) s[y] &= 0xFFFFFF;

            if (!intra) {
                uint32_t keep = block_err_worst(s, 8, d, e->st);
                /* Cheapest exit, and by far the most common one. Differences
                 * this small are compression noise in the source video. */
                if (keep <= 64 * 7 * 2 || keep < lam * 3) { emit_skip(e); continue; }
                bestc = (float)keep + lam * 0.25f;

                /* Motion: predictors first, then a shrinking diamond. */
                {
                    int px = (int)bx * 8, py = (int)by * 8, step;
                    if (bx) try_mv(e, s, px, py, e->mv[2 * i - 2], e->mv[2 * i - 1], &mv);
                    if (by) try_mv(e, s, px, py, e->mv[2 * (i - e->bw)], e->mv[2 * (i - e->bw) + 1], &mv);
                    try_mv(e, s, px, py, e->mv[2 * i], e->mv[2 * i + 1], &mv);
                    for (step = 8; step && mv.err > 64 * 7; step >>= 1) {
                        int cx = mv.dx, cy = mv.dy, r;
                        for (r = 0; r < 4; r++) {
                            try_mv(e, s, px, py, cx + step, cy, &mv);
                            try_mv(e, s, px, py, cx - step, cy, &mv);
                            try_mv(e, s, px, py, cx, cy + step, &mv);
                            try_mv(e, s, px, py, cx, cy - step, &mv);
                            if (mv.dx == cx && mv.dy == cy) break;
                            cx = mv.dx; cy = mv.dy;
                        }
                    }
                    if (mv.err != 0xFFFFFFFFu) {
                        int joins = e->mrun && (int8_t)e->out[e->mrun + 1] == mv.dx && (int8_t)e->out[e->mrun + 2] == mv.dy;
                        cost = (float)mv.err + lam * (joins ? 0.1f : 4.0f);
                        if (cost < bestc) { bestc = cost; bestn = 1; }
                    }
                }
            }
            for (k = 0; k < 5; k++) {
                static const uint8_t bytes[5] = { 4, 13, 11, 23, 33 };
                if (lam * bytes[k] >= bestc) continue; /* cannot win */
                n = make_code(e, ops[k], s, code);
                paint(ops[k], code + 1, t, 8);
                cost = (float)block_err(s, 8, t, 8) + lam * n;
                if (cost < bestc) { bestc = cost; bestn = n; memcpy(best, code, n); }
            }

            if (bestn == 0) { emit_skip(e); continue; }
            changed++;
            if (bestn == 1) {
                emit_move(e, mv.dx, mv.dy);
                e->mv[2 * i] = (int8_t)mv.dx; e->mv[2 * i + 1] = (int8_t)mv.dy;
                move_block(d, d + mv.dy * (int)e->st + mv.dx, e->st);
                continue;
            }
            e->mv[2 * i] = e->mv[2 * i + 1] = 0;
            if (intra) { e->off0[i] = e->len0; memcpy(e->code0 + e->len0, best, bestn); e->len0 += bestn; }
            emit_code(e, best, bestn);
            paint(best[0], best + 1, d, e->st);
        }

    if (intra) {
        e->off0[e->blocks] = e->len0;
        memcpy(e->first, e->pic, (size_t)e->st * e->rows * 4);
    } else if (e->budget > 0) {
        /* Steer towards the byte budget; quiet scenes earn credit for busy ones. */
        double used = e->len + 4, over;
        e->debt = e->debt * 0.9 + (used - e->budget);
        if (e->debt < -e->budget * 5) e->debt = -e->budget * 5;
        over = (used + e->debt * 0.5) / e->budget;
        if (over > 1.6) over = 1.6;
        if (over < 0.75) over = 0.75;
        e->lambda *= over;
        if (e->lambda < 12) e->lambda = 12;
        if (e->lambda > 4000) e->lambda = 4000;
    }
    if (!end_frame(e, changed != 0)) return 0;
    if (intra) e->loop_offset = e->offset;
    e->frames++;
    return 1;
}

int elw_enc_finish(ElwEncoder *e, ElwHeader *h)
{
    if (!e->frames) return 0;
    if (e->frames > 1) {
        /* Restore frame 0 exactly by replaying its codes where pixels differ,
         * so the loop can run for months without drifting. */
        uint32_t i = 0, bx, by, changed = 0;
        for (by = 0; by < e->bh; by++)
            for (bx = 0; bx < e->bw; bx++, i++) {
                uint32_t o = by * 8 * e->st + bx * 8;
                int y, same = 1;
                for (y = 0; y < 8 && same; y++)
                    same = !memcmp(e->pic + o + (uint32_t)y * e->st, e->first + o + (uint32_t)y * e->st, 32);
                if (same) { emit_skip(e); continue; }
                emit_code(e, e->code0 + e->off0[i], e->off0[i + 1] - e->off0[i]);
                changed = 1;
            }
        if (!end_frame(e, (int)changed)) return 0;
        memcpy(e->pic, e->first, (size_t)e->st * e->rows * 4);
    }
    memset(h, 0, sizeof *h);
    h->magic = ELW_MAGIC; h->width = e->w; h->height = e->h; h->frame_us = e->frame_us;
    h->frames = e->frames; h->loop_offset = e->loop_offset; h->data_end = e->offset;
    return !e->failed;
}
