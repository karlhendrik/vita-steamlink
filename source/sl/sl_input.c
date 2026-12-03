/*
 * Vita built-in controls -> one standard SDL gamepad for Steam Link.
 *
 * How libmain consumes controllers (RE of Steam Link 1.4.9 libmain.so):
 *   CHIDDeviceListSDL::EnumerateDevices walks SDL_GetJoysticks/SDL_IsGamepad,
 *   CreateDevice opens it with SDL_OpenGamepad (plain joysticks are rejected:
 *   "Generic joysticks aren't supported as Steam controllers"), and
 *   CHIDDeviceSDLGamepad turns SDL gamepad button/axis/touchpad/sensor events
 *   into HIDDeviceSDLGamepadStateV2_t reports for the host ("generic gamepad"
 *   report type). The host learns the controller type from VID/PID
 *   (GuessControllerType), so the VID/PID picks Steam Input config + glyphs.
 *
 * SDL3's Vita driver exposes "PSVita Controller" (VID/PID 0, with a DB
 * mapping) but has no rear-touch buttons, guide, touchpad or gyro. So we:
 *   - attach a virtual SDL gamepad (default: PS4 controller VID/PID) fed by
 *     our own high-priority input thread, which samples sceCtrl + sceTouch
 *     (+ sceMotion) at poll_hz and flushes changes through SDL at once, so
 *     libmain's HID path never waits for the main/render thread,
 *   - hide the original "PSVita Controller" from libmain (wrapped
 *     SDL_GetJoysticks/SDL_GetGamepads/SDL_IsGamepad + an event filter),
 *   - turn rear-touch quadrants / front-touch corners / button combos into
 *     L2/R2/L3/R3/guide per ux0:data/steamlink/controls.txt.
 *
 * Self-test: a line "--sl-input-test" in args.txt runs a 20 s event logger
 * (to log.txt and on screen) from a constructor, before libmain is loaded.
 * It also shows the poll rate, the sceCtrl sample rate and event latencies.
 * In normal runs the input thread logs a latency summary every 10 s of use.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/motion.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#include <SDL3/SDL.h>
#include <so_util/so_util.h>
#include <kubridge.h>

extern void SDL_SetMainReady(void); /* SDL_main.h would redefine main */

#include "utils/logger.h"

extern so_module so_mod;  /* libmain, loaded by main.c */

/* sl_logf formats into one static buffer, so lines from several threads
 * clobber each other; this one formats on the caller's stack and hands the
 * finished line to the file in a single write. Used for everything here
 * because the input thread and libmain's HID thread log too. */
#include <stdarg.h>
#include <psp2/kernel/clib.h>
__attribute__((format(printf, 1, 2))) static void ilog(const char *fmt, ...) {
    char b[512];
    va_list ap; va_start(ap, fmt);
    sceClibVsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    sceClibPrintf("%s", b);
    sl_log_file(b);
}

#define SL_DIR "ux0:data/steamlink/"
#define CONTROLS_FILE SL_DIR "controls.txt"

/* ---- targets: SDL gamepad buttons 0..20, plus the two trigger axes ---- */
#define T_NONE (-1)
#define T_LT 30
#define T_RT 31
#define BIT(t) (1u << (t))

