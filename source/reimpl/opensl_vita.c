/*
 * Clean PS Vita OpenSLES replacement for LEGO Star Wars: TCS (zero libOpenSLES.a!).
 *
 * Replaces VitaSDK's buggy libOpenSLES.a (whose global avail_buffers[32] freed live
 * SFX buffers after 32 enqueues, causing crackling and permanent SFX dropout while
 * music kept playing).
 *
 * Implements all 7 symbols imported by libTTapp.so:
 *   - slCreateEngine
 *   - SL_IID_ENGINE
 *   - SL_IID_ENGINECAPABILITIES
 *   - SL_IID_ENVIRONMENTALREVERB (stub)
 *   - SL_IID_VOLUME
 *   - SL_IID_ANDROIDSIMPLEBUFFERQUEUE
 *   - SL_IID_PLAY
 *
 * Features:
 *   - Static pool of 32 simultaneous voices (zero malloc/calloc/free in audio path).
 *   - 16-entry buffer queue per voice.
 *   - PCM S16LE & U8, mono & stereo, Q16.16 fixed-point linear resampling to 44100 Hz.
 *   - Per-voice millibel volume, mute, and stereo pan with int32 clamp mixer.
 *   - Fires bqPlayerCallback OUTSIDE the lock only AFTER a buffer is fully consumed.
 *   - Dedicated sceAudioOutOutput thread (adapted from SoLoud vita_homebrew backend):
 *     double-buffered 1024 stereo samples (4096 B, 64-byte aligned), priority 64,
 *     pinned to Core 3 (SCE_KERNEL_CPU_MASK_SYSTEM) with CapUnlocker else Core 2.
 */

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>

#include <psp2/audioout.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <math.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "utils/logger.h"
#include "utils/settings.h"

extern int g_has_4th_core;

// ---------------------------------------------------------------------------
// Exported Interface IDs (unique non-null struct pointers)
// ---------------------------------------------------------------------------
static const struct SLInterfaceID_ g_iid_engine      = { .time_low = 0x00000001u };
static const struct SLInterfaceID_ g_iid_engine_caps = { .time_low = 0x00000002u };
static const struct SLInterfaceID_ g_iid_env_reverb  = { .time_low = 0x00000003u };
static const struct SLInterfaceID_ g_iid_volume      = { .time_low = 0x00000004u };
static const struct SLInterfaceID_ g_iid_play        = { .time_low = 0x00000005u };
static const struct SLInterfaceID_ g_iid_android_sbq = { .time_low = 0x00000006u };

const SLInterfaceID SL_IID_ENGINE = &g_iid_engine;
const SLInterfaceID SL_IID_ENGINECAPABILITIES = &g_iid_engine_caps;
const SLInterfaceID SL_IID_ENVIRONMENTALREVERB = &g_iid_env_reverb;
const SLInterfaceID SL_IID_VOLUME = &g_iid_volume;
const SLInterfaceID SL_IID_PLAY = &g_iid_play;
const SLInterfaceID SL_IID_ANDROIDSIMPLEBUFFERQUEUE = &g_iid_android_sbq;

// ---------------------------------------------------------------------------
// Mixer constants
// ---------------------------------------------------------------------------
#define MIX_SAMPLE_RATE   44100
#define MIX_BLOCK_SAMPLES 1024                       // 23.2 ms @ 44.1 kHz
#define MIX_CHANNELS      2
#define MIX_BLOCK_BYTES   (MIX_BLOCK_SAMPLES * MIX_CHANNELS * 2)

#define MAX_VOICES        32
#define MAX_BQ_BUFFERS    16
#define MAX_CB_BATCH      64

typedef struct {
    const uint8_t *data;
    uint32_t size_bytes;
    uint32_t num_frames;
} bq_entry_t;

typedef struct {
    // Interfaces (each holds pointer to its own vtable)
    const struct SLObjectItf_ *obj_itf;
    const struct SLPlayItf_ *play_itf;
    const struct SLVolumeItf_ *vol_itf;
    const struct SLAndroidSimpleBufferQueueItf_ *bq_itf;

    int in_use;
    SLuint32 state;       // SL_OBJECT_STATE_*
    SLuint32 play_state;  // SL_PLAYSTATE_*

    // PCM format
    uint32_t sample_rate; // Hz
    uint32_t channels;    // 1 or 2
    uint32_t bits;        // 8 or 16
    uint32_t bytes_per_frame;
    uint32_t step_q16;    // (sample_rate << 16) / MIX_SAMPLE_RATE

    // Gain / pan
    SLmillibel vol_mb;
    SLboolean mute;
    SLboolean stereo_pos_en;
    SLpermille stereo_pos;
    int32_t gain_l_q15;
    int32_t gain_r_q15;

    // Buffer queue (ring of MAX_BQ_BUFFERS)
    bq_entry_t queue[MAX_BQ_BUFFERS];
    uint32_t q_head;
    uint32_t q_count;
    uint32_t bq_index;    // monotonic completed buffer count
    uint32_t cur_pos_q16; // fixed-point frame cursor inside queue[q_head]
    uint64_t frames_played; // monotonic input frames consumed (drives GetPosition ms clock!)
    uint32_t generation;  // incremented on Clear/Destroy to guard callbacks

    // Callbacks
    slAndroidSimpleBufferQueueCallback bq_cb;
    void *bq_ctx;
    slPlayCallback play_cb;
    void *play_ctx;
    SLuint32 play_event_mask;
} vita_voice_t;

typedef struct {
    slAndroidSimpleBufferQueueCallback bq_cb;
    SLAndroidSimpleBufferQueueItf bq_caller;
    void *bq_ctx;
    slPlayCallback play_cb;
    SLPlayItf play_caller;
    void *play_ctx;
    SLuint32 play_event;
    vita_voice_t *voice;
    uint32_t gen;
} pending_cb_t;

typedef struct {
    const struct SLObjectItf_ *obj_itf;
    const struct SLEngineItf_ *eng_itf;
    int initialized;
} vita_engine_t;

typedef struct {
    const struct SLObjectItf_ *obj_itf;
    int active;
} vita_output_mix_t;

static vita_engine_t g_engine;
static vita_output_mix_t g_output_mix;
static vita_voice_t g_voices[MAX_VOICES];

