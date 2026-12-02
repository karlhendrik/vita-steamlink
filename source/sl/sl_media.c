/*
 * Steam Link Vita: Android media NDK + SDL Android extras.
 *
 * Milestone 1: AMediaFormat is a real key/value store; AMediaCodec refuses to
 * create a decoder (logged), so we can see how far the client gets. The
 * sceAvcdec-backed decoder replaces the codec part in milestone 2.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <falso_jni/FalsoJNI.h>
#include "utils/logger.h"

/* ---- AMediaFormat ---- */
const char *AMEDIAFORMAT_KEY_MIME = "mime";
const char *AMEDIAFORMAT_KEY_WIDTH = "width";
const char *AMEDIAFORMAT_KEY_HEIGHT = "height";

#define MF_MAX 32
typedef struct {
    char key[MF_MAX][48];
    int type[MF_MAX]; /* 1 int32, 2 string, 3 buffer */
    int32_t i[MF_MAX];
    char *s[MF_MAX];
    void *buf[MF_MAX];
    size_t len[MF_MAX];
    int n;
} AMediaFormat;

static int mf_slot(AMediaFormat *f, const char *k) {
    for (int j = 0; j < f->n; j++) if (!strcmp(f->key[j], k)) return j;
    if (f->n >= MF_MAX) return -1;
    snprintf(f->key[f->n], sizeof f->key[0], "%s", k);
    return f->n++;
}
AMediaFormat *sl_AMediaFormat_new(void) { return calloc(1, sizeof(AMediaFormat)); }
int sl_AMediaFormat_delete(AMediaFormat *f) {
    if (!f) return 0;
    for (int j = 0; j < f->n; j++) { free(f->s[j]); free(f->buf[j]); }
    free(f);
    return 0;
}
void sl_AMediaFormat_setInt32(AMediaFormat *f, const char *k, int32_t v) {
    int j = mf_slot(f, k); if (j < 0) return;
    f->type[j] = 1; f->i[j] = v;
}
void sl_AMediaFormat_setString(AMediaFormat *f, const char *k, const char *v) {
    int j = mf_slot(f, k); if (j < 0) return;
    free(f->s[j]); f->type[j] = 2; f->s[j] = strdup(v);
}
void sl_AMediaFormat_setBuffer(AMediaFormat *f, const char *k, const void *d, size_t n) {
    int j = mf_slot(f, k); if (j < 0) return;
    free(f->buf[j]); f->type[j] = 3; f->buf[j] = malloc(n); memcpy(f->buf[j], d, n); f->len[j] = n;
}
bool sl_AMediaFormat_getInt32(AMediaFormat *f, const char *k, int32_t *out) {
    for (int j = 0; j < f->n; j++) if (f->type[j] == 1 && !strcmp(f->key[j], k)) { *out = f->i[j]; return true; }
    return false;
}
bool sl_AMediaFormat_getBuffer(AMediaFormat *f, const char *k, void **d, size_t *n) {
    for (int j = 0; j < f->n; j++) if (f->type[j] == 3 && !strcmp(f->key[j], k)) { *d = f->buf[j]; *n = f->len[j]; return true; }
    return false;
}
const char *sl_AMediaFormat_toString(AMediaFormat *f) {
    static char b[512];
    int o = 0;
    b[0] = 0;
    for (int j = 0; j < f->n && o < (int)sizeof b - 64; j++) {
        if (f->type[j] == 1) o += snprintf(b + o, sizeof b - o, "%s=%d ", f->key[j], (int)f->i[j]);
        else if (f->type[j] == 2) o += snprintf(b + o, sizeof b - o, "%s=%s ", f->key[j], f->s[j]);
        else o += snprintf(b + o, sizeof b - o, "%s=<%u bytes> ", f->key[j], (unsigned)f->len[j]);
    }
    return b;
}

/* ---- AMediaCodec (milestone 1: no decoder yet) ---- */
void *sl_AMediaCodec_createDecoderByType(const char *mime) {
    l_warn("AMediaCodec_createDecoderByType(%s): no decoder yet", mime ? mime : "-");
    return NULL;
}
void *sl_AMediaCodec_createCodecByName(const char *name) {
    l_warn("AMediaCodec_createCodecByName(%s): no decoder yet", name ? name : "-");
    return NULL;
}
int sl_AMediaCodec_fail(void) { return -10000; /* AMEDIA_ERROR_UNKNOWN */ }

/* ---- ANativeWindow ---- */
static int fake_window;
void *sl_ANativeWindow_fromSurface(void *env, void *surface) { l_info("ANativeWindow_fromSurface(%p)", surface); return &fake_window; }
void sl_ANativeWindow_acquire(void *w) {}
void sl_ANativeWindow_release(void *w) {}
int sl_ANativeWindow_lock(void *w, void *buf, void *rect) { return -1; }
int sl_ANativeWindow_unlockAndPost(void *w) { return -1; }

/* ---- pyrowave (Vulkan wavelet codec): unavailable on the Vita ---- */
void *sl_pyrowave_null(void) { return NULL; }
int sl_pyrowave_fail(void) { return -1; }
void sl_pyrowave_void(void) {}

/* ---- SDL Android extras ---- */
void *sl_SDL_GetAndroidJNIEnv(void) { return &jni; }
int sl_SDL_GetAndroidSDKVersion(void) { return 30; }
void sl_SDL_SendAndroidBackButton(void) {}
bool sl_SDL_SetRenderHDRHeadroom(void *r, float h) { return true; }

/* Render hooks: milestone 2 draws the decoded video right after the clear. */
extern bool SDL_RenderClear(void *r);
extern bool SDL_RenderPresent(void *r);
bool sl_SDL_RenderClear(void *r) { return SDL_RenderClear(r); }
bool sl_SDL_RenderPresent(void *r) { return SDL_RenderPresent(r); }

/* libmain refuses to run unless SDL reports >= the 3.5.0 it was built with.
 * The Vita SDL3 is 3.4.20; the APIs it uses exist there. */
int sl_SDL_GetVersion(void) { return 3 * 1000000 + 5 * 1000 + 0; }

