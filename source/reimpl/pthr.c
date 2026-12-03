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

#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>

#include "utils/utils.h"
#include "utils/logger.h"

#define PTHR_MAX_OBJECTS 1024

#define BIONIC_PTHREAD_COND_INITIALIZER              0
#define BIONIC_PTHREAD_MUTEX_INITIALIZER             0
#define BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER   0x4000
#define BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER  0x8000

enum {
    BIONIC_PTHREAD_MUTEX_NORMAL = 0,
    BIONIC_PTHREAD_MUTEX_RECURSIVE = 1,
    BIONIC_PTHREAD_MUTEX_ERRORCHECK = 2,

    BIONIC_PTHREAD_MUTEX_ERRORCHECK_NP = BIONIC_PTHREAD_MUTEX_ERRORCHECK,
    BIONIC_PTHREAD_MUTEX_RECURSIVE_NP  = BIONIC_PTHREAD_MUTEX_RECURSIVE,

    BIONIC_PTHREAD_MUTEX_DEFAULT = BIONIC_PTHREAD_MUTEX_NORMAL
};

#define PTHR_INLINE static inline __attribute__((always_inline))

void * initializedObjects[PTHR_MAX_OBJECTS] = {0};
static SceKernelLwMutexWork pthr_mutex;
static volatile short int pthr_mutex_inited = 0;

#define PTHR_LOCK \
    if (!pthr_mutex_inited) { \
        int ret = sceKernelCreateLwMutex(&pthr_mutex, "log_lock", 0, 0, NULL); \
        if (ret < 0) { \
            sceClibPrintf("Error: failed to create pthr mutex: 0x%x\n", ret); \
            return 0; \
        } \
        pthr_mutex_inited = 1; \
    } \
    sceKernelLockLwMutex(&pthr_mutex, 1, NULL);

#define PTHR_UNLOCK \
    if (pthr_mutex_inited) { \
        sceKernelUnlockLwMutex(&pthr_mutex, 1); \
    }

int isObjectInitialized(const void * mut) {
    PTHR_LOCK
    for (int i = 0; i < PTHR_MAX_OBJECTS; ++i) {
        if (initializedObjects[i] == mut) {
            PTHR_UNLOCK
            return 1;
        }
    }
    PTHR_UNLOCK
    return 0;
}

int rememberObject(void * mut) {
    PTHR_LOCK
    for (int i = 0; i < PTHR_MAX_OBJECTS; ++i) {
        if (initializedObjects[i] == 0) {
            initializedObjects[i] = mut;
            PTHR_UNLOCK
            return 1;
        }
    }
    PTHR_UNLOCK
    return 0;
}

int forgetObject(const void * mut) {
    PTHR_LOCK
    for (int i = 0; i < PTHR_MAX_OBJECTS; ++i) {
        if (initializedObjects[i] == mut) {
            initializedObjects[i] = 0;
            PTHR_UNLOCK
            return 1;
        }
    }
    PTHR_UNLOCK
    return 0;
}

// null check for `attr` must be performed before this
PTHR_INLINE int _attr_t_static_init(pthread_attr_t_bionic * attr) {
    if (attr->magic != 0x42424242) {
        attr->magic = 0x42424242;
        attr->real_ptr = malloc(sizeof(pthread_attr_t));
        return pthread_attr_init(attr->real_ptr);
    }
    return 0;
}

/*
 * bionic's pthread_mutex_t / pthread_cond_t are one 32-bit word. We keep a
 * pointer to the real (pthread-embedded) object in it. The word is either a
 * bionic static initializer (0, or 0x4000 / 0x8000 for recursive /
 * errorcheck mutexes) or our heap pointer, so "initialized?" is a value
 * check. (This replaces a 1024-entry table of initialized addresses: once
 * Steam Link had made more objects than that, every lock/wait/signal on a
 * new object silently got a fresh object, so condition signals were lost and
 * waits only ended on their timeouts.) Lazy init publishes the new object
 * with a compare-and-swap so racing threads agree on one.
 */
