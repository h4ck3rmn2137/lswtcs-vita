/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022      Rinnegatamante
 * Copyright (C) 2022      GrapheneCt
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/pthr.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>

#include "utils/utils.h"
#include "utils/logger.h"

#define BIONIC_PTHREAD_COND_INITIALIZER              0x0000
#define BIONIC_PTHREAD_MUTEX_INITIALIZER             0x0000
#define BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER   0x4000
#define BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER  0x8000

// Valid heap pointers on PS Vita are always >= 0x81000000, while Bionic static
// initializers (0, 0x4000, 0x8000) are all < 0x10000.
#define BIONIC_VALID_PTR_THRESHOLD ((uintptr_t)0x10000)

#define PTHR_MIN_STACK_SIZE (512 * 1024)

enum {
    BIONIC_PTHREAD_MUTEX_NORMAL = 0,
    BIONIC_PTHREAD_MUTEX_RECURSIVE = 1,
    BIONIC_PTHREAD_MUTEX_ERRORCHECK = 2,

    BIONIC_PTHREAD_MUTEX_ERRORCHECK_NP = BIONIC_PTHREAD_MUTEX_ERRORCHECK,
    BIONIC_PTHREAD_MUTEX_RECURSIVE_NP  = BIONIC_PTHREAD_MUTEX_RECURSIVE,

    BIONIC_PTHREAD_MUTEX_DEFAULT = BIONIC_PTHREAD_MUTEX_NORMAL
};

#define PTHR_INLINE static inline __attribute__((always_inline))

static SceKernelLwMutexWork g_pthr_init_mutex;
static atomic_bool g_pthr_inited = ATOMIC_VAR_INIT(false);

// Thread affinity & priority registry (avoids self-modifying SO_CONTINUE hooks on multi-threaded entrypoints)
#define MAX_AFFINITY_RULES 12
typedef struct {
    void *entry_fn;
    SceInt32 cpu_mask;
    int priority; // 0 = leave default priority
} thread_affinity_rule_t;

static thread_affinity_rule_t g_affinity_rules[MAX_AFFINITY_RULES];
static size_t g_affinity_rule_count = 0;

typedef struct {
    void *(*start)(void *);
    void *param;
    SceInt32 cpu_mask;
    int priority;
} thread_trampoline_arg_t;

void pthr_init(void) {
    if (!atomic_load_explicit(&g_pthr_inited, memory_order_acquire)) {
        int ret = sceKernelCreateLwMutex(&g_pthr_init_mutex, "pthr_init_lock", 0, 0, NULL);
        if (ret < 0) {
            sceClibPrintf("Error: failed to create pthr init mutex: 0x%x\n", ret);
            return;
        }
        atomic_store_explicit(&g_pthr_inited, true, memory_order_release);
    }
}

void pthr_register_thread_rule(void *entry_fn, SceInt32 cpu_mask, int priority) {
    if (!entry_fn || g_affinity_rule_count >= MAX_AFFINITY_RULES) {
        return;
    }
    g_affinity_rules[g_affinity_rule_count].entry_fn = entry_fn;
    g_affinity_rules[g_affinity_rule_count].cpu_mask = cpu_mask;
    g_affinity_rules[g_affinity_rule_count].priority = priority;
    g_affinity_rule_count++;
}

void pthr_register_thread_affinity(void *entry_fn, SceInt32 cpu_mask) {
    pthr_register_thread_rule(entry_fn, cpu_mask, 0);
}

static const thread_affinity_rule_t *lookup_thread_rule(void *entry_fn) {
    for (size_t i = 0; i < g_affinity_rule_count; ++i) {
        if (g_affinity_rules[i].entry_fn == entry_fn) {
            return &g_affinity_rules[i];
        }
    }
    return NULL;
}

static void *thread_affinity_trampoline(void *raw_arg) {
    thread_trampoline_arg_t *arg = (thread_trampoline_arg_t *)raw_arg;
    void *(*start)(void *) = arg->start;
    void *param = arg->param;
    SceInt32 cpu_mask = arg->cpu_mask;
    int priority = arg->priority;
    free(arg);

    SceUID self = sceKernelGetThreadId();
    if (cpu_mask != 0) {
        int ret = sceKernelChangeThreadCpuAffinityMask(self, cpu_mask);
        if (ret < 0 && cpu_mask == (SceInt32)SCE_KERNEL_CPU_MASK_SYSTEM) {
            // Fallback to core 2 when 4th core (CapUnlocker) is unavailable
            sceKernelChangeThreadCpuAffinityMask(self, SCE_KERNEL_CPU_MASK_USER_2);
        }
    }
    if (priority > 0) {
        sceKernelChangeThreadPriority(self, priority);
    }

    return start(param);
}