static const struct { const char *name; int t; } target_names[] = {
    { "none", T_NONE },
    { "a", SDL_GAMEPAD_BUTTON_SOUTH }, { "cross", SDL_GAMEPAD_BUTTON_SOUTH },
    { "b", SDL_GAMEPAD_BUTTON_EAST }, { "circle", SDL_GAMEPAD_BUTTON_EAST },
    { "x", SDL_GAMEPAD_BUTTON_WEST }, { "square", SDL_GAMEPAD_BUTTON_WEST },
    { "y", SDL_GAMEPAD_BUTTON_NORTH }, { "triangle", SDL_GAMEPAD_BUTTON_NORTH },
    { "back", SDL_GAMEPAD_BUTTON_BACK }, { "select", SDL_GAMEPAD_BUTTON_BACK },
    { "guide", SDL_GAMEPAD_BUTTON_GUIDE }, { "steam", SDL_GAMEPAD_BUTTON_GUIDE }, { "ps", SDL_GAMEPAD_BUTTON_GUIDE },
    { "start", SDL_GAMEPAD_BUTTON_START },
    { "leftstick", SDL_GAMEPAD_BUTTON_LEFT_STICK }, { "l3", SDL_GAMEPAD_BUTTON_LEFT_STICK },
    { "rightstick", SDL_GAMEPAD_BUTTON_RIGHT_STICK }, { "r3", SDL_GAMEPAD_BUTTON_RIGHT_STICK },
    { "leftshoulder", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER }, { "l1", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER }, { "l", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER },
    { "rightshoulder", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER }, { "r1", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER }, { "r", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER },
    { "dpup", SDL_GAMEPAD_BUTTON_DPAD_UP }, { "up", SDL_GAMEPAD_BUTTON_DPAD_UP },
    { "dpdown", SDL_GAMEPAD_BUTTON_DPAD_DOWN }, { "down", SDL_GAMEPAD_BUTTON_DPAD_DOWN },
    { "dpleft", SDL_GAMEPAD_BUTTON_DPAD_LEFT }, { "left", SDL_GAMEPAD_BUTTON_DPAD_LEFT },
    { "dpright", SDL_GAMEPAD_BUTTON_DPAD_RIGHT }, { "right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
    { "touchpad", SDL_GAMEPAD_BUTTON_TOUCHPAD },
    { "lefttrigger", T_LT }, { "l2", T_LT },
    { "righttrigger", T_RT }, { "r2", T_RT },
};

/* Physical Vita/PSTV buttons and their default targets. */
enum { P_CROSS, P_CIRCLE, P_SQUARE, P_TRIANGLE, P_SELECT, P_START, P_UP, P_DOWN, P_LEFT, P_RIGHT,
       P_L, P_R, P_L2, P_R2, P_L3, P_R3, P_COUNT };
static const struct { const char *name; unsigned sce; int def; } phys[P_COUNT] = {
    { "cross", SCE_CTRL_CROSS, SDL_GAMEPAD_BUTTON_SOUTH },
    { "circle", SCE_CTRL_CIRCLE, SDL_GAMEPAD_BUTTON_EAST },
    { "square", SCE_CTRL_SQUARE, SDL_GAMEPAD_BUTTON_WEST },
    { "triangle", SCE_CTRL_TRIANGLE, SDL_GAMEPAD_BUTTON_NORTH },
    { "select", SCE_CTRL_SELECT, SDL_GAMEPAD_BUTTON_BACK },
    { "start", SCE_CTRL_START, SDL_GAMEPAD_BUTTON_START },
    { "up", SCE_CTRL_UP, SDL_GAMEPAD_BUTTON_DPAD_UP },
    { "down", SCE_CTRL_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN },
    { "left", SCE_CTRL_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT },
    { "right", SCE_CTRL_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
    { "l", SCE_CTRL_L1, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER },
    { "r", SCE_CTRL_R1, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER },
    { "l2", SCE_CTRL_L2, T_LT },   /* PSTV DualShock only */
    { "r2", SCE_CTRL_R2, T_RT },
    { "l3", SCE_CTRL_L3, SDL_GAMEPAD_BUTTON_LEFT_STICK },
    { "r3", SCE_CTRL_R3, SDL_GAMEPAD_BUTTON_RIGHT_STICK },
};

enum { Z_TL, Z_TR, Z_BL, Z_BR };
#define MAX_COMBOS 4

static struct {
    int map[P_COUNT];
    int rear[4], front[4];
    int rear_enabled;
    int rear_strict;         /* corners only, dead middle/edges, minimum hold */
    float rear_corner;       /* strict: corner zone size, fraction of each axis */
    float rear_edge;         /* strict: dead margin along the panel edges */
    int rear_hold_ms;        /* strict: contact time before a press counts */
    float front_corner;      /* fraction of screen width */
    int touchpad;            /* 0 off, 1 rear, 2 front */
    int gyro;
    float accel_sign;
    int deadzone;            /* legacy: raw stick units 0..127, 0 = use stick_deadzone */
    int stick_dz;            /* inner radial deadzone, % of stick travel */
    int stick_outer;         /* outer edge treated as full deflection, % */
    int poll_hz;             /* input thread rate */
    int tap_ms;              /* shortest press delivered for a held-back combo tap */
    int hid_boost;           /* raise libmain's HID report thread priority */
    int hid_period_ms;       /* libmain's HID report loop sleep (Valve: 8 ms) */
    Uint16 vid, pid;
    char name[48];
    struct { Uint32 in; int out; } combo[MAX_COMBOS];
    int ncombo;
    int combo_ms;
} cfg;

static const char default_controls[] =
    "# Steam Link Vita controls. Lines: key = value. '#' starts a comment.\n"
    "# Targets: a b x y back guide start leftshoulder rightshoulder lefttrigger\n"
    "#   righttrigger leftstick rightstick dpup dpdown dpleft dpright touchpad none\n"
    "#   (aliases: cross circle square triangle select l1 r1 l2 r2 l3 r3 steam ps)\n"
    "\n"
    "# Controller type the PC sees: ps4 ps5 xbox360 xboxone switchpro, or vid:pid hex\n"
    "type = ps4\n"
    "\n"
    "# Rear touch quadrants (set rear_touch = 0 to ignore the rear panel)\n"
    "rear_touch = 1\n"
    "rear_tl = lefttrigger\n"
    "rear_tr = righttrigger\n"
    "rear_bl = leftstick\n"
    "rear_br = rightstick\n"
    "# Strict rear touch (rear_strict = 0: whole quadrants, instant): only the\n"
    "# corners count (rear_corner % of width/height), the middle and a rim of\n"
    "# rear_edge % are dead, and a finger must stay rear_hold_ms ms in the corner\n"
    "# it landed in. A finger that lands outside a corner or slides out is ignored.\n"
    "rear_strict = 1\n"
    "rear_corner = 30\n"
    "rear_edge = 3\n"
    "rear_hold_ms = 50\n"
    "\n"
    "# Front touch corners (square, size in % of screen width). Touches in a\n"
    "# mapped corner are kept from Steam Link; elsewhere the screen works as usual.\n"
    "front_corner = 12\n"
    "front_tl = none\n"
    "front_tr = none\n"
    "front_bl = none\n"
    "front_br = none\n"
    "\n"
    "# Button combos: combo = btn+btn > target   (combo = none clears them)\n"
    "# Combo buttons are held back combo_ms ms so a combo never leaks a press.\n"
    "combo = back+start > guide\n"
    "combo_ms = 60\n"
    "\n"
    "# Gamepad touchpad fed from a touch panel: off, rear, front\n"
    "# (rear: rear quadrants are disabled; front: screen touches go to the pad only)\n"
    "touchpad = off\n"
    "\n"
    "# Motion sensors as gamepad gyro/accelerometer (1 = on)\n"
    "gyro = 0\n"
    "accel_sign = 1\n"
    "\n"
    "# Sticks: inner deadzone and outer edge in % of travel. The deadzone is\n"
    "# radial and rescaled, so small moves stay smooth and the edge still gives\n"
    "# full range. (Old key 'deadzone' in raw units 0..127 wins if > 0.)\n"
    "stick_deadzone = 6\n"
    "stick_outer = 4\n"
    "\n"
    "# Input thread poll rate in Hz (125..1000)\n"
    "poll_hz = 500\n"
    "# Advanced: shortest delivered combo tap (ms); Steam Link's HID send loop\n"
    "# period (ms, Valve uses 8); raise that thread's priority (1/0)\n"
    "# tap_ms = 40\n"
    "# hid_period_ms = 4\n"
    "# hid_boost = 1\n"
    "\n"
    "# Remap physical buttons: map_<button> = target\n"
    "# buttons: cross circle square triangle select start up down left right l r\n"
    "#          l2 r2 l3 r3 (l2..r3 exist on PSTV DualShock only)\n"
    "# map_l = lefttrigger\n";

static int parse_target(const char *s) {
    for (size_t i = 0; i < SDL_arraysize(target_names); i++)
        if (strcasecmp(s, target_names[i].name) == 0) return target_names[i].t;
    ilog("[input] unknown target '%s'\n", s);
    return T_NONE;
}

static const char *target_name(int t) {
    for (size_t i = 0; i < SDL_arraysize(target_names); i++)
        if (target_names[i].t == t) return target_names[i].name;
    return "?";
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static void parse_combo(char *v) {
    if (strcasecmp(v, "none") == 0) { cfg.ncombo = 0; return; }
    char *gt = strchr(v, '>');
    if (!gt || cfg.ncombo >= MAX_COMBOS) return;
    *gt = 0;
    int out = parse_target(trim(gt + 1));
    Uint32 in = 0;
    for (char *tok = strtok(v, "+"); tok; tok = strtok(NULL, "+")) {
        int t = parse_target(trim(tok));
        if (t != T_NONE) in |= BIT(t);
    }
    if (in && out != T_NONE && (in & (in - 1))) { /* at least two inputs */
        cfg.combo[cfg.ncombo].in = in;
        cfg.combo[cfg.ncombo].out = out;
        cfg.ncombo++;
    }
}

static void set_type(const char *v) {
    static const struct { const char *n; Uint16 vid, pid; const char *name; } types[] = {
        { "ps4", 0x054c, 0x09cc, "PS4 Controller" },
        { "ps5", 0x054c, 0x0ce6, "DualSense Wireless Controller" },
        { "xbox360", 0x045e, 0x028e, "Xbox 360 Controller" },
        { "xboxone", 0x045e, 0x02ea, "Xbox One Controller" },
        { "switchpro", 0x057e, 0x2009, "Nintendo Switch Pro Controller" },
    };
    for (size_t i = 0; i < SDL_arraysize(types); i++)
        if (strcasecmp(v, types[i].n) == 0) {
            cfg.vid = types[i].vid; cfg.pid = types[i].pid;
            snprintf(cfg.name, sizeof cfg.name, "%s", types[i].name);
            return;
        }
    unsigned vid, pid;
    if (sscanf(v, "%x:%x", &vid, &pid) == 2) {
        cfg.vid = vid; cfg.pid = pid;
        snprintf(cfg.name, sizeof cfg.name, "PS Vita Controller");
    }
}

static void apply_line(char *line) {
    char *hash = strchr(line, '#');
    if (hash) *hash = 0;
    char *eq = strchr(line, '=');
    if (!eq) return;
    *eq = 0;
    char *k = trim(line), *v = trim(eq + 1);
    if (!*k) return;
    static const char *zn[4] = { "tl", "tr", "bl", "br" };
    for (int z = 0; z < 4; z++) {
        if (strncasecmp(k, "rear_", 5) == 0 && strcasecmp(k + 5, zn[z]) == 0) { cfg.rear[z] = parse_target(v); return; }
        if (strncasecmp(k, "front_", 6) == 0 && strcasecmp(k + 6, zn[z]) == 0) { cfg.front[z] = parse_target(v); return; }
    }
    if (strncasecmp(k, "map_", 4) == 0) {
        for (int p = 0; p < P_COUNT; p++)
            if (strcasecmp(k + 4, phys[p].name) == 0) { cfg.map[p] = parse_target(v); return; }
    } else if (!strcasecmp(k, "type")) set_type(v);
    else if (!strcasecmp(k, "rear_touch")) cfg.rear_enabled = atoi(v);
    else if (!strcasecmp(k, "rear_strict")) cfg.rear_strict = atoi(v);
    else if (!strcasecmp(k, "rear_corner")) cfg.rear_corner = SDL_clamp(atoi(v), 5, 50) / 100.0f;
    else if (!strcasecmp(k, "rear_edge")) cfg.rear_edge = SDL_clamp(atoi(v), 0, 20) / 100.0f;
    else if (!strcasecmp(k, "rear_hold_ms")) cfg.rear_hold_ms = SDL_clamp(atoi(v), 0, 500);
    else if (!strcasecmp(k, "front_corner")) cfg.front_corner = SDL_clamp(atoi(v), 1, 50) / 100.0f;
    else if (!strcasecmp(k, "touchpad")) cfg.touchpad = !strcasecmp(v, "rear") ? 1 : !strcasecmp(v, "front") ? 2 : 0;
    else if (!strcasecmp(k, "gyro")) cfg.gyro = atoi(v);
    else if (!strcasecmp(k, "accel_sign")) cfg.accel_sign = atoi(v) < 0 ? -1.0f : 1.0f;
    else if (!strcasecmp(k, "deadzone")) cfg.deadzone = SDL_clamp(atoi(v), 0, 127);
    else if (!strcasecmp(k, "stick_deadzone")) cfg.stick_dz = SDL_clamp(atoi(v), 0, 50);
    else if (!strcasecmp(k, "stick_outer")) cfg.stick_outer = SDL_clamp(atoi(v), 0, 30);
    else if (!strcasecmp(k, "poll_hz")) cfg.poll_hz = SDL_clamp(atoi(v), 125, 1000);
    else if (!strcasecmp(k, "tap_ms")) cfg.tap_ms = SDL_clamp(atoi(v), 0, 200);
    else if (!strcasecmp(k, "hid_boost")) cfg.hid_boost = atoi(v);
    else if (!strcasecmp(k, "hid_period_ms")) cfg.hid_period_ms = SDL_clamp(atoi(v), 1, 8);
    else if (!strcasecmp(k, "combo")) parse_combo(v);
    else if (!strcasecmp(k, "combo_ms")) cfg.combo_ms = SDL_clamp(atoi(v), 0, 500);
    else ilog("[input] unknown key '%s'\n", k);
}

static int read_file(const char *path, char *buf, int max) {
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (fd < 0) return -1;
    int n = sceIoRead(fd, buf, max - 1);
    sceIoClose(fd);
    if (n < 0) n = 0;
    buf[n] = 0;
    return n;
}

static void load_config(void) {
    memset(&cfg, 0, sizeof cfg);
    for (int p = 0; p < P_COUNT; p++) cfg.map[p] = phys[p].def;
    for (int z = 0; z < 4; z++) cfg.front[z] = T_NONE;
    cfg.rear[Z_TL] = T_LT; cfg.rear[Z_TR] = T_RT;
    cfg.rear[Z_BL] = SDL_GAMEPAD_BUTTON_LEFT_STICK; cfg.rear[Z_BR] = SDL_GAMEPAD_BUTTON_RIGHT_STICK;
    cfg.rear_enabled = 1;
    cfg.rear_strict = 1;
    cfg.rear_corner = 0.30f;
    cfg.rear_edge = 0.03f;
    cfg.rear_hold_ms = 50;
    cfg.front_corner = 0.12f;
    cfg.accel_sign = 1.0f;
    cfg.combo_ms = 60;
    cfg.stick_dz = 6;
    cfg.stick_outer = 4;
    cfg.poll_hz = 500;
    cfg.tap_ms = 40;
    cfg.hid_boost = 1;
    cfg.hid_period_ms = 4;
    set_type("ps4");
    cfg.combo[0].in = BIT(SDL_GAMEPAD_BUTTON_BACK) | BIT(SDL_GAMEPAD_BUTTON_START);
    cfg.combo[0].out = SDL_GAMEPAD_BUTTON_GUIDE;
    cfg.ncombo = 1;

    static char buf[8192];
    if (read_file(CONTROLS_FILE, buf, sizeof buf) < 0) {
        sceIoMkdir("ux0:data/steamlink", 0777);
        SceUID fd = sceIoOpen(CONTROLS_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
        if (fd >= 0) { sceIoWrite(fd, default_controls, sizeof default_controls - 1); sceIoClose(fd); }
        snprintf(buf, sizeof buf, "%s", default_controls);
    }
    int combos_seen = 0;
    for (char *save = NULL, *line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        /* the first combo line in the file replaces the built-in default */
        char *t = trim(line);
        if (!combos_seen && strncasecmp(t, "combo", 5) == 0 && strncasecmp(t, "combo_ms", 8) != 0) {
            cfg.ncombo = 0;
            combos_seen = 1;
        }
        apply_line(t);
    }
    if (cfg.touchpad == 1) cfg.rear_enabled = 0;
}

/* ---- device state ----
 * Everything below up to the rumble/LED/sensor callbacks is touched only by
 * the input thread (input_thread_fn). The SDL virtual joystick setters and
 * SDL_UpdateJoysticks run there with the SDL joystick lock held, so changes
 * reach libmain without waiting for the main thread (see sl_input_thread
 * notes further down). */
static SDL_JoystickID vpad_id, hidden_id;
static int ctrl_port = 1, ctrl_port_type = -1;
static Uint64 port_check_ms;
static SceTouchPanelInfo panel[2];
static volatile int sensors_on;
static int motion_started;
static unsigned last_motion_counter;
static Uint32 out_prev;      /* last reported target mask */
static Sint16 axes_prev[6];
static Uint8 raw_prev[4];    /* last raw stick values that were reported */
static int tp_down_prev[2];

/* exported for the self-test display */
static unsigned dbg_raw_buttons;
static Uint32 dbg_out;
static int dbg_rear_n, dbg_front_n;

static float norm_x(int port, int x) {
    const SceTouchPanelInfo *p = &panel[port];
    float r = (float)(x - p->minAaX) / (float)(p->maxAaX - p->minAaX ? p->maxAaX - p->minAaX : 1);
    return SDL_clamp(r, 0.0f, 1.0f);
}
static float norm_y(int port, int y) {
    const SceTouchPanelInfo *p = &panel[port];
    float r = (float)(y - p->minAaY) / (float)(p->maxAaY - p->minAaY ? p->maxAaY - p->minAaY : 1);
    return SDL_clamp(r, 0.0f, 1.0f);
}

/* Front corner hit test on normalized coordinates; -1 if none mapped there. */
static int front_zone(float x, float y) {
    float cx = cfg.front_corner, cy = cfg.front_corner * (960.0f / 544.0f);
    int z = -1;
    if (x < cx && y < cy) z = Z_TL;
    else if (x > 1 - cx && y < cy) z = Z_TR;
    else if (x < cx && y > 1 - cy) z = Z_BL;
    else if (x > 1 - cx && y > 1 - cy) z = Z_BR;
    return (z >= 0 && cfg.front[z] != T_NONE) ? z : -1;
}
/* Rear zone of a normalized point: quadrants, or in strict mode only the
 * corners inside the dead rim (-1 elsewhere). */
static int rear_zone(float x, float y) {
    if (!cfg.rear_strict) return (y < 0.5f ? Z_TL : Z_BL) + (x < 0.5f ? 0 : 1);
    float e = cfg.rear_edge, c = cfg.rear_corner;
    if (x < e || x > 1 - e || y < e || y > 1 - e) return -1;
    int left = x < c, right = x > 1 - c, top = y < c, bottom = y > 1 - c;
    if (!(left || right) || !(top || bottom)) return -1;
    return (top ? Z_TL : Z_BL) + (left ? 0 : 1);
}

/* Strict mode: each finger (by report id) keeps the zone it landed in and its
 * touch-down time; it presses only while still in that zone after rear_hold_ms. */
static struct { int used, id, zone, seen; Uint64 t0; } rear_f[8];
static Uint32 rear_buttons(const SceTouchData *td, Uint64 now_ms) {
    Uint32 out = 0;
    for (int k = 0; k < 8; k++) rear_f[k].seen = 0;
    for (unsigned i = 0; i < td->reportNum && i < 8; i++) {
        int z = rear_zone(norm_x(1, td->report[i].x), norm_y(1, td->report[i].y));
        if (!cfg.rear_strict) { if (z >= 0 && cfg.rear[z] != T_NONE) out |= BIT(cfg.rear[z]); continue; }
        int id = td->report[i].id, k = -1;
        for (int j = 0; j < 8; j++) if (rear_f[j].used && rear_f[j].id == id) { k = j; break; }
        if (k < 0) {
            for (int j = 0; j < 8; j++) if (!rear_f[j].used) { k = j; break; }
            if (k < 0) continue;
            rear_f[k].used = 1; rear_f[k].id = id; rear_f[k].zone = z; rear_f[k].t0 = now_ms;
        }
        rear_f[k].seen = 1;
        if (rear_f[k].zone >= 0 && z != rear_f[k].zone) rear_f[k].zone = -1; /* slid out: dead until lifted */
        z = rear_f[k].zone;
        if (z >= 0 && cfg.rear[z] != T_NONE && now_ms - rear_f[k].t0 >= (Uint64)cfg.rear_hold_ms) out |= BIT(cfg.rear[z]);
    }
    for (int k = 0; k < 8; k++) if (!rear_f[k].seen) rear_f[k].used = 0;
    return out;
}

static int any_front_zone(void) {
    for (int z = 0; z < 4; z++) if (cfg.front[z] != T_NONE) return 1;
    return 0;
}

/* Raw 0..255 stick pair -> SDL axes with a scaled radial deadzone: inside the
 * deadzone is 0, outside it the range is stretched so the outer edge (minus
 * stick_outer) is full deflection. Up and left are negative, as SDL expects. */
static void stick_pair(int rx, int ry, Sint16 *ox, Sint16 *oy) {
    /* 128 is rest; 0 and 255 are the ends (128 counts down, 127 up) */
    float x = (rx - 128) / (rx < 128 ? 128.0f : 127.0f), y = (ry - 128) / (ry < 128 ? 128.0f : 127.0f);
    float dz = cfg.deadzone ? cfg.deadzone / 127.0f : cfg.stick_dz / 100.0f;
    float edge = 1.0f - cfg.stick_outer / 100.0f;
    float m = SDL_sqrtf(x * x + y * y);
    if (m <= dz || edge <= dz) { *ox = *oy = 0; return; }
    float s = (m - dz) / (edge - dz);
    if (s > 1.0f) s = 1.0f;
    s /= m;
    /* rescaling the vector keeps the direction; clamp per axis (corners) */
    float fx = SDL_clamp(x * s, -1.0f, 1.0f), fy = SDL_clamp(y * s, -1.0f, 1.0f);
    *ox = (Sint16)(fx < 0 ? fx * 32768.0f : fx * 32767.0f);
    *oy = (Sint16)(fy < 0 ? fy * 32768.0f : fy * 32767.0f);
}

/* Combo filter: holds combo inputs back up to combo_ms so a chord never leaks
 * a single press; a tap shorter than that is still delivered, held for at
 * least tap_ms so the PC side and the game cannot miss it. */
enum { CS_IDLE, CS_HOLD, CS_PASS, CS_EAT, CS_PULSE };
static Uint8 cstate[32];
static Uint64 cstart[32];
static Uint32 apply_combos(Uint32 raw, Uint64 now) {
    Uint32 out = raw, combo_mask = 0, fired = 0;
    for (int c = 0; c < cfg.ncombo; c++) {
        combo_mask |= cfg.combo[c].in;
        if ((raw & cfg.combo[c].in) == cfg.combo[c].in) {
            fired |= cfg.combo[c].in;
            out |= BIT(cfg.combo[c].out);
        }
    }
    for (int b = 0; b < 32; b++) {
        if (!(combo_mask & BIT(b))) continue;
        int down = (raw & BIT(b)) != 0;
        if (fired & BIT(b)) cstate[b] = CS_EAT;
        switch (cstate[b]) {
        case CS_IDLE:
            if (down) { cstate[b] = cfg.combo_ms ? CS_HOLD : CS_PASS; cstart[b] = now; }
            if (cstate[b] == CS_HOLD) out &= ~BIT(b);
            break;
        case CS_HOLD:
            if (!down) { cstate[b] = CS_PULSE; cstart[b] = now; out |= BIT(b); }
            else if (now - cstart[b] >= (Uint64)cfg.combo_ms) cstate[b] = CS_PASS;
            else out &= ~BIT(b);
            break;
        case CS_PASS:
            if (!down) cstate[b] = CS_IDLE;
            break;
        case CS_EAT:
            out &= ~BIT(b);
            if (!down) cstate[b] = CS_IDLE;
            break;
        case CS_PULSE:  /* released tap: report it down for tap_ms, then up */
            if (down) { cstate[b] = CS_HOLD; cstart[b] = now; out &= ~BIT(b); }
            else if (now - cstart[b] < (Uint64)cfg.tap_ms) out |= BIT(b);
            else cstate[b] = CS_IDLE;
            break;
        }
    }
    return out;
}

static void refresh_port(Uint64 now) {
    if (ctrl_port_type >= 0 && now - port_check_ms < 2000) return;
    port_check_ms = now;
    SceCtrlPortInfo pi;
    if (sceCtrlGetControllerPortInfo(&pi) < 0) { ctrl_port_type = 0; return; }
    /* Same port choice as SDL's driver: port 1 (PSTV pad / paired pad), else 0. */
    SceCtrlData d;
    ctrl_port = sceCtrlPeekBufferPositive2(1, &d, 1) < 0 ? 0 : 1;
    ctrl_port_type = pi.port[ctrl_port];
}

/* ---- input thread ----
 * libmain does not read the gamepad on its main thread: every
 * CHIDDeviceSDLGamepad registers an SDL event *watch* (called synchronously
 * by SDL_PushEvent, on the pushing thread) that turns gamepad events into
 * queued HID states and commits them on SDL_EVENT_GAMEPAD_UPDATE_COMPLETE.
 * libmain's HID report thread (CStreamPlayer::RunHIDDeviceReportThread, an
 * ~8 ms ThreadSleep loop) then Read()s those states and sends them.
 *
 * Before, our virtual pad was sampled in its SDL Update callback, i.e. only
 * when the main thread ran SDL_PumpEvents once per rendered frame, so a busy
 * or stalled frame delayed input and taps shorter than a frame were lost.
 * Now a dedicated high-priority thread samples sceCtrl/sceTouch at poll_hz
 * and, on any change, sets the virtual joystick state and runs
 * SDL_UpdateJoysticks itself, all under SDL_LockJoysticks. The events and
 * libmain's watch therefore run right here, independent of the frame rate.
 *
 * Idea credit: VitaRPS5 (github.com/mauricio-gg/vitaki-vitarps5, AGPL-3.0)
 * polls sceCtrlPeekBufferPositive/sceTouchPeek from its own raised-priority
 * input thread every 2 ms and sends straight to the session; this thread
 * follows that design. No VitaRPS5 code is copied. */
#define INPUT_THREAD_PRIORITY 64   /* highest user priority; the loop sleeps ~all the time */

static volatile int input_thread_run;
static pthread_t input_thread;

/* stats, written by the input thread (and the HID Read hook), read by logs */
static struct {
    Uint32 polls, ctrl_samples, changes;
    Uint64 window_start_us;
    Uint64 last_ctrl_ts;
    Uint64 push_sum_us, push_max_us;     /* change detected -> libmain watch done */
    Uint64 age_sum_us, age_max_us;       /* sceCtrl sample -> change detected */
    Uint32 age_n;
    Uint64 read_sum_us, read_max_us;     /* change detected -> HID thread Read() */
    Uint32 read_n;
    Uint64 hid_last_us, hid_sum_us, hid_max_us; /* HID report loop period */
    Uint32 hid_n;
    float last_hz, last_sample_hz;
} st;
static volatile Uint64 pending_change_us;  /* oldest change not yet Read() by libmain */

static Uint64 now_us(void) { return sceKernelGetProcessTimeWide(); }

/* One sample of everything; returns 1 if something was sent to SDL. */
static int poll_once(void) {
    Uint64 t_detect = now_us();
    Uint64 now = t_detect / 1000;
    refresh_port(now);

    SceCtrlData pad;
    memset(&pad, 0, sizeof pad);
    if (sceCtrlPeekBufferPositive2(ctrl_port, &pad, 1) < 0) sceCtrlPeekBufferPositive2(0, &pad, 1);
    if (pad.timeStamp != st.last_ctrl_ts) { st.last_ctrl_ts = pad.timeStamp; st.ctrl_samples++; }
    unsigned btn = pad.buttons & ~SCE_CTRL_INTERCEPTED;
    /* The handheld's L/R may arrive as the L2/R2 (LTRIGGER/RTRIGGER) bits. */
    if (ctrl_port_type != SCE_CTRL_TYPE_DS3 && ctrl_port_type != SCE_CTRL_TYPE_DS4) {
        if (btn & SCE_CTRL_LTRIGGER) btn = (btn & ~SCE_CTRL_LTRIGGER) | SCE_CTRL_L1;
        if (btn & SCE_CTRL_RTRIGGER) btn = (btn & ~SCE_CTRL_RTRIGGER) | SCE_CTRL_R1;
    }
    dbg_raw_buttons = btn;

    Uint32 out = 0;
    for (int p = 0; p < P_COUNT; p++)
        if ((btn & phys[p].sce) && cfg.map[p] != T_NONE) out |= BIT(cfg.map[p]);

    /* touchpad fingers: [finger] = {down, x, y} */
    int tp_on = 0, tp_down[2] = { 0, 0 };
    float tp_x[2] = { 0, 0 }, tp_y[2] = { 0, 0 };
    SceTouchData td;
    dbg_rear_n = dbg_front_n = 0;
    if (cfg.rear_enabled || cfg.touchpad == 1) {
        if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &td, 1) >= 0) {
            dbg_rear_n = td.reportNum;
            if (cfg.rear_enabled) out |= rear_buttons(&td, now);
            if (cfg.touchpad == 1) {
                tp_on = 1;
                for (int f = 0; f < 2 && f < (int)td.reportNum; f++) {
                    tp_down[f] = 1; tp_x[f] = norm_x(1, td.report[f].x); tp_y[f] = norm_y(1, td.report[f].y);
                }
            }
        }
    }
    if (any_front_zone() || cfg.touchpad == 2) {
        if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1) >= 0) {
            dbg_front_n = td.reportNum;
            for (unsigned i = 0; i < td.reportNum && i < 8; i++) {
                int z = front_zone(norm_x(0, td.report[i].x), norm_y(0, td.report[i].y));
                if (z >= 0) out |= BIT(cfg.front[z]);
            }
            if (cfg.touchpad == 2) {
                tp_on = 1;
                for (int f = 0; f < 2 && f < (int)td.reportNum; f++) {
                    tp_down[f] = 1; tp_x[f] = norm_x(0, td.report[f].x); tp_y[f] = norm_y(0, td.report[f].y);
                }
            }
        }
    }

    out = apply_combos(out, now);
    dbg_out = out;

    /* Sticks: ignore single-count ADC flicker (Vita sticks jitter by ~1 count
     * at rest and while held), but always pass a return to rest or an edge. */
    Uint8 raw[4] = { pad.lx, pad.ly, pad.rx, pad.ry };
    for (int i = 0; i < 4; i++) {
        int d = raw[i] - raw_prev[i];
        if (d >= 2 || d <= -2 || raw[i] == 0 || raw[i] == 255) raw_prev[i] = raw[i];
    }
    Sint16 ax[6];
    stick_pair(raw_prev[0], raw_prev[1], &ax[0], &ax[1]);
    stick_pair(raw_prev[2], raw_prev[3], &ax[2], &ax[3]);
    int lt = (out & BIT(T_LT)) ? 255 : pad.lt, rt = (out & BIT(T_RT)) ? 255 : pad.rt;
    ax[4] = (Sint16)(lt * 257 - 32768);
    ax[5] = (Sint16)(rt * 257 - 32768);

    int axes_changed = memcmp(ax, axes_prev, sizeof ax) != 0;
    int tp_changed = tp_on && (tp_down[0] || tp_down[1] || tp_down_prev[0] || tp_down_prev[1]);
    int motion_new = 0;
    SceMotionSensorState ms;
    if (sensors_on && sceMotionGetSensorState(&ms, 1) >= 0 && ms.counter != last_motion_counter) {
        last_motion_counter = ms.counter;
        motion_new = 1;
    }
    if (out == out_prev && !axes_changed && !tp_changed && !motion_new) return 0;

    SDL_LockJoysticks();
    SDL_Joystick *vj = vpad_id ? SDL_GetJoystickFromID(vpad_id) : NULL;
    if (vj) {
        /* Buttons: virtual indices follow SDL's automatic mapping order, which
         * is enum order for the buttons we declare (0..14, then touchpad = 15). */
        Uint32 changed = (out ^ out_prev) & 0x7fff;
        for (int b = 0; changed; b++, changed >>= 1)
            if (changed & 1) SDL_SetJoystickVirtualButton(vj, b, (out & BIT(b)) != 0);
        if ((out ^ out_prev) & BIT(SDL_GAMEPAD_BUTTON_TOUCHPAD))
            SDL_SetJoystickVirtualButton(vj, 15, (out & BIT(SDL_GAMEPAD_BUTTON_TOUCHPAD)) != 0);
        for (int i = 0; i < 6; i++)
            if (ax[i] != axes_prev[i]) SDL_SetJoystickVirtualAxis(vj, i, ax[i]);
        if (tp_changed)
            for (int f = 0; f < 2; f++)
                if (tp_down[f] || tp_down_prev[f])
                    SDL_SetJoystickVirtualTouchpad(vj, 0, f, tp_down[f], tp_x[f], tp_y[f], tp_down[f] ? 1.0f : 0);
        if (motion_new) {
            Uint64 ts = (Uint64)ms.hostTimestamp * 1000;
            float a[3] = { ms.accelerometer.x * SDL_STANDARD_GRAVITY * cfg.accel_sign,
                           ms.accelerometer.y * SDL_STANDARD_GRAVITY * cfg.accel_sign,
                           ms.accelerometer.z * SDL_STANDARD_GRAVITY * cfg.accel_sign };
            float g[3] = { ms.gyro.x, ms.gyro.y, ms.gyro.z };
            SDL_SendJoystickVirtualSensorData(vj, SDL_SENSOR_ACCEL, ts, a, 3);
            SDL_SendJoystickVirtualSensorData(vj, SDL_SENSOR_GYRO, ts, g, 3);
        }
        /* Flush now: sends the joystick/gamepad events, runs libmain's event
         * watch (HID state + commit) on this thread, queues them for the UI. */
        SDL_UpdateJoysticks();
    }
    SDL_UnlockJoysticks();
    if (!vj) return 0;

    int input_changed = out != out_prev || axes_changed || tp_changed;
    out_prev = out;
    memcpy(axes_prev, ax, sizeof ax);
    tp_down_prev[0] = tp_down[0]; tp_down_prev[1] = tp_down[1];
    if (input_changed) {
        Uint64 t_done = now_us(), d = t_done - t_detect;
        st.changes++;
        st.push_sum_us += d;
        if (d > st.push_max_us) st.push_max_us = d;
        if (pad.timeStamp && pad.timeStamp <= t_detect && t_detect - pad.timeStamp < 1000000) {
            Uint64 age = t_detect - pad.timeStamp;
            st.age_sum_us += age; st.age_n++;
            if (age > st.age_max_us) st.age_max_us = age;
        }
        if (!pending_change_us) pending_change_us = t_detect;
    }
    return 1;
}

