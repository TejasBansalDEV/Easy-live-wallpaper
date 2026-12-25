/* codec_test               self-test (round trip, looping, damaged files)
 * codec_test W H FPS BPS [out.ppm] < raw BGRX frames     measure real footage */
#include "../src/codec.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { uint8_t *p; size_t n, cap, pos; } Mem;
static int mem_write(void *c, const void *s, uint32_t n)
{
    Mem *m = c;
    if (m->n + n > m->cap) { m->cap = (m->n + n) * 2; m->p = realloc(m->p, m->cap); }
    memcpy(m->p + m->n, s, n); m->n += n;
    return 1;
}
static uint32_t mem_read(void *c, void *d, uint32_t n)
{
    Mem *m = c; size_t left = m->n > m->pos ? m->n - m->pos : 0;
    if (n > left) n = (uint32_t)left;
    memcpy(d, m->p + m->pos, n); m->pos += n;
    return n;
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static uint32_t rnd = 1;
static uint32_t rng(void) { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; }

static void scene(uint32_t *p, int st, int rows, int f, int kind)
{
    int x, y;
    for (y = 0; y < rows; y++)
        for (x = 0; x < st; x++) {
            uint32_t v;
            if (kind == 0) v = (uint32_t)(y * 255 / rows) | (uint32_t)(x * 120 / st) << 16;       /* gradient */
            else if (kind == 1) { int u = x + f * 5, w = y + f * 2; v = (uint32_t)((u * w / 7) & 255) * 0x010203u; } /* pan */
            else if (kind == 2) v = rng();                                                         /* noise */
            else v = 0x203040;                                                                     /* still */
            p[y * st + x] = v;
        }
    if (kind == 0) for (y = 20; y < 40 && y < rows; y++) for (x = 0; x < 20; x++) p[y * st + (x + f * 3) % st] = 0xFFFFFF;
}

static void self_test(void)
{
    static const int dim[][2] = { { 8, 8 }, { 97, 61 }, { 320, 200 }, { 1366, 64 } };
    int d, kind, f;
    long fuzzed = 0;
    for (d = 0; d < 4; d++) for (kind = 0; kind < 4; kind++) {
        uint32_t w = dim[d][0], h = dim[d][1], st = ELW_ALIGN8(w), rows = ELW_ALIGN8(h);
        size_t bytes = (size_t)st * rows * 4;
        uint32_t *src = malloc(bytes), *fb = calloc(1, bytes), *hist = malloc(bytes * 12);
        ElwSpan *sp = calloc(rows / 8, sizeof *sp);
        Mem m = { 0 }; ElwHeader hd; ElwStream s = { mem_read, &m, malloc(ELW_BUF), 0, 0 };
        ElwEncoder *e = elw_enc_new(w, h, 66667, 300000, mem_write, &m);
        int loop, r;
        for (f = 0; f < 12; f++) {
            scene(src, st, rows, f, kind);
            CHECK(elw_enc_frame(e, src));
            memcpy((uint8_t *)hist + bytes * f, elw_enc_picture(e), bytes);
        }
        CHECK(elw_enc_finish(e, &hd));
        memcpy(m.p, &hd, sizeof hd);
        CHECK(elw_header_ok(&hd, m.n) && hd.data_end == m.n);
        m.pos = sizeof hd;
        CHECK(elw_decode_frame(&s, fb, w, h, sp) == 1 && !memcmp(fb, hist, bytes));
        for (loop = 0; loop < 50; loop++) {
            m.pos = hd.loop_offset; elw_stream_reset(&s);
            for (f = 1; f <= 12; f++) {
                uint32_t *prev = malloc(bytes); uint32_t x, y;
                memcpy(prev, fb, bytes); memset(sp, 0, rows / 8 * sizeof *sp);
                r = elw_decode_frame(&s, fb, w, h, sp);
                CHECK(r >= 0 && !memcmp(fb, (uint8_t *)hist + bytes * (f % 12), bytes));
                /* every changed pixel must be inside the reported spans */
                for (y = 0; y < rows; y++) for (x = 0; x < st; x++)
                    if (prev[y * st + x] != fb[y * st + x]) CHECK(x >= sp[y / 8].x0 * 8u && x < sp[y / 8].x1 * 8u);
                free(prev);
            }
        }
        if (kind == 3) CHECK(m.n - hd.loop_offset == 12 * 4); /* a still scene costs 4 bytes a frame */
        for (r = 0; r < 300; r++) {  /* damaged files: must fail or finish, never crash */
            Mem c = { malloc(m.n), m.n, m.n, 64 }; ElwStream z = { mem_read, &c, s.buf, 0, 0 };
            int k; memcpy(c.p, m.p, m.n);
            for (k = 0; k < 1 + r % 20; k++) c.p[64 + rng() % (m.n - 64)] = (uint8_t)rng();
            if (r & 1) c.n = 64 + rng() % (m.n - 64);
            for (k = 0; k < 13 && elw_decode_frame(&z, fb, w, h, sp) >= 0; k++) ;
            free(c.p); fuzzed++;
        }
        elw_enc_free(e); free(src); free(fb); free(hist); free(sp); free(m.p); free(s.buf);
    }
    printf("PASS: 16 scenes x 50 loops bit-exact, %ld damaged files survived\n", fuzzed);
}

int main(int argc, char **argv)
{
    if (argc < 5) { self_test(); return 0; }
    uint32_t w = atoi(argv[1]), h = atoi(argv[2]), st = ELW_ALIGN8(w), rows = ELW_ALIGN8(h), x, y;
    double fps = atof(argv[3]), sse = 0, t0, te, td; long n = 0;
    uint32_t *src = calloc(st * rows, 4), *fb = calloc(st * rows, 4); uint32_t *line = malloc(w * 4);
    ElwSpan *sp = calloc(rows / 8, sizeof *sp);
    Mem m = { 0 }; ElwHeader hd; ElwStream s = { mem_read, &m, malloc(ELW_BUF), 0, 0 };
    ElwEncoder *e = elw_enc_new(w, h, (uint32_t)(1e6 / fps), atoi(argv[4]), mem_write, &m);
    te = 0;
    for (;;) {
        for (y = 0; y < h; y++) {
            if (fread(line, 4, w, stdin) != w) goto done;
            memcpy(src + y * st, line, w * 4);
            for (x = w; x < st; x++) src[y * st + x] = line[w - 1];
        }
        for (; y < rows; y++) memcpy(src + y * st, src + (h - 1) * st, st * 4);
        t0 = now(); elw_enc_frame(e, src); te += now() - t0;
        for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
            uint32_t a = src[y * st + x], b = elw_enc_picture(e)[y * st + x]; int c;
            for (c = 0; c < 24; c += 8) { int q = (int)(a >> c & 255) - (int)(b >> c & 255); sse += q * q; }
        }
        n++;
        if (argc > 5 && n == 60) {
            FILE *f = fopen(argv[5], "wb"); fprintf(f, "P6 %u %u 255\n", w, h);
            for (y = 0; y < h; y++) for (x = 0; x < w; x++) { uint32_t b = elw_enc_picture(e)[y * st + x]; fputc(b >> 16, f); fputc(b >> 8, f); fputc(b, f); }
            fclose(f);
        }
    }
done:
    elw_enc_finish(e, &hd); m.pos = 64;
    elw_decode_frame(&s, fb, w, h, sp);
    t0 = now(); long k = 0;
    while (now() - t0 < 1) { long i; m.pos = hd.loop_offset; elw_stream_reset(&s); for (i = 1; i < n + 1; i++, k++) elw_decode_frame(&s, fb, w, h, sp); }
    td = (now() - t0) / k;
    printf("%ld frames  %.2f MB file (first %.0f KB, then %.2f MB/s)  PSNR %.1f dB  encode %.1f ms/frame  decode %.3f ms/frame = %.2f%% of a core at %.0f fps\n",
        n, m.n / 1e6, hd.loop_offset / 1e3, (m.n - hd.loop_offset) / 1e6 / (n / fps), 10 * log10(255.0 * 255 / (sse / (3.0 * w * h * n))),
        te / n * 1e3, td * 1e3, td * fps * 100, fps);
    return 0;
}
