/*
 * ac_dsound.c - DirectSound 8 for the recompiled game (dsound.dll #11 DirectSoundCreate8,
 * #2 DirectSoundEnumerateA, eax.dll #6 EAXDirectSoundCreate8).
 *
 * A software device: every buffer is software ("LOCSOFTWARE"), mixed by one host mixer at
 * 48 kHz stereo float. Buffer memory is guest memory, so Lock hands the game pointers into it
 * and the mixer reads it directly (Unlock has nothing to copy). Supported: PCM 8/16-bit
 * mono/stereo secondary buffers, looping, volume/pan/frequency, 3D buffers and the listener
 * (distance attenuation with min/max distance and rolloff, stereo pan from the listener's
 * orientation, head-relative mode, no Doppler, no cones), position notifications, duplicate
 * buffers. EAX is not offered: IKsPropertySet is not exposed, so the game uses plain DS3D.
 *
 * Output: Android AAudio (data callback drives the mixer); elsewhere a 10 ms timer thread
 * drives it so play cursors advance, and AC_AUDIO_WAV=<path> records the mix for checks.
 */
#define _GNU_SOURCE
#include "tmrt.h"
#include "tmcom.h"
#include "ds_stale.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

#define DS_OK 0u
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_BADFORMAT 0x88780064u
#define DSERR_INVALIDCALL 0x88780032u
#define DSERR_NODRIVER 0x88780078u
#define DSERR_OUTOFMEMORY 0x8007000Eu
#define DSERR_CONTROLUNAVAIL 0x8878001Eu
#define E_POINTER_ 0x80004003u

#define DSBCAPS_PRIMARYBUFFER 0x1u
#define DSBCAPS_CTRL3D 0x10u
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x100u
#define DSBCAPS_LOCSOFTWARE 0x8u
#define DSBCAPS_MUTE3DATMAXDISTANCE 0x20000u
#define DSBPLAY_LOOPING 0x1u
#define DSBLOCK_FROMWRITECURSOR 0x1u
#define DSBLOCK_ENTIREBUFFER 0x2u
#define DSBPN_OFFSETSTOP 0xFFFFFFFFu
#define DS3DMODE_NORMAL 0u
#define DS3DMODE_HEADRELATIVE 1u
#define DS3DMODE_DISABLE 2u

#define MIX_RATE 48000
#define MAX_VOICES 512
#define MAX_NOTIFY 64

typedef struct { float x, y, z; } vec3;

/* Sample data shared by a buffer and its duplicates. */
typedef struct { uint32_t va, bytes; int refs; } ds_data;

typedef struct ds_buffer {
    int refs;                       /* live interface objects (buffer, 3D, notify) */
    int primary;
    uint32_t flags;
    ds_data *data;
    uint16_t channels, bits, block;
    uint32_t rate, frequency;
    int32_t volume, pan;            /* hundredths of dB, -10000..0 / -10000..10000 */
    double pos;                     /* play position in frames */
    int playing, looping;
    /* 3D */
    uint32_t mode;
    vec3 position;
    float min_dist, max_dist;
    /* notifications */
    uint32_t n_notify, notify_off[MAX_NOTIFY], notify_ev[MAX_NOTIFY];
    uint32_t last_byte;             /* play cursor (bytes) at the previous mix, for crossings */
    /* stall diagnostics (TM_FRAME_LOG): a looping buffer the game rewrites while it plays is a
     * stream; ds_stale.h tracks which of its frames the mixer plays again without a rewrite */
    uint32_t stream_unlocks;        /* Unlocks while playing (>= 2: treat as a stream) */
    ds_stale stale;                 /* .written is NULL until the buffer counts as a stream */
} ds_buffer;

/* Frames of all streams the mixer played, and of those played stale (tm_audio_stale). */
static uint64_t g_stream_played, g_stream_stale;
void tm_audio_stale(uint64_t *played, uint64_t *stale) {
    *played = __atomic_load_n(&g_stream_played, __ATOMIC_RELAXED);
    *stale = __atomic_load_n(&g_stream_stale, __ATOMIC_RELAXED);
}

static struct {
    pthread_mutex_t mu;
    ds_buffer *voices[MAX_VOICES];
    /* listener */
    vec3 pos, front, top;
    float rolloff, distance_factor;
    int started;
    FILE *wav; uint32_t wav_bytes;
} g_ds = { .mu = PTHREAD_MUTEX_INITIALIZER, .front = { 0, 0, 1 }, .top = { 0, 1, 0 }, .rolloff = 1.0f, .distance_factor = 1.0f };

static tm_com_class c_ds, c_buf, c_3d, c_lst, c_ntf;