static void log_stats(Uint64 t) {
    Uint64 w = t - st.window_start_us;
    if (w < 10000000) return;
    st.last_hz = st.polls * 1e6f / w;
    st.last_sample_hz = st.ctrl_samples * 1e6f / w;
    static int windows;
    if (st.changes || windows++ < 3)  /* the first windows always: rates */
        ilog("[input] poll %.0f Hz, sceCtrl %.0f samples/s, %u changes: sample->detect avg %llu max %llu us, "
                "detect->libmain avg %llu max %llu us, detect->HID read avg %llu max %llu us (%u); "
                "HID loop avg %llu max %llu us\n",
                st.last_hz, st.last_sample_hz, st.changes,
                st.age_n ? st.age_sum_us / st.age_n : 0ULL, st.age_max_us,
                st.changes ? st.push_sum_us / st.changes : 0ULL, st.push_max_us,
                st.read_n ? st.read_sum_us / st.read_n : 0ULL, st.read_max_us, st.read_n,
                st.hid_n ? st.hid_sum_us / st.hid_n : 0ULL, st.hid_max_us);
    Uint64 keep = st.last_ctrl_ts, hid_last = st.hid_last_us;
    float hz = st.last_hz, shz = st.last_sample_hz;
    memset(&st, 0, sizeof st);
    st.window_start_us = t;
    st.last_ctrl_ts = keep;
    st.hid_last_us = hid_last;
    st.last_hz = hz; st.last_sample_hz = shz;
}

