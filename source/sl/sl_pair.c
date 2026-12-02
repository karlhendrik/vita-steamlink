/*
 * Steam Link Vita: find the host, pair, and ask it to start streaming.
 *
 * libmain.so's SDL_main is only the streaming *player*: on Android the Qt shell
 * (libshell) discovers the PC, pairs, sends CMsgRemoteDeviceStreamingRequest and
 * then launches SDL_main with
 *     --server ip:port --transport k_EStreamTransport* --steamid N <hex session key>
 * Without --transport SDL_main shows "Couldn't find a streaming game..." at once
 * (OnStreamError(3)) and never opens a socket.
 *
 * libmain still ships Valve's CServerManager (LAN discovery on UDP 27036, PIN
 * pairing, streaming request, proof, session-key decrypt), exported but unused.
 * We drive it here and build SDL_main's arguments from its result.
 *
 * CServerManager state (this+4): 1 idle, 4 waiting for PIN approval on the PC,
 * 5 streaming request sent, 6 host accepted (session ready).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <SDL3/SDL.h>
#include <so_util/so_util.h>
#include "utils/logger.h"

extern so_module so_mod;

#define SM_SIZE 0x1000
#define SM_STATE(m) (*(int *)((char *)(m) + 4))

/* libc++ long-mode std::string (Android NDK, arm32) for EStreamTransport_Parse. */
typedef struct { uint32_t cap; uint32_t size; const char *data; } ndk_string;

static uint64_t g_server_id;
static int g_server_error = -1;

static void dlg_log(int slot, uint32_t a, uint32_t b, uint32_t c) {
    sl_logf("[pair] delegate slot %d (%08x %08x %08x)\n", slot, (unsigned)a, (unsigned)b, (unsigned)c);
}
#define STUB(n) static void dlg_##n(void *self, uint32_t a, uint32_t b, uint32_t c) { (void)self; dlg_log(n, a, b, c); }
STUB(0) STUB(1) STUB(2) STUB(3) STUB(5) STUB(7) STUB(8) STUB(9) STUB(10) STUB(11) STUB(12) STUB(13) STUB(14) STUB(15)
/* slot 4 (+0x10): OnServerUpdate(uint64 clientID) -> r2:r3 */
static void dlg_4(void *self, uint32_t a, uint32_t lo, uint32_t hi) {
    (void)self; (void)a;
    uint64_t id = ((uint64_t)hi << 32) | lo;
    sl_logf("[pair] server update: client id %016llx\n", (unsigned long long)id);
    if (!g_server_id) g_server_id = id;
}
/* slot 6 (+0x18): OnServerError(EServerError) */
static void dlg_6(void *self, uint32_t err, uint32_t b, uint32_t c) {
    (void)self; (void)b; (void)c;
    sl_logf("[pair] server error %u\n", (unsigned)err);
    g_server_error = (int)err;
}
static void *dlg_vtbl[16] = {
    dlg_0, dlg_1, dlg_2, dlg_3, dlg_4, dlg_5, dlg_6, dlg_7,
    dlg_8, dlg_9, dlg_10, dlg_11, dlg_12, dlg_13, dlg_14, dlg_15,
};
static struct { void **vtbl; } dlg = { dlg_vtbl };

/* Valve's Log() goes through tier0 spew; send it to our log while pairing. */
static int spew_cb(int type, const char *msg) {
    if (msg) sl_logf("[valve] %s%s", msg, (msg[0] && msg[strlen(msg) - 1] == '\n') ? "" : "\n");
    return 1; /* SPEW_CONTINUE */
}

/* ---- on-screen status (SDL debug text; torn down before SDL_main) ---- */
static SDL_Window *ui_win;
static SDL_Renderer *ui_ren;