static float f32(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static uint32_t bits32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static vec3 rdvec(uint32_t va) { vec3 v = { f32(rd32(va)), f32(rd32(va + 4)), f32(rd32(va + 8)) }; return v; }
static void wrvec(uint32_t va, vec3 v) { wr32(va, bits32(v.x)); wr32(va + 4, bits32(v.y)); wr32(va + 8, bits32(v.z)); }

/* ------------------------------------------------------------ mixer */
static void signal_event(uint32_t h) {
    tm_object *o = tm_handle_get(h, TMO_EVENT);
    if (!o) return;
    tm_sync_lock(); o->signaled = 1; tm_sync_wake(o); tm_sync_unlock();
}

static float sample_at(const uint8_t *d, uint32_t frame, int ch, const ds_buffer *b) {
    uint32_t off = frame * b->block + (uint32_t)(ch < b->channels ? ch : 0) * (b->bits / 8u);
    if (b->bits == 8) return ((int)d[off] - 128) / 128.0f;
    int16_t s; memcpy(&s, d + off, 2); return s / 32768.0f;
}

static void gains(const ds_buffer *b, float *gl, float *gr) {
    float g = b->volume <= -10000 ? 0.0f : powf(10.0f, (float)b->volume / 2000.0f);
    float pan = 0.0f;                                   /* -1 left .. +1 right */
    if ((b->flags & DSBCAPS_CTRL3D) && b->mode != DS3DMODE_DISABLE) {
        vec3 r = b->position;
        if (b->mode == DS3DMODE_NORMAL) { r.x -= g_ds.pos.x; r.y -= g_ds.pos.y; r.z -= g_ds.pos.z; }
        float d = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z) * g_ds.distance_factor;
        float mn = b->min_dist > 0 ? b->min_dist : 1.0f, mx = b->max_dist > mn ? b->max_dist : 1e9f;
        if (d > mx) { if (b->flags & DSBCAPS_MUTE3DATMAXDISTANCE) g = 0; d = mx; }
        if (d > mn) g *= mn / (mn + g_ds.rolloff * (d - mn));
        if (d > 1e-4f) {
            vec3 f = b->mode == DS3DMODE_NORMAL ? g_ds.front : (vec3){ 0, 0, 1 };
            vec3 t = b->mode == DS3DMODE_NORMAL ? g_ds.top : (vec3){ 0, 1, 0 };
            vec3 right = { t.y * f.z - t.z * f.y, t.z * f.x - t.x * f.z, t.x * f.y - t.y * f.x };   /* top x front (left-handed) */
            float rl = sqrtf(right.x * right.x + right.y * right.y + right.z * right.z);
            if (rl > 1e-6f) pan = (r.x * right.x + r.y * right.y + r.z * right.z) / (rl * sqrtf(r.x * r.x + r.y * r.y + r.z * r.z));
        }
    } else if (b->pan) {
        pan = b->pan > 0 ? 1.0f - powf(10.0f, -(float)b->pan / 2000.0f) : -(1.0f - powf(10.0f, (float)b->pan / 2000.0f));
    }
    if (pan > 1) pan = 1;
    if (pan < -1) pan = -1;
    float a = (pan + 1.0f) * 0.78539816f;              /* equal power, unity at centre */
    *gl = g * cosf(a) * 1.41421356f; *gr = g * sinf(a) * 1.41421356f;
    if (*gl > g) *gl = g;
    if (*gr > g) *gr = g;
}

static void mix(float *out, uint32_t frames) {
    memset(out, 0, sizeof(float) * 2 * frames);
    uint32_t events[64]; int nev = 0;
    pthread_mutex_lock(&g_ds.mu);
    for (int i = 0; i < MAX_VOICES; i++) {
        ds_buffer *b = g_ds.voices[i];
        if (!b || !b->playing || !b->data || !b->block) continue;
        uint32_t count = b->data->bytes / b->block;
        if (!count) continue;
        const uint8_t *d = G2H(b->data->va);
        float gl, gr; gains(b, &gl, &gr);
        double step = (double)b->frequency / MIX_RATE;
        uint32_t f = 0;
        for (; f < frames; f++) {
            if (b->pos >= count) {
                if (b->looping) b->pos = fmod(b->pos, (double)count);
                else { b->playing = 0; b->pos = 0; break; }
            }
            uint32_t a = (uint32_t)b->pos, c = a + 1 < count ? a + 1 : (b->looping ? 0 : a);
            if (b->stale.written) ds_stale_play(&b->stale, a);
            float fr = (float)(b->pos - a);
            float l0 = sample_at(d, a, 0, b), l1 = sample_at(d, c, 0, b);
            float r0 = sample_at(d, a, 1, b), r1 = sample_at(d, c, 1, b);
            out[2 * f] += (l0 + (l1 - l0) * fr) * gl;
            out[2 * f + 1] += (r0 + (r1 - r0) * fr) * gr;
            b->pos += step;
        }
        if (b->stale.written && b->stale.played) {
            __atomic_fetch_add(&g_stream_played, b->stale.played, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_stream_stale, b->stale.stale, __ATOMIC_RELAXED);
            b->stale.played = b->stale.stale = 0;
        }
        /* position notifications: offsets crossed during this mix, and stop */
        if (b->n_notify) {
            uint32_t now = b->playing ? (uint32_t)b->pos * b->block : 0, before = b->last_byte;
            for (uint32_t k = 0; k < b->n_notify; k++) {
                uint32_t o = b->notify_off[k];
                int hit;
                if (o == DSBPN_OFFSETSTOP) hit = !b->playing;
                else if (now >= before) hit = o >= before && o < now;
                else hit = o >= before || o < now;          /* wrapped */
                if (hit && nev < 64) events[nev++] = b->notify_ev[k];
            }
            b->last_byte = now;
        }
    }
    int active = 0;
    for (int i = 0; i < MAX_VOICES; i++) if (g_ds.voices[i] && g_ds.voices[i]->playing) active++;
    pthread_mutex_unlock(&g_ds.mu);
    /* health line every 10 s: how many buffers play and how loud the mix is (evidence that the
     * game's sound reaches the output; AC_AUDIO_STATS=0 turns it off) */
    static uint64_t frames_total, next_report = MIX_RATE * 10ull; static float peak; static int stats = -1;
    if (stats < 0) { const char *e = getenv("AC_AUDIO_STATS"); stats = !(e && *e == '0'); }
    for (uint32_t i = 0; i < 2 * frames; i++) { float a = fabsf(out[i]); if (a > peak) peak = a; }
    frames_total += frames;
    if (stats && frames_total >= next_report) {
        next_report += MIX_RATE * 10ull;
        TM_INFO("DirectSound: %d buffers playing, mix peak %.3f (last 10 s)", active, peak);
        peak = 0;
    }
    for (uint32_t i = 0; i < 2 * frames; i++) { float v = out[i]; out[i] = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v; }
    for (int i = 0; i < nev; i++) signal_event(events[i]);
    if (g_ds.wav) {
        int16_t s[960];
        for (uint32_t i = 0; i < 2 * frames && i < 960; i++) s[i] = (int16_t)(out[i] * 32767.0f);
        fwrite(s, 2, 2 * frames, g_ds.wav); g_ds.wav_bytes += 4 * frames;
    }
}

static volatile int g_paused;
void tm_audio_pause(int paused) { g_paused = paused; }

#ifdef __ANDROID__
/* The game's timing must never hang on the audio device: DARE waits for streamed speech to
 * finish (cut-scenes advance on it) and that only happens while play cursors move. AAudio stops
 * calling back for good when the route changes under a stream (another app starting a
 * voice-communication capture, headphones, Bluetooth): the stream is then DISCONNECTED. So
 *   - an error callback asks the supervisor thread to reopen the stream;
 *   - the supervisor drives the mixer itself (into silence) whenever no callback has come for
 *     100 ms, so cursors and notifications keep going until output is back. */