static void *input_thread_fn(void *arg) {
    (void)arg;
    sceKernelChangeThreadPriority(0, INPUT_THREAD_PRIORITY);
    ilog("[input] input thread: %d Hz, priority %d\n", cfg.poll_hz, sceKernelGetThreadCurrentPriority());
    ilog("[input] rear touch: %s, %s (corner %d%%, edge %d%%, hold %d ms)\n", cfg.rear_enabled ? "on" : "off",
         cfg.rear_strict ? "strict corners" : "quadrants", (int)(cfg.rear_corner * 100 + 0.5f),
         (int)(cfg.rear_edge * 100 + 0.5f), cfg.rear_hold_ms);
    Uint64 period = 1000000 / (Uint64)cfg.poll_hz;
    Uint64 next = now_us();
    st.window_start_us = next;
    while (input_thread_run) {
        poll_once();
        st.polls++;
        Uint64 t = now_us();
        log_stats(t);
        next += period;
        if (next <= t) next = t + period / 2;   /* fell behind: don't burst */
        sceKernelDelayThread((SceUInt)(next - t));
    }
    return NULL;
}

static void start_input_thread(void) {
    if (input_thread_run) return;
    input_thread_run = 1;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 128 * 1024);  /* SDL + libmain's event watch run on it */
    if (pthread_create(&input_thread, &a, input_thread_fn, NULL) != 0) {
        input_thread_run = 0;
        ilog("[input] could not start the input thread\n");
    }
    pthread_attr_destroy(&a);
}

