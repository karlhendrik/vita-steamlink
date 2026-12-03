/*
 * Steam Link Vita: symbol overrides, merged ahead of the template's table.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>
#include <malloc.h>
#include <setjmp.h>
#include <zlib.h>
#include <so_util/so_util.h>
#include "utils/logger.h"

#define D(name, fn) extern void fn(void);
#define sl_find_exidx sl_find_exidx_decl
#define sl_close sl_close_decl
#define sl_getpwuid_r sl_getpwuid_r_decl
#define SYMS \
  /* net */ \
  D("socket", sl_socket) D("socketpair", sl_socketpair) D("bind", sl_bind) D("connect", sl_connect) \
  D("accept", sl_accept) D("sendto", sl_sendto) D("send", sl_send) D("recvfrom", sl_recvfrom) \
  D("recv", sl_recv) D("sendmsg", sl_sendmsg) D("recvmsg", sl_recvmsg) D("__cmsg_nxthdr", sl___cmsg_nxthdr) \
  D("getsockname", sl_getsockname) D("getpeername", sl_getpeername) D("setsockopt", sl_setsockopt) \
  D("getsockopt", sl_getsockopt) D("fcntl", sl_fcntl) D("ioctl", sl_ioctl) D("select", sl_select) \
  D("getaddrinfo", sl_getaddrinfo) D("getnameinfo", sl_getnameinfo) D("inet_ntop", sl_inet_ntop) \
  D("inet_pton", sl_inet_pton) D("if_nametoindex", sl_if_nametoindex) D("if_indextoname", sl_if_indextoname) \
  D("epoll_create1", sl_epoll_create1) D("epoll_create", sl_epoll_create) D("epoll_ctl", sl_epoll_ctl) \
  D("epoll_wait", sl_epoll_wait) D("close", sl_close) \
  /* libc */ \
  D("__memcpy_chk", sl___memcpy_chk) D("__memset_chk", sl___memset_chk) D("__read_chk", sl___read_chk) \
  D("__strchr_chk", sl___strchr_chk) D("__strcpy_chk", sl___strcpy_chk) D("__strlen_chk", sl___strlen_chk) \
  D("__strncpy_chk2", sl___strncpy_chk2) D("__vsnprintf_chk", sl___vsnprintf_chk) D("__vsprintf_chk", sl___vsprintf_chk) \
  D("_exit", sl__exit) D("exit", sl_exit) D("mkdir", sl_mkdir) D("abort", sl_abort) D("gettid", sl_gettid) D("getentropy", sl_getentropy) \
  D("open", sl_open) D("__open_2", sl___open_2) D("read", sl_read) D("fstat", sl_fstat) D("syscall", sl_syscall) \
  D("android_set_abort_message", sl_android_set_abort_message) D("syslog", sl_syslog) D("uname", sl_uname) \
  D("openat", sl_openat) D("unlinkat", sl_unlinkat) D("stat64", sl_stat64) D("isatty", sl_isatty) \
  D("pathconf", sl_pathconf) D("statvfs", sl_statvfs) D("getpwuid_r", sl_getpwuid_r) \
  D("iswalnum_l", sl_iswalnum_l) D("iswalpha_l", sl_iswalpha_l) D("iswblank_l", sl_iswblank_l) \
  D("iswcntrl_l", sl_iswcntrl_l) D("iswdigit_l", sl_iswdigit_l) D("iswlower_l", sl_iswlower_l) \
  D("iswprint_l", sl_iswprint_l) D("iswpunct_l", sl_iswpunct_l) D("iswspace_l", sl_iswspace_l) \
  D("iswupper_l", sl_iswupper_l) D("iswxdigit_l", sl_iswxdigit_l) D("towlower_l", sl_towlower_l) \
  D("towupper_l", sl_towupper_l) D("strcoll_l", sl_strcoll_l) D("strxfrm_l", sl_strxfrm_l) \
  D("wcscoll_l", sl_wcscoll_l) D("wcsxfrm_l", sl_wcsxfrm_l) D("strftime_l", sl_strftime_l) \
  D("strtold_l", sl_strtold_l) D("wcstold", sl_wcstold) D("strtoll_l", sl_strtoll_l) \
  D("strtoull_l", sl_strtoull_l) D("__ctype_get_mb_cur_max", sl___ctype_get_mb_cur_max) \
  D("__cxa_atexit", sl___cxa_atexit) D("__aeabi_atexit", sl___aeabi_atexit) \
  D("__cxa_thread_atexit_impl", sl___cxa_thread_atexit_impl) D("posix_memalign", sl_posix_memalign) \
  D("pthread_rwlock_init", sl_pthread_rwlock_init) D("pthread_rwlock_destroy", sl_pthread_rwlock_destroy) \
  D("pthread_rwlock_rdlock", sl_pthread_rwlock_rdlock) D("pthread_rwlock_wrlock", sl_pthread_rwlock_wrlock) \
  D("pthread_rwlock_unlock", sl_pthread_rwlock_unlock) D("pthread_condattr_init", sl_pthread_condattr_init) \
  D("pthread_condattr_destroy", sl_pthread_condattr_destroy) D("pthread_condattr_setclock", sl_pthread_condattr_setclock) \
  D("pthread_cond_init", sl_pthread_cond_init) D("pthread_cond_destroy", sl_pthread_cond_destroy) \
  D("pthread_cond_timedwait", sl_pthread_cond_timedwait) \
  D("getenv", sl_getenv) D("dl_unwind_find_exidx", sl_find_exidx) D("__gnu_Unwind_Find_exidx", sl_find_exidx) \
  /* stubs */ \
  D("getuid", sl_ret0) D("geteuid", sl_ret0) D("getgid", sl_ret0) D("getegid", sl_ret0) \
  D("nice", sl_ret0) D("setsid", sl_ret0) D("mlock", sl_ret0) D("madvise", sl_ret0) D("mprotect", sl_ret0) \
  D("fchmod", sl_ret0) D("fchmodat", sl_ret0) D("utimensat", sl_ret0) D("sem_close", sl_ret0) \
  D("openlog", sl_ret0) D("closelog", sl_ret0) D("pthread_atfork", sl_ret0) \
  D("sigaddset", sl_ret0) D("sigemptyset", sl_ret0) D("sigprocmask", sl_ret0) \
  D("kill", sl_retm1) D("readlink", sl_retm1) D("link", sl_retm1) D("symlink", sl_retm1) D("sendfile", sl_retm1) \
  D("fdopendir", sl_retnull) D("sem_open", sl_retnull) \
  /* media */ \
  D("AMediaFormat_new", sl_AMediaFormat_new) D("AMediaFormat_delete", sl_AMediaFormat_delete) \
  D("AMediaFormat_setInt32", sl_AMediaFormat_setInt32) D("AMediaFormat_setString", sl_AMediaFormat_setString) \
  D("AMediaFormat_setBuffer", sl_AMediaFormat_setBuffer) D("AMediaFormat_getInt32", sl_AMediaFormat_getInt32) \
  D("AMediaFormat_getBuffer", sl_AMediaFormat_getBuffer) D("AMediaFormat_toString", sl_AMediaFormat_toString) \
  D("AMediaCodec_createDecoderByType", sl_AMediaCodec_createDecoderByType) \
  D("AMediaCodec_createCodecByName", sl_AMediaCodec_createCodecByName) \
  D("AMediaCodec_configure", sl_AMediaCodec_configure) D("AMediaCodec_delete", sl_AMediaCodec_delete) \
  D("AMediaCodec_dequeueInputBuffer", sl_AMediaCodec_dequeueInputBuffer) \
  D("AMediaCodec_dequeueOutputBuffer", sl_AMediaCodec_dequeueOutputBuffer) \
  D("AMediaCodec_flush", sl_AMediaCodec_flush) D("AMediaCodec_getInputBuffer", sl_AMediaCodec_getInputBuffer) \
  D("AMediaCodec_getOutputFormat", sl_AMediaCodec_getOutputFormat) \
  D("AMediaCodec_queueInputBuffer", sl_AMediaCodec_queueInputBuffer) \
  D("AMediaCodec_releaseOutputBuffer", sl_AMediaCodec_releaseOutputBuffer) \
  D("AMediaCodec_releaseOutputBufferAtTime", sl_AMediaCodec_releaseOutputBufferAtTime) \
  D("AMediaCodec_start", sl_AMediaCodec_start) D("AMediaCodec_stop", sl_AMediaCodec_stop) \
  D("ANativeWindow_fromSurface", sl_ANativeWindow_fromSurface) D("ANativeWindow_acquire", sl_ANativeWindow_acquire) \
  D("ANativeWindow_release", sl_ANativeWindow_release) D("ANativeWindow_lock", sl_ANativeWindow_lock) \
  D("ANativeWindow_unlockAndPost", sl_ANativeWindow_unlockAndPost) \
  D("pyrowave_create_default_device", sl_pyrowave_null) D("pyrowave_create_device", sl_pyrowave_null) \
  D("pyrowave_decoder_create", sl_pyrowave_null) D("pyrowave_decoder_clear", sl_pyrowave_void) \
  D("pyrowave_decoder_decode_cpu_buffer_synchronous", sl_pyrowave_fail) D("pyrowave_decoder_decode_gpu_buffer", sl_pyrowave_fail) \
  D("pyrowave_decoder_destroy", sl_pyrowave_void) D("pyrowave_decoder_device_prefers_fragment_path", sl_ret0) \
  D("pyrowave_decoder_push_packet", sl_pyrowave_fail) D("pyrowave_device_destroy", sl_pyrowave_void) \
  D("pyrowave_device_set_command_buffer", sl_pyrowave_void) \
  /* SDL Android extras */ \
  D("SDL_GetAndroidJNIEnv", sl_SDL_GetAndroidJNIEnv) D("SDL_GetAndroidSDKVersion", sl_SDL_GetAndroidSDKVersion) \
  D("SDL_SendAndroidBackButton", sl_SDL_SendAndroidBackButton) D("SDL_SetRenderHDRHeadroom", sl_SDL_SetRenderHDRHeadroom) \
  D("SDL_RenderClear", sl_SDL_RenderClear) D("SDL_RenderPresent", sl_SDL_RenderPresent)