static inline int pthr_is_static(uintptr_t v) {
    return v == BIONIC_PTHREAD_MUTEX_INITIALIZER || v == BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER ||
           v == BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER;
}

static pthread_mutex_t *pthr_new_mutex(int kind) {
    pthread_mutex_t *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, kind);
    int ret = pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
    if (ret != 0) { l_error("mutex init failed: %d", ret); free(m); return NULL; }
    return m;
}

/* Real mutex behind a bionic one, created on first use for static initializers. */
static pthread_mutex_t *pthr_real_mutex(pthread_mutex_t_bionic *mutex) {
    uintptr_t v = __atomic_load_n((uintptr_t *)&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if (!pthr_is_static(v)) return (pthread_mutex_t *)v;
    int kind = v == BIONIC_PTHREAD_RECURSIVE_MUTEX_INITIALIZER ? PTHREAD_MUTEX_RECURSIVE
             : v == BIONIC_PTHREAD_ERRORCHECK_MUTEX_INITIALIZER ? PTHREAD_MUTEX_ERRORCHECK : PTHREAD_MUTEX_NORMAL;
    pthread_mutex_t *m = pthr_new_mutex(kind);
    if (!m) return NULL;
    if (__atomic_compare_exchange_n((uintptr_t *)&mutex->real_ptr, &v, (uintptr_t)m, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE))
        return m;
    pthread_mutex_destroy(m); /* another thread won; v now holds its object */
    free(m);
    return (pthread_mutex_t *)v;
}

/* A cond plus its clock: bionic conds can time out against CLOCK_MONOTONIC
 * (pthread_condattr_setclock); pthread-embedded only knows realtime. */
typedef struct {
    pthread_cond_t c; /* first, so the box and the cond share an address */
    int monotonic;
} pthr_cond_box;

static pthread_cond_t *pthr_new_cond(const pthread_condattr_t *attr) {
    pthr_cond_box *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    int ret = pthread_cond_init(&b->c, attr);
    if (ret != 0) { l_error("cond init failed: %d", ret); free(b); return NULL; }
    return &b->c;
}

static pthread_cond_t *pthr_real_cond(pthread_cond_t_bionic *cond) {
    uintptr_t v = __atomic_load_n((uintptr_t *)&cond->real_ptr, __ATOMIC_ACQUIRE);
    if (v != BIONIC_PTHREAD_COND_INITIALIZER) return (pthread_cond_t *)v;
    pthread_cond_t *c = pthr_new_cond(NULL);
    if (!c) return NULL;
    if (__atomic_compare_exchange_n((uintptr_t *)&cond->real_ptr, &v, (uintptr_t)c, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE))
        return c;
    pthread_cond_destroy(c);
    free(c);
    return (pthread_cond_t *)v;
}

int pthread_create_soloader(pthread_t *thread, const pthread_attr_t_bionic *attr, void *(*start)(void *), void *param) {
    int ret;

    if (!attr) {
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 512 * 1024);
        ret = pthread_create(thread, &a, start, param);
        pthread_attr_destroy(&a);
    } else{
        _attr_t_static_init((pthread_attr_t_bionic *) attr);
        pthread_attr_setstacksize(attr->real_ptr, 512 * 1024);
        ret = pthread_create(thread, attr->real_ptr, start, param);
    }

    return ret;
}

int pthread_mutexattr_init_soloader(pthread_mutexattr_t *attr)
{
    return pthread_mutexattr_init(attr);
}

int pthread_mutexattr_settype_soloader(pthread_mutexattr_t *attr, int type)
{
    return pthread_mutexattr_settype(attr, type);
}

int pthread_mutexattr_destroy_soloader(pthread_mutexattr_t *attr)
{
    return pthread_mutexattr_destroy(attr);
}

int pthread_kill_soloader(pthread_t thread, int sig)
{
    return pthread_kill(thread, sig);
}