/* ---- libmain HID Read() hook: measures when the report thread picks a change up ---- */
static int (*orig_hid_read)(void *self, unsigned char *buf, unsigned len, int timeout);
static int hid_read_boosted;

static int hid_read_hook(void *self, unsigned char *buf, unsigned len, int timeout) {
    if (!hid_read_boosted) {
        hid_read_boosted = 1;
        int before = sceKernelGetThreadCurrentPriority();
        if (cfg.hid_boost) sceKernelChangeThreadPriority(0, INPUT_THREAD_PRIORITY + 1);
        ilog("[input] HID report thread 0x%x priority %d -> %d\n", sceKernelGetThreadId(), before,
                sceKernelGetThreadCurrentPriority());
        pending_change_us = 0;  /* changes from before the stream started don't count */
    }
    int r = orig_hid_read(self, buf, len, timeout);
    if (r <= 0) {  /* queue drained: end of one report-loop pass */
        Uint64 t = now_us();
        if (st.hid_last_us) {
            Uint64 d = t - st.hid_last_us;
            st.hid_sum_us += d; st.hid_n++;
            if (d > st.hid_max_us) st.hid_max_us = d;
        }
        st.hid_last_us = t;
    } else {
        Uint64 p = pending_change_us;
        if (p) {
            pending_change_us = 0;
            Uint64 d = now_us() - p;
            st.read_sum_us += d; st.read_n++;
            if (d > st.read_max_us) st.read_max_us = d;
        }
    }
    return r;
}

