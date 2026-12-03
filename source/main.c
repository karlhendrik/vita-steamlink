/*
 * Steam Link for PS Vita: loads Valve's Android streaming client (libmain.so,
 * Steam Link 1.4.9 armeabi-v7a) with so_util and runs its SDL_main on the
 * Vita's native SDL3.
 *
 * Files expected in ux0:data/steamlink/:
 *   libc++_shared.so libh264bitstream.so libhevcbitstream.so libobuparse.so libmain.so
 * Optional: args.txt — one command-line option per line (e.g. --framerate / 30).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/power.h>
#include <psp2/apputil.h>
#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/kernel/clib.h>

#include <falso_jni/FalsoJNI.h>
#include <so_util/so_util.h>

#include "utils/logger.h"
#include "utils/utils.h"
#include "utils/dialog.h"

int _newlib_heap_size_user = 150 * 1024 * 1024;

/* vita-elf-create appends ~5 KB of SCE data to the end of the text segment and
 * fails ("segment 1 overlaps") when .text ends just below the 64 KB-aligned
 * data segment. This pad moved it past that boundary; if the error comes back
 * after code changes, change the size (any value that leaves >8 KB of room). */
__attribute__((used)) static const char sl_text_pad[8192] = { 1 };
unsigned int sceUserMainThreadStackSize = 8 * 1024 * 1024;

#define SL_DIR "ux0:data/steamlink/"
#define LOAD_BASE 0x98000000

extern void resolve_imports(so_module *mod);
extern void sl_register_module(so_module *m);
extern void sl_video_patch(so_module *m);
extern int sl_video_args(int argc, char **argv);
extern void jni_init(void);
extern void SDL_SetMainReady(void);
extern void SDL_SetLogOutputFunction(void (*cb)(void *, int, int, const char *), void *ud);
extern void SDL_SetLogPriorities(int priority);
extern void sl_sdl_log_cb(void *ud, int category, int priority, const char *msg);
extern int sl_pair_and_request(char **argv, int argc, int max);

/* so_mod is referenced by the template's helpers; it is libmain. */
so_module so_mod;
static so_module mods[4];
static const char *mod_files[] = { "libc++_shared.so", "libh264bitstream.so", "libhevcbitstream.so", "libobuparse.so" };

static uintptr_t module_end(const so_module *m) {
    uintptr_t end = m->text_base + m->text_size;
    for (int i = 0; i < m->n_data; i++)
        if (m->data_base[i] + m->data_size[i] > end) end = m->data_base[i] + m->data_size[i];
    return end;
}

static uintptr_t load_one(so_module *m, const char *file, uintptr_t addr) {
    char path[256];
    snprintf(path, sizeof path, SL_DIR "%s", file);
    if (!file_exists(path)) fatal_error("Missing %s", path);
    if (so_file_load(m, path, addr) < 0) fatal_error("Could not load %s", path);
    so_relocate(m);
    resolve_imports(m);
    so_flush_caches(m);
    sl_register_module(m);
    uintptr_t end = module_end(m);
    sl_logf("[sl] loaded %s at 0x%08x..0x%08x\n", file, (unsigned)m->text_base, (unsigned)end);
    return ((end + 0xFFFFF) & ~0xFFFFF) + 0x100000; /* room for the next module's patch area */
}

static int load_args(char **argv, int max) {
    static char buf[2048];
    int argc = 0;
    argv[argc++] = "steamlink";
    argv[argc] = NULL;
    FILE *f = fopen(SL_DIR "args.txt", "r");
    if (!f) return argc;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    for (char *line = strtok(buf, "\r\n"); line && argc < max - 1; line = strtok(NULL, "\r\n"))
        if (line[0] && line[0] != '#') argv[argc++] = line;
    argv[argc] = NULL; /* C requires argv[argc] == NULL; libmain scans until it */
    return argc;
}

static void net_init(void) {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    static char mem[8 * 1024 * 1024]; /* larger pool: fewer drops at high bitrates */
    SceNetInitParam p = { .memory = mem, .size = sizeof mem, .flags = 0 };
    int r = sceNetInit(&p);
    sl_logf("[sl] sceNetInit 0x%08x, NetCtl 0x%08x\n", r, sceNetCtlInit());
}

/* Breadcrumbs written with raw sceIo (no newlib) so we see how far startup gets. */
#include <psp2/io/fcntl.h>
static void crumb(const char *s) {
    SceUID fd = sceIoOpen(SL_DIR "crumbs.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) { sceIoWrite(fd, s, strlen(s)); sceIoClose(fd); }
}
__attribute__((constructor(101))) static void early_crumb(void) { crumb("ctor\n"); }

int main(void) {
    crumb("main\n");
    sceAppUtilInit(&(SceAppUtilInitParam){}, &(SceAppUtilBootParam){});
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sl_logf("[sl] Steam Link Vita loader starting\n");
    if (!module_loaded("kubridge")) fatal_error("kubridge.skprx is not installed.");
    net_init();

    uintptr_t addr = LOAD_BASE;
    for (int i = 0; i < 4; i++) addr = load_one(&mods[i], mod_files[i], addr);
    load_one(&so_mod, "libmain.so", addr);
    sl_video_patch(&so_mod);

    /* C++ runtime first, then the client (dependency order). */
    for (int i = 0; i < 4; i++) so_initialize(&mods[i]);
    so_initialize(&so_mod);
    sl_logf("[sl] constructors done\n");

    jni_init();

    int (*SDL_main)(int, char **) = (void *)so_symbol(&so_mod, "SDL_main");
    if (!SDL_main) fatal_error("SDL_main not found in libmain.so");

    char *argv[32];
    int argc = load_args(argv, 32);
    argc = sl_video_args(argc, argv); /* --sl-video-*; --sl-video-test runs the decoder self-test */

    SDL_SetMainReady();
    SDL_SetLogOutputFunction(sl_sdl_log_cb, NULL);
    SDL_SetLogPriorities(1 /* SDL_LOG_PRIORITY_VERBOSE */);

    /* SDL_main is only the player: without --transport it fails at once. Unless the
       user gave a full session by hand, discover/pair/request it first. */
    int manual = 0;
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--transport")) manual = 1;
    if (!manual) {
        int n = sl_pair_and_request(argv, argc, 32);
        if (n < 0) { sl_logf("[sl] no streaming session; exiting\n"); sceKernelExitProcess(0); }
        argc = n;
    }
    for (int i = 0; i < argc; i++)
        sl_logf("[sl] argv[%d] = %s\n", i, argv[i]);
    int r = SDL_main(argc, argv);
    sl_logf("[sl] SDL_main returned %d\n", r);
    sceKernelExitProcess(0);
    return 0;
}
