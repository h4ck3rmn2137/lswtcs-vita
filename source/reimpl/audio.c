/*
 * PS Vita OpenSLES -> SceAudioOut ring-buffered consumer thread + SFX lifetime fix.
 *
 * Root causes proven via objdump of libOpenSLES.a:
 *   1. libOpenSLES.a opens ONLY ONE sceAudioOut port (BGM, 128 stereo samples @ 44.1 kHz).
 *      Both music and SFX are mixed inside IOutputMixExt_FillBuffer onto that single port.
 *   2. BUG IN libOpenSLES.a IBufferQueue_Enqueue:
 *      For ANY buffer that is not native 44100 Hz stereo S16LE (i.e. mono/low-rate SFX!),
 *      IBufferQueue_Enqueue allocates a converted buffer via calloc(), stores it in a
 *      global 32-slot ring `void *avail_buffers[32]`, and frees `avail_buffers[idx]`
 *      modulo 32 -- EVEN IF THAT BUFFER IS STILL QUEUED OR PLAYING IN ANOTHER SFX VOICE!
 *      Music bypasses avail_buffers[32], which is why music kept playing cleanly while
 *      SFX crackled and died after ~3 seconds (after 32 enqueues).
 *      Fix: --wrap=IBufferQueue_Enqueue detours the old pointer into a 512-slot deferred-free
 *      pool (16x larger) so active SFX buffers are never freed prematurely.
 *   3. Dedicated consumer thread (adapted from SoLoud vita_homebrew backend) drains a
 *      lock-free 8192-sample SPSC ring buffer in 1024-sample (23.2 ms) double-buffered
 *      chunks, paced by a SceKernelSema (instead of busy DelayThread polling).
 *
 * Linked with:
 *   -Wl,--wrap=sceAudioOutOpenPort
 *   -Wl,--wrap=sceAudioOutOutput
 *   -Wl,--wrap=sceAudioOutReleasePort
 *   -Wl,--wrap=sceAudioOutSetConfig
 *   -Wl,--wrap=IBufferQueue_Enqueue
 */

#include <psp2/audioout.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "utils/logger.h"

extern int g_has_4th_core;

// Match native Vorbis sample rate in Audio.dat / libOpenSLES default (44100 Hz)
const unsigned int _opensles_user_freq = 44100;

// Symbols inside libOpenSLES.a (IBufferQueue.o)
extern void *avail_buffers[32];
extern int avail_buffers_idx;

#define SAFE_BQ_POOL_SIZE 512
#define SAFE_BQ_POOL_MASK (SAFE_BQ_POOL_SIZE - 1)
static void *g_safe_bq_pool[SAFE_BQ_POOL_SIZE];
static uint32_t g_safe_bq_idx = 0;
static atomic_uint g_bq_enq_count = ATOMIC_VAR_INIT(0);
static SceKernelLwMutexWork g_bq_lock;
static atomic_int g_bq_lock_inited = ATOMIC_VAR_INIT(0);

int __real_IBufferQueue_Enqueue(void *self, const void *pBuffer, uint32_t size);

int __wrap_IBufferQueue_Enqueue(void *self, const void *pBuffer, uint32_t size) {
    if (!atomic_load_explicit(&g_bq_lock_inited, memory_order_acquire)) {
        sceKernelCreateLwMutex(&g_bq_lock, "bq_safe_lock", 0, 0, NULL);
        atomic_store_explicit(&g_bq_lock_inited, 1, memory_order_release);
    }

    sceKernelLockLwMutex(&g_bq_lock, 1, NULL);
    int slot = avail_buffers_idx & 31;
    void *prev = avail_buffers[slot];
    if (prev != NULL) {
        // Prevent libOpenSLES from calling free() on a buffer that may still be playing
        avail_buffers[slot] = NULL;
        uint32_t pidx = g_safe_bq_idx & SAFE_BQ_POOL_MASK;
        if (g_safe_bq_pool[pidx] != NULL) {
            free(g_safe_bq_pool[pidx]);
        }
        g_safe_bq_pool[pidx] = prev;
        g_safe_bq_idx++;
    }
    sceKernelUnlockLwMutex(&g_bq_lock, 1);

    atomic_fetch_add_explicit(&g_bq_enq_count, 1, memory_order_relaxed);
    return __real_IBufferQueue_Enqueue(self, pBuffer, size);
}