static AAudioStream *g_aa;
/* Output underruns, for the stall diagnostics. Only the supervisor thread touches the stream.
 * It keeps the count of the streams it closed to itself and publishes one cumulative total
 * (closed streams plus the open one), so a reader never sees a closed stream's count twice. */
static int64_t g_aa_xruns_closed;           /* supervisor thread only */
static int64_t g_aa_xruns_total;            /* published */
int64_t tm_audio_xruns(void) { return __atomic_load_n(&g_aa_xruns_total, __ATOMIC_RELAXED); }
static volatile int g_aa_restart;
static volatile uint64_t g_aa_last_cb;
static uint64_t now_ns(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }
static aaudio_data_callback_result_t aa_cb(AAudioStream *s, void *u, void *data, int32_t frames) {
    (void)s; (void)u;
    g_aa_last_cb = now_ns();
    if (g_paused) memset(data, 0, sizeof(float) * 2 * (size_t)frames);
    else mix((float *)data, (uint32_t)frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void aa_err(AAudioStream *s, void *u, aaudio_result_t err) {
    (void)s; (void)u;
    TM_WARN("DirectSound: AAudio stream error %d (%s): reopening", err, AAudio_convertResultToText(err));
    g_aa_restart = 1;                                    /* closing here is not allowed: the supervisor does it */
}
static int open_output(void) {
    AAudioStreamBuilder *bld = NULL; AAudioStream *st = NULL;
    if (AAudio_createStreamBuilder(&bld) != AAUDIO_OK) return 0;
    AAudioStreamBuilder_setDirection(bld, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(bld, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(bld, 2);
    AAudioStreamBuilder_setSampleRate(bld, MIX_RATE);
    AAudioStreamBuilder_setPerformanceMode(bld, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(bld, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(bld, AAUDIO_CONTENT_TYPE_SONIFICATION);
    AAudioStreamBuilder_setDataCallback(bld, aa_cb, NULL);
    AAudioStreamBuilder_setErrorCallback(bld, aa_err, NULL);
    int ok = AAudioStreamBuilder_openStream(bld, &st) == AAUDIO_OK;
    AAudioStreamBuilder_delete(bld);
    if (!ok) return 0;
    int32_t burst = AAudioStream_getFramesPerBurst(st);
    int32_t want = burst > 0 ? burst * 6 : 1536;
    if (want < 1536) want = 1536; /* >= 32 ms at 48 kHz to prevent underruns on heavy frames */
    AAudioStream_setBufferSizeInFrames(st, want);
    if (AAudioStream_requestStart(st) != AAUDIO_OK) { AAudioStream_close(st); return 0; }
    g_aa = st;
    TM_INFO("DirectSound: AAudio output %d Hz stereo float (burst %d)", AAudioStream_getSampleRate(st), burst);
    return 1;
}
static void *supervisor_main(void *arg) {
    (void)arg;
    static float scratch[2 * 480];
    uint64_t next_try = 0;
    for (;;) {
        usleep(10000);
        uint64_t now = now_ns();
        if (g_aa_restart && now >= next_try) {
            g_aa_restart = 0;
            if (g_aa) {
                int32_t x = AAudioStream_getXRunCount(g_aa);
                if (x > 0) g_aa_xruns_closed += x;
                __atomic_store_n(&g_aa_xruns_total, g_aa_xruns_closed, __ATOMIC_RELAXED);
                AAudioStream_requestStop(g_aa); AAudioStream_close(g_aa); g_aa = NULL;
            }
            if (!open_output()) { g_aa_restart = 1; next_try = now + 500000000ull; }
        }
        if (g_aa && !g_aa_restart) {
            aaudio_stream_state_t st = AAudioStream_getState(g_aa);
            if (st == AAUDIO_STREAM_STATE_DISCONNECTED || st == AAUDIO_STREAM_STATE_CLOSED) g_aa_restart = 1;
            int32_t x = AAudioStream_getXRunCount(g_aa);
            if (x >= 0) __atomic_store_n(&g_aa_xruns_total, g_aa_xruns_closed + x, __ATOMIC_RELAXED);
        }
        /* no callback for 100 ms: keep the game's sound clock running ourselves (the callback may
         * have stamped a time after `now` was taken: that is "just now", not a huge age) */
        uint64_t last = g_aa_last_cb, age = last < now ? now - last : 0;
        if (!g_paused && age > 100000000ull) {
            static uint64_t warned;
            if (now - warned > 10000000000ull) { warned = now; TM_WARN("DirectSound: no audio callback for %llu ms, mixing without output", (unsigned long long)(age / 1000000ull)); }
            mix(scratch, 480);
        }
    }
    return NULL;
}
static int start_output(void) {
    g_aa_last_cb = now_ns();
    int ok = open_output();
    if (!ok) { TM_WARN("DirectSound: no AAudio output yet; mixing without output until one opens"); g_aa_restart = 1; }
    pthread_t t; pthread_create(&t, NULL, supervisor_main, NULL); pthread_detach(t);
    return 1;                                            /* the game always gets a working device */
}
#else
int64_t tm_audio_xruns(void) { return -1; }        /* no output device: nothing can underrun */
static void *timer_main(void *arg) {
    (void)arg;
    float buf[960];
    struct timespec next; clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_nsec += 10000000; if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        if (!g_paused) mix(buf, 480);
        if (g_ds.wav && (g_ds.wav_bytes & 0xFFFFF) < 1920) {       /* keep the WAV header current (~every 5 s) */
            long p = ftell(g_ds.wav); uint32_t riff = 36 + g_ds.wav_bytes;
            fseek(g_ds.wav, 4, SEEK_SET); fwrite(&riff, 4, 1, g_ds.wav);
            fseek(g_ds.wav, 40, SEEK_SET); fwrite(&g_ds.wav_bytes, 4, 1, g_ds.wav);
            fseek(g_ds.wav, p, SEEK_SET); fflush(g_ds.wav);
        }
    }
    return NULL;
}
static int start_output(void) {
    const char *w = getenv("AC_AUDIO_WAV");
    if (w && *w && (g_ds.wav = fopen(w, "wb"))) {
        static const uint8_t hdr[44] = { 'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,2,0,
            0x80,0xBB,0,0, 0x00,0xEE,0x02,0, 4,0,16,0,'d','a','t','a',0,0,0,0 };
        fwrite(hdr, 1, 44, g_ds.wav);
    }
    pthread_t t; pthread_create(&t, NULL, timer_main, NULL); pthread_detach(t);
    TM_INFO("DirectSound: host mixer timer (%s)", g_ds.wav ? "recording to AC_AUDIO_WAV" : "no output");
    return 1;
}
#endif

/* ------------------------------------------------------------ objects */
static ds_buffer *buf_of(uint32_t obj) { return (ds_buffer *)tm_com_host(obj); }
static void buf_unref(void *h) {
    ds_buffer *b = h;
    if (--b->refs > 0) return;
    pthread_mutex_lock(&g_ds.mu);
    for (int i = 0; i < MAX_VOICES; i++) if (g_ds.voices[i] == b) g_ds.voices[i] = NULL;
    pthread_mutex_unlock(&g_ds.mu);
    if (b->data && --b->data->refs == 0) { tm_gfree(b->data->va); free(b->data); }
    ds_stale_free(&b->stale);
    free(b);
}
static uint32_t new_iface(tm_com_class *c, ds_buffer *b) { b->refs++; return tm_com_new(c, b); }

static const tm_guid IID_DS = { 0x279AFA83, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DS8 = { 0xC50A7E93, 0xF395, 0x4834, { 0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66 } };
static const tm_guid IID_DSB = { 0x279AFA85, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DSB8 = { 0x6825A449, 0x7524, 0x4D82, { 0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E } };
static const tm_guid IID_DS3DB = { 0x279AFA86, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DS3DL = { 0x279AFA84, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DSN = { 0xB0210783, 0x89CD, 0x11D0, { 0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16 } };

static int ds_log(void) { static int v = -1; if (v < 0) { const char *e = getenv("AC_DS_LOG"); v = e && *e == '1'; } return v; }
static void log_qi(const char *who, uint32_t iid) {
    char g[64]; tm_guid_str(iid, g, sizeof g);
    TM_INFO("DirectSound %s::QueryInterface %s -> E_NOINTERFACE", who, g);
}

/* --- IDirectSound8 --- */
typedef struct { int dummy; } ds_device;
static void ds_destroy(void *h) { free(h); }
static void ds_QueryInterface(void) {
    uint32_t iid = ARG(1), out = ARG(2);
    if (!out) RET(E_POINTER_, 3);
    if (tm_guid_eq(iid, &IID_DS) || tm_guid_eq(iid, &IID_DS8) || tm_guid_eq(iid, &TM_IID_IUnknown)) { tm_com_addref(ARG(0)); wr32(out, ARG(0)); RET(S_OK, 3); }
    log_qi("IDirectSound8", iid); wr32(out, 0); RET(E_NOINTERFACE, 3);
}
static void ds_AddRef(void) { RET(tm_com_addref(ARG(0)), 1); }
static void ds_Release(void) { RET(tm_com_release(ARG(0), ds_destroy), 1); }
static int parse_format(uint32_t wfx, ds_buffer *b) {
    if (!wfx) return 0;
    uint16_t tag = rd16(wfx), ch = rd16(wfx + 2), bits = rd16(wfx + 14);
    uint32_t rate = rd32(wfx + 4);
    if (tag != 1 && tag != 0xFFFE) return 0;
    if ((ch != 1 && ch != 2) || (bits != 8 && bits != 16) || rate < 100 || rate > 200000) return 0;
    b->channels = ch; b->bits = bits; b->block = (uint16_t)(ch * bits / 8); b->rate = b->frequency = rate;
    return 1;
}
static void ds_CreateSoundBuffer(void) {
    uint32_t desc = ARG(1), out = ARG(2);
    if (!out || !desc) RET(DSERR_INVALIDPARAM, 4);
    wr32(out, 0);
    uint32_t size = rd32(desc), flags = rd32(desc + 4), bytes = rd32(desc + 8), wfx = rd32(desc + 16);
    if (size != 20 && size != 36) RET(DSERR_INVALIDPARAM, 4);
    ds_buffer *b = calloc(1, sizeof *b);
    b->flags = flags | DSBCAPS_LOCSOFTWARE; b->min_dist = 1.0f; b->max_dist = 1e9f;
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        b->primary = 1; b->channels = 2; b->bits = 16; b->block = 4; b->rate = b->frequency = 44100;
        wr32(out, new_iface(&c_buf, b));
        RET(DS_OK, 4);
    }
    if (!parse_format(wfx, b) || !bytes || bytes > (64u << 20)) {
        TM_WARN("DirectSound: CreateSoundBuffer bad format/size (%u bytes)", bytes);
        free(b); RET(DSERR_BADFORMAT, 4);
    }
    bytes -= bytes % b->block;
    b->data = calloc(1, sizeof *b->data);
    b->data->bytes = bytes; b->data->refs = 1; b->data->va = tm_galloc(bytes);
    if (!b->data->va) { free(b->data); free(b); RET(DSERR_OUTOFMEMORY, 4); }
    memset(G2H(b->data->va), b->bits == 8 ? 0x80 : 0, bytes);
    pthread_mutex_lock(&g_ds.mu);
    int slot = -1;
    for (int i = 0; i < MAX_VOICES; i++) if (!g_ds.voices[i]) { slot = i; break; }
    if (slot >= 0) g_ds.voices[slot] = b;
    pthread_mutex_unlock(&g_ds.mu);
    if (slot < 0) { tm_gfree(b->data->va); free(b->data); free(b); TM_WARN("DirectSound: out of voices"); RET(DSERR_OUTOFMEMORY, 4); }
    wr32(out, new_iface(&c_buf, b));
    if (ds_log()) TM_INFO("DirectSound: CreateSoundBuffer flags %08X, %u bytes, %u Hz %u ch %u bit -> %08X", flags, bytes, b->rate, b->channels, b->bits, rd32(out));
    RET(DS_OK, 4);
}
static void ds_GetCaps(void) {
    uint32_t p = ARG(1);
    if (!p || rd32(p) < 96) RET(DSERR_INVALIDPARAM, 2);
    memset(G2H(p + 4), 0, 92);
    wr32(p + 4, 0xF1F);           /* primary/secondary mono/stereo/8/16, continuous rate */
    wr32(p + 8, 100); wr32(p + 12, 200000); wr32(p + 16, 1);
    RET(DS_OK, 2);
}
static ds_buffer *duplicate_buffer(ds_buffer *o) {
    ds_buffer *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    pthread_mutex_lock(&g_ds.mu);
    for (int i = 0; i < MAX_VOICES; i++) {
        if (g_ds.voices[i]) continue;
        *b = *o;
        b->refs = 0; b->playing = 0; b->pos = 0; b->last_byte = 0; b->n_notify = 0;
        // Only sample data is shared. The duplicate starts its own history
        // on its second streaming Unlock, just like a newly created buffer.
        b->stream_unlocks = 0;
        b->stale = (ds_stale){0};
        b->data->refs++;
        g_ds.voices[i] = b;
        pthread_mutex_unlock(&g_ds.mu);
        return b;
    }
    pthread_mutex_unlock(&g_ds.mu);
    free(b);
    return NULL;
}
static void ds_DuplicateSoundBuffer(void) {
    ds_buffer *o = buf_of(ARG(1));
    uint32_t out = ARG(2);
    if (!o || !out || o->primary) RET(DSERR_INVALIDPARAM, 3);
    ds_buffer *b = duplicate_buffer(o);
    if (!b) RET(DSERR_OUTOFMEMORY, 3);
    wr32(out, new_iface(&c_buf, b));
    RET(DS_OK, 3);
}
static void ds_SetCooperativeLevel(void) { RET(DS_OK, 3); }
static void ds_Compact(void) { RET(DS_OK, 1); }
static void ds_GetSpeakerConfig(void) { if (ARG(1)) wr32(ARG(1), 4); RET(DS_OK, 2); }   /* DSSPEAKER_STEREO */
static void ds_SetSpeakerConfig(void) { RET(DS_OK, 2); }
static void ds_Initialize(void) { RET(DS_OK, 2); }
static void ds_VerifyCertification(void) { if (ARG(1)) wr32(ARG(1), 0); RET(DS_OK, 2); }   /* DS_UNCERTIFIED */
static tm_shim_fn ds_m[] = { ds_QueryInterface, ds_AddRef, ds_Release, ds_CreateSoundBuffer, ds_GetCaps,
    ds_DuplicateSoundBuffer, ds_SetCooperativeLevel, ds_Compact, ds_GetSpeakerConfig, ds_SetSpeakerConfig,
    ds_Initialize, ds_VerifyCertification };
static const char *ds_n[] = { "QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps",
    "DuplicateSoundBuffer", "SetCooperativeLevel", "Compact", "GetSpeakerConfig", "SetSpeakerConfig",
    "Initialize", "VerifyCertification" };

/* --- IDirectSoundBuffer8 --- */
static void b_QueryInterface(void) {
    ds_buffer *b = buf_of(ARG(0));
    uint32_t iid = ARG(1), out = ARG(2);
    if (!out) RET(E_POINTER_, 3);
    if (tm_guid_eq(iid, &IID_DSB) || tm_guid_eq(iid, &IID_DSB8) || tm_guid_eq(iid, &TM_IID_IUnknown)) { tm_com_addref(ARG(0)); wr32(out, ARG(0)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DB) && !b->primary && (b->flags & DSBCAPS_CTRL3D)) { wr32(out, new_iface(&c_3d, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DL) && b->primary) { wr32(out, new_iface(&c_lst, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DSN) && !b->primary) { wr32(out, new_iface(&c_ntf, b)); RET(S_OK, 3); }
    log_qi("IDirectSoundBuffer8", iid); wr32(out, 0); RET(E_NOINTERFACE, 3);
}
static void any_AddRef(void) { RET(tm_com_addref(ARG(0)), 1); }
static void any_Release(void) { RET(tm_com_release(ARG(0), buf_unref), 1); }
static void b_GetCaps(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1);
    if (!p || rd32(p) < 20) RET(DSERR_INVALIDPARAM, 2);
    wr32(p + 4, b->flags); wr32(p + 8, b->data ? b->data->bytes : 0); wr32(p + 12, 0); wr32(p + 16, 0);
    RET(DS_OK, 2);
}
static void b_GetCurrentPosition(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (b->primary || !b->data) { if (ARG(1)) wr32(ARG(1), 0); if (ARG(2)) wr32(ARG(2), 0); RET(DS_OK, 3); }
    pthread_mutex_lock(&g_ds.mu);
    uint32_t play = (uint32_t)b->pos * b->block, bytes = b->data->bytes;
    uint32_t ahead = (b->frequency / 50u) * b->block;                     /* write cursor ~20 ms ahead */
    if (ahead >= bytes / 2u) ahead = (bytes / 4u) - ((bytes / 4u) % b->block);
    pthread_mutex_unlock(&g_ds.mu);
    if (play >= bytes) play = 0;
    if (ARG(1)) wr32(ARG(1), play);
    if (ARG(2)) wr32(ARG(2), b->playing ? (play + ahead) % bytes : play);
    RET(DS_OK, 3);
}
static void b_GetFormat(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1), cap = ARG(2);
    if (ARG(3)) wr32(ARG(3), 18);
    if (!p) RET(DS_OK, 4);
    if (cap < 16) RET(DSERR_INVALIDPARAM, 4);
    wr16(p, 1); wr16(p + 2, b->channels); wr32(p + 4, b->rate); wr32(p + 8, b->rate * b->block);
    wr16(p + 12, b->block); wr16(p + 14, b->bits); if (cap >= 18) wr16(p + 16, 0);
    RET(DS_OK, 4);
}
static void b_GetVolume(void) { ds_buffer *b = buf_of(ARG(0)); if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2); wr32(ARG(1), (uint32_t)b->volume); RET(DS_OK, 2); }
static void b_GetPan(void) { ds_buffer *b = buf_of(ARG(0)); if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2); wr32(ARG(1), (uint32_t)b->pan); RET(DS_OK, 2); }
static void b_GetFrequency(void) { ds_buffer *b = buf_of(ARG(0)); if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2); wr32(ARG(1), b->frequency); RET(DS_OK, 2); }
static void b_GetStatus(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2);
    uint32_t s = 0;
    if (b->primary || b->playing) s |= 1;
    if (b->playing && b->looping) s |= 4;
    wr32(ARG(1), s); RET(DS_OK, 2);
}
static void b_Initialize(void) { RET(DSERR_INVALIDCALL, 3); }   /* "already initialised" */
static void b_Lock(void) {
    ds_buffer *b = buf_of(ARG(0));
    uint32_t off = ARG(1), len = ARG(2), p1 = ARG(3), n1 = ARG(4), p2 = ARG(5), n2 = ARG(6), flags = ARG(7);
    if (b->primary || !b->data || !p1 || !n1) RET(DSERR_INVALIDPARAM, 8);
    uint32_t bytes = b->data->bytes;
    if (flags & DSBLOCK_FROMWRITECURSOR) {
        pthread_mutex_lock(&g_ds.mu);
        uint32_t ahead = (b->frequency / 50u) * b->block;
        if (ahead >= bytes / 2u) ahead = (bytes / 4u) - ((bytes / 4u) % b->block);
        off = ((uint32_t)b->pos * b->block + ahead) % bytes;
        pthread_mutex_unlock(&g_ds.mu);
    }
    if (flags & DSBLOCK_ENTIREBUFFER) { off = 0; len = bytes; }
    if (off >= bytes || len > bytes || !len) RET(DSERR_INVALIDPARAM, 8);
    uint32_t first = len < bytes - off ? len : bytes - off, second = len - first;
    if (ds_log()) { static int n; if (n++ < 40) TM_INFO("DirectSound: Lock %08X off %u len %u flags %X (play %u)", ARG(0), off, len, flags, (uint32_t)b->pos * b->block); }
    wr32(p1, b->data->va + off); wr32(n1, first);
    if (p2) wr32(p2, second ? b->data->va : 0);
    if (n2) wr32(n2, second);
    RET(DS_OK, 8);
}
static void b_Play(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (ds_log()) TM_INFO("DirectSound: Play %08X flags %X", ARG(0), ARG(3));
    pthread_mutex_lock(&g_ds.mu);
    b->looping = (ARG(3) & DSBPLAY_LOOPING) != 0; b->playing = 1;
    b->last_byte = (uint32_t)b->pos * b->block;
    if (b->stale.written) ds_stale_reset(&b->stale);           /* filled before Play */
    pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 4);
}
static void b_SetCurrentPosition(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (b->primary || !b->data) RET(DSERR_INVALIDCALL, 2);
    uint32_t p = ARG(1);
    if (p >= b->data->bytes) RET(DSERR_INVALIDPARAM, 2);
    pthread_mutex_lock(&g_ds.mu); b->pos = (double)(p / b->block); b->last_byte = p - p % b->block;
    if (b->stale.written) ds_stale_reset(&b->stale);
    pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 2);
}
static void b_SetFormat(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (!b->primary) RET(DSERR_INVALIDCALL, 2);
    ds_buffer t = *b;
    if (parse_format(ARG(1), &t)) TM_INFO("DirectSound: primary format %u Hz, %u ch, %u bit", t.rate, t.channels, t.bits);
    RET(DS_OK, 2);
}
static void b_SetVolume(void) {
    ds_buffer *b = buf_of(ARG(0)); int32_t v = (int32_t)ARG(1);
    if (v < -10000 || v > 0) RET(DSERR_INVALIDPARAM, 2);
    b->volume = v; RET(DS_OK, 2);
}
static void b_SetPan(void) {
    ds_buffer *b = buf_of(ARG(0)); int32_t v = (int32_t)ARG(1);
    if (v < -10000 || v > 10000) RET(DSERR_INVALIDPARAM, 2);
    b->pan = v; RET(DS_OK, 2);
}
static void b_SetFrequency(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t f = ARG(1);
    if (!f) f = b->rate;
    if (f < 100 || f > 200000) RET(DSERR_INVALIDPARAM, 2);
    b->frequency = f; RET(DS_OK, 2);
}
static void b_Stop(void) { ds_buffer *b = buf_of(ARG(0)); pthread_mutex_lock(&g_ds.mu); b->playing = 0; pthread_mutex_unlock(&g_ds.mu); RET(DS_OK, 1); }
static void b_Unlock(void) {
    if (ds_log()) {
        static int n; uint32_t p1 = ARG(1), n1 = ARG(2), nz = 0;
        for (uint32_t i = 0; i < n1 && i < 65536; i++) nz += rd8(p1 + i) != 0;
        if (n++ < 40) TM_INFO("DirectSound: Unlock %08X %u bytes, %u non-zero", ARG(0), n1, nz);
    }
    ds_buffer *b = tm_diag_on() > 0 ? buf_of(ARG(0)) : NULL;
    if (b && !b->primary && b->data) {
        pthread_mutex_lock(&g_ds.mu);
        uint32_t va = b->data->va, size = b->data->bytes;
        if (b->playing && b->looping && ++b->stream_unlocks >= 2 && !b->stale.written && b->block && size <= (4u << 20))
            ds_stale_init(&b->stale, size / b->block);
        if (b->stale.written)
            for (int r = 0; r < 2; r++) {                /* the two parts of the Lock */
                uint32_t p = ARG(1 + 2 * r), n = ARG(2 + 2 * r);
                if (p >= va && p - va < size) ds_stale_write(&b->stale, p - va, n, b->block);
            }
        pthread_mutex_unlock(&g_ds.mu);
    }
    RET(DS_OK, 5);
}
static void b_Restore(void) { RET(DS_OK, 1); }
static void b_SetFX(void) { RET(DSERR_CONTROLUNAVAIL, 4); }
static void b_AcquireResources(void) { RET(DS_OK, 4); }
static void b_GetObjectInPath(void) { if (ARG(4)) wr32(ARG(4), 0); RET(E_NOINTERFACE, 5); }
static tm_shim_fn buf_m[] = { b_QueryInterface, any_AddRef, any_Release, b_GetCaps, b_GetCurrentPosition, b_GetFormat,
    b_GetVolume, b_GetPan, b_GetFrequency, b_GetStatus, b_Initialize, b_Lock, b_Play, b_SetCurrentPosition, b_SetFormat,
    b_SetVolume, b_SetPan, b_SetFrequency, b_Stop, b_Unlock, b_Restore, b_SetFX, b_AcquireResources, b_GetObjectInPath };
static const char *buf_n[] = { "QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat",
    "GetVolume", "GetPan", "GetFrequency", "GetStatus", "Initialize", "Lock", "Play", "SetCurrentPosition", "SetFormat",
    "SetVolume", "SetPan", "SetFrequency", "Stop", "Unlock", "Restore", "SetFX", "AcquireResources", "GetObjectInPath" };

/* --- IDirectSound3DBuffer8 --- */
static void q_QueryInterface(void) {
    /* every interface of a buffer answers for the others (COM identity is not checked by games) */
    ds_buffer *b = buf_of(ARG(0)); uint32_t iid = ARG(1), out = ARG(2);
    if (!out) RET(E_POINTER_, 3);
    if (tm_guid_eq(iid, &IID_DSB) || tm_guid_eq(iid, &IID_DSB8)) { wr32(out, new_iface(&c_buf, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DB) && !b->primary) { wr32(out, new_iface(&c_3d, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DL) && b->primary) { wr32(out, new_iface(&c_lst, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DSN) && !b->primary) { wr32(out, new_iface(&c_ntf, b)); RET(S_OK, 3); }
    log_qi("DS3D", iid); wr32(out, 0); RET(E_NOINTERFACE, 3);
}
/* DS3DBUFFER: dwSize, vPosition, vVelocity, dwInsideConeAngle, dwOutsideConeAngle, vConeOrientation,
 * lConeOutsideVolume, flMinDistance, flMaxDistance, dwMode = 64 bytes */
static void d_GetAllParameters(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 2);
    wrvec(p + 4, b->position); wrvec(p + 16, (vec3){ 0, 0, 0 }); wr32(p + 28, 360); wr32(p + 32, 360);
    wrvec(p + 36, (vec3){ 0, 0, 1 }); wr32(p + 48, 0); wr32(p + 52, bits32(b->min_dist)); wr32(p + 56, bits32(b->max_dist)); wr32(p + 60, b->mode);
    RET(DS_OK, 2);
}
static void d_GetConeAngles(void) { if (ARG(1)) wr32(ARG(1), 360); if (ARG(2)) wr32(ARG(2), 360); RET(DS_OK, 3); }
static void d_GetConeOrientation(void) { if (ARG(1)) wrvec(ARG(1), (vec3){ 0, 0, 1 }); RET(DS_OK, 2); }
static void d_GetConeOutsideVolume(void) { if (ARG(1)) wr32(ARG(1), 0); RET(DS_OK, 2); }
static void d_GetMaxDistance(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wr32(ARG(1), bits32(b->max_dist)); RET(DS_OK, 2); }
static void d_GetMinDistance(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wr32(ARG(1), bits32(b->min_dist)); RET(DS_OK, 2); }
static void d_GetMode(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wr32(ARG(1), b->mode); RET(DS_OK, 2); }
static void d_GetPosition(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wrvec(ARG(1), b->position); RET(DS_OK, 2); }
static void d_GetVelocity(void) { if (ARG(1)) wrvec(ARG(1), (vec3){ 0, 0, 0 }); RET(DS_OK, 2); }
static void d_SetAllParameters(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 3);
    b->position = rdvec(p + 4); b->min_dist = f32(rd32(p + 52)); b->max_dist = f32(rd32(p + 56)); b->mode = rd32(p + 60);
    RET(DS_OK, 3);
}
static void d_SetConeAngles(void) { RET(DS_OK, 4); }
static void d_SetConeOrientation(void) { RET(DS_OK, 5); }
static void d_SetConeOutsideVolume(void) { RET(DS_OK, 3); }
static void d_SetMaxDistance(void) { ds_buffer *b = buf_of(ARG(0)); b->max_dist = ARGF(1); RET(DS_OK, 3); }
static void d_SetMinDistance(void) { ds_buffer *b = buf_of(ARG(0)); b->min_dist = ARGF(1); RET(DS_OK, 3); }
static void d_SetMode(void) { ds_buffer *b = buf_of(ARG(0)); b->mode = ARG(1); RET(DS_OK, 3); }
static void d_SetPosition(void) { ds_buffer *b = buf_of(ARG(0)); b->position = (vec3){ ARGF(1), ARGF(2), ARGF(3) }; RET(DS_OK, 5); }
static void d_SetVelocity(void) { RET(DS_OK, 5); }
static tm_shim_fn d3_m[] = { q_QueryInterface, any_AddRef, any_Release, d_GetAllParameters, d_GetConeAngles,
    d_GetConeOrientation, d_GetConeOutsideVolume, d_GetMaxDistance, d_GetMinDistance, d_GetMode, d_GetPosition,
    d_GetVelocity, d_SetAllParameters, d_SetConeAngles, d_SetConeOrientation, d_SetConeOutsideVolume,
    d_SetMaxDistance, d_SetMinDistance, d_SetMode, d_SetPosition, d_SetVelocity };
static const char *d3_n[] = { "QueryInterface", "AddRef", "Release", "GetAllParameters", "GetConeAngles",
    "GetConeOrientation", "GetConeOutsideVolume", "GetMaxDistance", "GetMinDistance", "GetMode", "GetPosition",
    "GetVelocity", "SetAllParameters", "SetConeAngles", "SetConeOrientation", "SetConeOutsideVolume",
    "SetMaxDistance", "SetMinDistance", "SetMode", "SetPosition", "SetVelocity" };

/* --- IDirectSound3DListener8 ---
 * DS3DLISTENER: dwSize, vPosition, vVelocity, vOrientFront, vOrientTop, flDistanceFactor,
 * flRolloffFactor, flDopplerFactor = 64 bytes */
static void l_GetAllParameters(void) {
    uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 2);
    wrvec(p + 4, g_ds.pos); wrvec(p + 16, (vec3){ 0, 0, 0 }); wrvec(p + 28, g_ds.front); wrvec(p + 40, g_ds.top);
    wr32(p + 52, bits32(g_ds.distance_factor)); wr32(p + 56, bits32(g_ds.rolloff)); wr32(p + 60, bits32(1.0f));
    RET(DS_OK, 2);
}
static void l_GetDistanceFactor(void) { if (ARG(1)) wr32(ARG(1), bits32(g_ds.distance_factor)); RET(DS_OK, 2); }
static void l_GetDopplerFactor(void) { if (ARG(1)) wr32(ARG(1), bits32(1.0f)); RET(DS_OK, 2); }
static void l_GetOrientation(void) { if (ARG(1)) wrvec(ARG(1), g_ds.front); if (ARG(2)) wrvec(ARG(2), g_ds.top); RET(DS_OK, 3); }
static void l_GetPosition(void) { if (ARG(1)) wrvec(ARG(1), g_ds.pos); RET(DS_OK, 2); }
static void l_GetRolloffFactor(void) { if (ARG(1)) wr32(ARG(1), bits32(g_ds.rolloff)); RET(DS_OK, 2); }
static void l_GetVelocity(void) { if (ARG(1)) wrvec(ARG(1), (vec3){ 0, 0, 0 }); RET(DS_OK, 2); }
static void l_SetAllParameters(void) {
    uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 3);
    g_ds.pos = rdvec(p + 4); g_ds.front = rdvec(p + 28); g_ds.top = rdvec(p + 40);
    g_ds.distance_factor = f32(rd32(p + 52)); g_ds.rolloff = f32(rd32(p + 56));
    RET(DS_OK, 3);
}
static void l_SetDistanceFactor(void) { g_ds.distance_factor = ARGF(1); RET(DS_OK, 3); }
static void l_SetDopplerFactor(void) { RET(DS_OK, 3); }
static void l_SetOrientation(void) { g_ds.front = (vec3){ ARGF(1), ARGF(2), ARGF(3) }; g_ds.top = (vec3){ ARGF(4), ARGF(5), ARGF(6) }; RET(DS_OK, 8); }
static void l_SetPosition(void) { g_ds.pos = (vec3){ ARGF(1), ARGF(2), ARGF(3) }; RET(DS_OK, 5); }
static void l_SetRolloffFactor(void) { g_ds.rolloff = ARGF(1); RET(DS_OK, 3); }
static void l_SetVelocity(void) { RET(DS_OK, 5); }
static void l_CommitDeferredSettings(void) { RET(DS_OK, 1); }
static tm_shim_fn lst_m[] = { q_QueryInterface, any_AddRef, any_Release, l_GetAllParameters, l_GetDistanceFactor,
    l_GetDopplerFactor, l_GetOrientation, l_GetPosition, l_GetRolloffFactor, l_GetVelocity, l_SetAllParameters,
    l_SetDistanceFactor, l_SetDopplerFactor, l_SetOrientation, l_SetPosition, l_SetRolloffFactor, l_SetVelocity,
    l_CommitDeferredSettings };
static const char *lst_n[] = { "QueryInterface", "AddRef", "Release", "GetAllParameters", "GetDistanceFactor",
    "GetDopplerFactor", "GetOrientation", "GetPosition", "GetRolloffFactor", "GetVelocity", "SetAllParameters",
    "SetDistanceFactor", "SetDopplerFactor", "SetOrientation", "SetPosition", "SetRolloffFactor", "SetVelocity",
    "CommitDeferredSettings" };

/* --- IDirectSoundNotify --- SetNotificationPositions(count, DSBPOSITIONNOTIFY {offset, hEvent}*) */
static void n_SetNotificationPositions(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t n = ARG(1), p = ARG(2);
    if (n > MAX_NOTIFY || (n && !p)) RET(DSERR_INVALIDPARAM, 3);
    pthread_mutex_lock(&g_ds.mu);
    b->n_notify = n;
    for (uint32_t i = 0; i < n; i++) { b->notify_off[i] = rd32(p + 8 * i); b->notify_ev[i] = rd32(p + 8 * i + 4); }
    pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 3);
}
static tm_shim_fn ntf_m[] = { q_QueryInterface, any_AddRef, any_Release, n_SetNotificationPositions };
static const char *ntf_n[] = { "QueryInterface", "AddRef", "Release", "SetNotificationPositions" };

