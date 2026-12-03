/*
 * Steam Link Vita: hardware H.264 decoding.
 *
 * libmain's CAndroidVideoDecoder drives the NDK AMediaCodec API in "video
 * surface" mode: AMediaCodec_configure() gets an ANativeWindow (from the Java
 * activity's showVideoSurface()/videoSurfaceCreated() dance), Annex-B access
 * units (SPS/PPS inline before IDRs) go in through dequeueInputBuffer /
 * getInputBuffer / queueInputBuffer, and on the render thread it polls
 * dequeueOutputBuffer(timeout 0) and calls releaseOutputBufferAtTime(idx, 0)
 * for the frame to show (releaseOutputBuffer(idx, false) to drop). It never
 * reads output buffers itself (no getOutputBuffer import).
 *
 * Here AMediaCodec is backed by sceAvcdec. Decoding happens synchronously in
 * queueInputBuffer (libmain's decode thread), straight into NV12 SDL textures
 * (zero copy; GXM samples them directly). libmain's render pass
 * (BRenderFrameVideoSurface, on the render thread, after ClearScreen or
 * DrawBorders and before the UI overlays) drains dequeueOutputBuffer and
 * releases the frame to show: we draw it right there. If that pass finds no
 * newer picture, the final empty dequeueOutputBuffer draws the current one
 * again, and so does every SDL_RenderClear (startup, menus).
 *
 * The UI overlay surface Android uses next to a video surface is turned off
 * (ANDROID_CreateOverlay hook), so the player draws on a GXM window renderer.
 *
 * Fallbacks, chosen at runtime: before the textures exist (they are made on
 * the render thread), or if sceAvcdec rejects texture memory, decode into our
 * own physically contiguous buffers and upload with SDL_UpdateNVTexture when
 * shown ("copy mode"); if it rejects NV12 output, use RGBA.
 *
 * Self-test: args.txt line "--sl-video-test" plus ux0:data/steamlink/test.h264
 * runs this decoder on that file instead of SDL_main and logs timings.
 * "--sl-stall-sampler" samples the decode thread (status, wait object, crumb)
 * during DecodeFrame calls longer than 20 ms; the 5 s [stall] lines show it.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdbool.h>
#include <malloc.h>
#include <pthread.h>
#include <time.h>
#include <sys/time.h>
#include <psp2/videodec.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/clib.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <SDL3/SDL.h>
#include <falso_jni/FalsoJNI.h>
#include <so_util/so_util.h>
#include "utils/logger.h"

#define SL_DIR "ux0:data/steamlink/"
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

/* ---------------------------------------------------------------- logging */
static void vlog(const char *fmt, ...) {
    char b[512];
    va_list ap; va_start(ap, fmt);
    int n = sceClibVsnprintf(b, sizeof b - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = sizeof b - 2;
    if (n == 0 || b[n - 1] != '\n') { b[n++] = '\n'; b[n] = 0; }
    sceClibPrintf("%s", b);
    sl_log_file(b);
}
static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }

/* ------------------------------------------------------------- AMediaFormat */
/* The format store lives in sl_media.c. */
typedef struct AMediaFormat AMediaFormat;
extern AMediaFormat *sl_AMediaFormat_new(void);
extern void sl_AMediaFormat_setInt32(AMediaFormat *f, const char *k, int32_t v);
extern void sl_AMediaFormat_setString(AMediaFormat *f, const char *k, const char *v);
extern bool sl_AMediaFormat_getInt32(AMediaFormat *f, const char *k, int32_t *out);
extern const char *sl_AMediaFormat_toString(AMediaFormat *f);

/* --------------------------------------------------------------- state */
#define NSLOT 6        /* output frames (textures) */
#define NCOPY 3        /* slots with system buffers in copy mode */
#define IN_CAP (2 * 1024 * 1024)

enum { S_FREE, S_DECODING, S_READY, S_DEQUEUED, S_QUEUED, S_SHOWN, S_RETIRED };

typedef struct {
    int state;
    uint64_t pts;      /* libmain timestamp of the picture */
    uint32_t seq;      /* output order */
    uint32_t qseq;     /* release order */
    uint32_t retired_at;
    int w, h;          /* visible picture size */
    int cs;            /* SDL colorspace the picture wants */
    uint8_t *data;     /* where the decoder wrote it: pix[i] (texture) or copy[i] */
    int in_tex;        /* data is the slot texture's own memory (zero copy) */
    uint64_t t_in, t_dec; /* queueInputBuffer entry / decode done (latency stats) */
} slot_t;

typedef struct AMediaCodec {
    int configured, started;
    int cfg_w, cfg_h, cfg_cs;
    uint8_t *in;       /* single input buffer: we decode synchronously */
    int in_busy;
} AMediaCodec;

typedef struct { int32_t offset, size; int64_t presentationTimeUs; uint32_t flags; } AMediaCodecBufferInfo;

/* The firmware's "Internal" sceAvcdec entry points. Not in the SDK headers; the stub libraries
 * carry the NIDs. VitaRPS5 (vita-psremote 8ff3900) measured them on a PCH-1104 at 960x540: a
 * picture comes back after 2 frames instead of 4 on the public path. Sequence from VitaIPTV
 * tsplayer.c / OpenNOW-vita / wiliwili: SetConfigInternal(2), decode mode 0x80,
 * QueryMemSizeInternal, codec memory in CDRAM handed to the codec engine,
 * InitLibraryWithUnmapMemInternal. --sl-video-public-decoder turns it off. */
typedef struct { SceUInt32 memSize; } SlVideodecMemInfo;
typedef struct { SceAvcdecBuf memBuf; SceUID memBufUid; SceUIntVAddr vaContext; SceUInt32 contextSize; } SlVideodecCtrl;
extern SceInt32 sceVideodecSetConfigInternal(SceVideodecType codec, SceInt32 config);
extern SceInt32 sceAvcdecSetDecodeMode(SceVideodecType codec, SceInt32 mode);
extern SceInt32 sceVideodecQueryMemSizeInternal(SceVideodecType codec, const SceVideodecQueryInitInfo *init,
                                                SlVideodecMemInfo *mem);
extern SceInt32 sceVideodecInitLibraryWithUnmapMemInternal(SceVideodecType codec, SlVideodecCtrl *ctrl,
                                                           const SceVideodecQueryInitInfo *init);
extern SceInt32 sceAvcdecQueryDecoderMemSizeInternal(SceVideodecType codec, const SceAvcdecQueryDecoderInfo *q,
                                                     SceAvcdecDecoderInfo *qi);
extern SceInt32 sceAvcdecCreateDecoderInternal(SceVideodecType codec, SceAvcdecCtrl *d,
                                               const SceAvcdecQueryDecoderInfo *q);
extern SceInt32 sceAvcdecDecodeAuInternal(SceAvcdecCtrl *d, SceAvcdecAu *au, SceInt32 *pic);
extern SceInt32 sceAvcdecDecodeGetPictureWithWorkPictureInternal(SceAvcdecCtrl *d, SceAvcdecArrayPicture *pics,
                                                                 SceAvcdecArrayPicture *work, SceInt32 *pic);
extern SceUID sceCodecEngineOpenUnmapMemBlock(void *base, SceUInt32 size);
extern SceInt32 sceCodecEngineCloseUnmapMemBlock(SceUID uid);
extern SceUIntVAddr sceCodecEngineAllocMemoryFromUnmapMemBlock(SceUID uid, SceUInt32 size, SceUInt32 align);
extern SceInt32 sceCodecEngineFreeMemoryFromUnmapMemBlock(SceUID uid, SceUIntVAddr va);
#define AVCDEC_ERROR_ES_BUFFER_FULL 0x8062000Au
#define AVCDEC_ERROR_INVALID_STREAM 0x8062000Du
#define INTERNAL_DRAIN_MAX 4

static struct {
    pthread_mutex_t m;
    AMediaCodec *owner;       /* codec that owns the hw decoder */

    /* sceAvcdec */
    int lib_inited, lib_w, lib_h;
    int dec_open;
    SceAvcdecCtrl ctrl;
    SceUID frame_uid;
    uint32_t frame_size;
    int aw, ah;               /* aligned coded size we decode at */
    int rgba;                 /* output RGBA instead of NV12 */
    int copy_mode;            /* decode into sys buffers, upload on render */
    SceUID scratch_uid; uint8_t *scratch; uint32_t scratch_size;
    SceUID copy_uid; uint8_t *copy[NCOPY]; uint32_t copy_size;

    /* pts mapping: we hand sceAvcdec a small sequence number */
    uint32_t in_seq;
    struct { uint32_t seq; uint64_t pts; } fifo[32];
    int fifo_n;

    /* output slots */
    slot_t s[NSLOT];
    uint32_t out_seq, rel_seq;
    int shown;

    /* textures (created/destroyed on the render thread only) */
    SDL_Renderer *r;
    SDL_Texture *tex[NSLOT];
    uint8_t *pix[NSLOT];      /* zero-copy targets (NULL in copy mode) */
    int tex_w, tex_h, tex_rgba, tex_cs;
    int want_cs;              /* colorspace requested for the textures */
    int textures_ok;          /* tex[] match aw/ah/rgba/cs on renderer r */
    int reupload;             /* shown frame is in copy[]; its texture was recreated */
    int drop_textures;        /* codec gone: free them on the render thread */

    /* display */
    int visible;
    int rect_x, rect_y, rect_w, rect_h;
    SceUID render_thread, decode_thread;
    int in_frame;
    int drawn;                /* video drawn since the last present */
    uint32_t presents;

    /* stats */
    uint32_t n_dec, n_out, n_err, n_drop_noslot, n_stolen, n_upload, n_shown, n_dq;
    uint64_t upload_us_sum;
    uint64_t dec_us_sum, dec_us_max, last_dec_us;
    int logged_pics;
    int no_sps_fix;           /* --sl-video-no-sps-fix */
    /* latency of shown frames: queueInputBuffer -> decoded -> drawn -> present returned */
    uint64_t pend_in, pend_dec, pend_draw;   /* frame drawn in the current render frame */
    uint32_t lat_n, lat_dec_max, lat_wait_max, lat_pres_max, lat_tot_max;
    uint64_t lat_dec, lat_wait, lat_pres, lat_tot;
    uint32_t lag_n, lag_sum, lag_max;        /* decoder output lag: AUs in - picture's AU */
    /* Internal entry points */
    int public_dec;           /* --sl-video-public-decoder: never take the Internal path */
    int internal;             /* the library (and decoder) use the Internal entry points */
    int internal_set;         /* SetConfigInternal/SetDecodeMode done (process-wide, no reset) */
    SceInt32 ipic;            /* the int both Internal decode calls share */
    SceUID ilib_uid, ilib_unmap; SceUIntVAddr ilib_ctx;
    uint32_t n_drained, n_esfull, n_ierr;
} V = { .m = PTHREAD_MUTEX_INITIALIZER, .shown = -1, .frame_uid = -1, .scratch_uid = -1, .copy_uid = -1,
        .ilib_uid = -1, .ilib_unmap = -1 };

static int force_rgba, force_copy;

/* --------------------------------------------------------------- memory */
static void *phy_alloc(const char *name, uint32_t size, SceUID *uid, uint32_t *out_size) {
    size = ALIGN(size, 1024 * 1024);
    *uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, size, NULL);
    if (*uid < 0) {
        vlog("[video] phycont alloc %s %u failed 0x%08x, trying CDRAM", name, size, *uid);
        SceKernelAllocMemBlockOpt opt = { .size = sizeof opt, .attr = 4, .alignment = 1024 * 1024 };
        *uid = sceKernelAllocMemBlock(name, SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, &opt);
        if (*uid < 0) { vlog("[video] CDRAM alloc %s failed 0x%08x", name, *uid); return NULL; }
    }
    void *p = NULL;
    sceKernelGetMemBlockBase(*uid, &p);
    if (out_size) *out_size = size;
    return p;
}
static void phy_free(SceUID *uid) { if (*uid >= 0) sceKernelFreeMemBlock(*uid); *uid = -1; }

static uint32_t frame_bytes(int rgba) { return rgba ? V.aw * V.ah * 4 : V.aw * V.ah * 3 / 2; }