static void ui_open(void) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) { sl_logf("[pair] SDL video: %s\n", SDL_GetError()); return; }
    if (!SDL_CreateWindowAndRenderer("Steam Link", 960, 544, 0, &ui_win, &ui_ren))
        sl_logf("[pair] window: %s\n", SDL_GetError());
}
static void ui_close(void) {
    if (ui_ren) SDL_DestroyRenderer(ui_ren);
    if (ui_win) SDL_DestroyWindow(ui_win);
    ui_ren = NULL; ui_win = NULL;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
static void ui_show(const char *l1, const char *l2, const char *l3) {
    if (!ui_ren) return;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {}
    SDL_SetRenderScale(ui_ren, 1, 1);
    SDL_SetRenderDrawColor(ui_ren, 23, 26, 33, 255);
    SDL_RenderClear(ui_ren);
    SDL_SetRenderDrawColor(ui_ren, 255, 255, 255, 255);
    SDL_SetRenderScale(ui_ren, 3, 3);
    if (l1) SDL_RenderDebugText(ui_ren, 16, 30, l1);
    if (l2) { SDL_SetRenderScale(ui_ren, 8, 8); SDL_RenderDebugText(ui_ren, 10, 22, l2); }
    if (l3) { SDL_SetRenderScale(ui_ren, 2, 2); SDL_RenderDebugText(ui_ren, 24, 220, l3); }
    SDL_RenderPresent(ui_ren);
}

static int cancel_pressed(void) {
    SceCtrlData c;
    return sceCtrlPeekBufferPositive(0, &c, 1) > 0 && (c.buttons & SCE_CTRL_CIRCLE);
}

static void *sym(const char *name) {
    void *p = (void *)so_symbol(&so_mod, name);
    if (!p) sl_logf("[pair] missing symbol %s\n", name);
    return p;
}

static void hex(char *out, const uint8_t *p, int n) {
    for (int i = 0; i < n; i++) sprintf(out + i * 2, "%02x", p[i]);
    out[n * 2] = 0;
}

/* Debug: run CCrypto::RSAEncrypt's OpenSSL steps by hand (internal ARM funcs). */
/*
 * Run discovery + pairing + streaming request. On success appends SDL_main
 * arguments to argv (strings stay valid for the process lifetime) and returns
 * the new argc; returns -1 on failure.
 */
int sl_pair_and_request(char **argv, int argc, int max) {
    void (*ctor)(void *) = sym("_ZN14CServerManagerC1Ev");
    void (*set_remote)(void *, int) = sym("_ZN14CServerManager25SetRemoteStreamingEnabledEb");
    int (*bstart)(void *) = sym("_ZN14CServerManager6BStartEv");
    void (*update)(void *) = sym("_ZN14CServerManager6UpdateEv");
    void (*add_delegate)(void *, void *) = sym("_ZN14CServerManager11AddDelegateEP22IServerManagerDelegate");
    void (*start_streaming)(void *, uint64_t, const char *) = sym("_ZN14CServerManager14StartStreamingEyPKc");
    void (*ip_tostring)(const void *, char *, unsigned, int) = sym("_ZNK10CIPAndPort8ToStringEPcjb");
    int (*transport_parse)(const ndk_string *, int *) =
        sym("_Z22EStreamTransport_ParseRKNSt6__ndk112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEP16EStreamTransport");
    void (*enable_bcast)(void *) = sym("_ZN14CServerManager24EnableBroadcastDiscoveryEv");
    void (*spew)(void *) = sym("SpewOutputFunc");
    if (!ctor || !set_remote || !bstart || !update || !add_delegate || !start_streaming || !ip_tostring)
        return -1;
    if (spew) spew((void *)spew_cb);

    ui_open();
    ui_show("Looking for Steam on your network...", NULL, "Press O to cancel");

    void *sm = calloc(1, SM_SIZE);
    ctor(sm);
    set_remote(sm, 0); /* LAN only: no Steam CM session on the Vita */
    add_delegate(sm, &dlg);
    if (!bstart(sm)) {
        sl_logf("[pair] CServerManager::BStart failed (discovery socket)\n");
        ui_show("Network error: could not open discovery socket", NULL, NULL);
        SDL_Delay(4000);
        ui_close();
        return -1;
    }
    if (enable_bcast) enable_bcast(sm); /* RequestStatus only broadcasts while enabled */
    sl_logf("[pair] discovery started, state %d\n", SM_STATE(sm));

    int ok = 0, requested = 0, shown_pin = 0;
    uint32_t t0 = SDL_GetTicks(), tstate = t0;
    char pinmsg[64] = "";
    for (;;) {
        update(sm);
        uint32_t now = SDL_GetTicks();
        int st = SM_STATE(sm);

        if (!requested) {
            if (g_server_id) {
                sl_logf("[pair] requesting stream from %016llx\n", (unsigned long long)g_server_id);
                start_streaming(sm, g_server_id, NULL);
                requested = 1;
                tstate = now;
                ui_show("Found Steam. Connecting...", NULL, "Press O to cancel");
            } else if (now - t0 > 20000) {
                sl_logf("[pair] no Steam host answered discovery in 20 s\n");
                ui_show("No Steam PC found on the local network.", NULL, "Is Steam running with Remote Play on?");
                SDL_Delay(5000);
                break;
            }
        } else if (st == 6) {
            ok = 1;
            break;
        } else if (st == 4) {
            const char *pin = *(const char **)((char *)sm + 0x208);
            if (pin && !shown_pin) {
                snprintf(pinmsg, sizeof pinmsg, "%s", pin);
                sl_logf("[pair] PAIRING PIN: %s  (enter it in Steam on the PC)\n", pinmsg);
                FILE *f = fopen("ux0:data/steamlink/pin.txt", "w");
                if (f) { fprintf(f, "%s\n", pinmsg); fclose(f); }
                shown_pin = 1;
            }
            ui_show("Enter this PIN in Steam on your computer:", pinmsg, "Press O to cancel");
        } else if (st == 1 || st == 0) {
            sl_logf("[pair] stream request ended, state %d, error %d\n", st, g_server_error);
            char msg[96];
            snprintf(msg, sizeof msg, "Steam refused the stream (error %d).", g_server_error);
            ui_show(msg, NULL, "See ux0:data/steamlink/log.txt");
            SDL_Delay(5000);
            break;
        } else if (now - tstate > 1000 && !shown_pin) {
            ui_show("Waiting for Steam to start streaming...", NULL, "Press O to cancel");
        }
        if (cancel_pressed()) { sl_logf("[pair] cancelled\n"); break; }
        sceKernelDelayThread(16 * 1000);
    }
    if (!ok) { ui_close(); return -1; }

    /* Session parameters stored by HandleStartStreamingResponse. */
    char *base = sm;
    int transport = *(int *)(base + 0x290);
    uint64_t steamid = *(uint64_t *)(base + 0x288);
    const char *relay = *(const char **)(base + 0x2ac);
    const char *cert = *(const char **)(base + 0x2b0);
    const uint8_t *key = *(const uint8_t **)(base + 0x2e0);
    int keylen = *(int *)(base + 0x2f0);
    static char server[64], tname[48], sid[24], keyhex[2 * 64 + 1];
    ip_tostring(base + 0x294, server, sizeof server, 1);

    static const char *names[] = {
        "k_EStreamTransportNone", "k_EStreamTransportUDP", "k_EStreamTransportUDPRelay",
        "k_EStreamTransportWebRTC", "k_EStreamTransportSDR", "k_EStreamTransportUDP_SNS",
        "k_EStreamTransportUDPRelay_SNS", "k_EStreamTransportWebRTC_SNS", "k_EStreamTransportSDR_SNS",
    };
    tname[0] = 0;
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        ndk_string s = { 64 | 1, strlen(names[i]), names[i] };
        int v = -1;
        if (transport_parse && transport_parse(&s, &v) && v == transport) { snprintf(tname, sizeof tname, "%s", names[i]); break; }
    }
    if (!tname[0]) snprintf(tname, sizeof tname, "%s", transport == 1 ? names[1] : names[4]);
    snprintf(sid, sizeof sid, "%llu", (unsigned long long)steamid);
    if (keylen < 0 || keylen > 64) keylen = 0;
    hex(keyhex, key, keylen);

    sl_logf("[pair] host accepted: server %s transport %d (%s) steamid %s keylen %d relay '%s' cert %s\n",
            server, transport, tname, sid, keylen, relay ? relay : "", (cert && *cert) ? "yes" : "no");

#define ADD(s) do { if (argc < max - 1) argv[argc++] = (char *)(s); } while (0)
    ADD("--server"); ADD(server);
    ADD("--transport"); ADD(tname);
    if (steamid) { ADD("--steamid"); ADD(sid); }
    if (relay && *relay) { ADD("--relay"); ADD(strdup(relay)); }
    if (cert && *cert) { ADD("--cert"); ADD(strdup(cert)); }
    if (keylen) ADD(keyhex);
    argv[argc] = NULL;

    ui_close();
    return argc;
}
