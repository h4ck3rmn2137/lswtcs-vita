/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 * Copyright (C) 2024      Jan Smialkowski
 * Copyright (C) 2026      lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "../config.h"

#include "reimpl/io.h"

#include <string.h>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <stdlib.h>
#include <malloc.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

atomic_uint_least64_t g_prof_fread_us = ATOMIC_VAR_INIT(0);
atomic_uint_least64_t g_prof_fread_bytes = ATOMIC_VAR_INIT(0);
atomic_uint g_prof_fread_calls = ATOMIC_VAR_INIT(0);
atomic_uint g_prof_fseek_calls = ATOMIC_VAR_INIT(0);
atomic_uint g_prof_buf_hits = ATOMIC_VAR_INIT(0);
atomic_uint g_prof_buf_refills = ATOMIC_VAR_INIT(0);
atomic_uint_least64_t g_prof_raw_read_bytes = ATOMIC_VAR_INIT(0);

#ifdef USE_SCELIBC_IO
#include <libc_bridge/libc_bridge.h>
#endif

#include "utils/logger.h"
#include "utils/utils.h"

// Includes the following inline utilities:
// int oflags_bionic_to_newlib(int flags);
// dirent64_bionic * dirent_newlib_to_bionic(struct dirent* dirent_newlib);
// void stat_newlib_to_bionic(struct stat * src, stat64_bionic * dst);
#include "reimpl/bits/_struct_converters.c"

static _Thread_local char buf[512];
static _Thread_local size_t i = 0;

// ---------------------------------------------------------------------------
// Fast 16-slot x 32 KB LRU Buffered Stream Wrapper (layered on FIOS2 / SceLibc)
// Aligns 1:1 with FIOS2 RAMCACHEBLOCKSIZE (32 KB) and keeps 16 windows live so
// alternating index/data seeks inside .dat archives hit RAM instead of thrashing.
// ---------------------------------------------------------------------------
#define BUF_STREAM_MAX      32
#define BUF_SLOT_COUNT      16
#define BUF_SLOT_SIZE       (32 * 1024)
#define BUF_STREAM_SIZE     (BUF_SLOT_COUNT * BUF_SLOT_SIZE) // 512 KB per stream

typedef struct {
    int64_t start;      // Aligned down to BUF_SLOT_SIZE
    size_t len;         // 0 = empty slot
    uint32_t last_use;  // Monotonic LRU clock
} buf_slot_t;

typedef struct {
    atomic_int in_use;
    FILE *fp;
    uint8_t *data;
    int64_t file_size;
    int64_t pos;
    int64_t file_pos;
    buf_slot_t slots[BUF_SLOT_COUNT];
    uint32_t lru_clock;
    int unget_ch;
    SceKernelLwMutexWork lock;
} buf_stream_t;

static buf_stream_t g_buf_streams[BUF_STREAM_MAX];

int is_buf_stream(const FILE *stream) {
    uintptr_t p = (uintptr_t)stream;
    uintptr_t lo = (uintptr_t)&g_buf_streams[0];
    uintptr_t hi = (uintptr_t)&g_buf_streams[BUF_STREAM_MAX];
    return (p >= lo && p < hi && ((p - lo) % sizeof(buf_stream_t)) == 0);
}

static inline FILE *raw_fopen(const char *path, const char *mode) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fopen(path, mode);
#else
    return fopen(path, mode);
#endif
}

static inline int raw_fclose(FILE *f) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fclose(f);
#else
    return fclose(f);
#endif
}

static inline size_t raw_fread(void *ptr, size_t size, size_t count, FILE *f) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fread(ptr, size, count, f);
#else
    return fread(ptr, size, count, f);
#endif
}

static inline int raw_fseek(FILE *f, long offset, int origin) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_fseek(f, offset, origin);
#else
    return fseek(f, offset, origin);
#endif
}

static inline long raw_ftell(FILE *f) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_ftell(f);
#else
    return ftell(f);
#endif
}

static inline int raw_getc(FILE *f) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_getc(f);
#else
    return getc(f);
#endif
}