static int ensure_scratch(void) {
    uint32_t need = frame_bytes(V.rgba);
    if (V.scratch && V.scratch_size >= need) return 0;
    phy_free(&V.scratch_uid);
    V.scratch = phy_alloc("sl_vscratch", need, &V.scratch_uid, &V.scratch_size);
    return V.scratch ? 0 : -1;
}
static int ensure_copy_bufs(void) {
    uint32_t one = ALIGN(frame_bytes(V.rgba), 4096);
    if (V.copy[0] && V.copy_size >= one * NCOPY) return 0;
    phy_free(&V.copy_uid);
    memset(V.copy, 0, sizeof V.copy);
    uint8_t *p = phy_alloc("sl_vcopy", one * NCOPY, &V.copy_uid, &V.copy_size);
    if (!p) return -1;
    for (int i = 0; i < NCOPY; i++) V.copy[i] = p + i * one;
    return 0;
}

/* --------------------------------------------------------------- sceAvcdec */
static void dec_close(void) {
    if (V.dec_open) sceAvcdecDeleteDecoder(&V.ctrl);
    V.dec_open = 0;
}
static void ilib_free(void) {
    if (V.ilib_ctx) sceCodecEngineFreeMemoryFromUnmapMemBlock(V.ilib_unmap, V.ilib_ctx);
    V.ilib_ctx = 0;
    if (V.ilib_unmap > 0) sceCodecEngineCloseUnmapMemBlock(V.ilib_unmap);
    V.ilib_unmap = -1;
    phy_free(&V.ilib_uid);
}
static void lib_term(void) {
    dec_close();
    phy_free(&V.frame_uid);
    if (V.lib_inited) sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    V.lib_inited = 0;
    ilib_free();
}
/* Internal library init. Returns 0 or <0; on failure nothing stays allocated. */
static int lib_init_internal(int aw, int ah) {
    if (!V.internal_set) {
        int a = sceVideodecSetConfigInternal(SCE_VIDEODEC_TYPE_HW_AVCDEC, 2);
        int b = sceAvcdecSetDecodeMode(SCE_VIDEODEC_TYPE_HW_AVCDEC, 0x80);
        vlog("[video] internal: SetConfigInternal(2) 0x%08x, SetDecodeMode(0x80) 0x%08x", a, b);
        V.internal_set = 1;
    }
    SceVideodecQueryInitInfo init;
    memset(&init, 0, sizeof init);
    init.hwAvc.size = sizeof init.hwAvc;
    init.hwAvc.horizontal = aw; init.hwAvc.vertical = ah;
    init.hwAvc.numOfRefFrames = 5; init.hwAvc.numOfStreams = 1;
    SlVideodecMemInfo mi = { 0 };
    int r = sceVideodecQueryMemSizeInternal(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init, &mi);
    if (r >= 0 && (int)mi.memSize <= 0) r = -1;
    if (r < 0) { vlog("[video] internal: QueryMemSizeInternal 0x%08x", r); return r; }
    uint32_t block = ALIGN(mi.memSize, 1024 * 1024);
    SceKernelAllocMemBlockOpt opt = { .size = sizeof opt, .attr = 4, .alignment = 1024 * 1024 };
    V.ilib_uid = sceKernelAllocMemBlock("sl_videodec", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, block, &opt);
    if (V.ilib_uid < 0) { r = V.ilib_uid; V.ilib_uid = -1; vlog("[video] internal: CDRAM %u KB 0x%08x", block / 1024, r); return r; }
    void *base = NULL;
    sceKernelGetMemBlockBase(V.ilib_uid, &base);
    V.ilib_unmap = sceCodecEngineOpenUnmapMemBlock(base, block);
    if (V.ilib_unmap <= 0) { r = V.ilib_unmap < 0 ? V.ilib_unmap : -1; V.ilib_unmap = -1; ilib_free();
        vlog("[video] internal: OpenUnmapMemBlock 0x%08x", r); return r; }
    V.ilib_ctx = sceCodecEngineAllocMemoryFromUnmapMemBlock(V.ilib_unmap, mi.memSize, 256 * 1024);
    if ((int)V.ilib_ctx <= 0) { r = (int)V.ilib_ctx < 0 ? (int)V.ilib_ctx : -1; V.ilib_ctx = 0; ilib_free();
        vlog("[video] internal: AllocMemoryFromUnmapMemBlock 0x%08x", r); return r; }
    SlVideodecCtrl lc;
    memset(&lc, 0, sizeof lc);
    lc.vaContext = V.ilib_ctx;
    lc.contextSize = mi.memSize;
    r = sceVideodecInitLibraryWithUnmapMemInternal(SCE_VIDEODEC_TYPE_HW_AVCDEC, &lc, &init);
    if (r < 0) { ilib_free(); vlog("[video] internal: InitLibraryWithUnmapMemInternal 0x%08x", r); return r; }
    vlog("[video] internal: library %dx%d ctx %u KB", aw, ah, mi.memSize / 1024);
    return 0;
}
static int dec_open(int w, int h) {
    static int module_loaded;
    if (!module_loaded) {
        int r = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
        vlog("[video] load AVCDEC module 0x%08x", r);
        module_loaded = 1;
    }
    int aw = ALIGN(w, 16), ah = ALIGN(h, 16);
    if (V.lib_inited && (aw > V.lib_w || ah > V.lib_h)) lib_term();
    dec_close();
    if (!V.lib_inited) {
        int r = -1;
        V.internal = 0;
        if (!V.public_dec) {
            r = lib_init_internal(aw, ah);
            if (r >= 0) V.internal = 1;
            else vlog("[video] internal path failed, using the public entry points");
        }
        if (r < 0) {
            SceVideodecQueryInitInfoHwAvcdec init = { .size = sizeof init, .horizontal = aw, .vertical = ah,
                                                      .numOfRefFrames = 5, .numOfStreams = 1 };
            r = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init);
            if (r < 0) { vlog("[video] sceVideodecInitLibrary(%dx%d) 0x%08x", aw, ah, r); return r; }
        }
        V.lib_inited = 1; V.lib_w = aw; V.lib_h = ah;
    }
    SceAvcdecQueryDecoderInfo q = { .horizontal = V.lib_w, .vertical = V.lib_h, .numOfRefFrames = 5 };
    SceAvcdecDecoderInfo qi = { 0 };
    int r = V.internal ? sceAvcdecQueryDecoderMemSizeInternal(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &qi)
                       : sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &q, &qi);
    if (r < 0) { vlog("[video] sceAvcdecQueryDecoderMemSize%s 0x%08x", V.internal ? "Internal" : "", r); return r; }
    if (V.frame_uid < 0 || V.frame_size < qi.frameMemSize) {
        phy_free(&V.frame_uid);
        void *p = phy_alloc("sl_avcdec", qi.frameMemSize, &V.frame_uid, &V.frame_size);
        if (!p) return -1;
        V.ctrl.frameBuf.pBuf = p;
    }
    V.ctrl.handle = 0;
    V.ctrl.frameBuf.size = V.frame_size;
    V.ipic = 0;
    r = V.internal ? sceAvcdecCreateDecoderInternal(SCE_VIDEODEC_TYPE_HW_AVCDEC, &V.ctrl, &q)
                   : sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &V.ctrl, &q);
    if (r < 0) { vlog("[video] sceAvcdecCreateDecoder%s 0x%08x", V.internal ? "Internal" : "", r); return r; }
    V.dec_open = 1;
    V.aw = aw; V.ah = ah;
    vlog("[video] decoder open %dx%d (coded %dx%d, lib %dx%d, framemem %u KB, %s entry points)", w, h, aw, ah,
         V.lib_w, V.lib_h, qi.frameMemSize / 1024, V.internal ? "internal" : "public");
    return 0;
}

/* --------------------------------------------------------------- slots */
static void slots_reset_locked(void) {
    for (int i = 0; i < NSLOT; i++)
        if (V.s[i].state != S_DECODING) V.s[i].state = S_FREE;
    V.shown = -1;
    V.fifo_n = 0;
}

/* Drop frames that live in texture memory (textures are being replaced). */
static void slots_reset_tex_locked(void) {
    for (int i = 0; i < NSLOT; i++)
        if (V.s[i].state != S_DECODING && V.s[i].state != S_FREE && V.s[i].in_tex) V.s[i].state = S_FREE;
    if (V.shown >= 0 && V.s[V.shown].state != S_SHOWN) V.shown = -1;
}

/* Where the decoder writes slot i: straight into its texture when we can,
 * else into our own buffer (copy mode, or textures not created yet: the
 * render thread makes them on its next frame, and libmain must never see
 * dequeueOutputBuffer starve meanwhile). */
static uint8_t *slot_target(int i, int *in_tex) {
    *in_tex = 0;
    if (!V.copy_mode && V.textures_ok && V.pix[i]) { *in_tex = 1; return V.pix[i]; }
    if (i < NCOPY && V.copy[i]) return V.copy[i];
    return NULL;
}
static int slot_has_target(int i) { int t; return slot_target(i, &t) != NULL; }

/* ----------------------------------------------------------- AMediaCodec API */
AMediaCodec *sl_AMediaCodec_createDecoderByType(const char *mime) {
    if (!mime || strcmp(mime, "video/avc") != 0) {
        vlog("[video] createDecoderByType(%s): unsupported", mime ? mime : "-");
        return NULL;
    }
    AMediaCodec *c = calloc(1, sizeof *c);
    c->in = memalign(256, IN_CAP);
    vlog("[video] createDecoderByType(%s) -> %p", mime, c);
    return c;
}
AMediaCodec *sl_AMediaCodec_createCodecByName(const char *name) {
    if (name && (strstr(name, "avc") || strstr(name, "h264") || strstr(name, "AVC")))
        return sl_AMediaCodec_createDecoderByType("video/avc");
    vlog("[video] createCodecByName(%s): unsupported", name ? name : "-");
    return NULL;
}

static int colorspace_from_format(AMediaFormat *f, int h) {
    int32_t std = 0, range = 0;
    sl_AMediaFormat_getInt32(f, "color-standard", &std);   /* 1 BT709, 2/4 BT601, 6 BT2020 */
    sl_AMediaFormat_getInt32(f, "color-range", &range);    /* 1 full, 2 limited */
    bool full = range == 1;
    bool bt709 = std ? std == 1 || std == 6 : h >= 720;
    if (bt709) return full ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED;
    return full ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED;
}

int sl_AMediaCodec_configure(AMediaCodec *c, AMediaFormat *f, void *surface, void *crypto, uint32_t flags) {
    if (!c || !f) return -10000;
    int32_t w = 0, h = 0;
    sl_AMediaFormat_getInt32(f, "width", &w);
    sl_AMediaFormat_getInt32(f, "height", &h);
    if (w <= 0 || h <= 0 || w > 1920 || h > 1088) {
        vlog("[video] configure: unsupported size %dx%d", (int)w, (int)h);
        return -10000;
    }
    c->cfg_w = w; c->cfg_h = h;
    c->cfg_cs = colorspace_from_format(f, h);
    c->configured = 1;
    vlog("[video] configure %p: %s surface=%p flags=%u", c, sl_AMediaFormat_toString(f), surface, flags);
    return 0;
}

int sl_AMediaCodec_start(AMediaCodec *c) {
    if (!c || !c->configured) return -10000;
    pthread_mutex_lock(&V.m);
    if (V.owner && V.owner != c) {
        pthread_mutex_unlock(&V.m);
        vlog("[video] start %p: decoder busy (owned by %p)", c, V.owner);
        return -10000;
    }
    V.rgba = force_rgba || V.rgba;
    V.copy_mode = force_copy || V.copy_mode;
    int r = dec_open(c->cfg_w, c->cfg_h);
    if (r < 0 && V.internal) {
        vlog("[video] internal decoder failed (0x%08x), retrying on the public entry points", r);
        lib_term();
        V.public_dec = 1;
        r = dec_open(c->cfg_w, c->cfg_h);
    }
    if (r == 0) r = ensure_scratch();
    if (r == 0) r = ensure_copy_bufs();   /* also the fallback before textures exist */
    if (r < 0) { lib_term(); pthread_mutex_unlock(&V.m); return -10000; }
    V.owner = c;
    V.want_cs = c->cfg_cs;
    V.textures_ok = V.textures_ok && V.tex_w == V.aw && V.tex_h == V.ah && V.tex_rgba == V.rgba &&
                    V.tex_cs == V.want_cs;
    V.drop_textures = 0;
    slots_reset_locked();
    c->started = 1;
    pthread_mutex_unlock(&V.m);
    vlog("[video] start %p: %s, %s output", c, V.copy_mode ? "copy" : "zero-copy", V.rgba ? "RGBA" : "NV12");
    return 0;
}