SYMS
#undef D
#undef sl_find_exidx
#undef sl_close
#undef sl_getpwuid_r
uintptr_t sl_find_exidx(uintptr_t pc, int *pcount);
int sl_close(int fd);
int sl_getpwuid_r(int uid, void *pwd, char *buf, size_t n, void **result);

extern const char *AMEDIAFORMAT_KEY_MIME, *AMEDIAFORMAT_KEY_WIDTH, *AMEDIAFORMAT_KEY_HEIGHT;

#define D(name, fn) { name, (uintptr_t)&fn },
static const so_default_dynlib sl_overrides[] = {
    SYMS
    { "AMEDIAFORMAT_KEY_MIME", (uintptr_t)&AMEDIAFORMAT_KEY_MIME },
    { "AMEDIAFORMAT_KEY_WIDTH", (uintptr_t)&AMEDIAFORMAT_KEY_WIDTH },
    { "AMEDIAFORMAT_KEY_HEIGHT", (uintptr_t)&AMEDIAFORMAT_KEY_HEIGHT },
    { "sigsetjmp", (uintptr_t)&setjmp },
    { "siglongjmp", (uintptr_t)&longjmp },
    { "ctime", (uintptr_t)&ctime },
    { "log2", (uintptr_t)&log2 },
    { "iswalnum", (uintptr_t)&iswalnum },
    { "fputwc", (uintptr_t)&fputwc },
    { "swscanf", (uintptr_t)&swscanf },
    { "wcsncat", (uintptr_t)&wcsncat },
    { "zlibVersion", (uintptr_t)&zlibVersion },
    { "malloc_usable_size", (uintptr_t)&malloc_usable_size },
};
#undef D

