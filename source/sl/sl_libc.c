/*
 * Steam Link Vita: bionic libc functions the template doesn't cover.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>
#include <locale.h>
#include <malloc.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/rng.h>

#include "utils/logger.h"
#include "reimpl/io.h"

/* ---- fortify (_chk) variants: just call the plain function ---- */
void *sl___memcpy_chk(void *d, const void *s, size_t n, size_t dl) { return memcpy(d, s, n); }
void *sl___memset_chk(void *d, int c, size_t n, size_t dl) { return memset(d, c, n); }
ssize_t sl_read(int fd, void *buf, size_t n);
ssize_t sl___read_chk(int fd, void *b, size_t n, size_t bl) { return sl_read(fd, b, n); }
int sl_getentropy(void *buf, size_t n);
int sl_gettid(void);
char *sl___strchr_chk(const char *s, int c, size_t l) { return strchr(s, c); }
char *sl___strcpy_chk(char *d, const char *s, size_t dl) { return strcpy(d, s); }
size_t sl___strlen_chk(const char *s, size_t l) { return strlen(s); }
char *sl___strncpy_chk2(char *d, const char *s, size_t n, size_t dl, size_t sl) { return strncpy(d, s, n); }
int sl___vsnprintf_chk(char *b, size_t n, int f, size_t bl, const char *fmt, va_list ap) { return vsnprintf(b, n, fmt, ap); }
int sl___vsprintf_chk(char *b, int f, size_t bl, const char *fmt, va_list ap) { return vsprintf(b, fmt, ap); }

/* ---- process / identity ---- */
void sl__exit(int c) { l_warn("_exit(%d)", c); sceKernelExitProcess(c); }
int sl_ret0(void) { return 0; }
int sl_retm1(void) { errno = ENOSYS; return -1; }
void *sl_retnull(void) { return NULL; }
int sl_gettid(void) { return sceKernelGetThreadId(); }
int sl_getentropy(void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        size_t k = n > 64 ? 64 : n;
        if (sceKernelGetRandomNumber(p, k) < 0) { errno = EIO; return -1; }
        p += k; n -= k;
    }
    return 0;
}
void sl_android_set_abort_message(const char *m) { l_fatal("abort: %s", m ? m : "(null)"); }
void sl_syslog(int pri, const char *fmt, ...) {
    char b[512]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    l_info("syslog: %s", b);
}

/* struct utsname, bionic: 6 x 65 chars */
int sl_uname(char *u) {
    memset(u, 0, 6 * 65);
    strcpy(u + 0 * 65, "Linux");
    strcpy(u + 1 * 65, "vita");
    strcpy(u + 2 * 65, "4.14.0");
    strcpy(u + 3 * 65, "#1");
    strcpy(u + 4 * 65, "armv7l");
    return 0;
}

/* ---- files ---- */
#define L_AT_FDCWD -100
#define L_AT_REMOVEDIR 0x200
int sl_openat(int dirfd, const char *path, int flags, int mode) {
    if (dirfd != L_AT_FDCWD && path[0] != '/') { errno = ENOSYS; return -1; }
    return open_soloader(path, flags, mode);
}
int sl_unlinkat(int dirfd, const char *path, int flags) {
    return (flags & L_AT_REMOVEDIR) ? rmdir(path) : unlink(path);
}
int sl_stat64(const char *p, stat64_bionic *b) { return stat_soloader(p, b); }
int sl_isatty(int fd) { return 0; }
long sl_pathconf(const char *p, int n) { return 255; }
int sl_statvfs(const char *p, void *buf) {
    /* bionic arm32 struct statvfs: zero = unknown, but report some free space */
    memset(buf, 0, 72);
    ((unsigned long *)buf)[0] = 4096;   /* f_bsize */
    ((unsigned long *)buf)[1] = 4096;   /* f_frsize */
    ((unsigned long long *)((char *)buf + 8))[0] = 1u << 20; /* f_blocks */
    ((unsigned long long *)((char *)buf + 8))[1] = 1u << 19; /* f_bfree */
    ((unsigned long long *)((char *)buf + 8))[2] = 1u << 19; /* f_bavail */
    return 0;
}