static inline int raw_ungetc(int c, FILE *f) {
#ifdef USE_SCELIBC_IO
    return sceLibcBridge_ungetc(c, f);
#else
    return ungetc(c, f);
#endif
}

static FILE *buf_stream_open(const char *path, const char *mode) {
    // Only wrap pure read-only opens inside DATA_PATH (Levels.dat, Textures.dat, Others.dat, Audio.dat, etc.)
    if (!path || !mode) return NULL;
    if (!(strcmp(mode, "r") == 0 || strcmp(mode, "rb") == 0)) return NULL;
    if (strncmp(path, DATA_PATH, strlen(DATA_PATH)) != 0) return NULL;

    int slot = -1;
    for (int k = 0; k < BUF_STREAM_MAX; ++k) {
        int expected = 0;
        if (atomic_compare_exchange_strong_explicit(&g_buf_streams[k].in_use, &expected, 1,
                                                    memory_order_acq_rel, memory_order_relaxed)) {
            slot = k;
            break;
        }
    }
    if (slot < 0) return NULL;

    FILE *fp = raw_fopen(path, mode);
    if (!fp) {
        atomic_store_explicit(&g_buf_streams[slot].in_use, 0, memory_order_release);
        return NULL;
    }

    uint8_t *mem = (uint8_t *)memalign(64, BUF_STREAM_SIZE);
    if (!mem) {
        raw_fclose(fp);
        atomic_store_explicit(&g_buf_streams[slot].in_use, 0, memory_order_release);
        return NULL;
    }

    raw_fseek(fp, 0, SEEK_END);
    long sz = raw_ftell(fp);
    raw_fseek(fp, 0, SEEK_SET);
    if (sz < 0) sz = 0;

    buf_stream_t *s = &g_buf_streams[slot];
    s->fp = fp;
    s->data = mem;
    s->file_size = (int64_t)sz;
    s->pos = 0;
    s->file_pos = 0;
    memset(s->slots, 0, sizeof(s->slots));
    s->lru_clock = 0;
    s->unget_ch = -1;
    sceKernelCreateLwMutex(&s->lock, "buf_io", 0, 0, NULL);

    return (FILE *)s;
}

const char *fix_path(const char *filename) {
    const char* file = NULL;

    if (!filename || filename[0] != '/') {
        return filename;
    }

    if(strcmp(filename, ASSET_PACK_AUDIO_PATH) == 0) {
        return DATA_PATH "Audio.dat";
    }
    if(strcmp(filename, ASSET_PACK_LEVELS_PATH) == 0) {
        return DATA_PATH "Levels.dat";
    }
    if(strcmp(filename, ASSET_PACK_OTHERS_PATH) == 0) {
        if (file_exists(DATA_PATH "Others.dat")) {
            return DATA_PATH "Others.dat";
        }
        return DATA_PATH "Other.dat";
    }
    if(strcmp(filename, ASSET_PACK_TEXTURES_PATH) == 0) {
        return DATA_PATH "Textures.dat";
    }

    file = strstr(filename, INTERNAL_PATH);
    if (file != NULL) {
        const char *rest = file + strlen(INTERNAL_PATH);
        if (*rest == '/') {
            rest++;
        }
        char *offset = buf + i * (sizeof(buf) / 2);
        snprintf(offset, sizeof(buf) / 2, "%s%s", DATA_PATH, rest);
        i = (i + 1) % 2;
        return offset;
    }

    return filename;
}

FILE * fopen_soloader(const char * filename, const char * mode) {
    const char* p = fix_path(filename);

    FILE *ret = buf_stream_open(p, mode);
    if (!ret) {
        ret = raw_fopen(p, mode);
    }

    if (ret)
        l_debug("fopen(%s => %s, %s): %p", filename, p, mode, ret);
    else
        l_warn("fopen(%s => %s, %s): %p", filename, p, mode, ret);

    return ret;
}