#define AUDIO_HW_SAMPLES      1024                 // 23.2 ms @ 44100 Hz
#define AUDIO_CHANNELS        2
#define AUDIO_BYTES_PER_SAMP  (AUDIO_CHANNELS * 2) // Stereo S16LE = 4 bytes/sample
#define AUDIO_HW_BYTES        (AUDIO_HW_SAMPLES * AUDIO_BYTES_PER_SAMP)

// Power-of-two ring buffer: 8192 stereo samples = 32 KB (~186 ms @ 44.1 kHz)
#define AUDIO_RING_SAMPLES    8192
#define AUDIO_RING_MASK       (AUDIO_RING_SAMPLES - 1)
#define AUDIO_RING_BYTES      (AUDIO_RING_SAMPLES * AUDIO_BYTES_PER_SAMP)
#define AUDIO_RING_HIGH_WATER (AUDIO_RING_SAMPLES - 2048)

#define AUDIO_SLES_THRESHOLD  512

int __real_sceAudioOutOpenPort(SceAudioOutPortType type, int len, int freq, SceAudioOutMode mode);
int __real_sceAudioOutOutput(int port, const void *buf);
int __real_sceAudioOutReleasePort(int port);
int __real_sceAudioOutSetConfig(int port, SceSize len, int freq, SceAudioOutMode mode);

typedef struct {
    int active;
    int port;
    int req_samples;
    int ports_opened;
    atomic_int stop;
    atomic_uint write_pos;
    atomic_uint read_pos;
    SceUID consumer_tid;
    SceUID space_sema;
    // Diagnostics (logged every 2s)
    atomic_uint prod_calls;
    atomic_uint prod_waits;
    atomic_uint cons_underruns;
    uint32_t min_fill;
    uint32_t max_fill;
    uint64_t last_diag_us;
    uint8_t ring[AUDIO_RING_BYTES] __attribute__((aligned(64)));
    uint8_t out_buf[2][AUDIO_HW_BYTES] __attribute__((aligned(64)));
} audio_ring_state_t;

static audio_ring_state_t g_ring;

static inline uint32_t ring_used(const audio_ring_state_t *st) {
    uint32_t w = atomic_load_explicit(&st->write_pos, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&st->read_pos, memory_order_acquire);
    return w - r;
}

static void ring_write_samples(audio_ring_state_t *st, const uint8_t *src, uint32_t samples) {
    uint32_t w = atomic_load_explicit(&st->write_pos, memory_order_relaxed);
    uint32_t idx = w & AUDIO_RING_MASK;
    uint32_t first = AUDIO_RING_SAMPLES - idx;
    if (first > samples) first = samples;

    sceClibMemcpy(st->ring + idx * AUDIO_BYTES_PER_SAMP, src, first * AUDIO_BYTES_PER_SAMP);
    uint32_t rem = samples - first;
    if (rem > 0) {
        sceClibMemcpy(st->ring, src + first * AUDIO_BYTES_PER_SAMP, rem * AUDIO_BYTES_PER_SAMP);
    }
    atomic_store_explicit(&st->write_pos, w + samples, memory_order_release);
}

static uint32_t ring_read_samples(audio_ring_state_t *st, uint8_t *dst, uint32_t max_samples) {
    uint32_t w = atomic_load_explicit(&st->write_pos, memory_order_acquire);
    uint32_t r = atomic_load_explicit(&st->read_pos, memory_order_relaxed);
    uint32_t avail = w - r;
    if (avail > max_samples) avail = max_samples;
    if (avail == 0) return 0;

    uint32_t idx = r & AUDIO_RING_MASK;
    uint32_t first = AUDIO_RING_SAMPLES - idx;
    if (first > avail) first = avail;

    sceClibMemcpy(dst, st->ring + idx * AUDIO_BYTES_PER_SAMP, first * AUDIO_BYTES_PER_SAMP);
    uint32_t rem = avail - first;
    if (rem > 0) {
        sceClibMemcpy(dst + first * AUDIO_BYTES_PER_SAMP, st->ring, rem * AUDIO_BYTES_PER_SAMP);
    }
    atomic_store_explicit(&st->read_pos, r + avail, memory_order_release);
    return avail;
}