/* ---- locale _l variants: the Vita only has the C locale ---- */
int sl_iswalnum_l(wint_t c, void *l) { return iswalnum(c); }
int sl_iswalpha_l(wint_t c, void *l) { return iswalpha(c); }
int sl_iswblank_l(wint_t c, void *l) { return iswblank(c); }
int sl_iswcntrl_l(wint_t c, void *l) { return iswcntrl(c); }
int sl_iswdigit_l(wint_t c, void *l) { return iswdigit(c); }
int sl_iswlower_l(wint_t c, void *l) { return iswlower(c); }
int sl_iswprint_l(wint_t c, void *l) { return iswprint(c); }
int sl_iswpunct_l(wint_t c, void *l) { return iswpunct(c); }
int sl_iswspace_l(wint_t c, void *l) { return iswspace(c); }
int sl_iswupper_l(wint_t c, void *l) { return iswupper(c); }
int sl_iswxdigit_l(wint_t c, void *l) { return iswxdigit(c); }
wint_t sl_towlower_l(wint_t c, void *l) { return towlower(c); }
wint_t sl_towupper_l(wint_t c, void *l) { return towupper(c); }
int sl_strcoll_l(const char *a, const char *b, void *l) { return strcoll(a, b); }
size_t sl_strxfrm_l(char *d, const char *s, size_t n, void *l) { return strxfrm(d, s, n); }
int sl_wcscoll_l(const wchar_t *a, const wchar_t *b, void *l) { return wcscoll(a, b); }
size_t sl_wcsxfrm_l(wchar_t *d, const wchar_t *s, size_t n, void *l) { return wcsxfrm(d, s, n); }
size_t sl_strftime_l(char *s, size_t m, const char *f, const struct tm *t, void *l) { return strftime(s, m, f, t); }
long double sl_strtold_l(const char *s, char **e, void *l) { return strtod(s, e); }
long double sl_wcstold(const wchar_t *s, wchar_t **e) { return wcstod(s, e); }
long long sl_strtoll_l(const char *s, char **e, int b, void *l) { return strtoll(s, e, b); }
unsigned long long sl_strtoull_l(const char *s, char **e, int b, void *l) { return strtoull(s, e, b); }
size_t sl___ctype_get_mb_cur_max(void) { return 1; }

/* ---- C++ runtime support ---- */
/* newlib's __cxa_atexit has a fixed 32-slot table; libmain registers hundreds
 * of static destructors, so later calls fail and OpenSSL's init (atexit check)
 * fails with them. The app exits via sceKernelExitProcess, so just accept. */
int sl___cxa_atexit(void (*f)(void *), void *arg, void *dso) { return 0; }
int sl___aeabi_atexit(void *arg, void (*f)(void *), void *dso) { return 0; }
int sl___cxa_thread_atexit_impl(void (*dtor)(void *), void *obj, void *dso) {
    return 0; /* thread_local destructors: leaked (threads here live for the app's lifetime) */
}

int sl_posix_memalign(void **p, size_t a, size_t n) {
    *p = memalign(a < sizeof(void *) ? sizeof(void *) : a, n);
    return *p ? 0 : ENOMEM;
}

/* ---- pthread rwlock (bionic 40-byte object; first word holds our pointer) ---- */
static pthread_mutex_t rw_init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t *rw_get(void *rw) {
    pthread_rwlock_t **slot = rw;
    if (!*slot) {
        pthread_mutex_lock(&rw_init_lock);
        if (!*slot) {
            pthread_rwlock_t *r = malloc(sizeof *r);
            pthread_rwlock_init(r, NULL);
            *slot = r;
        }
        pthread_mutex_unlock(&rw_init_lock);
    }
    return *slot;
}
int sl_pthread_rwlock_init(void *rw, const void *a) { *(void **)rw = NULL; rw_get(rw); return 0; }
int sl_pthread_rwlock_destroy(void *rw) {
    pthread_rwlock_t **slot = rw;
    if (*slot) { pthread_rwlock_destroy(*slot); free(*slot); *slot = NULL; }
    return 0;
}
int sl_pthread_rwlock_rdlock(void *rw) { return pthread_rwlock_rdlock(rw_get(rw)); }
int sl_pthread_rwlock_wrlock(void *rw) { return pthread_rwlock_wrlock(rw_get(rw)); }
int sl_pthread_rwlock_unlock(void *rw) { return pthread_rwlock_unlock(rw_get(rw)); }