static inline int translate_bionic_mutex_type(int bionic_type) {
    switch (bionic_type) {
        case BIONIC_PTHREAD_MUTEX_RECURSIVE:
            return PTHREAD_MUTEX_RECURSIVE;
        case BIONIC_PTHREAD_MUTEX_ERRORCHECK:
            return PTHREAD_MUTEX_ERRORCHECK;
        case BIONIC_PTHREAD_MUTEX_NORMAL:
        default:
            return PTHREAD_MUTEX_NORMAL;
    }
}

// null check for `attr` must be performed before this
PTHR_INLINE int _attr_t_static_init(pthread_attr_t_bionic * attr) {
    if (attr->magic != 0x42424242) {
        pthread_attr_t *real = (pthread_attr_t *)malloc(sizeof(pthread_attr_t));
        if (!real) return ENOMEM;
        int ret = pthread_attr_init(real);
        if (ret != 0) {
            free(real);
            return ret;
        }
        attr->real_ptr = real;
        attr->stack_size = 0;
        attr->magic = 0x42424242;
        return 0;
    }
    return 0;
}

// Slow path for one-time lazy mutex initialization (double-checked locking)
static int _mutex_t_init_slow(pthread_mutex_t_bionic *mutex, const pthread_mutexattr_t *attr) {
    if (!atomic_load_explicit(&g_pthr_inited, memory_order_acquire)) {
        pthr_init();
    }

    sceKernelLockLwMutex(&g_pthr_init_mutex, 1, NULL);

    uintptr_t cur = __atomic_load_n((uintptr_t *)&mutex->real_ptr, __ATOMIC_RELAXED);
    if (cur >= BIONIC_VALID_PTR_THRESHOLD) {
        sceKernelUnlockLwMutex(&g_pthr_init_mutex, 1);
        return 0;
    }

    int kind = PTHREAD_MUTEX_NORMAL;
    if (attr) {
        pthread_mutexattr_gettype((pthread_mutexattr_t *)attr, &kind);
    } else {
        if (cur == BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER)
            kind = PTHREAD_MUTEX_RECURSIVE;
        else if (cur == BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER)
            kind = PTHREAD_MUTEX_ERRORCHECK;
        else
            kind = PTHREAD_MUTEX_NORMAL;
    }

    pthread_mutex_t *real = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    if (!real) {
        sceKernelUnlockLwMutex(&g_pthr_init_mutex, 1);
        return ENOMEM;
    }

    pthread_mutexattr_t mutattr;
    pthread_mutexattr_init(&mutattr);
    pthread_mutexattr_settype(&mutattr, kind);
    int ret = pthread_mutex_init(real, &mutattr);
    pthread_mutexattr_destroy(&mutattr);

    if (ret == 0) {
        __atomic_store_n((uintptr_t *)&mutex->real_ptr, (uintptr_t)real, __ATOMIC_RELEASE);
    } else {
        free(real);
        l_error("mutex initialization for %p has failed (%d)", mutex, ret);
    }

    sceKernelUnlockLwMutex(&g_pthr_init_mutex, 1);
    return ret;
}