int sl_AMediaCodec_stop(AMediaCodec *c) {
    if (!c) return -10000;
    pthread_mutex_lock(&V.m);
    if (V.owner == c) {
        dec_close();
        slots_reset_locked();
        V.owner = NULL;
    }
    c->started = 0;
    pthread_mutex_unlock(&V.m);
    return 0;
}

int sl_AMediaCodec_flush(AMediaCodec *c) {
    if (!c) return -10000;
    pthread_mutex_lock(&V.m);
    if (V.owner == c) {
        for (int i = 0; i < NSLOT; i++)
            if (V.s[i].state == S_READY || V.s[i].state == S_DEQUEUED || V.s[i].state == S_QUEUED)
                V.s[i].state = S_FREE;
        V.fifo_n = 0;
    }
    pthread_mutex_unlock(&V.m);
    return 0;
}

int sl_AMediaCodec_delete(AMediaCodec *c) {
    if (!c) return 0;
    sl_AMediaCodec_stop(c);
    pthread_mutex_lock(&V.m);
    if (!V.owner) {
        lib_term();
        phy_free(&V.scratch_uid); V.scratch = NULL;
        phy_free(&V.copy_uid); memset(V.copy, 0, sizeof V.copy);
        V.drop_textures = 1;    /* render thread frees them */
        V.textures_ok = 0;
    }
    pthread_mutex_unlock(&V.m);
    vlog("[video] delete %p: %u decoded, %u output, %u errors, avg %u us, max %u us", c, V.n_dec, V.n_out,
         V.n_err, V.n_dec ? (unsigned)(V.dec_us_sum / V.n_dec) : 0, (unsigned)V.dec_us_max);
    free(c->in);
    free(c);
    return 0;
}

static uint32_t n_dqin_fail; /* dequeueInputBuffer said "try later" */
ssize_t sl_AMediaCodec_dequeueInputBuffer(AMediaCodec *c, int64_t timeoutUs) {
    if (!c || !c->started) { n_dqin_fail++; return -1; }  /* AMEDIACODEC_INFO_TRY_AGAIN_LATER */
    if (c->in_busy) { n_dqin_fail++; return -1; }
    c->in_busy = 1;
    return 0;
}

uint8_t *sl_AMediaCodec_getInputBuffer(AMediaCodec *c, size_t idx, size_t *out_size) {
    if (!c || idx != 0) return NULL;
    if (out_size) *out_size = IN_CAP;
    return c->in;
}


/* ---------------------------------------------------------- SPS rewrite ----
 * Steam's SPS has no VUI bitstream_restriction, so sceAvcdec must assume
 * picture reordering and keeps up to a full DPB (measured: 4-5 pictures,
 * 67-83 ms) before it outputs a picture. The stream has no B-frames, so we add
 * bitstream_restriction with max_num_reorder_frames = 0 and
 * max_dec_frame_buffering = max_num_ref_frames to every SPS: the decoder then
 * outputs each picture from the call that decoded it. */
typedef struct { const uint8_t *p; size_t n, bit; int err; } br_t;
typedef struct { uint8_t *p; size_t cap, bit; int err; } bw_t;
static uint32_t br_u(br_t *b, int k) {
    uint32_t v = 0;
    while (k--) {
        if (b->bit >= b->n * 8) { b->err = 1; return 0; }
        v = (v << 1) | ((b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1);
        b->bit++;
    }
    return v;
}
static uint32_t br_ue(br_t *b) {
    int z = 0;
    while (!br_u(b, 1)) { if (b->err || ++z > 31) { b->err = 1; return 0; } }
    return z ? (1u << z) - 1 + br_u(b, z) : 0;
}
static void bw_u(bw_t *w, uint32_t v, int k) {
    while (k--) {
        if (w->bit >= w->cap * 8) { w->err = 1; return; }
        uint8_t *c = &w->p[w->bit >> 3];
        int sh = 7 - (w->bit & 7);
        *c = (uint8_t)((*c & ~(1 << sh)) | (((v >> k) & 1) << sh));
        w->bit++;
    }
}
static void bw_ue(bw_t *w, uint32_t v) {
    uint32_t x = v + 1;
    int len = 32 - __builtin_clz(x);
    bw_u(w, 0, len - 1);
    bw_u(w, x, len);
}
/* copy helpers: read from r, write the same bits to w */
static uint32_t cp_u(br_t *r, bw_t *w, int k) { uint32_t v = br_u(r, k); bw_u(w, v, k); return v; }
static uint32_t cp_ue(br_t *r, bw_t *w) { uint32_t v = br_ue(r); bw_ue(w, v); return v; }
static void cp_hrd(br_t *r, bw_t *w) {
    uint32_t cnt = cp_ue(r, w);
    cp_u(r, w, 8);
    for (uint32_t i = 0; i <= cnt && i < 32 && !r->err; i++) { cp_ue(r, w); cp_ue(r, w); cp_u(r, w, 1); }
    cp_u(r, w, 20);
}

static struct { int refs, had_vui, had_restr, reorder, dpb, logged; uint32_t n_rewritten, n_failed; } SPSI;

/* rbsp (after the NAL header byte) -> rewritten rbsp. Returns bytes, or -1. */
static int sps_rewrite_rbsp(const uint8_t *in, size_t n, uint8_t *out, size_t cap) {
    br_t r = { in, n, 0, 0 };
    bw_t w = { out, cap, 0, 0 };
    memset(out, 0, cap);
    uint32_t profile = cp_u(&r, &w, 8);
    cp_u(&r, &w, 16);                           /* constraint flags, level */
    cp_ue(&r, &w);                              /* sps id */
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 ||
        profile == 135) {
        if (cp_ue(&r, &w) == 3) cp_u(&r, &w, 1);
        cp_ue(&r, &w); cp_ue(&r, &w); cp_u(&r, &w, 1);
        if (cp_u(&r, &w, 1)) return -1;         /* scaling matrices: leave the SPS alone */
    }
    cp_ue(&r, &w);                              /* log2_max_frame_num */
    uint32_t poc = cp_ue(&r, &w);
    if (poc == 0) cp_ue(&r, &w);
    else if (poc == 1) {
        cp_u(&r, &w, 1); cp_ue(&r, &w); cp_ue(&r, &w);   /* se() copies bit-exact as ue() */
        uint32_t k = cp_ue(&r, &w);
        for (uint32_t i = 0; i < k && i < 256 && !r.err; i++) cp_ue(&r, &w);
    }
    uint32_t refs = cp_ue(&r, &w);
    cp_u(&r, &w, 1);                            /* gaps_in_frame_num_allowed */
    cp_ue(&r, &w); cp_ue(&r, &w);               /* size in MBs */
    if (!cp_u(&r, &w, 1)) cp_u(&r, &w, 1);      /* frame_mbs_only / mb_adaptive */
    cp_u(&r, &w, 1);                            /* direct_8x8_inference */
    if (cp_u(&r, &w, 1)) { cp_ue(&r, &w); cp_ue(&r, &w); cp_ue(&r, &w); cp_ue(&r, &w); }
    int had_vui = br_u(&r, 1), had_restr = 0, reorder = -1, dpb = -1;
    bw_u(&w, 1, 1);
    if (!had_vui) {
        bw_u(&w, 0, 8);                         /* aspect, overscan, signal, chroma loc, timing, nal/vcl hrd, pic_struct */
    } else {
        if (cp_u(&r, &w, 1) && cp_u(&r, &w, 8) == 255) cp_u(&r, &w, 32);
        if (cp_u(&r, &w, 1)) cp_u(&r, &w, 1);
        if (cp_u(&r, &w, 1)) { cp_u(&r, &w, 4); if (cp_u(&r, &w, 1)) cp_u(&r, &w, 24); }
        if (cp_u(&r, &w, 1)) { cp_ue(&r, &w); cp_ue(&r, &w); }
        if (cp_u(&r, &w, 1)) { cp_u(&r, &w, 32); cp_u(&r, &w, 32); cp_u(&r, &w, 1); }
        int nal = cp_u(&r, &w, 1);
        if (nal) cp_hrd(&r, &w);
        int vcl = cp_u(&r, &w, 1);
        if (vcl) cp_hrd(&r, &w);
        if (nal || vcl) cp_u(&r, &w, 1);
        cp_u(&r, &w, 1);                        /* pic_struct_present */
        had_restr = br_u(&r, 1);
        if (had_restr) {
            br_u(&r, 1); br_ue(&r); br_ue(&r); br_ue(&r); br_ue(&r);
            reorder = br_ue(&r); dpb = br_ue(&r);
        }
    }
    if (r.err) return -1;
    uint32_t want_dpb = refs ? refs : 1;
    bw_u(&w, 1, 1);                             /* bitstream_restriction_flag */
    bw_u(&w, 1, 1);                             /* motion_vectors_over_pic_boundaries */
    bw_ue(&w, 2); bw_ue(&w, 1);                 /* max_bytes_per_pic_denom, max_bits_per_mb_denom (defaults) */
    bw_ue(&w, 16); bw_ue(&w, 16);               /* log2_max_mv_length h/v (defaults) */
    bw_ue(&w, 0);                               /* max_num_reorder_frames */
    bw_ue(&w, want_dpb);                        /* max_dec_frame_buffering */
    bw_u(&w, 1, 1);                             /* rbsp_stop_one_bit + alignment */
    while (w.bit & 7) bw_u(&w, 0, 1);
    if (w.err) return -1;
    SPSI.refs = refs; SPSI.had_vui = had_vui; SPSI.had_restr = had_restr; SPSI.reorder = reorder; SPSI.dpb = dpb;
    return (int)(w.bit / 8);
}

/* Rewrite every SPS NAL in an Annex-B AU in place (buf has room up to cap).
 * Returns the new AU size. */
static size_t au_fix_sps(uint8_t *au, size_t len, size_t cap) {
    if (V.no_sps_fix) return len;
    size_t i = 0;
    while (i + 4 < len) {
        if (!(au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1)) { i++; continue; }
        size_t hdr = i + 3;
        if ((au[hdr] & 0x1f) != 7) { i = hdr; continue; }
        size_t end = hdr + 1;
        while (end + 2 < len && !(au[end] == 0 && au[end + 1] == 0 && (au[end + 2] == 1 || au[end + 2] == 0))) end++;
        if (end + 2 >= len) end = len;
        /* unescape */
        uint8_t rbsp[256], nrb[300], esc[400];
        size_t m = 0;
        for (size_t k = hdr + 1; k < end && m < sizeof rbsp; k++) {
            if (k >= hdr + 3 && au[k] == 3 && au[k - 1] == 0 && au[k - 2] == 0) continue;
            rbsp[m++] = au[k];
        }
        while (m && rbsp[m - 1] == 0) m--;     /* trailing zero bytes belong to the next start code */
        int nn = m < sizeof rbsp ? sps_rewrite_rbsp(rbsp, m, nrb, sizeof nrb) : -1;
        if (nn < 0) { SPSI.n_failed++; i = end; continue; }
        /* escape */
        size_t e = 0;
        esc[e++] = au[hdr];
        int zeros = 0;
        for (int k = 0; k < nn && e + 2 < sizeof esc; k++) {
            if (zeros >= 2 && nrb[k] <= 3) { esc[e++] = 3; zeros = 0; }
            esc[e++] = nrb[k];
            zeros = nrb[k] == 0 ? zeros + 1 : 0;
        }
        size_t old = end - hdr;
        if (len - old + e > cap) { SPSI.n_failed++; i = end; continue; }
        memmove(au + hdr + e, au + end, len - end);
        memcpy(au + hdr, esc, e);
        len = len - old + e;
        SPSI.n_rewritten++;
        if (!SPSI.logged) {
            SPSI.logged = 1;
            vlog("[video] SPS: %u ref frames, VUI %s, bitstream_restriction %s (reorder %d, dpb %d) -> "
                 "rewritten with reorder 0, dpb %d (%u -> %u bytes)", SPSI.refs, SPSI.had_vui ? "yes" : "no",
                 SPSI.had_restr ? "yes" : "no", SPSI.reorder, SPSI.dpb, SPSI.refs ? SPSI.refs : 1,
                 (unsigned)old, (unsigned)e);
        }
        i = hdr + e;
    }
    return len;
}