size_t fread_soloader(void *ptr, size_t size, size_t count, FILE *stream) {
    if (!stream || !ptr || size == 0 || count == 0) {
        return 0;
    }

    if (!is_buf_stream(stream)) {
        uint64_t t0 = sceKernelGetProcessTimeWide();
        size_t r = raw_fread(ptr, size, count, stream);
        uint64_t bytes = (uint64_t)(r * size);
        atomic_fetch_add_explicit(&g_prof_fread_us, sceKernelGetProcessTimeWide() - t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_prof_fread_bytes, bytes, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_prof_raw_read_bytes, bytes, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_prof_fread_calls, 1, memory_order_relaxed);
        return r;
    }

    uint64_t t0_buf = sceKernelGetProcessTimeWide();
    buf_stream_t *s = (buf_stream_t *)stream;
    sceKernelLockLwMutex(&s->lock, 1, NULL);

    uint8_t *dst = (uint8_t *)ptr;
    size_t total = size * count;
    size_t done = 0;

    if (s->unget_ch >= 0 && total > 0) {
        dst[done++] = (uint8_t)s->unget_ch;
        s->unget_ch = -1;
    }

    while (done < total) {
        if (s->file_size > 0 && s->pos >= s->file_size) {
            break;
        }
        size_t rem = total - done;

        // Direct large read bypasses extra memcpy while leveraging FIOS2 24 MB RAM cache
        if (rem >= BUF_SLOT_SIZE) {
            if (s->file_pos != s->pos) {
                raw_fseek(s->fp, (long)s->pos, SEEK_SET);
                s->file_pos = s->pos;
            }
            size_t got = raw_fread(dst + done, 1, rem, s->fp);
            atomic_fetch_add_explicit(&g_prof_raw_read_bytes, (uint64_t)got, memory_order_relaxed);
            s->pos += (int64_t)got;
            s->file_pos += (int64_t)got;
            done += got;
            if (got < rem) break;
            continue;
        }

        // Fast-path: LRU search across 16 x 32 KB windows (0 syscalls!)
        int hit = -1;
        for (int k = 0; k < BUF_SLOT_COUNT; ++k) {
            if (s->slots[k].len > 0 &&
                s->pos >= s->slots[k].start &&
                s->pos < s->slots[k].start + (int64_t)s->slots[k].len) {
                hit = k;
                break;
            }
        }
        if (hit >= 0) {
            s->slots[hit].last_use = ++s->lru_clock;
            size_t off = (size_t)(s->pos - s->slots[hit].start);
            size_t avail = s->slots[hit].len - off;
            size_t take = (rem < avail) ? rem : avail;
            sceClibMemcpy(dst + done, s->data + (size_t)hit * BUF_SLOT_SIZE + off, take);
            s->pos += (int64_t)take;
            done += take;
            atomic_fetch_add_explicit(&g_prof_buf_hits, 1, memory_order_relaxed);
            continue;
        }

        // Miss: choose empty slot or LRU victim
        int victim = 0;
        uint32_t oldest = s->slots[0].last_use;
        for (int k = 0; k < BUF_SLOT_COUNT; ++k) {
            if (s->slots[k].len == 0) {
                victim = k;
                break;
            }
            if (s->slots[k].last_use < oldest) {
                oldest = s->slots[k].last_use;
                victim = k;
            }
        }

        int64_t block_start = s->pos & ~((int64_t)BUF_SLOT_SIZE - 1);
        if (s->file_pos != block_start) {
            raw_fseek(s->fp, (long)block_start, SEEK_SET);
            s->file_pos = block_start;
        }
        size_t got = raw_fread(s->data + (size_t)victim * BUF_SLOT_SIZE, 1, BUF_SLOT_SIZE, s->fp);
        atomic_fetch_add_explicit(&g_prof_raw_read_bytes, (uint64_t)got, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_prof_buf_refills, 1, memory_order_relaxed);
        s->slots[victim].start = block_start;
        s->slots[victim].len = got;
        s->slots[victim].last_use = ++s->lru_clock;
        s->file_pos += (int64_t)got;
        if (got == 0 || s->pos >= block_start + (int64_t)got) {
            break;
        }
    }

    sceKernelUnlockLwMutex(&s->lock, 1);
    atomic_fetch_add_explicit(&g_prof_fread_us, sceKernelGetProcessTimeWide() - t0_buf, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof_fread_bytes, (uint64_t)done, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof_fread_calls, 1, memory_order_relaxed);
    return done / size;
}