static SceKernelLwMutexWork g_mix_lock;
static int g_mix_lock_inited = 0;

static atomic_int g_audio_running = ATOMIC_VAR_INIT(0);
static SceUID g_audio_tid = -1;
static int g_audio_port = -1;

// Diagnostic counters (printed every 2 s via sceClibPrintf)
static atomic_uint g_diag_enq = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_cb = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_bq_null = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_play_cb = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_gen_skip = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_drops = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_under = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_getpos_calls = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_stop_calls = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_clear_calls = ATOMIC_VAR_INIT(0);
static atomic_int g_diag_last_voice = ATOMIC_VAR_INIT(-1);
static atomic_uint g_diag_last_pos_ms = ATOMIC_VAR_INIT(0);
static atomic_uint_least64_t g_diag_last_frames = ATOMIC_VAR_INIT(0);
static atomic_uint g_diag_last_sr = ATOMIC_VAR_INIT(0);
static uint32_t g_players_created = 0;

static int16_t g_out_buf[2][MIX_BLOCK_SAMPLES * MIX_CHANNELS] __attribute__((aligned(64)));
static int32_t g_accum[MIX_BLOCK_SAMPLES * MIX_CHANNELS];

// Forward declarations of vtables
static const struct SLObjectItf_ g_engine_obj_vtbl;
static const struct SLEngineItf_ g_engine_vtbl;
static const struct SLObjectItf_ g_mix_obj_vtbl;
static const struct SLObjectItf_ g_voice_obj_vtbl;
static const struct SLPlayItf_ g_play_vtbl;
static const struct SLVolumeItf_ g_vol_vtbl;
static const struct SLAndroidSimpleBufferQueueItf_ g_bq_vtbl;

static inline void mix_lock(void) {
    if (g_mix_lock_inited) sceKernelLockLwMutex(&g_mix_lock, 1, NULL);
}

static inline void mix_unlock(void) {
    if (g_mix_lock_inited) sceKernelUnlockLwMutex(&g_mix_lock, 1);
}

static void update_voice_gains(vita_voice_t *v) {
    if (v->mute || v->vol_mb <= SL_MILLIBEL_MIN) {
        v->gain_l_q15 = 0;
        v->gain_r_q15 = 0;
        return;
    }

    float lin = powf(10.0f, (float)v->vol_mb / 2000.0f);
    if (lin > 1.0f) lin = 1.0f;
    if (lin < 0.0f) lin = 0.0f;

    float gl = lin;
    float gr = lin;
    if (v->stereo_pos_en) {
        float pan = (float)v->stereo_pos / 1000.0f; // [-1..1]
        if (pan < -1.0f) pan = -1.0f;
        if (pan > 1.0f) pan = 1.0f;
        if (pan > 0.0f) gl *= (1.0f - pan);
        else if (pan < 0.0f) gr *= (1.0f + pan);
    }

    v->gain_l_q15 = (int32_t)(gl * 32767.0f);
    v->gain_r_q15 = (int32_t)(gr * 32767.0f);
}

static inline void read_frame_s16(const vita_voice_t *v, const bq_entry_t *e, uint32_t frame,
                                  int32_t *out_l, int32_t *out_r) {
    if (frame >= e->num_frames) frame = e->num_frames - 1;
    if (v->bits == 8) {
        if (v->channels == 1) {
            int32_t s = ((int32_t)e->data[frame] - 128) << 8;
            *out_l = s;
            *out_r = s;
        } else {
            const uint8_t *p = e->data + frame * 2;
            *out_l = ((int32_t)p[0] - 128) << 8;
            *out_r = ((int32_t)p[1] - 128) << 8;
        }
    } else {
        const int16_t *p = (const int16_t *)(e->data + frame * v->bytes_per_frame);
        if (v->channels == 1) {
            *out_l = p[0];
            *out_r = p[0];
        } else {
            *out_l = p[0];
            *out_r = p[1];
        }
    }
}