static int audio_consumer_thread(SceSize args, void *argp) {
    (void)args;
    (void)argp;
    audio_ring_state_t *st = &g_ring;
    int buf_id = 0;

    for (int wait = 0; wait < 20; ++wait) {
        if (atomic_load_explicit(&st->stop, memory_order_acquire)) break;
        if (ring_used(st) >= AUDIO_HW_SAMPLES) break;
        sceKernelDelayThread(1000);
    }

    st->last_diag_us = sceKernelGetProcessTimeWide();
    st->min_fill = AUDIO_RING_SAMPLES;
    st->max_fill = 0;

    while (!atomic_load_explicit(&st->stop, memory_order_acquire)) {
        uint32_t used = ring_used(st);
        if (used < st->min_fill) st->min_fill = used;
        if (used > st->max_fill) st->max_fill = used;

        uint8_t *dst = st->out_buf[buf_id];
        uint32_t got = ring_read_samples(st, dst, AUDIO_HW_SAMPLES);
        if (got < AUDIO_HW_SAMPLES) {
            atomic_fetch_add_explicit(&st->cons_underruns, 1, memory_order_relaxed);
            memset(dst + got * AUDIO_BYTES_PER_SAMP, 0,
                   (AUDIO_HW_SAMPLES - got) * AUDIO_BYTES_PER_SAMP);
        }

        // Wake producer when a 1024-sample block is drained
        if (st->space_sema >= 0) {
            sceKernelSignalSema(st->space_sema, 1);
        }

        int ret = __real_sceAudioOutOutput(st->port, dst);
        if (ret < 0) {
            l_error("[audio] consumer sceAudioOutOutput failed: 0x%08x", ret);
            break;
        }
        buf_id ^= 1;

        uint64_t now = sceKernelGetProcessTimeWide();
        if (now - st->last_diag_us >= 2000000ULL) {
            uint32_t calls = atomic_exchange_explicit(&st->prod_calls, 0, memory_order_relaxed);
            uint32_t waits = atomic_exchange_explicit(&st->prod_waits, 0, memory_order_relaxed);
            uint32_t underruns = atomic_exchange_explicit(&st->cons_underruns, 0, memory_order_relaxed);
            uint32_t bq_enq = atomic_exchange_explicit(&g_bq_enq_count, 0, memory_order_relaxed);
            l_info("[audio_diag] ports=%d calls=%u fill=[%u..%u]/%d underruns=%u waits=%u bq_enq=%u",
                   st->ports_opened, calls, st->min_fill, st->max_fill, AUDIO_RING_SAMPLES,
                   underruns, waits, bq_enq);
            st->min_fill = AUDIO_RING_SAMPLES;
            st->max_fill = 0;
            st->last_diag_us = now;
        }
    }

    memset(st->out_buf[buf_id], 0, AUDIO_HW_BYTES);
    __real_sceAudioOutOutput(st->port, st->out_buf[buf_id]);
    return 0;
}