int pthread_mutex_init_soloader(pthread_mutex_t_bionic *uid, const pthread_mutexattr_t *attr)
{
    if (!uid) return EINVAL;
    int kind = PTHREAD_MUTEX_NORMAL;
    if (attr) pthread_mutexattr_gettype((pthread_mutexattr_t *)attr, &kind);
    /* Explicit init: the word may hold garbage (reused memory), so overwrite it. */
    pthread_mutex_t *m = pthr_new_mutex(kind);
    if (!m) return ENOMEM;
    __atomic_store_n((uintptr_t *)&uid->real_ptr, (uintptr_t)m, __ATOMIC_RELEASE);
    return 0;
}

int pthread_mutex_destroy_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return 0;
    uintptr_t v = __atomic_exchange_n((uintptr_t *)&mutex->real_ptr, 0, __ATOMIC_ACQ_REL);
    if (pthr_is_static(v)) return 0; /* static initializer, never locked: nothing to free */
    int ret = pthread_mutex_destroy((pthread_mutex_t *)v);
    free((void *)v);
    return ret;
}

/* Diagnostics: time one watched thread spends blocked in pthread_mutex_lock. */
SceUID pthr_watch_thread;
uint64_t pthr_watch_lock_us;
uint32_t pthr_watch_lock_max, pthr_watch_lock_slow;

int pthread_mutex_lock_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return EINVAL;
    pthread_mutex_t *m = pthr_real_mutex(mutex);
    if (!m) return ENOMEM;
    if (!pthr_watch_thread || sceKernelGetThreadId() != pthr_watch_thread) return pthread_mutex_lock(m);
    if (pthread_mutex_trylock(m) == 0) return 0;
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    int r = pthread_mutex_lock(m);
    uint32_t us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    pthr_watch_lock_us += us;
    pthr_watch_lock_slow++;
    if (us > pthr_watch_lock_max) pthr_watch_lock_max = us;
    return r;
}

int pthread_mutex_trylock_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return EINVAL;
    pthread_mutex_t *m = pthr_real_mutex(mutex);
    return m ? pthread_mutex_trylock(m) : ENOMEM;
}

int pthread_mutex_unlock_soloader(pthread_mutex_t_bionic *mutex)
{
    if (!mutex) return EINVAL;
    uintptr_t v = __atomic_load_n((uintptr_t *)&mutex->real_ptr, __ATOMIC_ACQUIRE);
    if (pthr_is_static(v)) return EPERM;
    return pthread_mutex_unlock((pthread_mutex_t *)v);
}

int pthread_join_soloader(pthread_t thread, void **value_ptr)
{
    return pthread_join(thread, value_ptr);
}

int pthread_condattr_init_soloader(pthread_condattr_t *attr)
{
    if (!attr) return EINVAL;
    return pthread_condattr_init(attr);
}

int pthread_condattr_destroy_soloader(pthread_condattr_t *attr)
{
    if (!attr) return EINVAL;
    return pthread_condattr_destroy(attr);
}

int pthread_cond_init_soloader(pthread_cond_t_bionic *cond,
                               const pthread_condattr_t *attr)
{
    if (!cond) return EINVAL;
    pthread_cond_t *c = pthr_new_cond(attr);
    if (!c) return ENOMEM;
    __atomic_store_n((uintptr_t *)&cond->real_ptr, (uintptr_t)c, __ATOMIC_RELEASE);
    return 0;
}

/* Mark a cond's timeouts as CLOCK_MONOTONIC (see sl_pthread_cond_timedwait). */
int pthread_cond_set_monotonic_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return EINVAL;
    pthread_cond_t *c = pthr_real_cond(cond);
    if (!c) return ENOMEM;
    ((pthr_cond_box *)c)->monotonic = 1;
    return 0;
}

int pthread_cond_is_monotonic_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return 0;
    uintptr_t v = __atomic_load_n((uintptr_t *)&cond->real_ptr, __ATOMIC_ACQUIRE);
    return v != BIONIC_PTHREAD_COND_INITIALIZER && ((pthr_cond_box *)v)->monotonic;
}