static int vita_mixer_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    int buf_id = 0;
    pending_cb_t callbacks[MAX_CB_BATCH];
    uint64_t last_diag_us = sceKernelGetProcessTimeWide();

    while (atomic_load_explicit(&g_audio_running, memory_order_acquire)) {
        memset(g_accum, 0, sizeof(g_accum));
        int cb_count = 0;
        int active_voices = 0;

        mix_lock();
        for (int vi = 0; vi < MAX_VOICES; ++vi) {
            vita_voice_t *v = &g_voices[vi];
            if (!v->in_use || v->play_state != SL_PLAYSTATE_PLAYING) {
                continue;
            }
            if (v->q_count == 0) {
                atomic_fetch_add_explicit(&g_diag_under, 1, memory_order_relaxed);
                continue;
            }
            active_voices++;

            uint32_t out_i = 0;
            while (out_i < MIX_BLOCK_SAMPLES && v->q_count > 0) {
                const bq_entry_t *e = &v->queue[v->q_head];
                if (!e->data || e->num_frames == 0) {
                    v->q_head = (v->q_head + 1) % MAX_BQ_BUFFERS;
                    v->q_count--;
                    v->cur_pos_q16 = 0;
                    v->bq_index++;
                    if (cb_count < MAX_CB_BATCH) {
                        if (v->bq_cb) {
                            callbacks[cb_count++] = (pending_cb_t){
                                .bq_cb = v->bq_cb, .bq_caller = &v->bq_itf, .bq_ctx = v->bq_ctx,
                                .voice = v, .gen = v->generation
                            };
                        } else {
                            atomic_fetch_add_explicit(&g_diag_bq_null, 1, memory_order_relaxed);
                        }
                        if (v->q_count == 0 && v->play_cb && (v->play_event_mask & SL_PLAYEVENT_HEADATEND)) {
                            callbacks[cb_count++] = (pending_cb_t){
                                .play_cb = v->play_cb, .play_caller = &v->play_itf, .play_ctx = v->play_ctx,
                                .play_event = SL_PLAYEVENT_HEADATEND, .voice = v, .gen = v->generation
                            };
                        }
                    }
                    continue;
                }

                uint32_t step = v->step_q16;
                uint32_t pos = v->cur_pos_q16;
                uint32_t nframes = e->num_frames;
                int32_t gl = v->gain_l_q15;
                int32_t gr = v->gain_r_q15;

                // Fast path for native 44100 Hz stereo S16LE (music & native SFX)
                if (step == (1u << 16) && v->bits == 16 && v->channels == 2) {
                    uint32_t cur_frame = pos >> 16;
                    uint32_t rem_in = nframes - cur_frame;
                    uint32_t rem_out = MIX_BLOCK_SAMPLES - out_i;
                    uint32_t n = (rem_in < rem_out) ? rem_in : rem_out;
                    const int16_t *src = (const int16_t *)(e->data + cur_frame * 4);
                    int32_t *dst = g_accum + out_i * 2;
                    for (uint32_t k = 0; k < n; ++k) {
                        dst[k * 2]     += (src[k * 2] * gl) >> 15;
                        dst[k * 2 + 1] += (src[k * 2 + 1] * gr) >> 15;
                    }
                    out_i += n;
                    pos = (cur_frame + n) << 16;
                    v->frames_played += n;
                } else {
                    uint32_t start_f = pos >> 16;
                    while (out_i < MIX_BLOCK_SAMPLES) {
                        uint32_t f0 = pos >> 16;
                        if (f0 >= nframes) {
                            break;
                        }
                        if (gl != 0 || gr != 0) {
                            int32_t l0, r0, l1, r1;
                            read_frame_s16(v, e, f0, &l0, &r0);
                            uint32_t frac = pos & 0xFFFFu;
                            if (frac != 0 && (f0 + 1) < nframes) {
                                read_frame_s16(v, e, f0 + 1, &l1, &r1);
                                l0 += (int32_t)(((int64_t)(l1 - l0) * frac) >> 16);
                                r0 += (int32_t)(((int64_t)(r1 - r0) * frac) >> 16);
                            }
                            g_accum[out_i * 2]     += (l0 * gl) >> 15;
                            g_accum[out_i * 2 + 1] += (r0 * gr) >> 15;
                        }
                        pos += step;
                        out_i++;
                    }
                    uint32_t end_f = pos >> 16;
                    if (end_f > nframes) end_f = nframes;
                    if (end_f > start_f) v->frames_played += (end_f - start_f);
                }

                if ((pos >> 16) >= nframes) {
                    v->q_head = (v->q_head + 1) % MAX_BQ_BUFFERS;
                    v->q_count--;
                    v->cur_pos_q16 = 0;
                    v->bq_index++;
                    if (cb_count < MAX_CB_BATCH) {
                        if (v->bq_cb) {
                            callbacks[cb_count++] = (pending_cb_t){
                                .bq_cb = v->bq_cb, .bq_caller = &v->bq_itf, .bq_ctx = v->bq_ctx,
                                .voice = v, .gen = v->generation
                            };
                        } else {
                            atomic_fetch_add_explicit(&g_diag_bq_null, 1, memory_order_relaxed);
                        }
                        if (v->q_count == 0 && v->play_cb && (v->play_event_mask & SL_PLAYEVENT_HEADATEND)) {
                            callbacks[cb_count++] = (pending_cb_t){
                                .play_cb = v->play_cb, .play_caller = &v->play_itf, .play_ctx = v->play_ctx,
                                .play_event = SL_PLAYEVENT_HEADATEND, .voice = v, .gen = v->generation
                            };
                        }
                    }
                } else {
                    v->cur_pos_q16 = pos;
                }
            }
        }
        mix_unlock();

        // Clamp int32 accumulator to S16LE
        int16_t *out = g_out_buf[buf_id];
        for (int i = 0; i < MIX_BLOCK_SAMPLES * MIX_CHANNELS; ++i) {
            int32_t s = g_accum[i];
            if (s > 32767) s = 32767;
            else if (s < -32768) s = -32768;
            out[i] = (int16_t)s;
        }

        // Fire completed buffer / play callbacks OUTSIDE the mixer lock (guarded by generation)
        for (int i = 0; i < cb_count; ++i) {
            pending_cb_t *c = &callbacks[i];
            int valid = 0;
            mix_lock();
            valid = (c->voice->in_use && c->voice->generation == c->gen);
            mix_unlock();
            if (!valid) {
                atomic_fetch_add_explicit(&g_diag_gen_skip, 1, memory_order_relaxed);
                continue;
            }
            if (c->bq_cb) {
                atomic_fetch_add_explicit(&g_diag_cb, 1, memory_order_relaxed);
                c->bq_cb(c->bq_caller, c->bq_ctx);
            } else if (c->play_cb) {
                atomic_fetch_add_explicit(&g_diag_play_cb, 1, memory_order_relaxed);
                c->play_cb(c->play_caller, c->play_ctx, c->play_event);
            }
        }

        uint64_t now_us = sceKernelGetProcessTimeWide();
        if (now_us - last_diag_us >= 2000000ULL) {
            uint32_t enq  = atomic_exchange_explicit(&g_diag_enq, 0, memory_order_relaxed);
            uint32_t cbs  = atomic_exchange_explicit(&g_diag_cb, 0, memory_order_relaxed);
            uint32_t bqn  = atomic_exchange_explicit(&g_diag_bq_null, 0, memory_order_relaxed);
            uint32_t pcb  = atomic_exchange_explicit(&g_diag_play_cb, 0, memory_order_relaxed);
            uint32_t gsk  = atomic_exchange_explicit(&g_diag_gen_skip, 0, memory_order_relaxed);
            uint32_t drp  = atomic_exchange_explicit(&g_diag_drops, 0, memory_order_relaxed);
            uint32_t und  = atomic_exchange_explicit(&g_diag_under, 0, memory_order_relaxed);
            uint32_t gp_calls = atomic_exchange_explicit(&g_diag_getpos_calls, 0, memory_order_relaxed);
            uint32_t stops    = atomic_exchange_explicit(&g_diag_stop_calls, 0, memory_order_relaxed);
            uint32_t clears   = atomic_exchange_explicit(&g_diag_clear_calls, 0, memory_order_relaxed);
            int last_v        = atomic_load_explicit(&g_diag_last_voice, memory_order_relaxed);
            uint32_t last_ms  = atomic_load_explicit(&g_diag_last_pos_ms, memory_order_relaxed);
            uint64_t last_fp  = atomic_load_explicit(&g_diag_last_frames, memory_order_relaxed);
            uint32_t last_sr  = atomic_load_explicit(&g_diag_last_sr, memory_order_relaxed);
            if (setting_debugLogs && (active_voices > 0 || enq > 0 || cbs > 0 || pcb > 0 || drp > 0)) {
                sceClibPrintf("[audio_diag] active=%d/%d enqueues=%u callbacks=%u bq_null=%u play_cb=%u gen_skip=%u drops=%u under=%u\n",
                              active_voices, MAX_VOICES, enq, cbs, bqn, pcb, gsk, drp, und);
#if 0
                sceClibPrintf("[audio_pos] v=%d getpos=%u ms=%u fp=%llu sr=%u stop=%u clear=%u\n",
                              last_v, gp_calls, last_ms, (unsigned long long)last_fp, last_sr, stops, clears);
#else
                (void)gp_calls; (void)stops; (void)clears;
                (void)last_v; (void)last_ms; (void)last_fp; (void)last_sr;
#endif
            }
            last_diag_us = now_us;
        }

        if (g_audio_port >= 0) {
            sceAudioOutOutput(g_audio_port, out);
        } else {
            sceKernelDelayThread(23000);
        }
        buf_id ^= 1;
    }

    if (g_audio_port >= 0) {
        memset(g_out_buf[buf_id], 0, MIX_BLOCK_BYTES);
        sceAudioOutOutput(g_audio_port, g_out_buf[buf_id]);
    }
    return 0;
}