static void log_picture(const struct SceAvcdecPicture *p) {
    if (V.logged_pics >= 3) return;
    V.logged_pics++;
    const SceAvcdecFrame *f = &p->frame;
    vlog("[video] picture: frame %ux%u pitch %u size %ux%u crop l%u r%u t%u b%u pts %08x:%08x "
         "matrix %u full %u", f->frameWidth, f->frameHeight, f->framePitch, f->horizontalSize, f->verticalSize,
         f->frameCropLeftOffset, f->frameCropRightOffset, f->frameCropTopOffset, f->frameCropBottomOffset,
         p->info.pts.upper, p->info.pts.lower, p->info.matrixCoefficients, p->info.videoFullRangeFlag);
}

/* Internal path: take the ready picture out (numOfOutput stays 0 while none is ready). */
static int internal_get(SceAvcdecArrayPicture *ap) {
    static struct SceAvcdecPicture work_pic;
    static struct SceAvcdecPicture *work_pp[1];
    static SceAvcdecArrayPicture work;
    memset(&work_pic, 0, sizeof work_pic);
    work_pp[0] = &work_pic;
    work.numOfOutput = 0; work.numOfElm = 0; work.pPicture = work_pp;
    ap->numOfOutput = 0;
    return sceAvcdecDecodeGetPictureWithWorkPictureInternal(&V.ctrl, ap, &work, &V.ipic);
}
/* Every ready picture, newest wins (one target per call); older ones are dropped, as a picture
 * left inside would raise the hold for good (VitaRPS5 #473). The picture's info.pts is the newest. */
static int internal_collect(SceAvcdecArrayPicture *ap) {
    int r = internal_get(ap);
    if (r < 0 || ap->numOfOutput != 1) return r < 0 ? r : 0;
    struct SceAvcdecPicture *pic = ap->pPicture[0];
    SceVideodecTimeStamp newest = pic->info.pts;
    for (int i = 0; i < INTERNAL_DRAIN_MAX; i++) {
        r = internal_get(ap);
        if (r < 0) return r;
        if (ap->numOfOutput != 1) break;
        newest = pic->info.pts;
        V.n_drained++;
    }
    ap->numOfOutput = 1;
    pic->info.pts = newest;
    return 1;
}
/* Feed one AU, then collect. ES buffer full: an empty AU lets pictures out, they are taken,
 * then the AU goes in again. "Invalid stream" counts as fed (seen on units that decode fine). */
static int decode_internal(SceAvcdecAu *au, SceAvcdecArrayPicture *ap) {
    int pulled = 0;
    int ra = sceAvcdecDecodeAuInternal(&V.ctrl, au, &V.ipic);
    if ((unsigned)ra == AVCDEC_ERROR_ES_BUFFER_FULL) {
        V.n_esfull++;
        SceAvcdecAu empty = *au;
        empty.es.pBuf = NULL; empty.es.size = 0;
        sceAvcdecDecodeAuInternal(&V.ctrl, &empty, &V.ipic);
        int rg = internal_collect(ap);
        if (rg < 0) return rg;
        pulled = 1;
        ra = sceAvcdecDecodeAuInternal(&V.ctrl, au, &V.ipic);
    }
    if (ra < 0 && (unsigned)ra != AVCDEC_ERROR_INVALID_STREAM) {
        V.n_ierr++;
        return pulled && ap->numOfOutput == 1 ? 1 : ra;
    }
    if (pulled) return ap->numOfOutput == 1 ? 1 : 0;
    return internal_collect(ap);
}

/* One sceAvcdecDecode into dst. Returns <0 on error, else number of pictures (0/1). */
static int decode_into(const uint8_t *au_buf, size_t au_len, uint32_t seq, uint8_t *dst,
                       struct SceAvcdecPicture *pic) {
    SceAvcdecAu au = { 0 };
    au.es.pBuf = (void *)au_buf;
    au.es.size = au_len;
    au.pts.upper = 0; au.pts.lower = seq;
    au.dts.upper = 0xFFFFFFFF; au.dts.lower = 0xFFFFFFFF;
    struct SceAvcdecPicture *pics[1] = { pic };
    SceAvcdecArrayPicture ap = { .numOfOutput = 0, .numOfElm = 1, .pPicture = pics };
    memset(pic, 0, sizeof *pic);
    pic->size = sizeof *pic;
    pic->frame.pixelType = V.rgba ? SCE_AVCDEC_PIXELFORMAT_RGBA8888 : SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER;
    pic->frame.framePitch = V.aw;
    pic->frame.frameWidth = V.aw;
    pic->frame.frameHeight = V.ah;
    pic->frame.opt.rgba.alpha = 0xFF;
    pic->frame.pPicture[0] = dst;
    pic->frame.pPicture[1] = V.rgba ? NULL : dst + V.aw * V.ah;
    if (V.internal) return decode_internal(&au, &ap);
    int r = sceAvcdecDecode(&V.ctrl, &au, &ap);
    if (r < 0) return r;
    return ap.numOfOutput;
}

int sl_AMediaCodec_queueInputBuffer(AMediaCodec *c, size_t idx, off_t offset, size_t size, uint64_t time,
                                    uint32_t flags) {
    if (!c || idx != 0) return -10000;
    c->in_busy = 0;
    if (!c->started || !V.dec_open || V.owner != c) return -10000;
    if (size == 0 || offset < 0 || (size_t)offset + size > IN_CAP) return 0;
    V.decode_thread = sceKernelGetThreadId();
    uint64_t t_in = now_us();

    pthread_mutex_lock(&V.m);
    /* Pick an output: a free slot, else steal the oldest undequeued frame. */
    int slot = -1;
    for (int i = 0; i < NSLOT; i++)
        if (V.s[i].state == S_FREE && slot_has_target(i)) { slot = i; break; }
    if (slot < 0) {
        for (int i = 0; i < NSLOT; i++)
            if (V.s[i].state == S_READY && slot_has_target(i) && (slot < 0 || V.s[i].seq < V.s[slot].seq)) slot = i;
        if (slot >= 0) V.n_stolen++;
    }
    uint8_t *dst = V.scratch;
    bool to_texture = false;
    if (slot >= 0) {
        int in_tex = 0;
        V.s[slot].state = S_DECODING;
        dst = slot_target(slot, &in_tex);
        V.s[slot].data = dst;
        V.s[slot].in_tex = in_tex;
        to_texture = in_tex;
    } else {
        V.n_drop_noslot++;
    }
    uint32_t seq = ++V.in_seq;
    if (V.fifo_n == 32) { memmove(V.fifo, V.fifo + 1, sizeof V.fifo[0] * 31); V.fifo_n--; }
    V.fifo[V.fifo_n].seq = seq; V.fifo[V.fifo_n].pts = time; V.fifo_n++;
    pthread_mutex_unlock(&V.m);

    struct SceAvcdecPicture pic;
    size = au_fix_sps(c->in + offset, size, IN_CAP - offset);
    const uint8_t *au = c->in + offset;
    uint64_t t0 = now_us();
    int n = decode_into(au, size, seq, dst, &pic);
    if (n < 0 && (to_texture || !V.rgba)) {
        int err = n;
        /* Retry into our own phycont memory to tell a target problem from a stream problem. */
        if (!V.rgba && (uint32_t)err == SCE_AVCDEC_ERROR_INVALID_COLOR_FORMAT) {
            vlog("[video] NV12 output rejected (0x%08x), switching to RGBA", err);
            pthread_mutex_lock(&V.m);
            V.rgba = 1;
            V.textures_ok = 0;
            ensure_scratch();
            ensure_copy_bufs();
            pthread_mutex_unlock(&V.m);
            to_texture = false;
            dst = V.scratch;
            n = decode_into(au, size, seq, dst, &pic);
        } else if (to_texture) {
            n = decode_into(au, size, seq, V.scratch, &pic);
            if (n >= 0) {
                vlog("[video] decode into texture memory failed (0x%08x), switching to copy mode", err);
                pthread_mutex_lock(&V.m);
                V.copy_mode = 1;
                ensure_copy_bufs();
                pthread_mutex_unlock(&V.m);
                to_texture = false;
                dst = V.scratch;
            }
        }
    }
    uint64_t dt = now_us() - t0;

    pthread_mutex_lock(&V.m);
    V.n_dec++;
    V.dec_us_sum += dt;
    V.last_dec_us = dt;
    if (dt > V.dec_us_max) V.dec_us_max = dt;
    if (n < 0) {
        V.n_err++;
        if (V.n_err <= 10 || V.n_err % 100 == 0)
            vlog("[video] sceAvcdecDecode(%u bytes) failed 0x%08x (%u errors)", (unsigned)size, n, V.n_err);
    }
    if (n == 1) log_picture(&pic);
    /* The output may belong to an earlier AU if the decoder delays pictures. */
    uint64_t out_pts = time;
    if (n == 1) {
        uint32_t oseq = pic.info.pts.lower;
        uint32_t lag = seq - oseq;
        if (lag < 64) { V.lag_n++; V.lag_sum += lag; if (lag > V.lag_max) V.lag_max = lag; }
        int k = -1;
        for (int i = 0; i < V.fifo_n; i++) if (V.fifo[i].seq == oseq) { k = i; break; }
        if (k < 0 && V.fifo_n) k = 0;
        if (k >= 0) {
            out_pts = V.fifo[k].pts;
            memmove(V.fifo, V.fifo + k + 1, sizeof V.fifo[0] * (V.fifo_n - k - 1));
            V.fifo_n -= k + 1;
        }
    }
    bool slot_valid = slot >= 0 && V.s[slot].state == S_DECODING;
    if (slot_valid) {
        /* If we fell back to scratch mid-call, the slot didn't get the picture. */
        if (n == 1 && dst == V.s[slot].data && dst != NULL) {
            slot_t *s = &V.s[slot];
            s->state = S_READY;
            s->pts = out_pts;
            s->seq = ++V.out_seq;
            s->t_in = t_in;
            s->t_dec = now_us();
            int w = pic.frame.horizontalSize ? (int)pic.frame.horizontalSize : c->cfg_w;
            int h = pic.frame.verticalSize ? (int)pic.frame.verticalSize : c->cfg_h;
            int cl = pic.frame.frameCropLeftOffset, cr = pic.frame.frameCropRightOffset;
            int ct = pic.frame.frameCropTopOffset, cb = pic.frame.frameCropBottomOffset;
            if (cl + cr < w / 4 && ct + cb < h / 4) { w -= cl + cr; h -= ct + cb; }
            if (w > V.aw) w = V.aw;
            if (h > V.ah) h = V.ah;
            s->w = w; s->h = h;
            V.n_out++;
        } else {
            V.s[slot].state = S_FREE;
        }
    }
    pthread_mutex_unlock(&V.m);
    return 0;
}

static void video_draw_now(SDL_Renderer *r);

ssize_t sl_AMediaCodec_dequeueOutputBuffer(AMediaCodec *c, AMediaCodecBufferInfo *info, int64_t timeoutUs) {
    if (!c || !c->started) return -1;
    uint64_t deadline = now_us() + (timeoutUs > 0 ? (uint64_t)timeoutUs : 0);
    for (;;) {
        pthread_mutex_lock(&V.m);
        int best = -1;
        for (int i = 0; i < NSLOT; i++)
            if (V.s[i].state == S_READY && (best < 0 || V.s[i].seq < V.s[best].seq)) best = i;
        if (best >= 0) {
            V.n_dq++;
            V.s[best].state = S_DEQUEUED;
            if (info) {
                info->offset = 0;
                info->size = frame_bytes(V.rgba);
                info->presentationTimeUs = (int64_t)V.s[best].pts;
                info->flags = 0;
            }
        }
        pthread_mutex_unlock(&V.m);
        if (best >= 0) return best;
        if (timeoutUs <= 0 || now_us() >= deadline) break;
        sceKernelDelayThread(1000);
    }
    /* libmain's render pass (BRenderFrameVideoSurface) ends here when there is
     * no newer picture: the video still has to be drawn into this frame. */
    if (!V.drawn && V.r && sceKernelGetThreadId() == V.render_thread) video_draw_now(V.r);
    return -1;
}