int pthread_cond_destroy_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return 0;
    uintptr_t v = __atomic_exchange_n((uintptr_t *)&cond->real_ptr, 0, __ATOMIC_ACQ_REL);
    if (v == BIONIC_PTHREAD_COND_INITIALIZER) return 0;
    int ret = pthread_cond_destroy((pthread_cond_t *)v);
    free((void *)v);
    return ret;
}

int pthread_cond_signal_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return EINVAL;
    pthread_cond_t *c = pthr_real_cond(cond);
    return c ? pthread_cond_signal(c) : ENOMEM;
}

/*
 * Timed waits. pthread-embedded measures an absolute deadline against newlib's
 * CLOCK_REALTIME (its ftime()), and turns the remaining milliseconds into
 * microseconds in 32 bits, so a wait longer than ~71 minutes wraps to a random
 * length. Bionic callers give a deadline on bionic's clocks, so convert the
 * deadline into a relative wait, cap it at an hour (an early return is a legal
 * spurious wakeup), and rebuild the deadline on newlib's clock.
 * pthread-embedded also returns newlib's ETIMEDOUT (116); bionic's is 110, and
 * libc++ throws on any other non-zero code.
 */
#define BIONIC_ETIMEDOUT 110
#define PTHR_MAX_WAIT_NS (3600LL * 1000000000LL)
extern int clock_gettime_soloader(int clock_id, struct timespec *tp);

int pthread_cond_timedwait_rel_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex, long long rel_ns)
{
    if (!cond || !mutex) return EINVAL;
    pthread_cond_t *c = pthr_real_cond(cond);
    pthread_mutex_t *m = pthr_real_mutex(mutex);
    if (!c || !m) return ENOMEM;
    if (rel_ns < 0) rel_ns = 0;
    bool capped = rel_ns > PTHR_MAX_WAIT_NS;
    if (capped) rel_ns = PTHR_MAX_WAIT_NS;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now); /* the clock pthread-embedded's ftime() reads */
    long long t = (long long)now.tv_sec * 1000000000LL + now.tv_nsec + rel_ns;
    struct timespec abs = { .tv_sec = (time_t)(t / 1000000000LL), .tv_nsec = (long)(t % 1000000000LL) };
    int r = pthread_cond_timedwait(c, m, &abs);
    if (r == ETIMEDOUT) return capped ? 0 : BIONIC_ETIMEDOUT;
    return r;
}

/* abstime is on bionic's CLOCK_REALTIME (the default cond clock). */
int pthread_cond_timedwait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex, struct timespec *abstime)
{
    if (!abstime) return pthread_cond_wait_soloader(cond, mutex);
    struct timespec now;
    clock_gettime_soloader(0 /* BIONIC_CLOCK_REALTIME */, &now);
    long long rel = (long long)(abstime->tv_sec - now.tv_sec) * 1000000000LL + (abstime->tv_nsec - now.tv_nsec);
    return pthread_cond_timedwait_rel_soloader(cond, mutex, rel);
}


int pthread_cond_wait_soloader(pthread_cond_t_bionic *cond, pthread_mutex_t_bionic *mutex)
{
    if (!cond || !mutex) return EINVAL;
    pthread_cond_t *c = pthr_real_cond(cond);
    pthread_mutex_t *m = pthr_real_mutex(mutex);
    if (!c || !m) return ENOMEM;
    return pthread_cond_wait(c, m);
}

int pthread_cond_broadcast_soloader(pthread_cond_t_bionic *cond)
{
    if (!cond) return EINVAL;
    pthread_cond_t *c = pthr_real_cond(cond);
    return c ? pthread_cond_broadcast(c) : ENOMEM;
}

int pthread_attr_init_soloader(pthread_attr_t_bionic *attr)
{
    if (!attr) return EINVAL;

    return _attr_t_static_init(attr);
}