static void start_mixer_if_needed(void) {
    if (atomic_load_explicit(&g_audio_running, memory_order_acquire)) {
        return;
    }

    if (!g_mix_lock_inited) {
        sceKernelCreateLwMutex(&g_mix_lock, "osl_mix_lock", 0, 0, NULL);
        g_mix_lock_inited = 1;
    }

    g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, MIX_BLOCK_SAMPLES,
                                       MIX_SAMPLE_RATE, SCE_AUDIO_OUT_MODE_STEREO);
    if (g_audio_port < 0) {
        l_error("[opensl] sceAudioOutOpenPort failed: 0x%08x", g_audio_port);
        return;
    }

    int vols[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(g_audio_port, SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH, vols);

    atomic_store_explicit(&g_audio_running, 1, memory_order_release);

    SceInt32 mask = g_has_4th_core ? SCE_KERNEL_CPU_MASK_SYSTEM : SCE_KERNEL_CPU_MASK_USER_2;
    g_audio_tid = sceKernelCreateThread("lswtcs_mixer", vita_mixer_thread, 64, 0x20000, 0, mask, NULL);
    if (g_audio_tid < 0) {
        mask = SCE_KERNEL_CPU_MASK_USER_2;
        g_audio_tid = sceKernelCreateThread("lswtcs_mixer", vita_mixer_thread, 64, 0x20000, 0, mask, NULL);
    }
    if (g_audio_tid < 0) {
        l_error("[opensl] sceKernelCreateThread failed: 0x%08x", g_audio_tid);
        atomic_store_explicit(&g_audio_running, 0, memory_order_release);
        sceAudioOutReleasePort(g_audio_port);
        g_audio_port = -1;
        return;
    }

    sceKernelStartThread(g_audio_tid, 0, NULL);
    l_success("[opensl] Native Vita mixer started (%d Hz stereo, %d samples, %d voices, core=%s, prio=64).",
              MIX_SAMPLE_RATE, MIX_BLOCK_SAMPLES, MAX_VOICES,
              (mask == (SceInt32)SCE_KERNEL_CPU_MASK_SYSTEM) ? "3 (CapUnlocker)" : "2");
}

// ---------------------------------------------------------------------------
// SLPlayItf
// ---------------------------------------------------------------------------
static inline vita_voice_t *voice_from_play(SLPlayItf self) {
    return (vita_voice_t *)((uintptr_t)self - offsetof(vita_voice_t, play_itf));
}

