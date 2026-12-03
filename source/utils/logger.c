/*
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/logger.h"

#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <stdbool.h>
#include <stdatomic.h>
#include <stdarg.h>

#define COLOR_RED    "\x1B[38;5;196m"
#define COLOR_PINK   "\x1B[38;5;212m"
#define COLOR_ORANGE "\x1B[38;5;202m"
#define COLOR_BLUE   "\x1B[38;5;32m"
#define COLOR_GREEN  "\x1B[32m"
#define COLOR_CYAN   "\x1B[36m"

#define COLOR_END    "\033[0m"

static SceKernelLwMutexWork _log_mutex;
static atomic_bool _log_mutex_ready = ATOMIC_VAR_INIT(false);

// Buffer A is used to adjust the format string.
static char buffer_a[2048];
// Buffer B is used to compile the final log using the updated format string.
static char buffer_b[2048];

/* Steam Link Vita: mirror every log line to a file readable over FTP.
 * Writing to ux0: costs milliseconds per sceIoWrite, and libmain logs from its
 * decode thread (one line per dropped frame), so a log call must never touch
 * the file. Lines go into a memory buffer; a low-priority thread writes it out
 * every 200 ms (or at once from sl_log_flush, e.g. before exit). */
#define SL_LOGBUF (128 * 1024)
static char sl_lb[2][SL_LOGBUF];
static int sl_lb_cur, sl_lb_len;
static unsigned sl_lb_dropped;
static SceKernelLwMutexWork sl_lb_mtx;  /* guards the buffers */
static SceKernelLwMutexWork sl_lb_wmtx; /* serializes file writes */
static atomic_int sl_lb_state;          /* 0 none, 1 initializing, 2 ready */
static SceUID sl_log_fd = -1;
static int sl_lb_nothread;               /* writer thread failed: write inline */