int fseek_soloader(FILE *stream, long offset, int origin) {
    if (!stream) return -1;
    atomic_fetch_add_explicit(&g_prof_fseek_calls, 1, memory_order_relaxed);

    if (!is_buf_stream(stream)) {
        return raw_fseek(stream, offset, origin);
    }

    buf_stream_t *s = (buf_stream_t *)stream;
    sceKernelLockLwMutex(&s->lock, 1, NULL);

    int64_t base = 0;
    if (origin == SEEK_SET) {
        base = 0;
    } else if (origin == SEEK_CUR) {
        base = s->pos;
    } else if (origin == SEEK_END) {
        base = s->file_size;
    } else {
        sceKernelUnlockLwMutex(&s->lock, 1);
        return -1;
    }

    int64_t target = base + (int64_t)offset;
    if (target < 0) {
        sceKernelUnlockLwMutex(&s->lock, 1);
        return -1;
    }

    // Keep all 16 x 32 KB LRU windows intact! Zero underlying fseek syscalls!
    s->pos = target;
    s->unget_ch = -1;

    sceKernelUnlockLwMutex(&s->lock, 1);
    return 0;
}

long ftell_soloader(FILE *stream) {
    if (!stream) return -1;

    if (!is_buf_stream(stream)) {
        return raw_ftell(stream);
    }

    buf_stream_t *s = (buf_stream_t *)stream;
    sceKernelLockLwMutex(&s->lock, 1, NULL);
    long p = (long)s->pos - (s->unget_ch >= 0 ? 1 : 0);
    sceKernelUnlockLwMutex(&s->lock, 1);
    return p;
}

int getc_soloader(FILE *stream) {
    if (!stream) return EOF;

    if (!is_buf_stream(stream)) {
        return raw_getc(stream);
    }

    uint8_t ch = 0;
    if (fread_soloader(&ch, 1, 1, stream) == 1) {
        return (int)ch;
    }
    return EOF;
}

int ungetc_soloader(int c, FILE *stream) {
    if (!stream || c == EOF) return EOF;

    if (!is_buf_stream(stream)) {
        return raw_ungetc(c, stream);
    }

    buf_stream_t *s = (buf_stream_t *)stream;
    sceKernelLockLwMutex(&s->lock, 1, NULL);
    s->unget_ch = (unsigned char)c;
    sceKernelUnlockLwMutex(&s->lock, 1);
    return (unsigned char)c;
}

int open_soloader(const char * path, int oflag, ...) {
    mode_t mode = 0666;
    if (((oflag & BIONIC_O_CREAT) == BIONIC_O_CREAT) ||
        ((oflag & BIONIC_O_TMPFILE) == BIONIC_O_TMPFILE)) {
        va_list args;
        va_start(args, oflag);
        mode = (mode_t)(va_arg(args, int));
        va_end(args);
    }

    const char *p = fix_path(path);
    oflag = oflags_bionic_to_newlib(oflag);
    int ret = open(p, oflag, mode);
    if (ret >= 0)
        l_debug("open(%s => %s, %x): %i", path, p, oflag, ret);
    else
        l_warn("open(%s => %s, %x): %i", path, p, oflag, ret);
    return ret;
}

int fstat_soloader(int fd, stat64_bionic * buf) {
    struct stat st;
    int res = fstat(fd, &st);

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("fstat(%i): %i", fd, res);
    return res;
}

int stat_soloader(const char * path, stat64_bionic * buf) {
    const char *p = fix_path(path);
    struct stat st;
    int res = stat(p, &st);

    if (res == 0)
        stat_newlib_to_bionic(&st, buf);

    l_debug("stat(%s => %s): %i", path, p, res);
    return res;
}

int fclose_soloader(FILE * f) {
    if (!f) return 0;

    if (is_buf_stream(f)) {
        buf_stream_t *s = (buf_stream_t *)f;
        sceKernelLockLwMutex(&s->lock, 1, NULL);
        int ret = s->fp ? raw_fclose(s->fp) : 0;
        s->fp = NULL;
        if (s->data) {
            free(s->data);
            s->data = NULL;
        }
        memset(s->slots, 0, sizeof(s->slots));
        s->lru_clock = 0;
        sceKernelUnlockLwMutex(&s->lock, 1);
        sceKernelDeleteLwMutex(&s->lock);
        atomic_store_explicit(&s->in_use, 0, memory_order_release);
        l_debug("fclose(buf %p): %i", f, ret);
        return ret;
    }

    int ret = raw_fclose(f);
    l_debug("fclose(%p): %i", f, ret);
    return ret;
}