static SLresult play_SetPlayState(SLPlayItf self, SLuint32 state) {
    vita_voice_t *v = voice_from_play(self);
    mix_lock();
    v->play_state = state;
    if (state == SL_PLAYSTATE_STOPPED) {
        v->cur_pos_q16 = 0;
        v->frames_played = 0;
        atomic_fetch_add_explicit(&g_diag_stop_calls, 1, memory_order_relaxed);
    }
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult play_GetPlayState(SLPlayItf self, SLuint32 *pState) {
    if (!pState) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_play(self);
    *pState = v->play_state;
    return SL_RESULT_SUCCESS;
}

static SLresult play_GetDuration(SLPlayItf self, SLmillisecond *pMsec) {
    if (!pMsec) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_play(self);
    mix_lock();
    uint64_t total_frames = v->frames_played;
    for (uint32_t i = 0; i < v->q_count; ++i) {
        uint32_t idx = (v->q_head + i) % MAX_BQ_BUFFERS;
        uint32_t nf = v->queue[idx].num_frames;
        if (i == 0) {
            uint32_t cur = v->cur_pos_q16 >> 16;
            if (cur < nf) total_frames += (nf - cur);
        } else {
            total_frames += nf;
        }
    }
    uint32_t sr = v->sample_rate ? v->sample_rate : MIX_SAMPLE_RATE;
    mix_unlock();
    *pMsec = total_frames ? (SLmillisecond)((total_frames * 1000ULL) / sr) : SL_TIME_UNKNOWN;
    return SL_RESULT_SUCCESS;
}

static SLresult play_GetPosition(SLPlayItf self, SLmillisecond *pMsec) {
    if (!pMsec) return SL_RESULT_PARAMETER_INVALID;
    atomic_fetch_add_explicit(&g_diag_getpos_calls, 1, memory_order_relaxed);
    vita_voice_t *v = voice_from_play(self);
    mix_lock();
    uint64_t fp = v->frames_played;
    uint32_t sr = v->sample_rate ? v->sample_rate : MIX_SAMPLE_RATE;
    int in_use = v->in_use;
    mix_unlock();
    SLmillisecond ms = (SLmillisecond)((fp * 1000ULL) / sr);
    *pMsec = ms;
    int vi = (int)(v - g_voices);
    uint32_t prev_sr = atomic_load_explicit(&g_diag_last_sr, memory_order_relaxed);
    if (in_use && (sr >= prev_sr || (vi == 0 && prev_sr == 0))) {
        atomic_store_explicit(&g_diag_last_voice, vi, memory_order_relaxed);
        atomic_store_explicit(&g_diag_last_pos_ms, (uint32_t)ms, memory_order_relaxed);
        atomic_store_explicit(&g_diag_last_frames, fp, memory_order_relaxed);
        atomic_store_explicit(&g_diag_last_sr, sr, memory_order_relaxed);
    }
    return SL_RESULT_SUCCESS;
}

static SLresult play_RegisterCallback(SLPlayItf self, slPlayCallback cb, void *ctx) {
    vita_voice_t *v = voice_from_play(self);
    mix_lock();
    v->play_cb = cb;
    v->play_ctx = ctx;
    mix_unlock();
#ifdef AUDIO_VERBOSE_LOG
    sceClibPrintf("[audio_diag] play_RegisterCallback voice=%d cb=%p ctx=%p\n",
                  (int)(v - g_voices), (void *)cb, ctx);
#endif
    return SL_RESULT_SUCCESS;
}

static SLresult play_SetCallbackEventsMask(SLPlayItf self, SLuint32 flags) {
    vita_voice_t *v = voice_from_play(self);
    v->play_event_mask = flags;
#ifdef AUDIO_VERBOSE_LOG
    sceClibPrintf("[audio_diag] play_SetCallbackEventsMask voice=%d flags=0x%x\n",
                  (int)(v - g_voices), flags);
#endif
    return SL_RESULT_SUCCESS;
}

static SLresult play_GetCallbackEventsMask(SLPlayItf self, SLuint32 *pFlags) {
    if (!pFlags) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_play(self);
    *pFlags = v->play_event_mask;
    return SL_RESULT_SUCCESS;
}

static SLresult play_SetMarkerPosition(SLPlayItf self, SLmillisecond mSec) {
    (void)self; (void)mSec;
    return SL_RESULT_SUCCESS;
}

static SLresult play_ClearMarkerPosition(SLPlayItf self) {
    (void)self;
    return SL_RESULT_SUCCESS;
}

static SLresult play_GetMarkerPosition(SLPlayItf self, SLmillisecond *pMsec) {
    (void)self;
    if (pMsec) *pMsec = 0;
    return SL_RESULT_SUCCESS;
}

static SLresult play_SetPositionUpdatePeriod(SLPlayItf self, SLmillisecond mSec) {
    (void)self; (void)mSec;
    return SL_RESULT_SUCCESS;
}

static SLresult play_GetPositionUpdatePeriod(SLPlayItf self, SLmillisecond *pMsec) {
    (void)self;
    if (pMsec) *pMsec = 0;
    return SL_RESULT_SUCCESS;
}

static const struct SLPlayItf_ g_play_vtbl = {
    play_SetPlayState,
    play_GetPlayState,
    play_GetDuration,
    play_GetPosition,
    play_RegisterCallback,
    play_SetCallbackEventsMask,
    play_GetCallbackEventsMask,
    play_SetMarkerPosition,
    play_ClearMarkerPosition,
    play_GetMarkerPosition,
    play_SetPositionUpdatePeriod,
    play_GetPositionUpdatePeriod
};

// ---------------------------------------------------------------------------
// SLVolumeItf
// ---------------------------------------------------------------------------
static inline vita_voice_t *voice_from_vol(SLVolumeItf self) {
    return (vita_voice_t *)((uintptr_t)self - offsetof(vita_voice_t, vol_itf));
}

static SLresult vol_SetVolumeLevel(SLVolumeItf self, SLmillibel level) {
    vita_voice_t *v = voice_from_vol(self);
    mix_lock();
    v->vol_mb = level;
    update_voice_gains(v);
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult vol_GetVolumeLevel(SLVolumeItf self, SLmillibel *pLevel) {
    if (!pLevel) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_vol(self);
    *pLevel = v->vol_mb;
    return SL_RESULT_SUCCESS;
}

static SLresult vol_GetMaxVolumeLevel(SLVolumeItf self, SLmillibel *pMaxLevel) {
    (void)self;
    if (!pMaxLevel) return SL_RESULT_PARAMETER_INVALID;
    *pMaxLevel = 0;
    return SL_RESULT_SUCCESS;
}

static SLresult vol_SetMute(SLVolumeItf self, SLboolean mute) {
    vita_voice_t *v = voice_from_vol(self);
    mix_lock();
    v->mute = mute;
    update_voice_gains(v);
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult vol_GetMute(SLVolumeItf self, SLboolean *pMute) {
    if (!pMute) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_vol(self);
    *pMute = v->mute;
    return SL_RESULT_SUCCESS;
}

static SLresult vol_EnableStereoPosition(SLVolumeItf self, SLboolean enable) {
    vita_voice_t *v = voice_from_vol(self);
    mix_lock();
    v->stereo_pos_en = enable;
    update_voice_gains(v);
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult vol_IsEnabledStereoPosition(SLVolumeItf self, SLboolean *pEnable) {
    if (!pEnable) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_vol(self);
    *pEnable = v->stereo_pos_en;
    return SL_RESULT_SUCCESS;
}

static SLresult vol_SetStereoPosition(SLVolumeItf self, SLpermille pos) {
    vita_voice_t *v = voice_from_vol(self);
    mix_lock();
    v->stereo_pos = pos;
    update_voice_gains(v);
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult vol_GetStereoPosition(SLVolumeItf self, SLpermille *pPos) {
    if (!pPos) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_vol(self);
    *pPos = v->stereo_pos;
    return SL_RESULT_SUCCESS;
}

static const struct SLVolumeItf_ g_vol_vtbl = {
    vol_SetVolumeLevel,
    vol_GetVolumeLevel,
    vol_GetMaxVolumeLevel,
    vol_SetMute,
    vol_GetMute,
    vol_EnableStereoPosition,
    vol_IsEnabledStereoPosition,
    vol_SetStereoPosition,
    vol_GetStereoPosition
};

// ---------------------------------------------------------------------------
// SLAndroidSimpleBufferQueueItf
// ---------------------------------------------------------------------------
static inline vita_voice_t *voice_from_bq(SLAndroidSimpleBufferQueueItf self) {
    return (vita_voice_t *)((uintptr_t)self - offsetof(vita_voice_t, bq_itf));
}

static SLresult bq_Enqueue(SLAndroidSimpleBufferQueueItf self, const void *pBuffer, SLuint32 size) {
    if (!pBuffer || size == 0) {
        return SL_RESULT_PARAMETER_INVALID;
    }

    vita_voice_t *v = voice_from_bq(self);
    mix_lock();
    if (!v->in_use) {
        mix_unlock();
        return SL_RESULT_CONTROL_LOST;
    }
    if (v->q_count >= MAX_BQ_BUFFERS) {
        mix_unlock();
        atomic_fetch_add_explicit(&g_diag_drops, 1, memory_order_relaxed);
        return SL_RESULT_BUFFER_INSUFFICIENT;
    }

    uint32_t tail = (v->q_head + v->q_count) % MAX_BQ_BUFFERS;
    v->queue[tail].data = (const uint8_t *)pBuffer;
    v->queue[tail].size_bytes = size;
    v->queue[tail].num_frames = v->bytes_per_frame ? (size / v->bytes_per_frame) : 0;
    v->q_count++;
    mix_unlock();
    atomic_fetch_add_explicit(&g_diag_enq, 1, memory_order_relaxed);
    return SL_RESULT_SUCCESS;
}

static SLresult bq_Clear(SLAndroidSimpleBufferQueueItf self) {
    vita_voice_t *v = voice_from_bq(self);
    atomic_fetch_add_explicit(&g_diag_clear_calls, 1, memory_order_relaxed);
    mix_lock();
    v->q_head = 0;
    v->q_count = 0;
    v->cur_pos_q16 = 0;
    v->frames_played = 0;
    v->generation++; // invalidate any in-flight callbacks for cleared buffers
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult bq_GetState(SLAndroidSimpleBufferQueueItf self, SLAndroidSimpleBufferQueueState *pState) {
    if (!pState) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_bq(self);
    mix_lock();
    pState->count = v->q_count;
    pState->index = v->bq_index;
    mix_unlock();
    return SL_RESULT_SUCCESS;
}

static SLresult bq_RegisterCallback(SLAndroidSimpleBufferQueueItf self,
                                    slAndroidSimpleBufferQueueCallback cb, void *ctx) {
    vita_voice_t *v = voice_from_bq(self);
    mix_lock();
    v->bq_cb = cb;
    v->bq_ctx = ctx;
    mix_unlock();
#ifdef AUDIO_VERBOSE_LOG
    sceClibPrintf("[audio_diag] bq_RegisterCallback voice=%d cb=%p ctx=%p\n",
                  (int)(v - g_voices), (void *)cb, ctx);
#endif
    return SL_RESULT_SUCCESS;
}

static const struct SLAndroidSimpleBufferQueueItf_ g_bq_vtbl = {
    bq_Enqueue,
    bq_Clear,
    bq_GetState,
    bq_RegisterCallback
};

// ---------------------------------------------------------------------------
// Voice SLObjectItf
// ---------------------------------------------------------------------------
static inline vita_voice_t *voice_from_obj(SLObjectItf self) {
    return (vita_voice_t *)self;
}

static SLresult voice_Realize(SLObjectItf self, SLboolean async) {
    (void)async;
    voice_from_obj(self)->state = SL_OBJECT_STATE_REALIZED;
    return SL_RESULT_SUCCESS;
}

static SLresult voice_Resume(SLObjectItf self, SLboolean async) {
    (void)self; (void)async;
    return SL_RESULT_SUCCESS;
}

static SLresult voice_GetState(SLObjectItf self, SLuint32 *pState) {
    if (!pState) return SL_RESULT_PARAMETER_INVALID;
    *pState = voice_from_obj(self)->state;
    return SL_RESULT_SUCCESS;
}

static SLresult voice_GetInterface(SLObjectItf self, const SLInterfaceID iid, void *pInterface) {
    if (!pInterface) return SL_RESULT_PARAMETER_INVALID;
    vita_voice_t *v = voice_from_obj(self);
    if (iid == SL_IID_PLAY) {
        *(SLPlayItf *)pInterface = &v->play_itf;
        return SL_RESULT_SUCCESS;
    }
    if (iid == SL_IID_VOLUME) {
        *(SLVolumeItf *)pInterface = &v->vol_itf;
        return SL_RESULT_SUCCESS;
    }
    if (iid == SL_IID_ANDROIDSIMPLEBUFFERQUEUE) {
        *(SLAndroidSimpleBufferQueueItf *)pInterface = &v->bq_itf;
        return SL_RESULT_SUCCESS;
    }
    return SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult voice_RegisterCallback(SLObjectItf self, slObjectCallback cb, void *ctx) {
    (void)self; (void)cb; (void)ctx;
    return SL_RESULT_SUCCESS;
}

static void voice_AbortAsyncOperation(SLObjectItf self) {
    (void)self;
}

static void voice_Destroy(SLObjectItf self) {
    vita_voice_t *v = voice_from_obj(self);
    mix_lock();
    v->generation++;
    v->play_state = SL_PLAYSTATE_STOPPED;
    v->q_head = 0;
    v->q_count = 0;
    v->cur_pos_q16 = 0;
    v->bq_cb = NULL;
    v->bq_ctx = NULL;
    v->play_cb = NULL;
    v->play_ctx = NULL;
    v->state = SL_OBJECT_STATE_UNREALIZED;
    v->in_use = 0;
    mix_unlock();
}

static SLresult voice_SetPriority(SLObjectItf self, SLint32 prio, SLboolean preempt) {
    (void)self; (void)prio; (void)preempt;
    return SL_RESULT_SUCCESS;
}

static SLresult voice_GetPriority(SLObjectItf self, SLint32 *pPrio, SLboolean *pPreempt) {
    (void)self;
    if (pPrio) *pPrio = SL_PRIORITY_NORMAL;
    if (pPreempt) *pPreempt = SL_BOOLEAN_FALSE;
    return SL_RESULT_SUCCESS;
}

static SLresult voice_SetLossOfControlInterfaces(SLObjectItf self, SLint16 n, SLInterfaceID *iids, SLboolean en) {
    (void)self; (void)n; (void)iids; (void)en;
    return SL_RESULT_SUCCESS;
}

static const struct SLObjectItf_ g_voice_obj_vtbl = {
    voice_Realize,
    voice_Resume,
    voice_GetState,
    voice_GetInterface,
    voice_RegisterCallback,
    voice_AbortAsyncOperation,
    voice_Destroy,
    voice_SetPriority,
    voice_GetPriority,
    voice_SetLossOfControlInterfaces
};

// ---------------------------------------------------------------------------
// OutputMix SLObjectItf (stub)
// ---------------------------------------------------------------------------
static SLresult mix_Realize(SLObjectItf self, SLboolean async) {
    (void)self; (void)async;
    return SL_RESULT_SUCCESS;
}

static SLresult mix_Resume(SLObjectItf self, SLboolean async) {
    (void)self; (void)async;
    return SL_RESULT_SUCCESS;
}

static SLresult mix_GetState(SLObjectItf self, SLuint32 *pState) {
    (void)self;
    if (pState) *pState = SL_OBJECT_STATE_REALIZED;
    return SL_RESULT_SUCCESS;
}

static SLresult mix_GetInterface(SLObjectItf self, const SLInterfaceID iid, void *pInterface) {
    (void)self; (void)iid; (void)pInterface;
    return SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult mix_RegisterCallback(SLObjectItf self, slObjectCallback cb, void *ctx) {
    (void)self; (void)cb; (void)ctx;
    return SL_RESULT_SUCCESS;
}

static void mix_AbortAsyncOperation(SLObjectItf self) {
    (void)self;
}

static void mix_Destroy(SLObjectItf self) {
    (void)self;
    g_output_mix.active = 0;
}

static SLresult mix_SetPriority(SLObjectItf self, SLint32 prio, SLboolean preempt) {
    (void)self; (void)prio; (void)preempt;
    return SL_RESULT_SUCCESS;
}

static SLresult mix_GetPriority(SLObjectItf self, SLint32 *pPrio, SLboolean *pPreempt) {
    (void)self;
    if (pPrio) *pPrio = SL_PRIORITY_NORMAL;
    if (pPreempt) *pPreempt = SL_BOOLEAN_FALSE;
    return SL_RESULT_SUCCESS;
}

static SLresult mix_SetLossOfControlInterfaces(SLObjectItf self, SLint16 n, SLInterfaceID *iids, SLboolean en) {
    (void)self; (void)n; (void)iids; (void)en;
    return SL_RESULT_SUCCESS;
}

static const struct SLObjectItf_ g_mix_obj_vtbl = {
    mix_Realize,
    mix_Resume,
    mix_GetState,
    mix_GetInterface,
    mix_RegisterCallback,
    mix_AbortAsyncOperation,
    mix_Destroy,
    mix_SetPriority,
    mix_GetPriority,
    mix_SetLossOfControlInterfaces
};

// ---------------------------------------------------------------------------
// SLEngineItf
// ---------------------------------------------------------------------------
static SLresult eng_Unsupported(void) {
    return SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult eng_CreateAudioPlayer(SLEngineItf self, SLObjectItf *pPlayer,
                                      SLDataSource *pAudioSrc, SLDataSink *pAudioSnk,
                                      SLuint32 numInterfaces, const SLInterfaceID *pInterfaceIds,
                                      const SLboolean *pInterfaceRequired) {
    (void)self; (void)pAudioSnk; (void)numInterfaces; (void)pInterfaceIds; (void)pInterfaceRequired;
    if (!pPlayer || !pAudioSrc || !pAudioSrc->pFormat) {
        return SL_RESULT_PARAMETER_INVALID;
    }

    start_mixer_if_needed();

    uint32_t sample_rate = MIX_SAMPLE_RATE;
    uint32_t channels = 2;
    uint32_t bits = 16;

    const SLDataFormat_PCM *pcm = (const SLDataFormat_PCM *)pAudioSrc->pFormat;
    if (pcm->formatType == SL_DATAFORMAT_PCM) {
        if (pcm->samplesPerSec > 0) sample_rate = pcm->samplesPerSec / 1000u;
        if (pcm->numChannels == 1 || pcm->numChannels == 2) channels = pcm->numChannels;
        if (pcm->bitsPerSample == 8 || pcm->bitsPerSample == 16) bits = pcm->bitsPerSample;
    }

    mix_lock();
    vita_voice_t *v = NULL;
    for (int i = 0; i < MAX_VOICES; ++i) {
        if (!g_voices[i].in_use) {
            v = &g_voices[i];
            break;
        }
    }
    if (!v) {
        mix_unlock();
        l_warn("[opensl] No free voices (MAX_VOICES=%d).", MAX_VOICES);
        return SL_RESULT_RESOURCE_ERROR;
    }

    uint32_t prev_gen = v->generation;
    memset(v, 0, sizeof(*v));
    v->obj_itf = &g_voice_obj_vtbl;
    v->play_itf = &g_play_vtbl;
    v->vol_itf = &g_vol_vtbl;
    v->bq_itf = &g_bq_vtbl;
    v->in_use = 1;
    v->state = SL_OBJECT_STATE_UNREALIZED;
    v->play_state = SL_PLAYSTATE_STOPPED;
    v->generation = prev_gen + 1;
    v->sample_rate = sample_rate ? sample_rate : MIX_SAMPLE_RATE;
    v->channels = channels;
    v->bits = bits;
    v->bytes_per_frame = channels * (bits / 8);
    v->step_q16 = (uint32_t)(((uint64_t)v->sample_rate << 16) / MIX_SAMPLE_RATE);
    if (v->step_q16 == 0) v->step_q16 = (1u << 16);
    v->vol_mb = 0; // 0 dB
    v->mute = SL_BOOLEAN_FALSE;
    v->stereo_pos_en = SL_BOOLEAN_FALSE;
    v->stereo_pos = 0;
    update_voice_gains(v);
    mix_unlock();

#ifdef AUDIO_VERBOSE_LOG
    uint32_t pnum = ++g_players_created;
    sceClibPrintf("[audio_diag] CreateAudioPlayer #%u: rate=%u Hz ch=%u bits=%u step_q16=0x%x\n",
                  pnum, v->sample_rate, v->channels, v->bits, v->step_q16);
#else
    (void)g_players_created;
#endif
    *pPlayer = &v->obj_itf;
    return SL_RESULT_SUCCESS;
}

static SLresult eng_CreateOutputMix(SLEngineItf self, SLObjectItf *pMix,
                                    SLuint32 numInterfaces, const SLInterfaceID *pInterfaceIds,
                                    const SLboolean *pInterfaceRequired) {
    (void)self; (void)numInterfaces; (void)pInterfaceIds; (void)pInterfaceRequired;
    if (!pMix) return SL_RESULT_PARAMETER_INVALID;
    g_output_mix.obj_itf = &g_mix_obj_vtbl;
    g_output_mix.active = 1;
    *pMix = &g_output_mix.obj_itf;
    start_mixer_if_needed();
    return SL_RESULT_SUCCESS;
}

static SLresult eng_QueryNumSupportedInterfaces(SLEngineItf self, SLuint32 objectID, SLuint32 *pNum) {
    (void)self; (void)objectID;
    if (pNum) *pNum = 0;
    return SL_RESULT_SUCCESS;
}

static const struct SLEngineItf_ g_engine_vtbl = {
    (void *)eng_Unsupported,         // CreateLEDDevice
    (void *)eng_Unsupported,         // CreateVibraDevice
    eng_CreateAudioPlayer,           // CreateAudioPlayer
    (void *)eng_Unsupported,         // CreateAudioRecorder
    (void *)eng_Unsupported,         // CreateMidiPlayer
    (void *)eng_Unsupported,         // CreateListener
    (void *)eng_Unsupported,         // Create3DGroup
    eng_CreateOutputMix,             // CreateOutputMix
    (void *)eng_Unsupported,         // CreateMetadataExtractor
    (void *)eng_Unsupported,         // CreateExtensionObject
    eng_QueryNumSupportedInterfaces, // QueryNumSupportedInterfaces
    (void *)eng_Unsupported,         // QuerySupportedInterfaces
    (void *)eng_Unsupported          // QueryExtension
};

// ---------------------------------------------------------------------------
// Engine SLObjectItf
// ---------------------------------------------------------------------------
static SLresult eng_obj_Realize(SLObjectItf self, SLboolean async) {
    (void)self; (void)async;
    return SL_RESULT_SUCCESS;
}

static SLresult eng_obj_Resume(SLObjectItf self, SLboolean async) {
    (void)self; (void)async;
    return SL_RESULT_SUCCESS;
}

static SLresult eng_obj_GetState(SLObjectItf self, SLuint32 *pState) {
    (void)self;
    if (pState) *pState = SL_OBJECT_STATE_REALIZED;
    return SL_RESULT_SUCCESS;
}

static SLresult eng_obj_GetInterface(SLObjectItf self, const SLInterfaceID iid, void *pInterface) {
    (void)self;
    if (!pInterface) return SL_RESULT_PARAMETER_INVALID;
    if (iid == SL_IID_ENGINE) {
        *(SLEngineItf *)pInterface = &g_engine.eng_itf;
        return SL_RESULT_SUCCESS;
    }
    return SL_RESULT_FEATURE_UNSUPPORTED;
}

static SLresult eng_obj_RegisterCallback(SLObjectItf self, slObjectCallback cb, void *ctx) {
    (void)self; (void)cb; (void)ctx;
    return SL_RESULT_SUCCESS;
}

static void eng_obj_AbortAsyncOperation(SLObjectItf self) {
    (void)self;
}

static void eng_obj_Destroy(SLObjectItf self) {
    (void)self;
    if (atomic_exchange_explicit(&g_audio_running, 0, memory_order_acq_rel)) {
        if (g_audio_tid >= 0) {
            sceKernelWaitThreadEnd(g_audio_tid, NULL, NULL);
            sceKernelDeleteThread(g_audio_tid);
            g_audio_tid = -1;
        }
        if (g_audio_port >= 0) {
            sceAudioOutReleasePort(g_audio_port);
            g_audio_port = -1;
        }
    }
    g_engine.initialized = 0;
}

static SLresult eng_obj_SetPriority(SLObjectItf self, SLint32 prio, SLboolean preempt) {
    (void)self; (void)prio; (void)preempt;
    return SL_RESULT_SUCCESS;
}

static SLresult eng_obj_GetPriority(SLObjectItf self, SLint32 *pPrio, SLboolean *pPreempt) {
    (void)self;
    if (pPrio) *pPrio = SL_PRIORITY_NORMAL;
    if (pPreempt) *pPreempt = SL_BOOLEAN_FALSE;
    return SL_RESULT_SUCCESS;
}

static SLresult eng_obj_SetLossOfControlInterfaces(SLObjectItf self, SLint16 n, SLInterfaceID *iids, SLboolean en) {
    (void)self; (void)n; (void)iids; (void)en;
    return SL_RESULT_SUCCESS;
}

static const struct SLObjectItf_ g_engine_obj_vtbl = {
    eng_obj_Realize,
    eng_obj_Resume,
    eng_obj_GetState,
    eng_obj_GetInterface,
    eng_obj_RegisterCallback,
    eng_obj_AbortAsyncOperation,
    eng_obj_Destroy,
    eng_obj_SetPriority,
    eng_obj_GetPriority,
    eng_obj_SetLossOfControlInterfaces
};

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
SLresult slCreateEngine(SLObjectItf *pEngine, SLuint32 numOptions, const SLEngineOption *pEngineOptions,
                        SLuint32 numInterfaces, const SLInterfaceID *pInterfaceIds,
                        const SLboolean *pInterfaceRequired) {
    (void)numOptions; (void)pEngineOptions; (void)numInterfaces;
    (void)pInterfaceIds; (void)pInterfaceRequired;

    if (!pEngine) {
        return SL_RESULT_PARAMETER_INVALID;
    }

    if (!g_engine.initialized) {
        g_engine.obj_itf = &g_engine_obj_vtbl;
        g_engine.eng_itf = &g_engine_vtbl;
        g_engine.initialized = 1;
        sceClibPrintf("[audio_diag] slCreateEngine init (%d Hz, %d samples, %d voices, core=%s)\n",
                      MIX_SAMPLE_RATE, MIX_BLOCK_SAMPLES, MAX_VOICES,
                      g_has_4th_core ? "3 (CapUnlocker)" : "2");
    }

    *pEngine = &g_engine.obj_itf;
    return SL_RESULT_SUCCESS;
}
