/*
 * Persistent Morton-swizzled UBC1/DXT1 texture cache for PS Vita.
 * Uses a 512 KB in-RAM write-behind buffer flushed ONCE per burst via
 * tex_cache_flush() (eliminates the 3339x sceIoOpen/Write/Close regression
 * that turned 6.1s into 63.5s!).
 *
 * File: ux0:data/lswtcs/tex_dxt1.cache (single append-only binary, capped at 24 MB).
 */

#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <xxhash/xxhash.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define TEX_CACHE_FILE       DATA_PATH "tex_dxt1.cache"
#define TEX_CACHE_MAGIC      0x31545844u // "DXT1"
#define TEX_CACHE_SLOTS      16384       // Power of two (~192 KB, low load factor)
#define TEX_CACHE_MAX_DISK   (24u * 1024u * 1024u)
#define TEX_CACHE_MAX_ENTRY  (256u * 1024u)
#define TEX_WRITE_BUF_SIZE   (512u * 1024u)

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t size;
    uint64_t hash;
} tex_rec_hdr_t;

typedef struct {
    uint64_t hash;
    uint8_t *data;
    uint32_t size;
} tex_slot_t;

static tex_slot_t g_slots[TEX_CACHE_SLOTS];
static uint8_t *g_bulk_buf = NULL;
static uint8_t *g_write_buf = NULL;
static uint32_t g_write_used = 0;
static uint32_t g_disk_bytes = 0;
static SceKernelLwMutexWork g_lock;
static int g_inited = 0;
static uint32_t g_hits = 0;
static uint32_t g_misses = 0;
static uint32_t g_pending_entries = 0;

static inline uint32_t slot_idx(uint64_t h) {
    return (uint32_t)((h ^ (h >> 32)) & (TEX_CACHE_SLOTS - 1));
}

static uint64_t compute_key(const void *src, uint32_t w, uint32_t h, uint32_t dst_size) {
    uint64_t src_len = (uint64_t)w * (uint64_t)h * 4ULL;
    uint64_t seed = ((uint64_t)w << 32) | ((uint64_t)h << 16) | (dst_size & 0xFFFFu);
    return XXH64(src, (size_t)src_len, seed);
}

static void insert_locked(uint64_t hash, uint8_t *data, uint32_t size) {
    if (!hash || !data || !size) return;
    uint32_t idx = slot_idx(hash);
    for (uint32_t p = 0; p < TEX_CACHE_SLOTS; ++p) {
        tex_slot_t *s = &g_slots[(idx + p) & (TEX_CACHE_SLOTS - 1)];
        if (s->data == NULL) {
            s->hash = hash;
            s->data = data;
            s->size = size;
            return;
        }
        if (s->hash == hash) {
            return;
        }
    }
}

static void flush_write_buf_locked(void) {
    if (!g_write_buf || g_write_used == 0) {
        return;
    }
    SceUID fd = sceIoOpen(TEX_CACHE_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        int written = sceIoWrite(fd, g_write_buf, g_write_used);
        sceIoClose(fd);
        if (written > 0) {
            sceClibPrintf("[tex_cache] Flushed %u new textures (%.1f KB) -> total %.1f MB (hits=%u misses=%u)\n",
                          g_pending_entries, written / 1024.0, g_disk_bytes / (1024.0 * 1024.0),
                          g_hits, g_misses);
        }
    }
    g_write_used = 0;
    g_pending_entries = 0;
}

void tex_cache_flush(void) {
    if (!g_inited) return;
    sceKernelLockLwMutex(&g_lock, 1, NULL);
    flush_write_buf_locked();
    sceKernelUnlockLwMutex(&g_lock, 1);
}