static void sl_log_write_out(void) {
    sceKernelLockLwMutex(&sl_lb_wmtx, 1, NULL);
    sceKernelLockLwMutex(&sl_lb_mtx, 1, NULL);
    int idx = sl_lb_cur, len = sl_lb_len;
    unsigned dropped = sl_lb_dropped;
    sl_lb_cur ^= 1;
    sl_lb_len = 0;
    sl_lb_dropped = 0;
    sceKernelUnlockLwMutex(&sl_lb_mtx, 1);
    if (len > 0 || dropped) {
        if (sl_log_fd < 0) {
            sceIoMkdir("ux0:data/steamlink", 0777);
            sl_log_fd = sceIoOpen("ux0:data/steamlink/log.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        }
        if (sl_log_fd >= 0) {
            if (len > 0) sceIoWrite(sl_log_fd, sl_lb[idx], len);
            if (dropped) {
                char m[64];
                int n = sceClibSnprintf(m, sizeof m, "[log] %u lines dropped (buffer full)\n", dropped);
                sceIoWrite(sl_log_fd, m, n);
            }
        }
    }
    sceKernelUnlockLwMutex(&sl_lb_wmtx, 1);
}

static int sl_log_thread(SceSize args, void *argp) {
    for (;;) {
        sceKernelDelayThread(200 * 1000);
        sl_log_write_out();
    }
    return 0;
}

static int sl_log_init(void) {
    int st = atomic_load(&sl_lb_state);
    if (st == 2) return 1;
    int expect = 0;
    if (atomic_compare_exchange_strong(&sl_lb_state, &expect, 1)) {
        sceKernelCreateLwMutex(&sl_lb_mtx, "log_buf", 0, 0, NULL);
        sceKernelCreateLwMutex(&sl_lb_wmtx, "log_write", 0, 0, NULL);
        atomic_store(&sl_lb_state, 2);
        /* 191 is the lowest user priority; 0x10000100 + 40 (= 200) is out of
         * range and made the create fail silently, so nothing was ever written. */
        SceUID t = sceKernelCreateThread("log_writer", sl_log_thread, 191, 0x4000, 0, 0, NULL);
        if (t >= 0) t = sceKernelStartThread(t, 0, NULL);
        if (t < 0) sl_lb_nothread = 1;
        return 1;
    }
    while (atomic_load(&sl_lb_state) != 2) sceKernelDelayThread(100);
    return 1;
}

void sl_log_file(const char *line) {
    sl_log_init();
    int n = sceClibStrnlen(line, 4096);
    sceKernelLockLwMutex(&sl_lb_mtx, 1, NULL);
    if (sl_lb_len + n <= SL_LOGBUF) {
        sceClibMemcpy(sl_lb[sl_lb_cur] + sl_lb_len, line, n);
        sl_lb_len += n;
    } else {
        sl_lb_dropped++;
    }
    sceKernelUnlockLwMutex(&sl_lb_mtx, 1);
    if (sl_lb_nothread) sl_log_write_out();
}

/* Write everything buffered so far (call before exiting). */
void sl_log_flush(void) {
    if (atomic_load(&sl_lb_state) == 2) sl_log_write_out();
}

/* Stall diagnostics: time sceClibPrintf takes (all threads / the decode thread). */
extern SceUID sl_tw_thread;
extern volatile int sl_crumb;
struct sl_acc { unsigned n, max_us; unsigned long long us; };
struct sl_acc sl_acc_printf_all, sl_acc_printf_dec;
static void sl_printf_timed(const char *b) {
    int dec = sl_tw_thread && sceKernelGetThreadId() == sl_tw_thread;
    int prev = sl_crumb;
    if (dec) sl_crumb = 2;
    unsigned long long t0 = sceKernelGetProcessTimeWide();
    sceClibPrintf("%s", b);
    unsigned us = (unsigned)(sceKernelGetProcessTimeWide() - t0);
    struct sl_acc *a = dec ? &sl_acc_printf_dec : &sl_acc_printf_all;
    a->n++; a->us += us; if (us > a->max_us) a->max_us = us;
    if (dec) sl_crumb = prev;
}

void sl_logf(const char *fmt, ...) {
    char b[1024];
    va_list ap; va_start(ap, fmt);
    sceClibVsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    sl_printf_timed(b);
    sl_log_file(b);
}

void _log_print(int t, const char* fmt, ...) {
    if (!atomic_load_explicit(&_log_mutex_ready, memory_order_relaxed)) {
        int ret = sceKernelCreateLwMutex(&_log_mutex, "log_lock", 0, 0, NULL);
        if (ret < 0) {
            sceClibPrintf("Error: failed to create log mutex: 0x%x\n", ret);
            return;
        }
        atomic_store_explicit(&_log_mutex_ready, true, memory_order_relaxed);
    }
    sceKernelLockLwMutex(&_log_mutex, 1, NULL);

    switch (t) {
        case LT_DEBUG:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %s• debug%s    %s\n",
                            COLOR_PINK, COLOR_END, fmt); break;
        case LT_INFO:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %sℹ info%s     %s\n",
                            COLOR_BLUE, COLOR_END, fmt); break;
        case LT_WARN:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %s⚠ warning%s  %s\n",
                            COLOR_ORANGE, COLOR_END, fmt); break;
        case LT_ERROR:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %s⨯ error%s    %s\n",
                            COLOR_RED, COLOR_END, fmt); break;
        case LT_FATAL:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %s! fatal%s    %s\n",
                            COLOR_RED, COLOR_END, fmt); break;
        case LT_SUCCESS:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %s! success%s  %s\n",
                            COLOR_GREEN, COLOR_END, fmt); break;
        case LT_WAIT:
            sceClibSnprintf(buffer_a, sizeof(buffer_a), " %s… waiting%s  %s\n",
                            COLOR_CYAN, COLOR_END, fmt); break;
        default:
            if (atomic_load_explicit(&_log_mutex_ready, memory_order_relaxed)) {
                sceKernelUnlockLwMutex(&_log_mutex, 1);
            }
            return;
    }

    va_list list;
    va_start(list, fmt);
    sceClibVsnprintf(buffer_b, sizeof(buffer_b), buffer_a, list);
    va_end(list);
    sceClibPrintf(buffer_b);
    sl_log_file(buffer_b);

    if (atomic_load_explicit(&_log_mutex_ready, memory_order_relaxed)) {
        sceKernelUnlockLwMutex(&_log_mutex, 1);
    }
}