int __wrap_sceAudioOutOpenPort(SceAudioOutPortType type, int len, int freq, SceAudioOutMode mode) {
    g_ring.ports_opened++;
    l_info("[audio] sceAudioOutOpenPort #%d (type=%d, len=%d, freq=%d, mode=%d)",
           g_ring.ports_opened, (int)type, len, freq, (int)mode);

    int use_ring = (!g_ring.active && mode == SCE_AUDIO_OUT_MODE_STEREO && len > 0 && len < AUDIO_SLES_THRESHOLD);
    if (!use_ring) {
        return __real_sceAudioOutOpenPort(type, len, freq, mode);
    }

    int port = __real_sceAudioOutOpenPort(type, AUDIO_HW_SAMPLES, freq, mode);
    if (port < 0) {
        l_error("[audio] sceAudioOutOpenPort(hw=%d) failed: 0x%08x", AUDIO_HW_SAMPLES, port);
        return port;
    }

    int opened = g_ring.ports_opened;
    memset(&g_ring, 0, sizeof(g_ring));
    g_ring.ports_opened = opened;
    g_ring.active = 1;
    g_ring.port = port;
    g_ring.req_samples = len;
    g_ring.space_sema = sceKernelCreateSema("audio_space", 0, 0, 16, NULL);
    atomic_store_explicit(&g_ring.stop, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ring.write_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&g_ring.read_pos, 0, memory_order_relaxed);

    SceUID prod_tid = sceKernelGetThreadId();
    sceKernelChangeThreadPriority(prod_tid, 68);
    SceInt32 mask = g_has_4th_core ? SCE_KERNEL_CPU_MASK_SYSTEM : SCE_KERNEL_CPU_MASK_USER_2;
    if (sceKernelChangeThreadCpuAffinityMask(prod_tid, mask) < 0 && mask == (SceInt32)SCE_KERNEL_CPU_MASK_SYSTEM) {
        mask = SCE_KERNEL_CPU_MASK_USER_2;
        sceKernelChangeThreadCpuAffinityMask(prod_tid, mask);
    }

    g_ring.consumer_tid = sceKernelCreateThread("lswtcs_audio_out", audio_consumer_thread, 64, 0x10000, 0, mask, NULL);
    if (g_ring.consumer_tid < 0) {
        g_ring.consumer_tid = sceKernelCreateThread("lswtcs_audio_out", audio_consumer_thread, 64, 0x10000, 0, SCE_KERNEL_CPU_MASK_USER_2, NULL);
    }
    if (g_ring.consumer_tid < 0) {
        l_error("[audio] Failed to create audio consumer thread: 0x%08x", g_ring.consumer_tid);
        if (g_ring.space_sema >= 0) sceKernelDeleteSema(g_ring.space_sema);
        g_ring.active = 0;
        __real_sceAudioOutReleasePort(port);
        return -1;
    }

    sceKernelStartThread(g_ring.consumer_tid, 0, NULL);
    l_info("[audio] Ring-buffered port %d ready (freq=%d Hz, sles=%d -> hw=%d, ring=%d samples, bq_pool=%d, core=%s).",
           port, freq, len, AUDIO_HW_SAMPLES, AUDIO_RING_SAMPLES, SAFE_BQ_POOL_SIZE,
           (mask == (SceInt32)SCE_KERNEL_CPU_MASK_SYSTEM) ? "3 (CapUnlocker)" : "2");
    return port;
}

int __wrap_sceAudioOutSetConfig(int port, SceSize len, int freq, SceAudioOutMode mode) {
    if (g_ring.active && g_ring.port == port) {
        if (len != (SceSize)-1 && len < AUDIO_HW_SAMPLES) {
            len = AUDIO_HW_SAMPLES;
        }
    }
    return __real_sceAudioOutSetConfig(port, len, freq, mode);
}

int __wrap_sceAudioOutOutput(int port, const void *buf) {
    if (!g_ring.active || g_ring.port != port) {
        return __real_sceAudioOutOutput(port, buf);
    }
    if (!buf) {
        return 0;
    }

    atomic_fetch_add_explicit(&g_ring.prod_calls, 1, memory_order_relaxed);
    const uint32_t samples = (uint32_t)g_ring.req_samples;

    // Wait on consumer semaphore when buffer is above high-water mark or full
    while (!atomic_load_explicit(&g_ring.stop, memory_order_acquire) &&
           ring_used(&g_ring) > AUDIO_RING_HIGH_WATER) {
        atomic_fetch_add_explicit(&g_ring.prod_waits, 1, memory_order_relaxed);
        SceUInt timeout = 5000;
        if (g_ring.space_sema >= 0) {
            sceKernelWaitSema(g_ring.space_sema, 1, &timeout);
        } else {
            sceKernelDelayThread(1000);
        }
    }

    if (!atomic_load_explicit(&g_ring.stop, memory_order_acquire)) {
        ring_write_samples(&g_ring, (const uint8_t *)buf, samples);
    }
    return 0;
}

int __wrap_sceAudioOutReleasePort(int port) {
    if (g_ring.active && g_ring.port == port) {
        atomic_store_explicit(&g_ring.stop, 1, memory_order_release);
        if (g_ring.space_sema >= 0) {
            sceKernelSignalSema(g_ring.space_sema, 1);
        }
        if (g_ring.consumer_tid >= 0) {
            sceKernelWaitThreadEnd(g_ring.consumer_tid, NULL, NULL);
            sceKernelDeleteThread(g_ring.consumer_tid);
            g_ring.consumer_tid = -1;
        }
        if (g_ring.space_sema >= 0) {
            sceKernelDeleteSema(g_ring.space_sema);
            g_ring.space_sema = -1;
        }
        g_ring.active = 0;
        g_ring.port = -1;
    }
    return __real_sceAudioOutReleasePort(port);
}