/* ------------------------------------------------------------ exports */
uint32_t ac_dsound_create_instance(uint32_t out) {
    if (!out) return DSERR_INVALIDPARAM;
    wr32(out, 0);
    if (!g_ds.started) {
        g_ds.started = start_output();
        if (!g_ds.started) { TM_WARN("DirectSound: no audio output device"); return DSERR_NODRIVER; }
    }
    wr32(out, tm_com_new(&c_ds, calloc(1, sizeof(ds_device))));
    TM_INFO("DirectSoundCreate8/CoCreateInstance -> %08X", rd32(out));
    return DS_OK;
}
/* DirectSoundCreate8(guid, IDirectSound8 **out, outer) */
static void shim_DirectSoundCreate8(void) {
    RET(ac_dsound_create_instance(ARG(1)), 3);
}
/* DirectSoundEnumerateA(LPDSENUMCALLBACKA cb, ctx): the default device only */
static void shim_DirectSoundEnumerateA(void) {
    uint32_t cb = ARG(0), ctx = ARG(1);
    static uint32_t desc, mod;
    if (!desc) { desc = tm_gstrdup("Primary Sound Driver"); mod = tm_gstrdup(""); }
    if (cb) tm_call_guest(cb, 4, 0, desc, mod, ctx);
    RET(DS_OK, 2);
}