/* ---- condattr / monotonic condition variables ----
 * bionic pthread_condattr_t is a long; bit 0 = CLOCK_MONOTONIC.
 * Conds created with it get their absolute timeouts converted to realtime. */
int sl_pthread_condattr_init(long *a) { *a = 0; return 0; }
int sl_pthread_condattr_destroy(long *a) { return 0; }
int sl_pthread_condattr_setclock(long *a, int clk) { if (clk == 1) *a |= 1; else *a &= ~1; return 0; }

extern int pthread_cond_init_soloader(void *cond, const void *attr);
extern int pthread_cond_destroy_soloader(void *cond);
extern int pthread_cond_timedwait_soloader(void *cond, void *mutex, struct timespec *abstime);
extern int pthread_cond_set_monotonic_soloader(void *cond);
extern int pthread_cond_is_monotonic_soloader(void *cond);
extern int clock_gettime_soloader(int clk, struct timespec *tp);

/* The clock lives in the cond object itself (pthr.c); a table of monotonic
 * conds would overflow, as Steam Link makes many of them. */
unsigned sl_mono_conds; /* how many were made, for the log */
int sl_pthread_cond_init(void *cond, const long *attr) {
    int r = pthread_cond_init_soloader(cond, NULL);
    if (r == 0 && attr && (*attr & 1)) { pthread_cond_set_monotonic_soloader(cond); sl_mono_conds++; }
    return r;
}
int sl_pthread_cond_destroy(void *cond) { return pthread_cond_destroy_soloader(cond); }
/* Timed-wait stats for one watched thread (sl_video sets sl_tw_thread to the decode thread). */
SceUID sl_tw_thread;
struct sl_tw_stats { uint32_t n, n_mono, n_timeout, max_us; uint64_t req_us, act_us; } sl_tw;
/* Stall diagnostics: what the decode thread is doing right now (a sampler reads it). */
volatile int sl_crumb;
struct sl_acc { uint32_t n, max_us; uint64_t us; };
struct sl_acc sl_acc_log;   /* libmain Log() -> SDL_LogMessageV on the decode thread */
static inline void acc_add(struct sl_acc *a, uint32_t us) { a->n++; a->us += us; if (us > a->max_us) a->max_us = us; }
/* libmain's Log() ends in SDL_LogMessageV. SDL's version takes its log locks
 * (SDL mutexes); on the decode thread each call blocked ~13 ms there, and a
 * keyframe after a stall logs one "Marking frame N complete" line per skipped
 * frame, so DecodeFrame stalled for (frames behind) x 13 ms, which put the
 * stream further behind: the start-of-stream stall cascade. Format here and go
 * straight to our output callback (which has its own short lock) instead. */
