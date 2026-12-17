/*
 * ds_stale.h - which frames of a looping DirectSound stream the mixer plays again without the
 * game having rewritten them since it last played them (stall diagnostics, TM_FRAME_LOG).
 *
 * The game streams its mix through a short looping buffer that it rewrites ahead of the play
 * cursor. When the writing thread falls behind, the output device still gets data, but it is
 * the previous lap's audio: heard as a short echo with clicks at the seams. One 64-bit word per
 * chunk of 64 frames holds a bit per frame: set when a write covers the whole frame, cleared when
 * the mixer plays it. A frame played with its bit clear was played stale. A write that covers
 * only part of a chunk, or only part of a frame, freshens only the frames it fully covers.
 */
#ifndef DS_STALE_H
#define DS_STALE_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define DS_STALE_CHUNK 64u

typedef struct {
    uint64_t *written;           /* per chunk: bit i = frame i written since the mixer played it */
    uint32_t frames, chunks;
    uint32_t last;               /* frame the mixer played last (UINT32_MAX: none yet) */
    uint64_t played, stale;      /* frames played, and of those played stale (caller drains them) */
} ds_stale;

/* Bits of chunk k that are real frames (the last chunk may be partial). */
static inline uint64_t ds_stale_mask(const ds_stale *t, uint32_t k) {
    uint32_t n = t->frames - k * DS_STALE_CHUNK;
    return n >= DS_STALE_CHUNK ? ~0ull : (1ull << n) - 1;
}

/* Everything counts as written: the buffer was filled before Play, or the cursor moved. */
static inline void ds_stale_reset(ds_stale *t) {
    for (uint32_t k = 0; k < t->chunks; k++) t->written[k] = ds_stale_mask(t, k);
    t->last = UINT32_MAX;
}

static inline int ds_stale_init(ds_stale *t, uint32_t frames) {
    memset(t, 0, sizeof *t);
    if (!frames) return 0;
    t->frames = frames;
    t->chunks = (frames + DS_STALE_CHUNK - 1) / DS_STALE_CHUNK;
    t->written = (uint64_t *)malloc(sizeof(uint64_t) * t->chunks);
    if (!t->written) return 0;
    ds_stale_reset(t);
    return 1;
}

static inline void ds_stale_free(ds_stale *t) { free(t->written); t->written = NULL; }

/* The game wrote bytes [off, off + n) of the buffer (one part of a Lock/Unlock: a write that
 * wraps around the end of the buffer arrives as two parts). Only whole frames count. */
static inline void ds_stale_write(ds_stale *t, uint32_t off, uint32_t n, uint32_t block) {
    if (!t->written || !block || !n) return;
    uint64_t end = (uint64_t)off + n, size = (uint64_t)t->frames * block;
    if (end > size) end = size;
    uint64_t f = ((uint64_t)off + block - 1) / block, fe = end / block;   /* frames fully inside */
    while (f < fe) {
        uint32_t k = (uint32_t)(f / DS_STALE_CHUNK), b = (uint32_t)(f % DS_STALE_CHUNK);
        uint64_t take = fe - f < DS_STALE_CHUNK - b ? fe - f : DS_STALE_CHUNK - b;
        t->written[k] |= (take == 64 ? ~0ull : ((1ull << take) - 1)) << b;
        f += take;
    }
}

/* The mixer is playing frame `frame` (once per output frame; a frame held for several output
 * frames when resampling counts once). */
static inline void ds_stale_play(ds_stale *t, uint32_t frame) {
    if (frame == t->last || frame >= t->frames || !t->written) return;
    t->last = frame;
    uint64_t bit = 1ull << (frame % DS_STALE_CHUNK), *w = &t->written[frame / DS_STALE_CHUNK];
    t->played++;
    if (!(*w & bit)) t->stale++;
    *w &= ~bit;
}
#endif