int close_soloader(int fd) {
    int ret = close(fd);
    l_debug("close(%i): %i", fd, ret);
    return ret;
}

DIR* opendir_soloader(char* _pathname) {
    const char *p = fix_path(_pathname);
    DIR* ret = opendir(p);
    l_debug("opendir(\"%s\" => \"%s\"): %p", _pathname, p, ret);
    return ret;
}

struct dirent64_bionic * readdir_soloader(DIR * dir) {
    static _Thread_local struct dirent64_bionic dirent_tmp;

    struct dirent* ret = readdir(dir);
    l_debug("readdir(%p): %p", dir, ret);

    if (ret) {
        dirent64_bionic* entry_tmp = dirent_newlib_to_bionic(ret);
        memcpy(&dirent_tmp, entry_tmp, sizeof(dirent64_bionic));
        free(entry_tmp);
        return &dirent_tmp;
    }

    return NULL;
}

int readdir_r_soloader(DIR * dirp, dirent64_bionic * entry,
                       dirent64_bionic ** result) {
    struct dirent dirent_tmp;
    struct dirent * pdirent_tmp;

    int ret = readdir_r(dirp, &dirent_tmp, &pdirent_tmp);

    if (ret == 0) {
        dirent64_bionic* entry_tmp = dirent_newlib_to_bionic(&dirent_tmp);
        memcpy(entry, entry_tmp, sizeof(dirent64_bionic));
        *result = (pdirent_tmp != NULL) ? entry : NULL;
        free(entry_tmp);
    }

    l_debug("readdir_r(%p, %p, %p): %i", dirp, entry, result, ret);
    return ret;
}

int closedir_soloader(DIR * dir) {
    int ret = closedir(dir);
    l_debug("closedir(%p): %i", dir, ret);
    return ret;
}

int fcntl_soloader(int fd, int cmd, ...) {
    l_warn("fcntl(%i, %i, ...): not implemented", fd, cmd);
    return 0;
}

int ioctl_soloader(int fd, int request, ...) {
    l_warn("ioctl(%i, %i, ...): not implemented", fd, request);
    return 0;
}

int fsync_soloader(int fd) {
    int ret = fsync(fd);
    l_debug("fsync(%i): %i", fd, ret);
    return ret;
}

int chdir_soloader(const char *__path) {
    const char *p = fix_path(__path);

    const int ret = chdir(p);

    if (ret == 0)
        l_debug("chdir(%s => %s): %i", __path, p, ret);
    else
        l_warn("chdir(%s => %s): %i", __path, p, ret);

    return ret;
}

int mkdir_soloader(const char *_path, mode_t __mode) {
    const char *p = fix_path(_path);

    const int ret = mkdir(p, __mode);

    if (ret == 0)
        l_debug("mkdir(%s => %s, %u): %i", _path, p, __mode, ret);
    else
        l_warn("mkdir(%s => %s, %u): %i", _path, p, __mode, ret);

    return ret;
}

int remove_soloader(const char *pathname) {
    const char *p = fix_path(pathname);

    const int ret = remove(p);

    if (ret == 0)
        l_debug("remove(%s => %s): %i", pathname, p, ret);
    else
        l_warn("remove(%s => %s): %i", pathname, p, ret);

    return ret;
}

int rename_soloader(const char *old_filename, const char *new_filename) {
    const char *old_p = fix_path(old_filename);
    const char *new_p = fix_path(new_filename);

    const int ret = rename(old_p, new_p);

    if (ret == 0)
        l_debug("rename(%s => %s, %s => %s): %i", old_filename, old_p, new_filename, new_p, ret);
    else
        l_warn("rename(%s => %s, %s => %s): %i", old_filename, old_p, new_filename, new_p, ret);

    return ret;
}