// Lock-free fast-path: zero global locks, zero linear scans, no 1024-object limit
PTHR_INLINE pthread_mutex_t *_mutex_get_or_init(pthread_mutex_t_bionic *mutex) {
    uintptr_t ptr = __atomic_load_n((uintptr_t *)&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if (__builtin_expect(ptr >= BIONIC_VALID_PTR_THRESHOLD, 1)) {
        return (pthread_mutex_t *)ptr;
    }
    if (_mutex_t_init_slow(mutex, NULL) != 0) {
        return NULL;
    }
    return (pthread_mutex_t *)__atomic_load_n((uintptr_t *)&mutex->real_ptr, __ATOMIC_ACQUIRE);
}

// Slow path for one-time lazy condvar initialization
static int _cond_t_init_slow(pthread_cond_t_bionic *cond, const pthread_condattr_t *attr) {
    if (!atomic_load_explicit(&g_pthr_inited, memory_order_acquire)) {
        pthr_init();
    }

    sceKernelLockLwMutex(&g_pthr_init_mutex, 1, NULL);

    uintptr_t cur = __atomic_load_n((uintptr_t *)&cond->real_ptr, __ATOMIC_RELAXED);
    if (cur >= BIONIC_VALID_PTR_THRESHOLD) {
        sceKernelUnlockLwMutex(&g_pthr_init_mutex, 1);
        return 0;
    }

    pthread_cond_t *real = (pthread_cond_t *)malloc(sizeof(pthread_cond_t));
    if (!real) {
        sceKernelUnlockLwMutex(&g_pthr_init_mutex, 1);
        return ENOMEM;
    }

    int ret = pthread_cond_init(real, attr);
    if (ret == 0) {
        __atomic_store_n((uintptr_t *)&cond->real_ptr, (uintptr_t)real, __ATOMIC_RELEASE);
    } else {
        free(real);
        l_error("cond initialization for %p has failed (%d)", cond, ret);
    }

    sceKernelUnlockLwMutex(&g_pthr_init_mutex, 1);
    return ret;
}

PTHR_INLINE pthread_cond_t *_cond_get_or_init(pthread_cond_t_bionic *cond) {
    uintptr_t ptr = __atomic_load_n((uintptr_t *)&cond->real_ptr, __ATOMIC_ACQUIRE);
    if (__builtin_expect(ptr >= BIONIC_VALID_PTR_THRESHOLD, 1)) {
        return (pthread_cond_t *)ptr;
    }
    if (_cond_t_init_slow(cond, NULL) != 0) {
        return NULL;
    }
    return (pthread_cond_t *)__atomic_load_n((uintptr_t *)&cond->real_ptr, __ATOMIC_ACQUIRE);
}

int pthread_create_soloader(pthread_t *thread, const pthread_attr_t_bionic *attr, void *(*start)(void *), void *param) {
    int ret;
    const thread_affinity_rule_t *rule = lookup_thread_rule((void *)start);

    void *(*entry)(void *) = start;
    void *entry_arg = param;
    thread_trampoline_arg_t *tramp = NULL;

    if (rule && (rule->cpu_mask != 0 || rule->priority > 0)) {
        tramp = (thread_trampoline_arg_t *)malloc(sizeof(thread_trampoline_arg_t));
        if (tramp) {
            tramp->start = start;
            tramp->param = param;
            tramp->cpu_mask = rule->cpu_mask;
            tramp->priority = rule->priority;
            entry = thread_affinity_trampoline;
            entry_arg = tramp;
        }
    }

    if (!attr) {
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, PTHR_MIN_STACK_SIZE);
        ret = pthread_create(thread, &a, entry, entry_arg);
        pthread_attr_destroy(&a);
    } else {
        pthread_attr_t_bionic *mut_attr = (pthread_attr_t_bionic *)attr;
        _attr_t_static_init(mut_attr);
        size_t req_stack = mut_attr->stack_size;
        if (req_stack < PTHR_MIN_STACK_SIZE) {
            pthread_attr_setstacksize(mut_attr->real_ptr, PTHR_MIN_STACK_SIZE);
        }
        ret = pthread_create(thread, mut_attr->real_ptr, entry, entry_arg);
    }

    if (ret != 0 && tramp) {
        free(tramp);
    }

    return ret;
}

int pthread_mutexattr_init_soloader(pthread_mutexattr_t *attr) {
    return pthread_mutexattr_init(attr);
}

int pthread_mutexattr_settype_soloader(pthread_mutexattr_t *attr, int type) {
    return pthread_mutexattr_settype(attr, translate_bionic_mutex_type(type));
}

int pthread_mutexattr_destroy_soloader(pthread_mutexattr_t *attr) {
    return pthread_mutexattr_destroy(attr);
}

int pthread_kill_soloader(pthread_t thread, int sig) {
    return pthread_kill(thread, sig);
}

int pthread_mutex_init_soloader(pthread_mutex_t_bionic *uid, const pthread_mutexattr_t *attr) {
    if (!uid) return EINVAL;
    // Explicit init always resets slot before creating a fresh mutex
    __atomic_store_n((uintptr_t *)&uid->real_ptr, 0, __ATOMIC_RELAXED);
    return _mutex_t_init_slow(uid, attr);
}