static int release(AMediaCodec *c, size_t idx, bool render) {
    if (!c || idx >= NSLOT) return -10000;
    pthread_mutex_lock(&V.m);
    slot_t *s = &V.s[idx];
    if (s->state == S_DEQUEUED) {
        if (render) { s->state = S_QUEUED; s->qseq = ++V.rel_seq; }
        else s->state = S_FREE;
    }
    /* Draw right away on the render thread: libmain calls this from
     * CVideoFrame::Render, after its ClearScreen/DrawBorders and before the
     * overlays. (During streaming it uses DrawBorders, not SDL_RenderClear.) */
    bool draw = render && V.r && sceKernelGetThreadId() == V.render_thread;
    pthread_mutex_unlock(&V.m);
    if (draw) video_draw_now(V.r);
    return 0;
}
int sl_AMediaCodec_releaseOutputBuffer(AMediaCodec *c, size_t idx, bool render) { return release(c, idx, render); }
int sl_AMediaCodec_releaseOutputBufferAtTime(AMediaCodec *c, size_t idx, int64_t ts) { return release(c, idx, true); }

AMediaFormat *sl_AMediaCodec_getOutputFormat(AMediaCodec *c) {
    if (!c) return NULL;
    AMediaFormat *f = sl_AMediaFormat_new();
    sl_AMediaFormat_setString(f, "mime", "video/raw");
    sl_AMediaFormat_setInt32(f, "width", V.aw ? V.aw : c->cfg_w);
    sl_AMediaFormat_setInt32(f, "height", V.ah ? V.ah : c->cfg_h);
    sl_AMediaFormat_setInt32(f, "crop-left", 0);
    sl_AMediaFormat_setInt32(f, "crop-top", 0);
    sl_AMediaFormat_setInt32(f, "crop-right", c->cfg_w - 1);
    sl_AMediaFormat_setInt32(f, "crop-bottom", c->cfg_h - 1);
    sl_AMediaFormat_setInt32(f, "color-format", 21); /* COLOR_FormatYUV420SemiPlanar */
    return f;
}

/* ----------------------------------------------------------- render side */
static void destroy_textures(void) {
    for (int i = 0; i < NSLOT; i++) {
        if (V.tex[i]) SDL_DestroyTexture(V.tex[i]);
        V.tex[i] = NULL; V.pix[i] = NULL;
    }
    V.textures_ok = 0;
    V.tex_w = V.tex_h = 0;
}

/* Render thread, V.m held. (Re)creates the slot textures when needed. */
static void ensure_textures_locked(SDL_Renderer *r) {
    if (V.drop_textures) {
        for (int i = 0; i < NSLOT; i++) if (V.s[i].state == S_DECODING) return;
        destroy_textures();
        V.r = NULL;
        V.drop_textures = 0;
        return;
    }
    if (!V.dec_open || !V.aw) return;
    if (V.textures_ok && V.r == r) return;
    for (int i = 0; i < NSLOT; i++) if (V.s[i].state == S_DECODING) return; /* try next frame */

    if (V.r == r) destroy_textures();
    else { /* another renderer: the old textures died with it (or will) */
        for (int i = 0; i < NSLOT; i++) { V.tex[i] = NULL; V.pix[i] = NULL; }
    }
    /* Frames in texture memory are gone; frames in copy[] survive (uploaded when shown). */
    slots_reset_tex_locked();
    V.reupload = V.shown >= 0;
    V.r = r;
    SDL_PixelFormat fmt = V.rgba ? SDL_PIXELFORMAT_ABGR8888 : SDL_PIXELFORMAT_NV12;
    SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, fmt);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, V.aw);
    SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, V.ah);
    if (!V.rgba) SDL_SetNumberProperty(p, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, V.want_cs);
    int expect_pitch = V.rgba ? V.aw * 4 : V.aw;
    bool direct = !V.copy_mode;
    for (int i = 0; i < NSLOT; i++) {
        V.tex[i] = SDL_CreateTextureWithProperties(r, p);
        if (!V.tex[i]) { vlog("[video] texture %dx%d failed: %s", V.aw, V.ah, SDL_GetError()); break; }
        SDL_SetTextureBlendMode(V.tex[i], SDL_BLENDMODE_NONE);
        SDL_SetTextureScaleMode(V.tex[i], SDL_SCALEMODE_LINEAR);
        void *px = NULL; int pitch = 0;
        if (SDL_LockTexture(V.tex[i], NULL, &px, &pitch)) {
            /* Start black (Y=16, UV=128), so a first stale frame isn't garbage. */
            if (!V.rgba) { memset(px, 16, V.aw * V.ah); memset((uint8_t *)px + V.aw * V.ah, 128, V.aw * V.ah / 2); }
            else memset(px, 0, V.aw * V.ah * 4);
            SDL_UnlockTexture(V.tex[i]);
        }
        if (pitch != expect_pitch || !px) direct = false;
        V.pix[i] = px;
    }
    SDL_DestroyProperties(p);
    if (!direct && !V.copy_mode) {
        vlog("[video] texture memory not directly usable (pitch), using copy mode");
        V.copy_mode = 1;
        ensure_copy_bufs();
    }
    if (V.copy_mode) for (int i = 0; i < NSLOT; i++) V.pix[i] = NULL;
    V.tex_w = V.aw; V.tex_h = V.ah; V.tex_rgba = V.rgba; V.tex_cs = V.want_cs;
    V.textures_ok = V.tex[NSLOT - 1] != NULL;
    vlog("[video] textures %dx%d %s cs=0x%x on renderer %p (%s)", V.aw, V.ah, V.rgba ? "ABGR8888" : "NV12",
         V.want_cs, (void *)r, V.copy_mode ? "copy" : "direct");
}

/* Render thread: make the newest released frame current and draw the current frame. */
static void video_draw_now(SDL_Renderer *r) {
    if (!r || SDL_GetRenderTarget(r)) return;
    int draw = -1, upload = -1;
    int w = 0, h = 0;
    pthread_mutex_lock(&V.m);
    ensure_textures_locked(r);
    if (V.textures_ok && V.r == r) {
        int best = -1;
        for (int i = 0; i < NSLOT; i++)
            if (V.s[i].state == S_QUEUED && (best < 0 || V.s[i].qseq > V.s[best].qseq)) best = i;
        if (best >= 0) {
            for (int i = 0; i < NSLOT; i++)
                if (i != best && V.s[i].state == S_QUEUED) V.s[i].state = S_FREE;
            if (V.shown >= 0 && V.s[V.shown].state == S_SHOWN) {
                V.s[V.shown].state = S_RETIRED;
                V.s[V.shown].retired_at = V.presents;
            }
            V.s[best].state = S_SHOWN;
            V.shown = best;
            V.n_shown++;
            V.pend_in = V.s[best].t_in; V.pend_dec = V.s[best].t_dec; V.pend_draw = now_us();
            V.reupload = 0;
            if (!V.s[best].in_tex) upload = best;
        } else if (V.reupload && V.shown >= 0 && V.s[V.shown].state == S_SHOWN) {
            V.reupload = 0;
            if (!V.s[V.shown].in_tex) upload = V.shown;
        }
        if (V.shown >= 0 && V.s[V.shown].state == S_SHOWN && V.visible) {
            draw = V.shown;
            w = V.s[draw].w; h = V.s[draw].h;
        }
    }
    pthread_mutex_unlock(&V.m);

    /* SHOWN slots are never written by the decoder, so no lock needed below. */
    uint8_t *src_buf = upload >= 0 ? V.s[upload].data : NULL;
    if (src_buf && V.tex[upload]) {
        uint64_t t0 = now_us();
        if (V.rgba) SDL_UpdateTexture(V.tex[upload], NULL, src_buf, V.aw * 4);
        else SDL_UpdateNVTexture(V.tex[upload], NULL, src_buf, V.aw, src_buf + V.aw * V.ah, V.aw);
        uint32_t dt = (uint32_t)(now_us() - t0);
        V.n_upload++;
        V.upload_us_sum += dt;
        if (V.n_upload <= 3) vlog("[video] upload from own buffer %u us", (unsigned)dt);
    }
    if (draw < 0 || w <= 0 || h <= 0) return;

    SDL_FRect src = { 0, 0, (float)w, (float)h }, dst;
    if (V.rect_w > 0 && V.rect_h > 0) {
        dst.x = V.rect_x; dst.y = V.rect_y; dst.w = V.rect_w; dst.h = V.rect_h;
    } else {
        int ow = 960, oh = 544;
        SDL_GetCurrentRenderOutputSize(r, &ow, &oh);
        float s = (float)ow / w < (float)oh / h ? (float)ow / w : (float)oh / h;
        dst.w = w * s; dst.h = h * s;
        dst.x = (ow - dst.w) / 2; dst.y = (oh - dst.h) / 2;
    }
    SDL_RenderTexture(r, V.tex[draw], &src, &dst);
    V.drawn = 1;
}

extern bool SDL_RenderClear(SDL_Renderer *r);
extern bool SDL_RenderPresent(SDL_Renderer *r);

bool sl_SDL_RenderClear(SDL_Renderer *r) {
    bool ok = SDL_RenderClear(r);
    if (r && !SDL_GetRenderTarget(r)) {
        V.render_thread = sceKernelGetThreadId();
        V.in_frame = 1;
        if (V.visible || V.drop_textures) video_draw_now(r);
    }
    return ok;
}

/* Scheduling snapshot of one thread: CPU time used since the last call. */
extern SceUID sl_net_rx_thread;
static void thread_line(const char *what, SceUID tid, uint64_t *last_clk, uint32_t ms) {
    if (tid <= 0) return;
    SceKernelThreadInfo ti = { .size = sizeof ti };
    if (sceKernelGetThreadInfo(tid, &ti) < 0) return;
    uint64_t clk = (uint64_t)ti.runClocks;
    uint32_t used = (uint32_t)((clk - *last_clk) / 1000);
    *last_clk = clk;
    vlog("[video]   %s '%s': prio 0x%x aff 0x%x cpu %d status 0x%x wait %d, ran %u ms of %u (%u%%), "
         "preempt %u", what, ti.name, ti.currentPriority, ti.currentCpuAffinityMask, ti.currentCpuId, ti.status,
         ti.waitType, used, ms, ms ? used * 100 / ms : 0, ti.threadPreemptCount);
}

/* ---- libmain's video pipeline, seen through CStreamDecoderVideoStandalone's vtable ----
 * Network packets go to DecodeFrame (vtable 0x24), which files them in a list of
 * partial frames; OnThink (0x10) hands at most one complete frame per call to
 * FinalDecode (0x38), which calls BSubmitFrame. OnThink's return value is the
 * decode thread's next wait (1 ms if frames remain, else until the next packet).
 * We wrap the three slots to count calls and snapshot the list head, so the log
 * shows where frames stop. Field offsets are from the 1.4.9 libmain decompile. */
typedef uint32_t (*think_fn)(void *);
typedef void (*decf_fn)(void *, void *);
typedef void (*final_fn)(void *, void *);
static think_fn pipe_think;
static decf_fn pipe_decf;
static final_fn pipe_final;
static void *(*pipe_frame_data)(void *);
static struct {
    uint32_t think, think_1ms, think_inf, decf, decf_key, decf_gap, final;
    SceUID think_thr, decf_thr;
    /* snapshot at the last OnThink entry */
    uint32_t n_part, head, e0e2, d345, x164, x40, x48;
    uint32_t h0, h4, h8, hc, h10;
    /* where the decode thread's time goes (us) */
    uint64_t t_think, t_final, t_gap, last_think_end;
    uint32_t max_final, max_gap;
    /* the player's half of FinalDecode (IStreamPlayer vtable 0x20) */
    uint64_t t_decf;
    uint32_t max_decf;
    /* stall diagnostics */
    uint64_t t_key, t_flush;
    uint32_t max_key, max_flush, n_flush;
    volatile uint64_t decf_t0;      /* start of the DecodeFrame in progress, 0 if none */
    struct { uint32_t dt, key, id, logs, log_us, pf_us, flush_us, marks; } longc[4];
    int n_long;
} P;
typedef void (*flush_fn)(void *);
static flush_fn pipe_flush;
struct sl_acc { uint32_t n, max_us; uint64_t us; };
extern struct sl_acc sl_acc_log, sl_acc_printf_all, sl_acc_printf_dec;
extern volatile int sl_crumb;

/* Sampler: while a DecodeFrame call runs > 20 ms, look at the decode thread
 * every 2 ms (status, wait type/object, and our crumb) to see where it blocks. */