void sl_sdl_log_cb(void *ud, int category, int priority, const char *msg);
void sl_SDL_LogMessageV(int category, int priority, const char *fmt, va_list ap) {
    int dec = sl_tw_thread && sceKernelGetThreadId() == sl_tw_thread;
    int prev = sl_crumb;
    if (dec) sl_crumb = 1;
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    char b[1024];
    vsnprintf(b, sizeof b, fmt ? fmt : "", ap);
    size_t n = strlen(b);
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;  /* SDL strips it too */
    sl_sdl_log_cb(NULL, category, priority, b);
    if (dec) {
        acc_add(&sl_acc_log, (uint32_t)(sceKernelGetProcessTimeWide() - t0));
        sl_crumb = prev;
    }
}
static int cond_timedwait_conv(void *cond, void *mutex, struct timespec *abs);
int sl_pthread_cond_timedwait(void *cond, void *mutex, struct timespec *abs) {
    if (!sl_tw_thread || sceKernelGetThreadId() != sl_tw_thread || !abs) return cond_timedwait_conv(cond, mutex, abs);
    int mono = pthread_cond_is_monotonic_soloader(cond);
    struct timespec now;
    clock_gettime_soloader(mono ? 1 : 0, &now);
    long long req = (abs->tv_sec - now.tv_sec) * 1000000LL + (abs->tv_nsec - now.tv_nsec) / 1000;
    SceUInt64 t0 = sceKernelGetProcessTimeWide();
    int prev = sl_crumb;
    sl_crumb = 6;
    int r = cond_timedwait_conv(cond, mutex, abs);
    sl_crumb = prev;
    uint32_t us = (uint32_t)(sceKernelGetProcessTimeWide() - t0);
    sl_tw.n++;
    if (mono) sl_tw.n_mono++;
    if (r != 0) sl_tw.n_timeout++;
    sl_tw.req_us += req > 0 ? (uint64_t)req : 0;
    sl_tw.act_us += us;
    if (us > sl_tw.max_us) sl_tw.max_us = us;
    return r;
}
static int cond_timedwait_conv(void *cond, void *mutex, struct timespec *abs) {
    if (!abs || !pthread_cond_is_monotonic_soloader(cond)) return pthread_cond_timedwait_soloader(cond, mutex, abs);
    struct timespec now_m;
    clock_gettime_soloader(1, &now_m);
    long long rel = (abs->tv_sec - now_m.tv_sec) * 1000000000LL + (abs->tv_nsec - now_m.tv_nsec);
    if (rel < 0) rel = 0;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    long long t = tv.tv_sec * 1000000000LL + tv.tv_usec * 1000LL + rel;
    struct timespec rt = { .tv_sec = t / 1000000000LL, .tv_nsec = t % 1000000000LL };
    return pthread_cond_timedwait_soloader(cond, mutex, &rt);
}

/* getenv: OpenSSL probes ARM crypto extensions with SIGILL traps unless
 * OPENSSL_armcap is set. The Cortex-A9 has NEON only (ARMV7_NEON = 1). */
char *sl_getenv(const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "OPENSSL_armcap")) return "1";
    if (!strcmp(name, "HOME")) return "ux0:data/steamlink";
    if (!strcmp(name, "TMPDIR")) return "ux0:data/steamlink/tmp";
    l_debug("getenv(%s) -> NULL", name);
    return NULL;
}

/* exit/abort with a log line so we can see who ends the process */
extern void abort_soloader(void);
extern void sl_log_flush(void);
void sl_exit(int c) { sl_logf("[sl] exit(%d) from %p\n", c, __builtin_return_address(0)); sl_log_flush(); exit(c); }
void sl_abort(void) { sl_logf("[sl] abort() from %p\n", __builtin_return_address(0)); sl_log_flush(); abort_soloader(); }

/* SDL log output -> log.txt */
/* libmain logs one "Marking frame N complete with status ..." line per frame it
 * gives up on (hundreds per keyframe reset); fold runs of them into one line. */
static SceKernelLwMutexWork log_cb_mtx;
static volatile int log_cb_mtx_ok;
static void log_cb_locked(int category, int priority, const char *msg);
void sl_sdl_log_cb(void *ud, int category, int priority, const char *msg) {
    if (!log_cb_mtx_ok) {   /* first call comes from the main thread before any streaming threads */
        sceKernelCreateLwMutex(&log_cb_mtx, "sl_logcb", 0, 0, NULL);
        log_cb_mtx_ok = 1;
    }
    sceKernelLockLwMutex(&log_cb_mtx, 1, NULL);
    log_cb_locked(category, priority, msg);
    sceKernelUnlockLwMutex(&log_cb_mtx, 1);
}
static void log_cb_locked(int category, int priority, const char *msg) {
    static unsigned marked, first, last;
    static char status[48];
    unsigned id;
    char st[48];
    if (sscanf(msg, "Marking frame %u complete with status %47s", &id, st) == 2) {
        if (marked && !strcmp(st, status) && id == last + 1) { last = id; marked++; return; }
        if (marked) sl_logf("[SDL %d/%d] Marked frames %u-%u (%u) complete with status %s\n", category, priority,
                            first, last, marked, status);
        strcpy(status, st);
        first = last = id;
        marked = 1;
        return;
    }
    if (marked) {
        sl_logf("[SDL %d/%d] Marked frames %u-%u (%u) complete with status %s\n", category, priority, first, last,
                marked, status);
        marked = 0;
    }
    sl_logf("[SDL %d/%d] %s\n", category, priority, msg);
}