void tex_cache_init(void) {
    if (g_inited) return;
    sceKernelCreateLwMutex(&g_lock, "tex_cache_lock", 0, 0, NULL);
    g_write_buf = (uint8_t *)malloc(TEX_WRITE_BUF_SIZE);
    g_inited = 1;

    SceUID fd = sceIoOpen(TEX_CACHE_FILE, SCE_O_RDONLY, 0);
    if (fd < 0) {
        sceClibPrintf("[tex_cache] No existing cache (%s), will create on demand.\n", TEX_CACHE_FILE);
        return;
    }

    SceOff sz = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    if (sz <= (SceOff)sizeof(tex_rec_hdr_t) || sz > (SceOff)(TEX_CACHE_MAX_DISK + 1024 * 1024)) {
        sceIoClose(fd);
        return;
    }

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        sceIoClose(fd);
        return;
    }

    int got = sceIoRead(fd, buf, (SceSize)sz);
    sceIoClose(fd);
    if (got <= 0) {
        free(buf);
        return;
    }

    g_bulk_buf = buf;
    g_disk_bytes = (uint32_t)got;

    size_t off = 0;
    uint32_t loaded = 0;
    while (off + sizeof(tex_rec_hdr_t) <= (size_t)got) {
        const tex_rec_hdr_t *hdr = (const tex_rec_hdr_t *)(buf + off);
        if (hdr->magic != TEX_CACHE_MAGIC || hdr->size == 0 || hdr->size > TEX_CACHE_MAX_ENTRY) {
            break;
        }
        off += sizeof(tex_rec_hdr_t);
        if (off + hdr->size > (size_t)got) {
            break;
        }
        insert_locked(hdr->hash, buf + off, hdr->size);
        off += hdr->size;
        loaded++;
    }

    sceClibPrintf("[tex_cache] Loaded %u DXT1 textures (%.1f MB) into RAM.\n",
                  loaded, g_disk_bytes / (1024.0 * 1024.0));
}

int vgl_ext_dxt_cache_get(const void *src, uint32_t w, uint32_t h, void *dst, uint32_t dst_size) {
    if (!g_inited || !src || !dst || dst_size == 0 || dst_size > TEX_CACHE_MAX_ENTRY) {
        return 0;
    }
    uint64_t hash = compute_key(src, w, h, dst_size);
    int found = 0;

    sceKernelLockLwMutex(&g_lock, 1, NULL);
    uint32_t idx = slot_idx(hash);
    for (uint32_t p = 0; p < TEX_CACHE_SLOTS; ++p) {
        tex_slot_t *s = &g_slots[(idx + p) & (TEX_CACHE_SLOTS - 1)];
        if (s->data == NULL) {
            break;
        }
        if (s->hash == hash && s->size == dst_size) {
            sceClibMemcpy(dst, s->data, dst_size);
            g_hits++;
            found = 1;
            break;
        }
    }
    if (!found) g_misses++;
    sceKernelUnlockLwMutex(&g_lock, 1);
    return found;
}

void vgl_ext_dxt_cache_put(const void *src, uint32_t w, uint32_t h, const void *dst, uint32_t dst_size) {
    if (!g_inited || !src || !dst || dst_size == 0 || dst_size > TEX_CACHE_MAX_ENTRY) {
        return;
    }
    if (g_disk_bytes + sizeof(tex_rec_hdr_t) + dst_size > TEX_CACHE_MAX_DISK) {
        return;
    }

    uint64_t hash = compute_key(src, w, h, dst_size);
    uint8_t *copy = (uint8_t *)malloc(dst_size);
    if (!copy) return;
    sceClibMemcpy(copy, dst, dst_size);

    sceKernelLockLwMutex(&g_lock, 1, NULL);
    insert_locked(hash, copy, dst_size);
    g_disk_bytes += (uint32_t)sizeof(tex_rec_hdr_t) + dst_size;

    // Buffer record in RAM and flush in 512 KB batches (zero per-texture SD card stalls!)
    if (g_write_buf) {
        uint32_t rec_size = (uint32_t)sizeof(tex_rec_hdr_t) + dst_size;
        if (g_write_used + rec_size > TEX_WRITE_BUF_SIZE) {
            flush_write_buf_locked();
        }
        if (rec_size <= TEX_WRITE_BUF_SIZE) {
            tex_rec_hdr_t hdr;
            hdr.magic = TEX_CACHE_MAGIC;
            hdr.size = dst_size;
            hdr.hash = hash;
            sceClibMemcpy(g_write_buf + g_write_used, &hdr, sizeof(hdr));
            g_write_used += (uint32_t)sizeof(hdr);
            sceClibMemcpy(g_write_buf + g_write_used, copy, dst_size);
            g_write_used += dst_size;
            g_pending_entries++;
        }
    }
    sceKernelUnlockLwMutex(&g_lock, 1);
}