#define NSAMP 12
static struct { uint32_t status, wtype, crumb, cpu, n; SceUID wid; } samp[NSAMP];
static uint32_t samp_total, samp_lost;
static SceKernelLwMutexWork samp_mtx;
static int sampler_thread(SceSize a, void *p) {
    for (;;) {
        sceKernelDelayThread(2000);
        uint64_t t0 = P.decf_t0;
        if (!t0 || now_us() - t0 < 20000 || !P.decf_thr) continue;
        SceKernelThreadInfo ti = { .size = sizeof ti };
        int crumb = sl_crumb;
        if (sceKernelGetThreadInfo(P.decf_thr, &ti) < 0) continue;
        uint32_t cpu = (uint32_t)ti.currentCpuId & 0xff;
        sceKernelLockLwMutex(&samp_mtx, 1, NULL);
        samp_total++;
        int k = -1;
        for (int i = 0; i < NSAMP; i++)
            if (samp[i].n && samp[i].status == ti.status && samp[i].wtype == ti.waitType && samp[i].wid == ti.waitId &&
                samp[i].crumb == (uint32_t)crumb && (ti.status != 1 || samp[i].cpu == cpu)) { k = i; break; }
        if (k < 0) for (int i = 0; i < NSAMP; i++) if (!samp[i].n) { k = i; break; }
        if (k >= 0) {
            samp[k].status = ti.status; samp[k].wtype = ti.waitType; samp[k].wid = ti.waitId;
            samp[k].crumb = crumb; samp[k].cpu = cpu; samp[k].n++;
        } else samp_lost++;
        sceKernelUnlockLwMutex(&samp_mtx, 1);
    }
    return 0;
}
static void samp_name(SceUID id, char *out, int n) {
    out[0] = 0;
    if (id <= 0) return;
    SceKernelSemaInfo si = { .size = sizeof si };
    if (sceKernelGetSemaInfo(id, &si) >= 0) { sceClibSnprintf(out, n, "sema '%s' count %d", si.name, si.currentCount); return; }
    SceKernelMutexInfo mi = { .size = sizeof mi };
    if (sceKernelGetMutexInfo(id, &mi) >= 0) { sceClibSnprintf(out, n, "mutex '%s'", mi.name); return; }
    SceKernelEventFlagInfo ei = { .size = sizeof ei };
    if (sceKernelGetEventFlagInfo(id, &ei) >= 0) { sceClibSnprintf(out, n, "evflag '%s'", ei.name); return; }
    sceClibSnprintf(out, n, "?");
}
static void samp_line(void) {
    sceKernelLockLwMutex(&samp_mtx, 1, NULL);
    typeof(samp) c;
    memcpy(c, samp, sizeof c);
    uint32_t tot = samp_total, lost = samp_lost;
    memset(samp, 0, sizeof samp);
    samp_total = samp_lost = 0;
    sceKernelUnlockLwMutex(&samp_mtx, 1);
    if (!tot) return;
    vlog("[stall] %u samples of the decode thread inside DecodeFrame > 20 ms (%u unclassified) "
         "[crumb 0 libmain 1 Log 2 printf 5 cond_wait 6 cond_timedwait 7 mutex 8 sem_wait 9 flush]", tot, lost);
    for (int i = 0; i < NSAMP; i++) {
        if (!c[i].n) continue;
        char nm[96];
        samp_name(c[i].wid, nm, sizeof nm);
        vlog("[stall]   %u x status 0x%x cpu %d wait type %u id 0x%x %s, crumb %u", c[i].n, c[i].status,
             c[i].cpu == 0xff ? -1 : (int)c[i].cpu, c[i].wtype, c[i].wid, nm, c[i].crumb);
    }
}
static inline uint32_t rd32(const void *o, int off) { return *(const volatile uint32_t *)((const char *)o + off); }
static inline uint8_t rd8(const void *o, int off) { return *(const volatile uint8_t *)((const char *)o + off); }

extern SceUID sl_tw_thread, pthr_watch_thread;
extern uint64_t pthr_watch_lock_us;
extern uint32_t pthr_watch_lock_max, pthr_watch_lock_slow;
extern struct sl_tw_stats { uint32_t n, n_mono, n_timeout, max_us; uint64_t req_us, act_us; } sl_tw;
static uint32_t sl_pipe_OnThink(void *self) {
    P.think_thr = sceKernelGetThreadId();
    sl_tw_thread = P.think_thr;
    pthr_watch_thread = P.think_thr;
    P.n_part = rd32(self, 0x180);
    P.head = rd32(self, 0x174);
    P.e0e2 = rd32(self, 0xe0);
    P.d345 = rd8(self, 0xd3) | rd8(self, 0xd4) << 8 | rd8(self, 0xd5) << 16;
    P.x164 = rd32(self, 0x164);
    P.x40 = rd32(self, 0x40);
    P.x48 = rd8(self, 0x48);
    if (P.head != 0xffffffff && rd32(self, 0x168)) {
        const char *e = (const char *)rd32(self, 0x168) + P.head * 0x24;
        P.h0 = rd32(e, 0); P.h4 = rd32(e, 4); P.h8 = rd8(e, 8); P.hc = rd32(e, 0xc); P.h10 = rd32(e, 0x10);
    } else {
        P.h0 = P.h4 = P.h8 = P.hc = P.h10 = 0;
    }
    uint64_t t0 = now_us();
    if (P.last_think_end) {
        uint32_t gap = (uint32_t)(t0 - P.last_think_end);
        P.t_gap += gap;
        if (gap > P.max_gap) P.max_gap = gap;
    }
    uint32_t r = pipe_think(self);
    P.last_think_end = now_us();
    P.t_think += P.last_think_end - t0;
    P.think++;
    if (r == 1) P.think_1ms++;
    else if (r == 0xffffffff) P.think_inf++;
    return r;
}

static void sl_pipe_DecodeFrame(void *self, void *frame) {
    P.decf++;
    P.decf_thr = sceKernelGetThreadId();
    const uint8_t *d = pipe_frame_data ? pipe_frame_data(frame) : NULL;
    if (d) {
        uint16_t seq = d[0] | d[1] << 8;
        if (d[2] & 0x10) P.decf_key++;
        else if (seq != (uint16_t)rd32(self, 0xe0)) P.decf_gap++;
    }
    int key = d && (d[2] & 0x10);
    uint32_t log_n0 = sl_acc_log.n;
    uint64_t log_us0 = sl_acc_log.us, pf_us0 = sl_acc_printf_dec.us, fl_us0 = P.t_flush;
    uint16_t e2_0 = (uint16_t)(rd32(self, 0xe0) >> 16);
    uint64_t t0 = now_us();
    P.decf_t0 = t0;
    pipe_decf(self, frame);
    P.decf_t0 = 0;
    uint32_t dt = (uint32_t)(now_us() - t0);
    P.t_decf += dt;
    if (dt > P.max_decf) P.max_decf = dt;
    if (key) { P.t_key += dt; if (dt > P.max_key) P.max_key = dt; }
    if (dt > 30000 && P.n_long < 4) {
        int i = P.n_long++;
        P.longc[i].dt = dt; P.longc[i].key = key; P.longc[i].id = d ? (d[0] | d[1] << 8) : 0;
        P.longc[i].logs = sl_acc_log.n - log_n0;
        P.longc[i].log_us = (uint32_t)(sl_acc_log.us - log_us0);
        P.longc[i].pf_us = (uint32_t)(sl_acc_printf_dec.us - pf_us0);
        P.longc[i].flush_us = (uint32_t)(P.t_flush - fl_us0);
        P.longc[i].marks = (uint16_t)((uint16_t)(rd32(self, 0xe0) >> 16) - e2_0);
    }
}

static void sl_pipe_FlushPendingData(void *self) {
    int prev = sl_crumb;
    sl_crumb = 9;
    uint64_t t0 = now_us();
    pipe_flush(self);
    uint32_t dt = (uint32_t)(now_us() - t0);
    sl_crumb = prev;
    P.t_flush += dt; P.n_flush++;
    if (dt > P.max_flush) P.max_flush = dt;
}

static void sl_pipe_FinalDecode(void *self, void *vf) {
    P.final++;
    uint64_t t0 = now_us();
    pipe_final(self, vf);
    uint32_t dt = (uint32_t)(now_us() - t0);
    P.t_final += dt;
    if (dt > P.max_final) P.max_final = dt;
}

static void pipe_patch(so_module *mod) {
    uintptr_t vt = so_symbol(mod, "_ZTV29CStreamDecoderVideoStandalone");
    pipe_frame_data = (void *(*)(void *))so_symbol(mod, "_ZN12CStreamFrame12GetFrameDataEv");
    if (!vt) { vlog("[pipe] no CStreamDecoderVideoStandalone vtable"); return; }
    uintptr_t *slots = (uintptr_t *)(vt + 8);
    pipe_think = (think_fn)slots[0x10 / 4];
    pipe_decf = (decf_fn)slots[0x24 / 4];
    pipe_final = (final_fn)slots[0x38 / 4];
    slots[0x10 / 4] = (uintptr_t)&sl_pipe_OnThink;
    slots[0x24 / 4] = (uintptr_t)&sl_pipe_DecodeFrame;
    slots[0x38 / 4] = (uintptr_t)&sl_pipe_FinalDecode;
    pipe_flush = (flush_fn)slots[0x3c / 4];
    slots[0x3c / 4] = (uintptr_t)&sl_pipe_FlushPendingData;
    sceKernelCreateLwMutex(&samp_mtx, "sl_samp", 0, 0, NULL);
    vlog("[pipe] vtable %p: OnThink %p DecodeFrame %p FinalDecode %p wrapped, GetFrameData %p", (void *)vt,
         (void *)pipe_think, (void *)pipe_decf, (void *)pipe_final, (void *)pipe_frame_data);
}

extern unsigned sl_mono_conds;
static void pipe_line(void) {
    static uint32_t t0, t1, ti, d0, dk, dg, f0;
    static uint64_t tt0, tf0, tg0;
    uint32_t nt = P.think - t0, nf = P.final - f0;
    vlog("[pipe] decode thread: OnThink %u ms total, FinalDecode %u ms (avg %u us, max %u us), waits between "
         "OnThinks %u ms (avg %u us, max %u us)", (unsigned)((P.t_think - tt0) / 1000),
         (unsigned)((P.t_final - tf0) / 1000), nf ? (unsigned)((P.t_final - tf0) / nf) : 0, P.max_final,
         (unsigned)((P.t_gap - tg0) / 1000), nt ? (unsigned)((P.t_gap - tg0) / nt) : 0, P.max_gap);
    tt0 = P.t_think; tf0 = P.t_final; tg0 = P.t_gap; P.max_final = P.max_gap = 0;
    static struct sl_tw_stats w0;
    uint32_t nw = sl_tw.n - w0.n;
    vlog("[pipe] decode thread cond_timedwait: %u calls (%u monotonic, %u timed out), asked avg %u us, took avg %u us, "
         "max %u us", nw, sl_tw.n_mono - w0.n_mono, sl_tw.n_timeout - w0.n_timeout,
         nw ? (unsigned)((sl_tw.req_us - w0.req_us) / nw) : 0, nw ? (unsigned)((sl_tw.act_us - w0.act_us) / nw) : 0,
         sl_tw.max_us);
    w0 = sl_tw; sl_tw.max_us = 0;
    static uint64_t td0, lk0;
    static uint32_t ls0;
    vlog("[pipe] decode thread: DecodeFrame %u ms (max %u us); blocked in mutex_lock %u times, %u ms (max %u us)",
         (unsigned)((P.t_decf - td0) / 1000), P.max_decf, pthr_watch_lock_slow - ls0,
         (unsigned)((pthr_watch_lock_us - lk0) / 1000), pthr_watch_lock_max);
    td0 = P.t_decf; lk0 = pthr_watch_lock_us; ls0 = pthr_watch_lock_slow; P.max_decf = 0; pthr_watch_lock_max = 0;
    vlog("[pipe] packets %u (key %u, gap %u) thr 0x%x | OnThink %u (1ms %u, wait %u) thr 0x%x | FinalDecode %u | "
         "parts %u head %d e0 %u e2 %u d3/4/5 %u/%u/%u x164 %u x40 %u threaded %u | head seq %u id %u ts %u fl 0x%02x "
         "c %u 10 %u | dqin fails %u, monotonic conds %u",
         P.decf - d0, P.decf_key - dk, P.decf_gap - dg, (unsigned)P.decf_thr, P.think - t0, P.think_1ms - t1,
         P.think_inf - ti, (unsigned)P.think_thr, P.final - f0, P.n_part, (int)P.head, P.e0e2 & 0xffff,
         P.e0e2 >> 16, P.d345 & 0xff, (P.d345 >> 8) & 0xff, P.d345 >> 16, P.x164, P.x40, P.x48, P.h0 & 0xffff,
         P.h0 >> 16, P.h4, P.h8, P.hc, P.h10, n_dqin_fail, sl_mono_conds);
    t0 = P.think; t1 = P.think_1ms; ti = P.think_inf; d0 = P.decf; dk = P.decf_key; dg = P.decf_gap; f0 = P.final;
    static uint64_t tk0, tfl0;
    static uint32_t nfl0;
    static struct sl_acc lg0, pa0, pd0;
    vlog("[stall] keyframe DecodeFrames %u ms (max %u us); FlushPendingData %u calls %u ms (max %u us); "
         "Log on decode thread %u calls %u ms (max %u us); printf decode thread %u calls %u ms (max %u us), "
         "other threads %u calls %u ms (max %u us)", (unsigned)((P.t_key - tk0) / 1000), P.max_key, P.n_flush - nfl0,
         (unsigned)((P.t_flush - tfl0) / 1000), P.max_flush, sl_acc_log.n - lg0.n, (unsigned)((sl_acc_log.us - lg0.us) / 1000),
         sl_acc_log.max_us, sl_acc_printf_dec.n - pd0.n, (unsigned)((sl_acc_printf_dec.us - pd0.us) / 1000),
         sl_acc_printf_dec.max_us, sl_acc_printf_all.n - pa0.n, (unsigned)((sl_acc_printf_all.us - pa0.us) / 1000),
         sl_acc_printf_all.max_us);
    tk0 = P.t_key; tfl0 = P.t_flush; nfl0 = P.n_flush; lg0 = sl_acc_log; pa0 = sl_acc_printf_all; pd0 = sl_acc_printf_dec;
    P.max_key = P.max_flush = 0; sl_acc_log.max_us = sl_acc_printf_all.max_us = sl_acc_printf_dec.max_us = 0;
    for (int i = 0; i < P.n_long; i++)
        vlog("[stall] long DecodeFrame %u us: frame %u%s, %u frames marked, Log %u calls %u us, printf %u us, flush %u us",
             P.longc[i].dt, P.longc[i].id, P.longc[i].key ? " (key)" : "", P.longc[i].marks, P.longc[i].logs,
             P.longc[i].log_us, P.longc[i].pf_us, P.longc[i].flush_us);
    P.n_long = 0;
    samp_line();
}