int pthread_mutex_destroy_soloader(pthread_mutex_t_bionic *mutex) {
    if (!mutex) return 0;

    uintptr_t ptr = __atomic_exchange_n((uintptr_t *)&mutex->real_ptr, 0, __ATOMIC_ACQ_REL);
    if (ptr < BIONIC_VALID_PTR_THRESHOLD) {
        // Static initializer that was never locked — nothing to destroy or free
        return 0;
    }

    int ret = pthread_mutex_destroy((pthread_mutex_t *)ptr);
    free((void *)ptr);
    return ret;
}

int pthread_mutex_lock_soloader(pthread_mutex_t_bionic *mutex) {
    if (!mutex) return EINVAL;
    pthread_mutex_t *real = _mutex_get_or_init(mutex);
    if (!real) return ENOMEM;
    return pthread_mutex_lock(real);
}

int pthread_mutex_trylock_soloader(pthread_mutex_t_bionic *mutex) {
    if (!mutex) return EINVAL;
    pthread_mutex_t *real = _mutex_get_or_init(mutex);
    if (!real) return ENOMEM;
    return pthread_mutex_trylock(real);
}

int pthread_mutex_unlock_soloader(pthread_mutex_t_bionic *mutex) {
    if (!mutex) return EINVAL;
    uintptr_t ptr = __atomic_load_n((uintptr_t *)&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if (ptr < BIONIC_VALID_PTR_THRESHOLD) return EINVAL;
    return pthread_mutex_unlock((pthread_mutex_t *)ptr);
}

int pthread_join_soloader(pthread_t thread, void **value_ptr) {
    return pthread_join(thread, value_ptr);
}

int pthread_condattr_init_soloader(pthread_condattr_t *attr) {
    if (!attr) return EINVAL;
    return pthread_condattr_init(attr);
}

int pthread_condattr_destroy_soloader(pthread_condattr_t *attr) {
    if (!attr) return EINVAL;
    return pthread_condattr_destroy(attr);
}

int pthread_cond_init_soloader(pthread_cond_t_bionic *cond, const pthread_condattr_t *attr) {
    if (!cond) return EINVAL;
    __atomic_store_n((uintptr_t *)&cond->real_ptr, 0, __ATOMIC_RELAXED);
    return _cond_t_init_slow(cond, attr);
}

int pthread_cond_destroy_soloader(pthread_cond_t_bionic *cond) {
    if (!cond) return 0;

    uintptr_t ptr = __atomic_exchange_n((uintptr_t *)&cond->real_ptr, 0, __ATOMIC_ACQ_REL);
    if (ptr < BIONIC_VALID_PTR_THRESHOLD) {
        return 0;
    }

    int ret = pthread_cond_destroy((pthread_cond_t *)ptr);
    free((void *)ptr);
    return ret;
}

int pthread_cond_signal_soloader(pthread_cond_t_bionic *cond) {
    if (!cond) return EINVAL;
    pthread_cond_t *real = _cond_get_or_init(cond);
    if (!real) return ENOMEM;
    return pthread_cond_signal(real);
}

int pthread_cond_timedwait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex, struct timespec *abstime) {
    if (!cond || !mutex) return EINVAL;
    pthread_cond_t *real_c = _cond_get_or_init(cond);
    pthread_mutex_t *real_m = _mutex_get_or_init(mutex);
    if (!real_c || !real_m) return ENOMEM;
    return pthread_cond_timedwait(real_c, real_m, abstime);
}

int pthread_cond_wait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex) {
    if (!cond || !mutex) return EINVAL;
    pthread_cond_t *real_c = _cond_get_or_init(cond);
    pthread_mutex_t *real_m = _mutex_get_or_init(mutex);
    if (!real_c || !real_m) return ENOMEM;
    return pthread_cond_wait(real_c, real_m);
}

int pthread_cond_broadcast_soloader(pthread_cond_t_bionic *cond) {
    if (!cond) return EINVAL;
    pthread_cond_t *real = _cond_get_or_init(cond);
    if (!real) return ENOMEM;
    return pthread_cond_broadcast(real);
}

int pthread_attr_init_soloader(pthread_attr_t_bionic *attr) {
    if (!attr) return EINVAL;
    attr->magic = 0;
    return _attr_t_static_init(attr);
}

int pthread_attr_destroy_soloader(pthread_attr_t_bionic *attr) {
    if (!attr) return 0;
    if (attr->magic != 0x42424242) return 0;

    int ret = pthread_attr_destroy(attr->real_ptr);
    free(attr->real_ptr);
    attr->real_ptr = NULL;
    attr->magic = 0x0;

    return ret;
}