/* libmain's HID report thread (CStreamPlayer::RunHIDDeviceReportThread) is
 * "loop { UpdateHIDDeviceReports(); ThreadSleep(8); }", so a committed state
 * waits up to ~8 ms (+ wake-up jitter) before it is sent. Patch the sleep's
 * immediate ("movs r0, #8" at +0x40) to hid_period_ms. Only if the bytes
 * match this libmain build. */
static void patch_hid_period(void) {
    if (cfg.hid_period_ms == 8) return;
    uintptr_t f = so_symbol(&so_mod, "_ZN13CStreamPlayer24RunHIDDeviceReportThreadEv");
    if (!f) { ilog("[input] HID period patch: symbol not found\n"); return; }
    Uint16 *ins = (Uint16 *)((f & ~(uintptr_t)1) + 0x40);
    /* expect: blx UpdateHIDDeviceReports (f7xx/f000 pair) ; movs r0, #8 ; blx ThreadSleep */
    if (ins[0] != 0x2008 || (ins[1] & 0xf800) != 0xf000 || (ins[-2] & 0xf800) != 0xf000) {
        ilog("[input] HID period patch: unexpected code %04x %04x, left at 8 ms\n", ins[0], ins[1]);
        return;
    }
    Uint16 v = (Uint16)(0x2000 | cfg.hid_period_ms);
    kuKernelCpuUnrestrictedMemcpy(ins, &v, sizeof v);
    kuKernelFlushCaches(ins, sizeof v);
    ilog("[input] HID report loop sleep 8 -> %d ms\n", ins[0] & 0xff);
}

static void hook_hid_read(void) {
    static int done;
    if (done || !so_mod.text_base) return;
    done = 1;
    patch_hid_period();
    uintptr_t vt = so_symbol(&so_mod, "_ZTV20CHIDDeviceSDLGamepad");
    uintptr_t rd = so_symbol(&so_mod, "_ZN20CHIDDeviceSDLGamepad4ReadEPhji");
    if (!vt || !rd) { ilog("[input] HID Read hook: symbols not found\n"); return; }
    uintptr_t *slot = (uintptr_t *)vt;
    for (int i = 2; i < 16; i++)  /* 64-byte vtable: offset-to-top, typeinfo, 14 slots */
        if ((slot[i] | 1) == (rd | 1)) {
            orig_hid_read = (void *)slot[i];
            slot[i] = (uintptr_t)&hid_read_hook;
            ilog("[input] HID Read hooked (vtable slot %d)\n", i - 2);
            return;
        }
    ilog("[input] HID Read hook: slot not found\n");
}

static bool SDLCALL vpad_rumble(void *ud, Uint16 lo, Uint16 hi) {
    (void)ud;
    if (ctrl_port_type == SCE_CTRL_TYPE_DS3 || ctrl_port_type == SCE_CTRL_TYPE_DS4) {
        SceCtrlActuator act = { .small = hi >> 8, .large = lo >> 8 };
        sceCtrlSetActuator(ctrl_port, &act);
    }
    return true; /* the handheld has no motor; pretend so libmain stays quiet */
}

static bool SDLCALL vpad_led(void *ud, Uint8 r, Uint8 g, Uint8 b) {
    (void)ud;
    if (ctrl_port_type == SCE_CTRL_TYPE_DS4) sceCtrlSetLightBar(ctrl_port, r, g, b);
    return true;
}

static bool SDLCALL vpad_sensors(void *ud, bool enabled) {
    (void)ud;
    if (enabled && !motion_started) { sceMotionStartSampling(); motion_started = 1; }
    else if (!enabled && motion_started) { sceMotionStopSampling(); motion_started = 0; }
    sensors_on = enabled;
    ilog("[input] sensors %s\n", enabled ? "on" : "off");
    return true;
}

/* ---- hiding the original Vita joystick from libmain ---- */
static float win_w = 960, win_h = 544;
static SDL_FingerID eaten_finger[8];
static int eaten_n, mouse_eaten;

static int finger_eaten(SDL_FingerID f, int remove) {
    for (int i = 0; i < eaten_n; i++)
        if (eaten_finger[i] == f) {
            if (remove) eaten_finger[i] = eaten_finger[--eaten_n];
            return 1;
        }
    return 0;
}