int pthread_attr_destroy_soloader(pthread_attr_t_bionic *attr)
{
    if (!attr) return 0;
    if (attr->magic != 0x42424242) return 0;

    int ret = pthread_attr_destroy(attr->real_ptr);
    free(attr->real_ptr);
    attr->magic = 0x0;

    return ret;
}

int pthread_attr_setdetachstate_soloader(pthread_attr_t_bionic *attr, int state)
{
    if (!attr) return -1;
    _attr_t_static_init(attr);
    state = !state; // pthread-embedded has JOINABLE/DETACHED swapped compared to BIONIC...
    return pthread_attr_setdetachstate(attr->real_ptr, state);
}

int pthread_attr_setstacksize_soloader(pthread_attr_t_bionic *attr, size_t stacksize) {
    if (!attr) return -1;
    _attr_t_static_init(attr);
    return pthread_attr_setstacksize(attr->real_ptr, stacksize);
}

int pthread_setschedparam_soloader(pthread_t thread, int policy,
                                   const struct sched_param *param)
{
   return pthread_setschedparam(thread, policy, param);
}

int pthread_getschedparam_soloader(pthread_t thread, int *policy,
                                   struct sched_param *param)
{
    return pthread_getschedparam(thread, policy, param);
}

int pthread_detach_soloader(pthread_t thread)
{
    return pthread_detach(thread);
}

int pthread_equal_soloader(const pthread_t t1, const pthread_t t2)
{
    if (t1 == t2)
        return 1;
    if (!t1 || !t2)
        return 0;
    return pthread_equal(t1, t2);
}

pthread_t pthread_self_soloader()
{
    return pthread_self();
}

int pthread_once_soloader(volatile int *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine)
        return -1;
    if (__sync_lock_test_and_set(once_control, 1) == 0)
        (*init_routine)();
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

    sceClibPrintf("PTHREAD: pthread_setname_np with name %s for thread:0x%x\n", thread_name, pthread_self());

    return 0;
}

int sem_destroy_soloader(int * uid) {
    if (sceKernelDeleteSema(*uid) < 0)
        return -1;
    return 0;
}

int sem_getvalue_soloader (int * uid, int * sval) {
    SceKernelSemaInfo info;
    info.size = sizeof(SceKernelSemaInfo);

    if (sceKernelGetSemaInfo(*uid, &info) < 0) return -1;
    if (!sval) sval = malloc(sizeof(int32_t));
    *sval = info.currentCount;
    return 0;
}

int sem_init_soloader (int * uid, int pshared, unsigned int value) {
    *uid = sceKernelCreateSema("sema", 0, (int) value, 0x7fffffff, NULL);
    if (*uid < 0)
        return -1;
    return 0;
}

int sem_post_soloader (int * uid) {
    if (sceKernelSignalSema(*uid, 1) < 0)
        return -1;
    return 0;
}

/* abstime is on bionic's CLOCK_REALTIME. (The old version gave up when the
 * deadline was still ahead and waited ~forever once it had passed.) */
int sem_timedwait_soloader (int * uid, const struct timespec * abstime) {
    if (!abstime) return sem_wait_soloader(uid);
    struct timespec now;
    clock_gettime_soloader(0 /* BIONIC_CLOCK_REALTIME */, &now);
    long long rel_us = (long long)(abstime->tv_sec - now.tv_sec) * 1000000LL + (abstime->tv_nsec - now.tv_nsec) / 1000;
    if (rel_us < 0) rel_us = 0;
    if (rel_us > 0x7fffffffLL) rel_us = 0x7fffffffLL;
    SceUInt timeout = (SceUInt)rel_us;
    if (sceKernelWaitSema(*uid, 1, &timeout) < 0)
        return -1;
    return 0;
}

int sem_trywait_soloader (int * uid) {
    uint timeout = 1000;
    if (sceKernelWaitSema(*uid, 1, &timeout) < 0)
        return -1;
    return 0;
}

int sem_wait_soloader (int * uid) {
    if (sceKernelWaitSema(*uid, 1, NULL) < 0)
        return -1;
    return 0;
}