/* Render thread, V.m held: one line of throughput numbers every 5 s while streaming. */
static void stats_tick_locked(void) {
    static uint64_t t_last;
    static uint32_t dec0, out0, dq0, shown0, pres0, err0, noslot0, stolen0, up0;
    static uint64_t decus0, upus0;
    uint64_t t = now_us();
    if (!t_last) t_last = t;
    if (t - t_last < 5000000) return;
    if (V.n_dec != dec0 || V.n_shown != shown0) {
        uint32_t ms = (uint32_t)((t - t_last) / 1000);
        uint32_t nd = V.n_dec - dec0, nu = V.n_upload - up0, ns = V.n_shown - shown0, np = V.presents - pres0;
#define PER10(n) (unsigned)((uint64_t)(n) * 10000 / ms / 10), (unsigned)((uint64_t)(n) * 10000 / ms % 10)
        vlog("[video] %u ms: decoded %u (%u.%u/s, avg %u us, max %u us) out %u dequeued %u shown %u (%u.%u fps) "
             "presents %u (%u.%u/s) uploads %u (avg %u us) noslot %u stolen %u err %u",
             ms, nd, PER10(nd), nd ? (unsigned)((V.dec_us_sum - decus0) / nd) : 0, (unsigned)V.dec_us_max,
             V.n_out - out0, V.n_dq - dq0, ns, PER10(ns), np, PER10(np), nu,
             nu ? (unsigned)((V.upload_us_sum - upus0) / nu) : 0,
             V.n_drop_noslot - noslot0, V.n_stolen - stolen0, V.n_err - err0);
#undef PER10
        static uint64_t c_r, c_d, c_n;
        if (V.lat_n) {
            uint32_t n = V.lat_n;
            vlog("[latency] %u shown frames: queue->decoded avg %u us (max %u), decoded->drawn avg %u us (max %u), "
                 "drawn->present returned avg %u us (max %u), total avg %u us (max %u)", n,
                 (unsigned)(V.lat_dec / n), V.lat_dec_max, (unsigned)(V.lat_wait / n), V.lat_wait_max,
                 (unsigned)(V.lat_pres / n), V.lat_pres_max, (unsigned)(V.lat_tot / n), V.lat_tot_max);
            if (V.lag_n)
                vlog("[latency] decoder output lag: avg %u.%02u AUs, max %u (%u pictures, %s; drained %u "
                     "esfull %u ierr %u)", V.lag_sum / V.lag_n, V.lag_sum * 100 / V.lag_n % 100, V.lag_max,
                     V.lag_n, V.internal ? "internal" : "public", V.n_drained, V.n_esfull, V.n_ierr);
            V.lag_n = V.lag_sum = V.lag_max = 0;
            V.lat_n = 0; V.lat_dec = V.lat_wait = V.lat_pres = V.lat_tot = 0;
            V.lat_dec_max = V.lat_wait_max = V.lat_pres_max = V.lat_tot_max = 0;
        }
        thread_line("render", V.render_thread, &c_r, ms);
        thread_line("decode", V.decode_thread, &c_d, ms);
        thread_line("net rx", sl_net_rx_thread, &c_n, ms);
        pipe_line();
        V.dec_us_max = 0;
    }
    t_last = t;
    dec0 = V.n_dec; out0 = V.n_out; dq0 = V.n_dq; shown0 = V.n_shown; pres0 = V.presents; err0 = V.n_err;
    noslot0 = V.n_drop_noslot; stolen0 = V.n_stolen; up0 = V.n_upload; decus0 = V.dec_us_sum;
    upus0 = V.upload_us_sum;
}

bool sl_SDL_RenderPresent(SDL_Renderer *r) {
    bool ok = SDL_RenderPresent(r);
    uint64_t t_pres = now_us();
    pthread_mutex_lock(&V.m);
    if (V.pend_in && V.pend_draw) {
        uint32_t dec = (uint32_t)(V.pend_dec - V.pend_in), wait = (uint32_t)(V.pend_draw - V.pend_dec);
        uint32_t pres = (uint32_t)(t_pres - V.pend_draw), tot = (uint32_t)(t_pres - V.pend_in);
        V.lat_n++; V.lat_dec += dec; V.lat_wait += wait; V.lat_pres += pres; V.lat_tot += tot;
        if (dec > V.lat_dec_max) V.lat_dec_max = dec;
        if (wait > V.lat_wait_max) V.lat_wait_max = wait;
        if (pres > V.lat_pres_max) V.lat_pres_max = pres;
        if (tot > V.lat_tot_max) V.lat_tot_max = tot;
    }
    V.pend_in = V.pend_draw = 0;
    if (r && r == V.r) V.render_thread = sceKernelGetThreadId();
    V.in_frame = 0;
    V.drawn = 0;
    V.presents++;
    stats_tick_locked();
    /* GXM may still sample a frame for a couple of presents after it is replaced. */
    for (int i = 0; i < NSLOT; i++)
        if (V.s[i].state == S_RETIRED && V.presents - V.s[i].retired_at >= 3) V.s[i].state = S_FREE;
    pthread_mutex_unlock(&V.m);
    return ok;
}

/* ----------------------------------------------------------- Java side */
/* SteamLink activity methods (FalsoJNI). The "video surface" is virtual: we
 * hand libmain a fake Surface and draw frames ourselves. */
static int fake_surface;
void sl_jni_showVideoSurface(jmethodID id, va_list args) {
    vlog("[video] showVideoSurface");
    V.visible = 1;
    extern so_module so_mod;
    void (*created)(void *, void *, void *) =
        (void *)so_symbol(&so_mod, "Java_com_valvesoftware_steamlink_SteamLink_videoSurfaceCreated");
    if (created) created(&jni, NULL, &fake_surface);
}
void sl_jni_hideVideoSurface(jmethodID id, va_list args) {
    vlog("[video] hideVideoSurface");
    V.visible = 0;
}
void sl_jni_setVideoDisplayRect(jmethodID id, va_list args) {
    int x = va_arg(args, int), y = va_arg(args, int), w = va_arg(args, int), h = va_arg(args, int);
    if (x != V.rect_x || y != V.rect_y || w != V.rect_w || h != V.rect_h)
        vlog("[video] setVideoDisplayRect %d,%d %dx%d", x, y, w, h);
    V.rect_x = x; V.rect_y = y; V.rect_w = w; V.rect_h = h;
}
void sl_jni_void_nop(jmethodID id, va_list args) {}
jobject sl_jni_null_object(jmethodID id, va_list args) { return NULL; }
jboolean sl_jni_false(jmethodID id, va_list args) { return JNI_FALSE; }
/* org.libsdl.app.SDL.getContext(): a token activity object. 0x42424242 is
 * FalsoJNI's reserved "fake object" value, never freed by DeleteGlobalRef. */
jobject sl_jni_getContext(jmethodID id, va_list args) { return (jobject)0x42424242; }

/* ----------------------------------------------------------- loader hooks */
static bool sl_BShouldUseVideoSurface(void) { return true; }

/* With a video surface, Android's player draws its UI with a CPU software
 * renderer into a separate overlay surface (ANDROID_CreateOverlay) and copies
 * that into an ANativeWindow. We have no such window: say "no overlay", and
 * CStreamPlayer::Init/CreateBestRenderer fall back to a normal window renderer
 * (VITA gxm here). The player then clears it and draws the UI over the video
 * each frame (ClearScreen uses alpha 0 "so the surface shows through"); our
 * SDL_RenderClear hook puts the video frame there. */
static void *sl_ANDROID_CreateOverlay(int w, int h) {
    vlog("[video] ANDROID_CreateOverlay(%d, %d): none, use the window renderer", w, h);
    return NULL;
}

/* ---- timing self-test: how long do bionic-style timed waits really take? ---- */
extern int sl_pthread_cond_init(void *cond, const long *attr);
extern int sl_pthread_cond_timedwait(void *cond, void *mutex, struct timespec *abs);
extern int pthread_mutex_lock_soloader(void *m);
extern int pthread_mutex_unlock_soloader(void *m);
extern int pthread_cond_signal_soloader(void *c);
extern int clock_gettime_soloader(int clk, struct timespec *tp);
static uint32_t tst_cond, tst_mutex;
static void ts_add_ms(struct timespec *t, int ms) {
    t->tv_nsec += (long)ms * 1000000L;
    while (t->tv_nsec >= 1000000000L) { t->tv_sec++; t->tv_nsec -= 1000000000L; }
}
static uint32_t timed_wait_us(int clk, int ms) {
    struct timespec abs;
    clock_gettime_soloader(clk, &abs);
    ts_add_ms(&abs, ms);
    uint64_t t0 = now_us();
    pthread_mutex_lock_soloader(&tst_mutex);
    int r = sl_pthread_cond_timedwait(&tst_cond, &tst_mutex, &abs);
    pthread_mutex_unlock_soloader(&tst_mutex);
    uint32_t us = (uint32_t)(now_us() - t0);
    vlog("[timing] %s cond timedwait %d ms: ret %d after %u us", clk ? "monotonic" : "realtime", ms, r, us);
    return us;
}
static void *tst_signaller(void *arg) {
    sceKernelDelayThread(5000);
    pthread_mutex_lock_soloader(&tst_mutex);
    pthread_cond_signal_soloader(&tst_cond);
    pthread_mutex_unlock_soloader(&tst_mutex);
    return NULL;
}
static void timing_selftest(void) {
    struct timespec a, b, n0, n1;
    struct timeval tv;
    clock_gettime_soloader(0, &a);
    clock_gettime_soloader(1, &b);
    clock_gettime(CLOCK_REALTIME, &n0);
    gettimeofday(&tv, NULL);
    sceKernelDelayThread(1500);
    clock_gettime(CLOCK_REALTIME, &n1);
    vlog("[timing] bionic realtime %ld.%09ld mono %ld.%09ld | newlib realtime %ld.%09ld then %ld.%09ld (1.5 ms later) "
         "| gettimeofday %ld.%06ld", (long)a.tv_sec, a.tv_nsec, (long)b.tv_sec, b.tv_nsec, (long)n0.tv_sec, n0.tv_nsec,
         (long)n1.tv_sec, n1.tv_nsec, (long)tv.tv_sec, (long)tv.tv_usec);
    long mono_attr = 1;
    sl_pthread_cond_init(&tst_cond, &mono_attr);
    timed_wait_us(1, 1);
    timed_wait_us(1, 20);
    timed_wait_us(0, 1);
    timed_wait_us(0, 20);
    pthread_t th;
    if (pthread_create(&th, NULL, tst_signaller, NULL) == 0) {
        uint32_t us = timed_wait_us(1, 2000);
        vlog("[timing] signal after 5 ms woke a 2 s monotonic wait after %u us", us);
        pthread_join(th, NULL);
    }
}