static const tm_shim_def ds_shims[] = {
    { "dsound.dll", "#11", shim_DirectSoundCreate8 }, { "dsound.dll", "#2", shim_DirectSoundEnumerateA },
    { "dsound.dll", "DirectSoundCreate8", shim_DirectSoundCreate8 }, { "dsound.dll", "DirectSoundEnumerateA", shim_DirectSoundEnumerateA },
    { "eax.dll", "#6", shim_DirectSoundCreate8 }, { "eax.dll", "EAXDirectSoundCreate8", shim_DirectSoundCreate8 },
};
void ac_dsound_register(void) {
#define CLS(c, name, m, n, id) c = (tm_com_class){ name, (int)(sizeof m / sizeof m[0]), m, n, id, 0, 0 }
    CLS(c_ds, "IDirectSound8", ds_m, ds_n, 0x44530000);
    CLS(c_buf, "IDirectSoundBuffer8", buf_m, buf_n, 0x44530001);
    CLS(c_3d, "IDirectSound3DBuffer8", d3_m, d3_n, 0x44530002);
    CLS(c_lst, "IDirectSound3DListener8", lst_m, lst_n, 0x44530003);
    CLS(c_ntf, "IDirectSoundNotify8", ntf_m, ntf_n, 0x44530004);
#undef CLS
    tm_register_shims(ds_shims, sizeof ds_shims / sizeof ds_shims[0]);
}