int pthread_attr_setdetachstate_soloader(pthread_attr_t_bionic *attr, int state) {
    if (!attr) return EINVAL;
    _attr_t_static_init(attr);
    return pthread_attr_setdetachstate(attr->real_ptr, state);
}

int pthread_attr_setstacksize_soloader(pthread_attr_t_bionic *attr, size_t stacksize) {
    if (!attr) return EINVAL;
    _attr_t_static_init(attr);
    attr->stack_size = stacksize;
    size_t final_size = stacksize < PTHR_MIN_STACK_SIZE ? PTHR_MIN_STACK_SIZE : stacksize;
    return pthread_attr_setstacksize(attr->real_ptr, final_size);
}

int pthread_setschedparam_soloader(pthread_t thread, int policy, const struct sched_param *param) {
    return pthread_setschedparam(thread, policy, param);
}

int pthread_getschedparam_soloader(pthread_t thread, int *policy, struct sched_param *param) {
    return pthread_getschedparam(thread, policy, param);
}

int pthread_detach_soloader(pthread_t thread) {
    return pthread_detach(thread);
}

int pthread_equal_soloader(const pthread_t t1, const pthread_t t2) {
    if (t1 == t2)
        return 1;
    if (!t1 || !t2)
        return 0;
    return pthread_equal(t1, t2);
}

pthread_t pthread_self_soloader() {
    return pthread_self();
}

// Proper 3-state pthread_once: 0 = uninitialized, 1 = in progress, 2 = completed
int pthread_once_soloader(volatile int *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine)
        return EINVAL;

    if (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 2) {
        return 0;
    }

    int expected = 0;
    if (__atomic_compare_exchange_n(once_control, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        (*init_routine)();
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) != 2) {
            sceKernelDelayThread(100);
        }
    }
    return 0;
}

#ifndef MAX_TASK_COMM_LEN
#define MAX_TASK_COMM_LEN 16
#endif

int pthread_setname_np_soloader(pthread_t thread, const char* thread_name) {
    if (thread == 0 || thread_name == NULL) {
        return EINVAL;
    }
    size_t thread_name_len = strlen(thread_name);
    if (thread_name_len >= MAX_TASK_COMM_LEN) {
        return ERANGE;
    }

    l_debug("PTHREAD: pthread_setname_np with name %s for thread:0x%x", thread_name, (unsigned int)pthread_self());
    return 0;
}

int sem_destroy_soloader(int * uid) {
    if (!uid || sceKernelDeleteSema(*uid) < 0)
        return -1;
    return 0;
}

int sem_getvalue_soloader(int * uid, int * sval) {
    if (!uid || !sval) return -1;
    SceKernelSemaInfo info;
    info.size = sizeof(SceKernelSemaInfo);

    if (sceKernelGetSemaInfo(*uid, &info) < 0) return -1;
    *sval = info.currentCount;
    return 0;
}

int sem_init_soloader(int * uid, int pshared, unsigned int value) {
    if (!uid) return -1;
    *uid = sceKernelCreateSema("sema", 0, (int) value, 0x7fffffff, NULL);
    if (*uid < 0)
        return -1;
    return 0;
}

int sem_post_soloader(int * uid) {
    if (!uid || sceKernelSignalSema(*uid, 1) < 0)
        return -1;
    return 0;
}

int sem_timedwait_soloader(int * uid, const struct timespec * abstime) {
    if (!uid) return -1;
    if (sceKernelPollSema(*uid, 1) >= 0)
        return 0;
    if (!abstime) return -1;
    long long now = (long long) current_timestamp_ms() * 1000LL; // us
    long long deadline = (long long) abstime->tv_sec * 1000000LL + abstime->tv_nsec / 1000LL; // us
    if (deadline <= now) return -1;
    SceUInt timeout_real = (SceUInt)(deadline - now);
    if (sceKernelWaitSema(*uid, 1, &timeout_real) < 0)
        return -1;
    return 0;
}

int sem_trywait_soloader(int * uid) {
    if (!uid || sceKernelPollSema(*uid, 1) < 0)
        return -1;
    return 0;
}

int sem_wait_soloader(int * uid) {
    if (!uid || sceKernelWaitSema(*uid, 1, NULL) < 0)
        return -1;
    return 0;
}