static bool SDLCALL input_filter(void *ud, SDL_Event *e) {
    (void)ud;
    Uint32 t = e->type;
    if (t >= SDL_EVENT_JOYSTICK_AXIS_MOTION && t < SDL_EVENT_FINGER_DOWN)
        return !(hidden_id && e->jdevice.which == hidden_id);
    if (!any_front_zone()) return true;
    /* Touches that start in a mapped front corner are buttons, not touches. */
    if (t >= SDL_EVENT_FINGER_DOWN && t <= SDL_EVENT_FINGER_CANCELED && e->tfinger.touchID == 1) {
        if (t == SDL_EVENT_FINGER_DOWN) {
            if (front_zone(e->tfinger.x, e->tfinger.y) >= 0 && eaten_n < 8) {
                eaten_finger[eaten_n++] = e->tfinger.fingerID;
                return false;
            }
            return true;
        }
        return !finger_eaten(e->tfinger.fingerID, t == SDL_EVENT_FINGER_UP || t == SDL_EVENT_FINGER_CANCELED);
    }
    if ((t == SDL_EVENT_MOUSE_BUTTON_DOWN || t == SDL_EVENT_MOUSE_BUTTON_UP) && e->button.which == SDL_TOUCH_MOUSEID) {
        if (t == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            SDL_Window *w = SDL_GetWindowFromID(e->button.windowID);
            int iw, ih;
            if (w && SDL_GetWindowSize(w, &iw, &ih) && iw > 0 && ih > 0) { win_w = iw; win_h = ih; }
            mouse_eaten = front_zone(e->button.x / win_w, e->button.y / win_h) >= 0;
            return !mouse_eaten;
        }
        int was = mouse_eaten;
        mouse_eaten = 0;
        return !was;
    }
    if (t == SDL_EVENT_MOUSE_MOTION && e->motion.which == SDL_TOUCH_MOUSEID && mouse_eaten)
        return false;
    return true;
}

static void find_hidden(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    hidden_id = 0;
    for (int i = 0; ids && i < n; i++) {
        const char *nm = SDL_GetJoystickNameForID(ids[i]);
        if (ids[i] != vpad_id && !SDL_IsJoystickVirtual(ids[i]) && nm && strcmp(nm, "PSVita Controller") == 0 &&
            (!hidden_id || ids[i] < hidden_id))
            hidden_id = ids[i];
    }
    SDL_free(ids);
}

static int joystick_present(SDL_JoystickID id) {
    int n = 0, found = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    for (int i = 0; ids && i < n; i++) found |= ids[i] == id;
    SDL_free(ids);
    return found;
}

static void attach_vpad(void) {
    if (vpad_id && joystick_present(vpad_id)) return;

    for (int port = 0; port < 2; port++) {
        sceTouchGetPanelInfo(port, &panel[port]);
        sceTouchSetSamplingState(port, SCE_TOUCH_SAMPLING_STATE_START);
    }
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);

    static const SDL_VirtualJoystickTouchpadDesc tp = { 2, { 0, 0, 0 } };
    static const SDL_VirtualJoystickSensorDesc sens[2] = { { SDL_SENSOR_ACCEL, 62.5f }, { SDL_SENSOR_GYRO, 62.5f } };
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = cfg.vid;
    d.product_id = cfg.pid;
    d.naxes = 6;
    d.nbuttons = 16;
    d.button_mask = 0x7fff | BIT(SDL_GAMEPAD_BUTTON_TOUCHPAD);
    d.axis_mask = 0x3f;
    d.ntouchpads = 1;
    d.touchpads = &tp;
    d.nsensors = cfg.gyro ? 2 : 0;
    d.sensors = cfg.gyro ? sens : NULL;
    d.name = cfg.name;
    d.Update = NULL;   /* state is pushed by the input thread, not pulled per frame */
    d.Rumble = vpad_rumble;
    d.SetLED = vpad_led;
    d.SetSensorsEnabled = vpad_sensors;

    /* SDL's Vita driver hard-codes instance IDs 1..4 while virtual joysticks
     * take SDL's global object counter; re-attach if the two collide. */
    for (int tries = 0; tries < 8; tries++) {
        vpad_id = SDL_AttachVirtualJoystick(&d);
        if (!vpad_id) { ilog("[input] AttachVirtualJoystick failed: %s\n", SDL_GetError()); return; }
        int n = 0, clash = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&n);
        for (int i = 0; ids && i < n; i++) clash += ids[i] == vpad_id;
        SDL_free(ids);
        if (clash <= 1) break;
        SDL_DetachVirtualJoystick(vpad_id);
    }
    SDL_LockJoysticks();
    memset(axes_prev, 0, sizeof axes_prev);
    out_prev = 0;
    tp_down_prev[0] = tp_down_prev[1] = 0;
    SDL_UnlockJoysticks();
    /* Keep it open so the input thread can always reach it by ID, also
     * before libmain opens it and while it re-enumerates. */
    SDL_OpenJoystick(vpad_id);
    find_hidden();
    SDL_SetEventFilter(input_filter, NULL);
    char guid[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(vpad_id), guid, sizeof guid);
    ilog("[input] virtual gamepad id %u \"%s\" %04x:%04x type %d guid %s; hiding Vita joystick id %u\n",
            (unsigned)vpad_id, cfg.name, cfg.vid, cfg.pid, (int)SDL_GetGamepadTypeForID(vpad_id), guid, (unsigned)hidden_id);
    char *m = SDL_GetGamepadMappingForID(vpad_id);
    ilog("[input] mapping: %s\n", m ? m : "(none)");
    SDL_free(m);
    start_input_thread();
}

/* ---- wrappers installed in libmain's SDL import table ---- */
static int in_selftest;

bool sl_SDL_InitSubSystem(SDL_InitFlags flags) {
    bool r = SDL_InitSubSystem(flags);
    if (SDL_WasInit(SDL_INIT_JOYSTICK)) {
        attach_vpad();
        if (!in_selftest) hook_hid_read();
    }
    return r;
}

static SDL_JoystickID *drop_hidden(SDL_JoystickID *ids, int *count) {
    if (!ids || !hidden_id) return ids;
    int n = count ? *count : 0, j = 0;
    if (!count) while (ids[n]) n++;
    for (int i = 0; i < n; i++) if (ids[i] != hidden_id) ids[j++] = ids[i];
    ids[j] = 0;
    if (count) *count = j;
    return ids;
}

SDL_JoystickID *sl_SDL_GetJoysticks(int *count) { return drop_hidden(SDL_GetJoysticks(count), count); }
SDL_JoystickID *sl_SDL_GetGamepads(int *count) { return drop_hidden(SDL_GetGamepads(count), count); }
bool sl_SDL_IsGamepad(SDL_JoystickID id) { return id != hidden_id && SDL_IsGamepad(id); }

/* ---- configuration + self-test, run before main() ---- */
static const char *btn_short[] = { "A", "B", "X", "Y", "Back", "Guide", "Start", "L3", "R3", "L1", "R1",
                                   "Up", "Down", "Left", "Right", "Misc", "P1", "P2", "P3", "P4", "Pad" };

/* self-test: event queue wait (push on the input thread -> main thread poll) */
static Uint64 qwait_sum_ns, qwait_max_ns;
static Uint32 qwait_n;