/* Called by main.c after libmain is loaded. Forces the surface path: the
 * texture path needs GLES2/Vulkan (SDL_GetRendererName must be "opengles2"). */
void sl_video_patch(so_module *mod) {
    uintptr_t a = so_symbol(mod, "_Z22BShouldUseVideoSurfacev");
    if (a) hook_addr(a, (uintptr_t)&sl_BShouldUseVideoSurface);
    uintptr_t o = so_symbol(mod, "_Z21ANDROID_CreateOverlayii");
    if (o) hook_addr(o, (uintptr_t)&sl_ANDROID_CreateOverlay);
    pipe_patch(mod);
    timing_selftest();
    so_flush_caches(mod);
    vlog("[video] BShouldUseVideoSurface @ %p, ANDROID_CreateOverlay @ %p hooked", (void *)a, (void *)o);
}

/* ----------------------------------------------------------- self-test */
typedef struct { const uint8_t *p; size_t n, bit; } bits_t;
static uint32_t rbit(bits_t *b) {
    if (b->bit >= b->n * 8) return 0;
    uint32_t v = (b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1;
    b->bit++;
    return v;
}
static uint32_t rbits(bits_t *b, int n) { uint32_t v = 0; while (n--) v = (v << 1) | rbit(b); return v; }
static uint32_t rue(bits_t *b) {
    int z = 0;
    while (!rbit(b) && z < 32) z++;
    return (z ? ((1u << z) - 1 + rbits(b, z)) : 0);
}
static int32_t rse(bits_t *b) { uint32_t v = rue(b); return (v & 1) ? (int32_t)((v + 1) / 2) : -(int32_t)(v / 2); }

/* Width/height from an SPS NAL payload (after the 1-byte header). */
static int parse_sps(const uint8_t *nal, size_t n, int *w, int *h, int *refs) {
    uint8_t rbsp[256];
    size_t m = 0;
    for (size_t i = 0; i < n && m < sizeof rbsp; i++) {
        if (i >= 2 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
        rbsp[m++] = nal[i];
    }
    bits_t b = { rbsp, m, 0 };
    int profile = rbits(&b, 8);
    rbits(&b, 16);
    rue(&b);
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128) {
        if (rue(&b) == 3) rbit(&b);
        rue(&b); rue(&b); rbit(&b);
        if (rbit(&b)) return -1; /* scaling matrices: not needed for test streams */
    }
    rue(&b);
    int poc = rue(&b);
    if (poc == 0) rue(&b);
    else if (poc == 1) { rbit(&b); rse(&b); rse(&b); int k = rue(&b); while (k--) rse(&b); }
    *refs = rue(&b);
    rbit(&b);
    int wm = rue(&b) + 1, hm = rue(&b) + 1;
    int frame_mbs_only = rbit(&b);
    if (!frame_mbs_only) rbit(&b);
    rbit(&b);
    *w = wm * 16; *h = hm * 16 * (2 - frame_mbs_only);
    if (rbit(&b)) {
        int l = rue(&b), r = rue(&b), t = rue(&b), bo = rue(&b);
        *w -= 2 * (l + r); *h -= 2 * (t + bo) * (2 - frame_mbs_only);
    }
    return 0;
}

typedef struct { size_t off, len; } au_t;

/* Split an Annex-B stream into access units (new AU at AUD/SPS/PPS/SEI after a
 * slice, or at a slice with first_mb_in_slice == 0 after a slice). */
static int split_aus(const uint8_t *d, size_t n, au_t **out, int *w, int *h, int *refs) {
    int cap = 1024, cnt = 0;
    au_t *a = malloc(cap * sizeof *a);
    size_t au_start = 0;
    bool have_slice = false, have_au = false;
    size_t i = 0;
    while (i + 3 < n) {
        if (!(d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && d[i + 3] == 1)))) { i++; continue; }
        size_t sc = i;
        size_t hdr = i + (d[i + 2] == 1 ? 3 : 4);
        int type = d[hdr] & 0x1f;
        bool slice = type == 1 || type == 5;
        bool first_mb0 = slice && hdr + 1 < n && (d[hdr + 1] & 0x80);
        bool boundary = have_slice && (type == 9 || type == 7 || type == 8 || type == 6 || (slice && first_mb0));
        if (boundary) {
            if (cnt == cap) { cap *= 2; a = realloc(a, cap * sizeof *a); }
            a[cnt].off = au_start; a[cnt].len = sc - au_start; cnt++;
            au_start = sc; have_slice = false;
        }
        if (!have_au) { au_start = sc; have_au = true; }
        if (type == 7 && *w == 0) parse_sps(d + hdr + 1, n - hdr - 1 > 200 ? 200 : n - hdr - 1, w, h, refs);
        if (slice) have_slice = true;
        i = hdr + 1;
    }
    if (have_au && n > au_start) { a[cnt].off = au_start; a[cnt].len = n - au_start; cnt++; }
    *out = a;
    return cnt;
}

static void selftest(void) {
    vlog("[video-test] starting");
    SceUID fd = sceIoOpen(SL_DIR "test.h264", SCE_O_RDONLY, 0);
    if (fd < 0) { vlog("[video-test] no " SL_DIR "test.h264"); return; }
    size_t n = sceIoLseek(fd, 0, SCE_SEEK_END);
    sceIoLseek(fd, 0, SCE_SEEK_SET);
    uint8_t *data = malloc(n);
    sceIoRead(fd, data, n);
    sceIoClose(fd);

    au_t *aus; int w = 0, h = 0, refs = 0;
    int naus = split_aus(data, n, &aus, &w, &h, &refs);
    vlog("[video-test] %u bytes, %d access units, SPS %dx%d refs %d", (unsigned)n, naus, w, h, refs);
    if (!naus || !w || !h) { vlog("[video-test] couldn't parse stream"); return; }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) vlog("[video-test] SDL_Init: %s", SDL_GetError());
    SDL_Window *win = SDL_CreateWindow("sl-video-test", 960, 544, 0);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, NULL) : NULL;
    if (!r) { vlog("[video-test] window/renderer: %s", SDL_GetError()); return; }
    SDL_SetRenderVSync(r, 1);
    vlog("[video-test] renderer %s", SDL_GetRendererName(r));

    AMediaCodec *c = sl_AMediaCodec_createDecoderByType("video/avc");
    AMediaFormat *f = sl_AMediaFormat_new();
    sl_AMediaFormat_setString(f, "mime", "video/avc");
    sl_AMediaFormat_setInt32(f, "width", w);
    sl_AMediaFormat_setInt32(f, "height", h);
    extern int sl_AMediaFormat_delete(AMediaFormat *f);
    int rc = sl_AMediaCodec_stop(c);              /* libmain stops before configuring, too */
    rc |= sl_AMediaCodec_configure(c, f, &fake_surface, NULL, 0);
    sl_AMediaFormat_delete(f);
    rc |= sl_AMediaCodec_start(c);
    if (rc) { vlog("[video-test] codec setup failed"); return; }
    V.visible = 1;

    uint64_t t_start = now_us(), submit_sum = 0, submit_max = 0;
    uint32_t frames = 0, shown = 0, lag_sum = 0, lag_max = 0;
    const int loops = 3;
    bool quit = false;
    for (int loop = 0; loop < loops && !quit; loop++) {
        for (int k = 0; k < naus && !quit; k++) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev))
                if (ev.type == SDL_EVENT_QUIT || (ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
                                                  ev.gbutton.button == SDL_GAMEPAD_BUTTON_START)) quit = true;
            SDL_SetRenderDrawColor(r, 0, 0, 40, 255);
            sl_SDL_RenderClear(r);

            uint64_t pts = (uint64_t)frames * 16667;
            ssize_t idx = sl_AMediaCodec_dequeueInputBuffer(c, 250000);
            size_t cap = 0;
            uint8_t *buf = idx >= 0 ? sl_AMediaCodec_getInputBuffer(c, idx, &cap) : NULL;
            if (buf && aus[k].len <= cap) {
                memcpy(buf, data + aus[k].off, aus[k].len);
                uint64_t t0 = now_us();
                sl_AMediaCodec_queueInputBuffer(c, idx, 0, aus[k].len, pts, 0);
                uint64_t dt = now_us() - t0;
                submit_sum += dt;
                if (dt > submit_max) submit_max = dt;
            }
            frames++;

            AMediaCodecBufferInfo info;
            ssize_t o;
            while ((o = sl_AMediaCodec_dequeueOutputBuffer(c, &info, 0)) >= 0) {
                uint32_t lag = (uint32_t)((pts - (uint64_t)info.presentationTimeUs) / 16667);
                lag_sum += lag;
                if (lag > lag_max) lag_max = lag;
                shown++;
                sl_AMediaCodec_releaseOutputBufferAtTime(c, o, 0);
            }
            sl_SDL_RenderPresent(r);
            if (frames % 120 == 0)
                vlog("[video-test] frame %u: last decode %u us, avg %u us, max %u us, out %u, err %u, noslot %u",
                     frames, (unsigned)V.last_dec_us, (unsigned)(V.dec_us_sum / (V.n_dec ? V.n_dec : 1)),
                     (unsigned)V.dec_us_max, V.n_out, V.n_err, V.n_drop_noslot);
        }
    }
    uint64_t total = now_us() - t_start;
    vlog("[video-test] DONE: %u frames in %u ms (%.1f fps incl. vsync), mode %s/%s", frames,
         (unsigned)(total / 1000), frames * 1e6 / (double)total, V.copy_mode ? "copy" : "zero-copy",
         V.rgba ? "RGBA" : "NV12");
    vlog("[video-test] sceAvcdecDecode avg %u us max %u us; queueInputBuffer avg %u us max %u us",
         (unsigned)(V.dec_us_sum / (V.n_dec ? V.n_dec : 1)), (unsigned)V.dec_us_max,
         (unsigned)(submit_sum / (frames ? frames : 1)), (unsigned)submit_max);
    vlog("[video-test] outputs %u (shown %u), errors %u, no-slot drops %u, stolen %u, output lag avg %.2f max %u frames",
         V.n_out, shown, V.n_err, V.n_drop_noslot, V.n_stolen, shown ? (double)lag_sum / shown : 0.0, lag_max);
    sl_AMediaCodec_delete(c);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 255);
    sl_SDL_RenderClear(r);   /* frees the textures */
    sl_SDL_RenderPresent(r);
}

/* Called by main.c with the args.txt argv: consumes --sl-video-* options.
 * Runs the self-test (and exits) for --sl-video-test. Returns the new argc. */
int sl_video_args(int argc, char **argv) {
    bool test = false;
    int o = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sl-video-test")) test = true;
        else if (!strcmp(argv[i], "--sl-video-rgba")) force_rgba = 1;
        else if (!strcmp(argv[i], "--sl-video-copy")) force_copy = 1;
        else if (!strcmp(argv[i], "--sl-video-no-sps-fix")) V.no_sps_fix = 1;
        else if (!strcmp(argv[i], "--sl-video-public-decoder")) V.public_dec = 1;
        else if (!strcmp(argv[i], "--sl-stall-sampler")) {
            /* debug: sample the decode thread every 2 ms during long DecodeFrame calls */
            SceUID st = sceKernelCreateThread("sl_stall_sampler", sampler_thread, 64, 0x2000, 0, 0, NULL);
            if (st >= 0) sceKernelStartThread(st, 0, NULL);
        }
        else { argv[o++] = argv[i]; continue; }
        vlog("[video] option %s", argv[i]);
    }
    argv[o] = NULL;
    if (test) {
        selftest();
        sceKernelExitProcess(0);
    }
    return o;
}
