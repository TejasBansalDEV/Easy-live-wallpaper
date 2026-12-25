/* Built-in scene: a night lake under an aurora. Most of the picture is
 * perfectly still, which is what makes it nearly free to replay. */
#include <math.h>
#include <stdint.h>

#define TAU 6.2831853f

static uint32_t hash(uint32_t a, uint32_t b)
{
    uint32_t h = a * 374761393u + b * 668265263u;
    h = (h ^ h >> 13) * 1274126177u;
    return h ^ h >> 16;
}
static float ridge(float x, int seed, float rough)
{
    float y = 0, a = 1;
    int o;
    for (o = 0; o < 7; o++, x *= 2.03f, a *= rough) {
        int i = (int)floorf(x);
        float f = x - (float)i, p = (float)(hash((uint32_t)i, (uint32_t)(seed + o)) & 1023) / 1023.0f;
        float q = (float)(hash((uint32_t)(i + 1), (uint32_t)(seed + o)) & 1023) / 1023.0f;
        f = f * f * (3 - 2 * f);
        y += a * (p + (q - p) * f - 0.5f);
    }
    return y;
}

void demo_frame(uint32_t *px, int stride, int w, int h, float t)
{
    int x, y, shore = h * 70 / 100, k;
    float ph = t * TAU;
    for (x = 0; x < w; x++) {
        float u = (float)x / (float)h; /* square units: same look on any screen */
        float far = 0.55f - 0.10f * ridge(u * 1.6f + 3, 11, 0.5f), near = 0.655f - 0.055f * ridge(u * 3.1f + 9, 47, 0.52f);
        /* aurora: two curtains whose lower edges sway; whole turns only, so it loops */
        float e1 = 0.36f + 0.05f * sinf(u * 2.1f + ph) + 0.022f * sinf(u * 5.3f - 2 * ph);
        float e2 = 0.27f + 0.06f * sinf(u * 1.4f - ph + 2) + 0.018f * sinf(u * 6.1f + ph);
        float s1 = 0.55f + 0.30f * sinf(u * 9 + 2 * ph) + 0.15f * sinf(u * 23 - ph);
        float s2 = 0.50f + 0.30f * sinf(u * 7 - 2 * ph + 1) + 0.15f * sinf(u * 19 + ph);
        for (y = 0; y < h; y++) {
            int sy = y < shore ? y : shore - (int)((float)(y - shore) * 1.9f); /* mirror in the lake */
            float v = (float)sy / (float)h, r, g, b, d;
            r = 5 + 16 * v; g = 8 + 34 * v; b = 26 + 62 * v;
            d = e1 - v;
            if (d > -0.02f) { float a = (d < 0 ? 1 + d * 50 : expf(-d * 8)) * s1; r += 14 * a; g += 135 * a; b += 78 * a; }
            d = e2 - v;
            if (d > -0.02f) { float a = (d < 0 ? 1 + d * 50 : expf(-d * 9)) * s2; r += 62 * a; g += 40 * a; b += 100 * a; }
            if (v > near) { r = 4; g = 8; b = 15; }
            else if (v > far) { float m = (v - far) * 60; if (m > 1) m = 1; r = 13 + 4 * m; g = 23 + 9 * m; b = 44 + 10 * m; }
            if (y >= shore) {
                float dep = (float)(y - shore) / (float)(h - shore);
                r = r * 0.55f + 2; g = g * 0.6f + 5; b = b * 0.62f + 10;
                if ((y - shore) % 7 < 2) { /* glints drifting on the water */
                    float gl = sinf(u * (26 - 14 * dep) + (float)((y - shore) / 7) * 2.4f + ph * (y / 7 % 2 ? 1 : -1));
                    if (gl > 0.80f) { gl = (gl - 0.80f) * 130 * (0.3f + dep); r += gl * 0.45f; g += gl; b += gl * 0.95f; }
                }
            }
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            px[y * stride + x] = (uint32_t)b | (uint32_t)g << 8 | (uint32_t)r << 16;
        }
    }
    for (k = 0; k < 260; k++) { /* stars; one in three twinkles */
        uint32_t a = hash((uint32_t)k, 5), c = hash((uint32_t)k, 77);
        int sx = (int)(a % (uint32_t)w), sy = (int)(c % (uint32_t)(h * 46 / 100)), i, big = k % 9 == 0;
        float li = 70 + (float)(a >> 24) * 0.6f;
        float u = (float)sx / (float)h;
        if ((float)sy / (float)h > 0.52f - 0.10f * ridge(u * 1.6f + 3, 11, 0.5f)) continue;
        if (k % 3 == 0) li *= 0.55f + 0.45f * sinf(ph * (float)(1 + k % 2) + (float)k);
        for (i = 0; i < (big ? 4 : 1); i++) {
            int qx = sx + (i & 1), qy = sy + (i >> 1);
            uint32_t *p = px + qy * stride + qx, v = *p;
            int b = (int)(v & 255) + (int)li, g = (int)(v >> 8 & 255) + (int)li, r = (int)(v >> 16) + (int)li;
            if (qx >= w) continue;
            *p = (uint32_t)(b > 255 ? 255 : b) | (uint32_t)(g > 255 ? 255 : g) << 8 | (uint32_t)(r > 255 ? 255 : r) << 16;
        }
    }
}
