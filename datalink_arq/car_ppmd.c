/* car_ppmd -- the carousel's payload-compression backend, PPMd var.H (#506).
 *
 * The same entry points as car_zstd.h, so the data plane is one backend or
 * the other at link time.  What differs, and why:
 *
 *  - ONE ADAPTIVE MODEL per direction, kept across every block of the
 *    session.  A block's bytes are encoded through it and the range coder is
 *    flushed at the block's end (a block's bytes are self-delimiting given
 *    the model), so the next block starts from everything the session has
 *    already said.  (libzstd's ZSTD_e_end, by contrast, closes the frame and
 *    forgets: each block compressed as if it were the first.)
 *  - A STORED BLOCK STILL FEEDS THE MODEL.  The sender has already run the
 *    block's bytes through its model by the time it can tell the result does
 *    not pay, and a model cannot be un-fed; so the receiver feeds the stored
 *    bytes through its own (car_ppmd_absorb), in the block order, and the two
 *    models stay equal.  The model's update depends on the symbols only,
 *    never on the range coder, so the receiver's replay needs no output.
 *  - A compressed block is: u16 length of the application's bytes, then the
 *    range coder's bytes minus the leading zero byte every 7z-style stream
 *    starts with (the decoder is given it back).
 *
 * Order and memory: CAR_PPMD_ORDER / CAR_PPMD_MEM (compile time; the
 * environment overrides them for the bench: CAR_PPMD_ORDER, CAR_PPMD_MEM_KB).
 * Both ends must agree, so a shipped build would pin them.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "car_zstd.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ppmd7/Ppmd7.h"

#ifndef CAR_PPMD_ORDER
#define CAR_PPMD_ORDER 6
#endif
#ifndef CAR_PPMD_MEM
#define CAR_PPMD_MEM (4u << 20)
#endif

typedef struct { CPpmd7 p; } ppmd_t;

static void *sz_alloc(ISzAllocPtr a, size_t n) { (void)a; return malloc(n); }
static void sz_free(ISzAllocPtr a, void *p) { (void)a; free(p); }
static const ISzAlloc g_alloc = { sz_alloc, sz_free };

/* The range coder's byte sinks and sources. */
typedef struct {
    IByteOut vt;
    uint8_t *out;
    size_t cap, n;
    bool over, first;           /* drop the always-zero first byte */
} wr_t;

static void wr_write(IByteOutPtr vt, Byte b)
{
    wr_t *w = (wr_t *)(const void *)vt;
    if (w->first) { w->first = false; return; }
    if (!w->out) return;        /* the absorb replay: output discarded */
    if (w->n < w->cap) w->out[w->n++] = b; else w->over = true;
}

typedef struct {
    IByteIn vt;
    const uint8_t *in;
    size_t len, pos;
    bool lead;                  /* the zero byte the encoder never sent */
} rd_t;

static Byte rd_read(IByteInPtr vt)
{
    rd_t *r = (rd_t *)(const void *)vt;
    if (r->lead) { r->lead = false; return 0; }
    return r->pos < r->len ? r->in[r->pos++] : (r->pos++, 0);   /* zero-padded past the end */
}

bool car_zstd_available(void) { return true; }

void *car_zstd_stream_open(bool compress)
{
    (void)compress;
    ppmd_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    unsigned order = CAR_PPMD_ORDER;
    uint32_t mem = CAR_PPMD_MEM;
    const char *e;
    if ((e = getenv("CAR_PPMD_ORDER")) && atoi(e) >= 2 && atoi(e) <= 32) order = (unsigned)atoi(e);
    if ((e = getenv("CAR_PPMD_MEM_KB")) && atoi(e) >= 64) mem = (uint32_t)atoi(e) << 10;
    Ppmd7_Construct(&s->p);
    if (!Ppmd7_Alloc(&s->p, mem, &g_alloc)) { free(s); return NULL; }
    Ppmd7_Init(&s->p, order);
    return s;
}

void car_zstd_stream_free(void *stream, bool compress)
{
    (void)compress;
    ppmd_t *s = stream;
    if (!s) return;
    Ppmd7_Free(&s->p, &g_alloc);
    free(s);
}

size_t car_zstd_bound(size_t len) { return len + len / 4 + 16; }

/* The block's bytes through the model.  The model has consumed them whatever
 * this returns: 0 (the output did not fit) means store the block, and the
 * receiver absorbs it. */
size_t car_zstd_compress_block(void *stream, const uint8_t *in, size_t len,
                               uint8_t *out, size_t out_cap)
{
    ppmd_t *s = stream;
    if (!s || !len || len > 0xFFFF || out_cap < 2) return 0;
    wr_t w = { .vt = { wr_write }, .out = out + 2, .cap = out_cap - 2, .first = true };
    s->p.rc.enc.Stream = &w.vt;
    Ppmd7z_Init_RangeEnc(&s->p);
    Ppmd7z_EncodeSymbols(&s->p, in, in + len);
    Ppmd7z_Flush_RangeEnc(&s->p);
    if (w.over) return 0;
    out[0] = (uint8_t)len; out[1] = (uint8_t)(len >> 8);
    return w.n + 2;
}

size_t car_zstd_decompress_block(void *stream, const uint8_t *in, size_t len,
                                 uint8_t *out, size_t app_max)
{
    ppmd_t *s = stream;
    if (!s || len < 2) return (size_t)-1;
    size_t n = (size_t)in[0] | ((size_t)in[1] << 8);
    if (!n || n > app_max) return (size_t)-1;
    rd_t r = { .vt = { rd_read }, .in = in + 2, .len = len - 2, .lead = true };
    s->p.rc.dec.Stream = &r.vt;
    if (!Ppmd7z_RangeDec_Init(&s->p.rc.dec)) return (size_t)-1;
    for (size_t i = 0; i < n; i++) {
        int sym = Ppmd7z_DecodeSymbol(&s->p);
        if (sym < 0 || r.pos > r.len + 8) return (size_t)-1;
        out[i] = (uint8_t)sym;
    }
    if (!Ppmd7z_RangeDec_IsFinishedOK(&s->p.rc.dec)) return (size_t)-1;
    return n;
}

void car_zstd_absorb(void *stream, const uint8_t *in, size_t len)
{
    ppmd_t *s = stream;
    if (!s || !len) return;
    wr_t w = { .vt = { wr_write }, .out = NULL, .cap = 0, .first = false };
    s->p.rc.enc.Stream = &w.vt;
    Ppmd7z_Init_RangeEnc(&s->p);
    Ppmd7z_EncodeSymbols(&s->p, in, in + len);
}
