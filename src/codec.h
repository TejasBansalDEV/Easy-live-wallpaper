/* ELW codec: a video format designed for one job - being replayed forever on a
 * weak laptop. All the expensive thinking happens once in the encoder; the
 * decoder is memcpy-grade work on the 8x8 blocks that actually changed.
 *
 * File layout
 *   ElwHeader (64 bytes)
 *   frame 0          self-contained picture
 *   frame 1..n-1     changes relative to the previous frame
 *   loop frame       changes from frame n-1 back to frame 0 (only if n > 1)
 * After the loop frame, playback continues at frame 1 (loop_offset), so the
 * full picture is decoded once and never again.
 *
 * Every frame is a u32 payload size followed by block codes in raster order.
 * A payload size of 0 means "nothing changed".
 */
#ifndef ELW_CODEC_H
#define ELW_CODEC_H
#include <stddef.h>
#include <stdint.h>

#define ELW_MAGIC 0x31574C45u /* "ELW1" */
#define ELW_MAX_DIM 4096
#define ELW_BUF 65536        /* the decoder's entire read buffer */

typedef struct {
    uint32_t magic;
    uint32_t width, height;  /* visible size */
    uint32_t frame_us;       /* time per frame */
    uint32_t frames;         /* n, not counting the loop frame */
    uint32_t loop_offset;    /* file offset of frame 1 */
    uint32_t data_end;       /* file offset just past the last frame */
    uint32_t reserved[9];
} ElwHeader;

#define ELW_ALIGN8(v) (((v) + 7u) & ~7u)

int elw_header_ok(const ElwHeader *h, uint64_t file_size);

/* ---- decoder ---- */
/* read(): fill dst with up to n bytes, return bytes read (0 = end/error). */
typedef uint32_t (*ElwRead)(void *ctx, void *dst, uint32_t n);

typedef struct {
    ElwRead read;
    void *ctx;
    uint8_t *buf;            /* ELW_BUF bytes */
    uint32_t pos, len;
} ElwStream;

/* Changed area, per row of blocks: pixels [x0*8, x1*8). x0 >= x1 = clean. */
typedef struct { uint16_t x0, x1; } ElwSpan;

void elw_stream_reset(ElwStream *s);
/* fb is 32-bit BGRX, stride ELW_ALIGN8(w) pixels, ELW_ALIGN8(h) rows.
 * spans has ELW_ALIGN8(h)/8 entries and is accumulated into, never cleared.
 * Returns 1 = changed, 0 = nothing changed, -1 = damaged data. */
int elw_decode_frame(ElwStream *s, uint32_t *fb, uint32_t w, uint32_t h, ElwSpan *spans);

/* ---- encoder ---- */
typedef struct ElwEncoder ElwEncoder;
/* write(): append n bytes, return nonzero on success. */
typedef int (*ElwWrite)(void *ctx, const void *src, uint32_t n);

/* bytes_per_sec is the long-run target for changes between frames. */
ElwEncoder *elw_enc_new(uint32_t w, uint32_t h, uint32_t frame_us,
                        uint32_t bytes_per_sec, ElwWrite write, void *ctx);
/* src is 32-bit BGRX, stride = ELW_ALIGN8(w) pixels, ELW_ALIGN8(h) rows. */
int elw_enc_frame(ElwEncoder *e, const uint32_t *src);
/* Writes the loop frame and fills in the header, which the caller must store at
 * offset 0 (the encoder starts by writing a 64-byte placeholder). */
int elw_enc_finish(ElwEncoder *e, ElwHeader *out);
const uint32_t *elw_enc_picture(const ElwEncoder *e); /* what the viewer sees */
void elw_enc_free(ElwEncoder *e);
#endif
