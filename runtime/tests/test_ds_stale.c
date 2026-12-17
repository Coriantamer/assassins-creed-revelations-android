/*
 * test_ds_stale.c - host test for the DirectSound stale-frame tracker (runtime/src/ds_stale.h).
 * Sources:
 *
 * Frames are 4 bytes (16-bit stereo) throughout, as in the game's stream buffer.
 */
#include "ds_stale.h"
#include <stdio.h>

static int g_fails;
#define CHECK(c, ...) do { if (!(c)) { g_fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define B 4u

static void play(ds_stale *t, uint32_t from, uint32_t n) {      /* n frames from `from`, looping */
    for (uint32_t i = 0; i < n; i++) ds_stale_play(t, (from + i) % t->frames);
}
static void drain(ds_stale *t, uint64_t *played, uint64_t *stale) {
    *played = t->played; *stale = t->stale; t->played = t->stale = 0;
}

static void full_lap(void) {
    ds_stale t; uint64_t p, s;
    CHECK(ds_stale_init(&t, 256), "init");
    play(&t, 0, 256); drain(&t, &p, &s);
    CHECK(p == 256 && s == 0, "first lap after Play: played %llu stale %llu, want 256 0", (unsigned long long)p, (unsigned long long)s);
    play(&t, 0, 256); drain(&t, &p, &s);
    CHECK(p == 256 && s == 256, "lap without writes: played %llu stale %llu, want 256 256", (unsigned long long)p, (unsigned long long)s);
    ds_stale_write(&t, 0, 256 * B, B);
    play(&t, 0, 256); drain(&t, &p, &s);
    CHECK(s == 0, "lap after a full rewrite: stale %llu, want 0", (unsigned long long)s);
    ds_stale_free(&t);
    printf("full_lap: ok\n");
}

/* A small write into a stale chunk freshens only the frames it covers. */
static void partial_rewrite(void) {
    ds_stale t; uint64_t p, s;
    ds_stale_init(&t, 256);
    play(&t, 0, 256); drain(&t, &p, &s);         /* everything played: all stale now */
    ds_stale_write(&t, 64 * B, 4 * B, B);        /* frames 64..67: 4 of chunk 1's 64 */
    play(&t, 64, 64); drain(&t, &p, &s);
    CHECK(p == 64 && s == 60, "4-frame write into a stale chunk: played %llu stale %llu, want 64 60",
          (unsigned long long)p, (unsigned long long)s);
    ds_stale_write(&t, 128 * B + 2, 8, B);       /* bytes 2..9 of chunk 2: only frame 129 is whole */
    play(&t, 128, 64); drain(&t, &p, &s);
    CHECK(s == 63, "write not aligned to frames: stale %llu, want 63", (unsigned long long)s);
    ds_stale_write(&t, 192 * B + 1, 2, B);       /* part of one frame: freshens nothing */
    play(&t, 192, 64); drain(&t, &p, &s);
    CHECK(s == 64, "write inside one frame: stale %llu, want 64", (unsigned long long)s);
    ds_stale_free(&t);
    printf("partial_rewrite: ok\n");
}

/* 200 frames: the last chunk has 8 frames. A Lock across the end of the buffer arrives as two
 * parts; the mixer wraps from the last frame to frame 0. */
static void wraparound(void) {
    ds_stale t; uint64_t p, s;
    ds_stale_init(&t, 200);
    CHECK(t.chunks == 4, "200 frames: %u chunks, want 4", t.chunks);
    play(&t, 0, 200); drain(&t, &p, &s);
    CHECK(p == 200 && s == 0, "first lap with a partial last chunk: played %llu stale %llu", (unsigned long long)p, (unsigned long long)s);
    ds_stale_write(&t, 190 * B, 10 * B, B);      /* part 1: frames 190..199 */
    ds_stale_write(&t, 0, 20 * B, B);            /* part 2: frames 0..19 */
    play(&t, 185, 41); drain(&t, &p, &s);        /* 185..199, then 0..25 */
    CHECK(p == 41 && s == 11, "across the end: played %llu stale %llu, want 41 11 (185..189 and 20..25)",
          (unsigned long long)p, (unsigned long long)s);
    ds_stale_write(&t, 195 * B, 40 * B, B);      /* runs past the end: clamped, does not wrap */
    play(&t, 195, 6); drain(&t, &p, &s);         /* 195..199, then 0 */
    CHECK(p == 6 && s == 1, "write past the end: played %llu stale %llu, want 6 1 (frame 0)",
          (unsigned long long)p, (unsigned long long)s);
    ds_stale_free(&t);
    printf("wraparound: ok\n");
}

/* Resampling holds a frame for several output frames; it counts once. A reset (Play,
 * SetCurrentPosition) makes everything fresh again. */
static void hold_and_reset(void) {
    ds_stale t; uint64_t p, s;
    ds_stale_init(&t, 64);
    play(&t, 0, 64); drain(&t, &p, &s);
    ds_stale_play(&t, 5); ds_stale_play(&t, 5); ds_stale_play(&t, 5); drain(&t, &p, &s);
    CHECK(p == 1 && s == 1, "frame held 3 output frames: played %llu stale %llu, want 1 1", (unsigned long long)p, (unsigned long long)s);
    ds_stale_reset(&t);
    play(&t, 0, 64); drain(&t, &p, &s);
    CHECK(p == 64 && s == 0, "after reset: played %llu stale %llu, want 64 0", (unsigned long long)p, (unsigned long long)s);
    ds_stale_play(&t, 64); drain(&t, &p, &s);
    CHECK(p == 0, "frame past the end counted");
    ds_stale_free(&t);
    printf("hold_and_reset: ok\n");
}

int main(void) {
    full_lap();
    partial_rewrite();
    wraparound();
    hold_and_reset();
    if (g_fails) { fprintf(stderr, "%d check(s) failed\n", g_fails); return 1; }
    printf("all passed\n");
    return 0;
}