static void run_selftest(void) {
    in_selftest = 1;
    ilog("[input-test] Steam Link input self-test (20 s)\n");
    ilog("[input-test] config: type %04x:%04x rear=%d rear_tl=%s rear_tr=%s rear_bl=%s rear_br=%s touchpad=%d gyro=%d combos=%d\n",
            cfg.vid, cfg.pid, cfg.rear_enabled, target_name(cfg.rear[0]), target_name(cfg.rear[1]),
            target_name(cfg.rear[2]), target_name(cfg.rear[3]), cfg.touchpad, cfg.gyro, cfg.ncombo);
    SDL_SetMainReady();
    if (!sl_SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS))
        ilog("[input-test] SDL init: %s\n", SDL_GetError());

    int n = 0;
    SDL_JoystickID *all = SDL_GetJoysticks(&n);
    for (int i = 0; all && i < n; i++) {
        char g[64];
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(all[i]), g, sizeof g);
        ilog("[input-test] SDL joystick id %u \"%s\" %04x:%04x virtual=%d gamepad=%d type=%d guid %s\n",
                (unsigned)all[i], SDL_GetJoystickNameForID(all[i]), SDL_GetJoystickVendorForID(all[i]),
                SDL_GetJoystickProductForID(all[i]), SDL_IsJoystickVirtual(all[i]), SDL_IsGamepad(all[i]),
                (int)SDL_GetGamepadTypeForID(all[i]), g);
    }
    SDL_free(all);
    SDL_JoystickID *gp = sl_SDL_GetGamepads(&n);
    ilog("[input-test] libmain would see %d gamepad(s)\n", n);
    SDL_Gamepad *pads[4] = { 0 };
    for (int i = 0; gp && i < n && i < 4; i++) {
        pads[i] = SDL_OpenGamepad(gp[i]);
        ilog("[input-test]  gamepad %u \"%s\" %s\n", (unsigned)gp[i], SDL_GetGamepadNameForID(gp[i]),
                pads[i] ? "opened" : SDL_GetError());
        if (pads[i] && SDL_GamepadHasSensor(pads[i], SDL_SENSOR_GYRO)) {
            SDL_SetGamepadSensorEnabled(pads[i], SDL_SENSOR_GYRO, true);
            SDL_SetGamepadSensorEnabled(pads[i], SDL_SENSOR_ACCEL, true);
        }
    }
    SDL_free(gp);

    SDL_Window *win = SDL_CreateWindow("input test", 960, 544, 0);
    SDL_Renderer *ren = win ? SDL_CreateRenderer(win, NULL) : NULL;
    if (ren) SDL_SetRenderScale(ren, 2.0f, 2.0f);
    ilog("[input-test] window %s\n", ren ? "ok" : SDL_GetError());

    Uint64 t0 = SDL_GetTicks(), last_sensor = 0;
    unsigned last_raw = ~0u;
    int axis_q[6] = { 99, 99, 99, 99, 99, 99 };
    while (SDL_GetTicks() - t0 < 20000) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            Uint64 ms = SDL_GetTicks() - t0;
            if (e.type >= SDL_EVENT_GAMEPAD_AXIS_MOTION && e.type <= SDL_EVENT_GAMEPAD_BUTTON_UP && e.common.timestamp) {
                Uint64 w = SDL_GetTicksNS() - e.common.timestamp;
                qwait_sum_ns += w; qwait_n++;
                if (w > qwait_max_ns) qwait_max_ns = w;
            }
            switch (e.type) {
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                ilog("[input-test] %6llu ms pad %u button %s %s\n", (unsigned long long)ms, (unsigned)e.gbutton.which,
                        SDL_GetGamepadStringForButton(e.gbutton.button), e.gbutton.down ? "down" : "up");
                break;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                int q = e.gaxis.value / 8192;
                if (e.gaxis.axis < 6 && q != axis_q[e.gaxis.axis]) {
                    axis_q[e.gaxis.axis] = q;
                    ilog("[input-test] %6llu ms pad %u axis %s %d\n", (unsigned long long)ms, (unsigned)e.gaxis.which,
                            SDL_GetGamepadStringForAxis(e.gaxis.axis), e.gaxis.value);
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
            case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
                ilog("[input-test] %6llu ms touchpad finger %d %s %.2f,%.2f\n", (unsigned long long)ms, e.gtouchpad.finger,
                        e.type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN ? "down" : "up", e.gtouchpad.x, e.gtouchpad.y);
                break;
            case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
                if (ms - last_sensor >= 500) {
                    last_sensor = ms;
                    ilog("[input-test] %6llu ms sensor %d %.2f %.2f %.2f\n", (unsigned long long)ms, e.gsensor.sensor,
                            e.gsensor.data[0], e.gsensor.data[1], e.gsensor.data[2]);
                }
                break;
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_UP:
                ilog("[input-test] %6llu ms screen touch %s (touch %llu) %.2f,%.2f\n", (unsigned long long)ms,
                        e.type == SDL_EVENT_FINGER_DOWN ? "down" : "up", (unsigned long long)e.tfinger.touchID,
                        e.tfinger.x, e.tfinger.y);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                ilog("[input-test] %6llu ms mouse down %.0f,%.0f\n", (unsigned long long)ms, e.button.x, e.button.y);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED:
            case SDL_EVENT_JOYSTICK_ADDED:
            case SDL_EVENT_JOYSTICK_REMOVED:
                ilog("[input-test] %6llu ms device event 0x%x id %u\n", (unsigned long long)ms, e.type, (unsigned)e.jdevice.which);
                break;
            default:
                break;
            }
        }
        if (dbg_raw_buttons != last_raw) {
            last_raw = dbg_raw_buttons;
            ilog("[input-test] raw sceCtrl buttons 0x%08x (port %d type %d)\n", last_raw, ctrl_port, ctrl_port_type);
        }
        if (ren) {
            char line[128];
            int y = 8;
            SDL_SetRenderDrawColor(ren, 16, 24, 40, 255);
            SDL_RenderClear(ren);
            SDL_SetRenderDrawColor(ren, 255, 255, 255, 255);
            snprintf(line, sizeof line, "Steam Link input test  %2d s left", (int)(20 - (SDL_GetTicks() - t0) / 1000));
            SDL_RenderDebugText(ren, 8, y, line); y += 16;
            snprintf(line, sizeof line, "%s %04x:%04x  raw 0x%08x", cfg.name, cfg.vid, cfg.pid, dbg_raw_buttons);
            SDL_RenderDebugText(ren, 8, y, line); y += 16;
            line[0] = 0;
            for (int b = 0; b <= SDL_GAMEPAD_BUTTON_TOUCHPAD; b++)
                if (dbg_out & BIT(b)) { strncat(line, btn_short[b], sizeof line - strlen(line) - 2); strcat(line, " "); }
            if (dbg_out & BIT(T_LT)) strcat(line, "L2 ");
            if (dbg_out & BIT(T_RT)) strcat(line, "R2 ");
            SDL_RenderDebugText(ren, 8, y, "pressed:"); SDL_RenderDebugText(ren, 80, y, line); y += 16;
            snprintf(line, sizeof line, "LX %6d LY %6d RX %6d RY %6d", axes_prev[0], axes_prev[1], axes_prev[2], axes_prev[3]);
            SDL_RenderDebugText(ren, 8, y, line); y += 16;
            snprintf(line, sizeof line, "LT %6d RT %6d  rear %d  front %d", axes_prev[4], axes_prev[5], dbg_rear_n, dbg_front_n);
            SDL_RenderDebugText(ren, 8, y, line); y += 16;
            snprintf(line, sizeof line, "poll %.0f Hz  sceCtrl %.0f/s", st.last_hz, st.last_sample_hz);
            SDL_RenderDebugText(ren, 8, y, line); y += 24;
            SDL_RenderDebugText(ren, 8, y, "log: ux0:data/steamlink/log.txt");
            SDL_RenderPresent(ren);
        } else {
            SDL_Delay(5);
        }
    }
    ilog("[input-test] main-thread queue wait for gamepad events (old path): avg %llu max %llu us over %u\n",
            qwait_n ? qwait_sum_ns / qwait_n / 1000 : 0ULL, qwait_max_ns / 1000, qwait_n);
    log_stats(now_us() + 10000000);  /* flush the input thread's numbers */
    ilog("[input-test] done\n");
    sceKernelExitProcess(0);
}

__attribute__((constructor(200))) static void sl_input_ctor(void) {
    load_config();
    /* We sample the rear panel ourselves; keep SDL from also reporting it as
     * screen touches. Front touch stays with SDL unless it feeds the pad. */
    SDL_SetHint(SDL_HINT_VITA_ENABLE_BACK_TOUCH, "0");
    if (cfg.touchpad == 2) SDL_SetHint(SDL_HINT_VITA_ENABLE_FRONT_TOUCH, "0");

    static char args[2048];
    if (read_file(SL_DIR "args.txt", args, sizeof args) > 0)
        for (char *save = NULL, *l = strtok_r(args, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save))
            if (strcmp(trim(l), "--sl-input-test") == 0) run_selftest();
}