/* mkdir: Valve creates every parent ("ux0:", "ux0:/data", ...). The Vita
 * refuses a device root and may not report EEXIST for existing folders. */
/* Valve joins relative paths onto getcwd() ("app0:"), so a path can arrive as
 * "app0:/app0:/ux0:/data". Keep only the part from the last device name on. */
static const char *strip_dev_prefix(const char *path) {
    const char *best = path, *seg = path;
    for (const char *c = path; *c; c++) {
        if (*c == ':' && (c[1] == '/' || c[1] == 0)) best = seg;
        if (*c == '/') seg = c + 1;
    }
    return best;
}
int sl_mkdir(const char *path, int mode) {
    if (path) path = strip_dev_prefix(path);
    size_t n = path ? strlen(path) : 0;
    if (n && (path[n - 1] == ':' || (n >= 2 && path[n - 2] == ':' && path[n - 1] == '/'))) { errno = EEXIST; return -1; }
    struct stat st;
    if (stat(path, &st) == 0) { errno = EEXIST; return -1; }
    int r = mkdir(path, mode);
    if (r < 0) l_debug("mkdir(%s) failed: errno %d", path, errno);
    return r;
}

/* ---- /dev/urandom + getrandom: real entropy for OpenSSL / CCrypto ----
 * The template mapped /dev/urandom to a fixed 1 KB file in app0:, which makes
 * every key and nonce predictable and lets OpenSSL's RAND fail (RSA-OAEP in the
 * pairing request did). Serve a virtual device backed by the Vita's RNG. */
#include <stdarg.h>
#include <sys/stat.h>
#define SL_URANDOM_FD 0x7d00dead
extern int open_soloader(const char *path, int oflag, ...);
extern int close_soloader(int fd);
static int is_random_dev(const char *p) {
    return p && (!strcmp(p, "/dev/urandom") || !strcmp(p, "/dev/random"));
}
int sl_open(const char *path, int flags, ...) {
    va_list ap; va_start(ap, flags);
    int mode = va_arg(ap, int);
    va_end(ap);
    if (is_random_dev(path)) return SL_URANDOM_FD;
    return open_soloader(path, flags, mode);
}
int sl___open_2(const char *path, int flags) {
    if (is_random_dev(path)) return SL_URANDOM_FD;
    return open_soloader(path, flags);
}
ssize_t sl_read(int fd, void *buf, size_t n) {
    if (fd == SL_URANDOM_FD) return sl_getentropy(buf, n) == 0 ? (ssize_t)n : -1;
    return read(fd, buf, n);
}
int sl_fstat(int fd, void *st) {
    if (fd == SL_URANDOM_FD) {
        memset(st, 0, 104); /* bionic arm32 struct stat64 */
        *(uint32_t *)((char *)st + 16) = 0020666; /* st_mode: S_IFCHR */
        return 0;
    }
    return fstat_soloader(fd, (void *)st);
}
int sl_is_urandom_fd(int fd) { return fd == SL_URANDOM_FD; }
long sl_syscall(long nr, long a, long b, long c, long d, long e) {
    switch (nr) {
    case 384: /* getrandom(buf, len, flags) */
        return sl_getentropy((void *)a, (size_t)b) == 0 ? b : -1;
    case 224: /* gettid */
        return sl_gettid();
    }
    l_warn("syscall(%ld) not implemented", nr);
    errno = ENOSYS;
    return -1;
}