extern const so_default_dynlib sl_sdl_dynlib[];
extern const int sl_sdl_dynlib_size;

/* Overrides first, then SDL, then the template's defaults (first match wins). */
so_default_dynlib *sl_merge_tables(const so_default_dynlib *def, int def_bytes, int *out_bytes) {
    static so_default_dynlib *merged;
    static int merged_bytes;
    if (!merged) {
        merged_bytes = sizeof(sl_overrides) + sl_sdl_dynlib_size + def_bytes;
        merged = malloc(merged_bytes);
        char *p = (char *)merged;
        memcpy(p, sl_overrides, sizeof(sl_overrides)); p += sizeof(sl_overrides);
        memcpy(p, sl_sdl_dynlib, sl_sdl_dynlib_size); p += sl_sdl_dynlib_size;
        memcpy(p, def, def_bytes);
    }
    *out_bytes = merged_bytes;
    return merged;
}

/* ---- loaded modules registry (for C++ exception unwinding) ---- */
#define SL_MAX_MODS 8
static so_module *sl_mods[SL_MAX_MODS];
static int sl_nmods;
void sl_register_module(so_module *m) { if (sl_nmods < SL_MAX_MODS) sl_mods[sl_nmods++] = m; }

/* Return the .ARM.exidx table of the module containing pc. */
uintptr_t sl_find_exidx(uintptr_t pc, int *pcount) {
    for (int i = 0; i < sl_nmods; i++) {
        so_module *m = sl_mods[i];
        if (pc >= m->text_base && pc < m->text_base + m->text_size) {
            *pcount = m->exidx_size / 8;
            return m->exidx_base;
        }
    }
    *pcount = 0;
    return 0;
}

/* close(): our emulated epoll handles aren't real fds. */
extern int sl_epoll_is(int fd);
extern void sl_epoll_close(int fd);
extern int close_soloader(int fd);
extern int sl_is_urandom_fd(int fd);
int sl_close(int fd) {
    if (sl_epoll_is(fd)) { sl_epoll_close(fd); return 0; }
    if (sl_is_urandom_fd(fd)) return 0;
    return close_soloader(fd);
}

int sl_getpwuid_r(int uid, void *pwd, char *buf, size_t n, void **result) {
    *result = NULL;
    return 2; /* ENOENT */
}
