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
 *   - attach a virtual SDL gamepad (default: PS4 controller VID/PID) whose
 *     Update callback samples sceCtrl + sceTouch (+ sceMotion) directly,
 *   - hide the original "PSVita Controller" from libmain (wrapped
 *     SDL_GetJoysticks/SDL_GetGamepads/SDL_IsGamepad + an event filter),
 *   - turn rear-touch quadrants / front-touch corners / button combos into
 *     L2/R2/L3/R3/guide per ux0:data/steamlink/controls.txt.
 *
 * Self-test: a line "--sl-input-test" in args.txt runs a 20 s event logger
 * (to log.txt and on screen) from a constructor, before libmain is loaded.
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
#include <SDL3/SDL.h>

extern void SDL_SetMainReady(void); /* SDL_main.h would redefine main */

#include "utils/logger.h"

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
    float front_corner;      /* fraction of screen width */
    int touchpad;            /* 0 off, 1 rear, 2 front */
    int gyro;
    float accel_sign;
    int deadzone;            /* raw stick units, 0..127 */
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
    "# Stick deadzone in raw units 0..127 (Steam adds its own)\n"
    "deadzone = 0\n"
    "\n"
    "# Remap physical buttons: map_<button> = target\n"
    "# buttons: cross circle square triangle select start up down left right l r\n"
    "#          l2 r2 l3 r3 (l2..r3 exist on PSTV DualShock only)\n"
    "# map_l = lefttrigger\n";

static int parse_target(const char *s) {
    for (size_t i = 0; i < SDL_arraysize(target_names); i++)
        if (strcasecmp(s, target_names[i].name) == 0) return target_names[i].t;
    sl_logf("[input] unknown target '%s'\n", s);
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
    else if (!strcasecmp(k, "front_corner")) cfg.front_corner = SDL_clamp(atoi(v), 1, 50) / 100.0f;
    else if (!strcasecmp(k, "touchpad")) cfg.touchpad = !strcasecmp(v, "rear") ? 1 : !strcasecmp(v, "front") ? 2 : 0;
    else if (!strcasecmp(k, "gyro")) cfg.gyro = atoi(v);
    else if (!strcasecmp(k, "accel_sign")) cfg.accel_sign = atoi(v) < 0 ? -1.0f : 1.0f;
    else if (!strcasecmp(k, "deadzone")) cfg.deadzone = SDL_clamp(atoi(v), 0, 127);
    else if (!strcasecmp(k, "combo")) parse_combo(v);
    else if (!strcasecmp(k, "combo_ms")) cfg.combo_ms = SDL_clamp(atoi(v), 0, 500);
    else sl_logf("[input] unknown key '%s'\n", k);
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
    cfg.front_corner = 0.12f;
    cfg.accel_sign = 1.0f;
    cfg.combo_ms = 60;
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

/* ---- device state (touched only from the joystick Update callback) ---- */
static SDL_JoystickID vpad_id, hidden_id;
static SDL_Joystick *vpad;
static int ctrl_port = 1, ctrl_port_type = -1;
static Uint64 port_check_ms;
static SceTouchPanelInfo panel[2];
static int sensors_on, motion_started;
static unsigned last_motion_counter;
static Uint32 out_prev;      /* last reported target mask */
static Sint16 axes_prev[6];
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
static int any_front_zone(void) {
    for (int z = 0; z < 4; z++) if (cfg.front[z] != T_NONE) return 1;
    return 0;
}

static Sint16 stick(int v) {
    int r = (v - 128) * 258;
    return (Sint16)SDL_clamp(r, -32768, 32767);
}

/* Combo filter: holds combo inputs back up to combo_ms so a chord never leaks
 * a single press; a tap shorter than that is still delivered as a short pulse. */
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
            if (!down) { cstate[b] = CS_PULSE; out |= BIT(b); }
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
        case CS_PULSE:  /* one update down, then released */
            cstate[b] = CS_IDLE;
            if (down) { cstate[b] = CS_HOLD; cstart[b] = now; out &= ~BIT(b); }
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

static void SDLCALL vpad_update(void *ud) {
    (void)ud;
    if (!vpad) return;
    Uint64 now = SDL_GetTicks();
    refresh_port(now);

    SceCtrlData pad;
    memset(&pad, 0, sizeof pad);
    if (sceCtrlPeekBufferPositive2(ctrl_port, &pad, 1) < 0) sceCtrlPeekBufferPositive2(0, &pad, 1);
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

    SceTouchData td;
    dbg_rear_n = dbg_front_n = 0;
    if (cfg.rear_enabled || cfg.touchpad == 1) {
        if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &td, 1) >= 0) {
            dbg_rear_n = td.reportNum;
            if (cfg.rear_enabled)
                for (unsigned i = 0; i < td.reportNum && i < 8; i++) {
                    float x = norm_x(1, td.report[i].x), y = norm_y(1, td.report[i].y);
                    int z = (y < 0.5f ? Z_TL : Z_BL) + (x < 0.5f ? 0 : 1);
                    if (cfg.rear[z] != T_NONE) out |= BIT(cfg.rear[z]);
                }
            if (cfg.touchpad == 1)
                for (int f = 0; f < 2; f++) {
                    int down = f < (int)td.reportNum;
                    if (down || tp_down_prev[f])
                        SDL_SetJoystickVirtualTouchpad(vpad, 0, f, down,
                            down ? norm_x(1, td.report[f].x) : 0, down ? norm_y(1, td.report[f].y) : 0, down ? 1.0f : 0);
                    tp_down_prev[f] = down;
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
            if (cfg.touchpad == 2)
                for (int f = 0; f < 2; f++) {
                    int down = f < (int)td.reportNum;
                    if (down || tp_down_prev[f])
                        SDL_SetJoystickVirtualTouchpad(vpad, 0, f, down,
                            down ? norm_x(0, td.report[f].x) : 0, down ? norm_y(0, td.report[f].y) : 0, down ? 1.0f : 0);
                    tp_down_prev[f] = down;
                }
        }
    }

    out = apply_combos(out, now);
    dbg_out = out;

    /* Buttons: virtual indices follow SDL's automatic mapping order, which is
     * enum order for the buttons we declare (0..14, then touchpad = 15). */
    Uint32 changed = (out ^ out_prev) & 0x7fff;
    for (int b = 0; changed; b++, changed >>= 1)
        if (changed & 1) SDL_SetJoystickVirtualButton(vpad, b, (out & BIT(b)) != 0);
    if ((out ^ out_prev) & BIT(SDL_GAMEPAD_BUTTON_TOUCHPAD))
        SDL_SetJoystickVirtualButton(vpad, 15, (out & BIT(SDL_GAMEPAD_BUTTON_TOUCHPAD)) != 0);
    out_prev = out;

    /* Axes */
    int lx = pad.lx, ly = pad.ly, rx = pad.rx, ry = pad.ry;
    if (cfg.deadzone) {
        int dz2 = cfg.deadzone * cfg.deadzone;
        if ((lx - 128) * (lx - 128) + (ly - 128) * (ly - 128) < dz2) lx = ly = 128;
        if ((rx - 128) * (rx - 128) + (ry - 128) * (ry - 128) < dz2) rx = ry = 128;
    }
    Sint16 ax[6];
    ax[0] = stick(lx); ax[1] = stick(ly); ax[2] = stick(rx); ax[3] = stick(ry);
    int lt = (out & BIT(T_LT)) ? 255 : pad.lt, rt = (out & BIT(T_RT)) ? 255 : pad.rt;
    ax[4] = (Sint16)(lt * 257 - 32768);
    ax[5] = (Sint16)(rt * 257 - 32768);
    for (int i = 0; i < 6; i++)
        if (ax[i] != axes_prev[i]) { SDL_SetJoystickVirtualAxis(vpad, i, ax[i]); axes_prev[i] = ax[i]; }

    /* Motion */
    if (sensors_on) {
        SceMotionSensorState ms;
        if (sceMotionGetSensorState(&ms, 1) >= 0 && ms.counter != last_motion_counter) {
            last_motion_counter = ms.counter;
            Uint64 ts = (Uint64)ms.hostTimestamp * 1000;
            float a[3] = { ms.accelerometer.x * SDL_STANDARD_GRAVITY * cfg.accel_sign,
                           ms.accelerometer.y * SDL_STANDARD_GRAVITY * cfg.accel_sign,
                           ms.accelerometer.z * SDL_STANDARD_GRAVITY * cfg.accel_sign };
            float g[3] = { ms.gyro.x, ms.gyro.y, ms.gyro.z };
            SDL_SendJoystickVirtualSensorData(vpad, SDL_SENSOR_ACCEL, ts, a, 3);
            SDL_SendJoystickVirtualSensorData(vpad, SDL_SENSOR_GYRO, ts, g, 3);
        }
    }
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
    sl_logf("[input] sensors %s\n", enabled ? "on" : "off");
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
    vpad = NULL;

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
    d.Update = vpad_update;
    d.Rumble = vpad_rumble;
    d.SetLED = vpad_led;
    d.SetSensorsEnabled = vpad_sensors;

    /* SDL's Vita driver hard-codes instance IDs 1..4 while virtual joysticks
     * take SDL's global object counter; re-attach if the two collide. */
    for (int tries = 0; tries < 8; tries++) {
        vpad_id = SDL_AttachVirtualJoystick(&d);
        if (!vpad_id) { sl_logf("[input] AttachVirtualJoystick failed: %s\n", SDL_GetError()); return; }
        int n = 0, clash = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&n);
        for (int i = 0; ids && i < n; i++) clash += ids[i] == vpad_id;
        SDL_free(ids);
        if (clash <= 1) break;
        SDL_DetachVirtualJoystick(vpad_id);
    }
    memset(axes_prev, 0, sizeof axes_prev);
    out_prev = 0;
    vpad = SDL_OpenJoystick(vpad_id); /* keeps Update running even before libmain opens it */
    find_hidden();
    SDL_SetEventFilter(input_filter, NULL);
    char guid[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(vpad_id), guid, sizeof guid);
    sl_logf("[input] virtual gamepad id %u \"%s\" %04x:%04x type %d guid %s; hiding Vita joystick id %u\n",
            (unsigned)vpad_id, cfg.name, cfg.vid, cfg.pid, (int)SDL_GetGamepadTypeForID(vpad_id), guid, (unsigned)hidden_id);
    char *m = SDL_GetGamepadMappingForID(vpad_id);
    sl_logf("[input] mapping: %s\n", m ? m : "(none)");
    SDL_free(m);
}

/* ---- wrappers installed in libmain's SDL import table ---- */
bool sl_SDL_InitSubSystem(SDL_InitFlags flags) {
    bool r = SDL_InitSubSystem(flags);
    if (SDL_WasInit(SDL_INIT_JOYSTICK)) attach_vpad();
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

static void run_selftest(void) {
    sl_logf("[input-test] Steam Link input self-test (20 s)\n");
    sl_logf("[input-test] config: type %04x:%04x rear=%d rear_tl=%s rear_tr=%s rear_bl=%s rear_br=%s touchpad=%d gyro=%d combos=%d\n",
            cfg.vid, cfg.pid, cfg.rear_enabled, target_name(cfg.rear[0]), target_name(cfg.rear[1]),
            target_name(cfg.rear[2]), target_name(cfg.rear[3]), cfg.touchpad, cfg.gyro, cfg.ncombo);
    SDL_SetMainReady();
    if (!sl_SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_EVENTS))
        sl_logf("[input-test] SDL init: %s\n", SDL_GetError());

    int n = 0;
    SDL_JoystickID *all = SDL_GetJoysticks(&n);
    for (int i = 0; all && i < n; i++) {
        char g[64];
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(all[i]), g, sizeof g);
        sl_logf("[input-test] SDL joystick id %u \"%s\" %04x:%04x virtual=%d gamepad=%d type=%d guid %s\n",
                (unsigned)all[i], SDL_GetJoystickNameForID(all[i]), SDL_GetJoystickVendorForID(all[i]),
                SDL_GetJoystickProductForID(all[i]), SDL_IsJoystickVirtual(all[i]), SDL_IsGamepad(all[i]),
                (int)SDL_GetGamepadTypeForID(all[i]), g);
    }
    SDL_free(all);
    SDL_JoystickID *gp = sl_SDL_GetGamepads(&n);
    sl_logf("[input-test] libmain would see %d gamepad(s)\n", n);
    SDL_Gamepad *pads[4] = { 0 };
    for (int i = 0; gp && i < n && i < 4; i++) {
        pads[i] = SDL_OpenGamepad(gp[i]);
        sl_logf("[input-test]  gamepad %u \"%s\" %s\n", (unsigned)gp[i], SDL_GetGamepadNameForID(gp[i]),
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
    sl_logf("[input-test] window %s\n", ren ? "ok" : SDL_GetError());

    Uint64 t0 = SDL_GetTicks(), last_sensor = 0;
    unsigned last_raw = ~0u;
    int axis_q[6] = { 99, 99, 99, 99, 99, 99 };
    while (SDL_GetTicks() - t0 < 20000) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            Uint64 ms = SDL_GetTicks() - t0;
            switch (e.type) {
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            case SDL_EVENT_GAMEPAD_BUTTON_UP:
                sl_logf("[input-test] %6llu ms pad %u button %s %s\n", (unsigned long long)ms, (unsigned)e.gbutton.which,
                        SDL_GetGamepadStringForButton(e.gbutton.button), e.gbutton.down ? "down" : "up");
                break;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
                int q = e.gaxis.value / 8192;
                if (e.gaxis.axis < 6 && q != axis_q[e.gaxis.axis]) {
                    axis_q[e.gaxis.axis] = q;
                    sl_logf("[input-test] %6llu ms pad %u axis %s %d\n", (unsigned long long)ms, (unsigned)e.gaxis.which,
                            SDL_GetGamepadStringForAxis(e.gaxis.axis), e.gaxis.value);
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN:
            case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
                sl_logf("[input-test] %6llu ms touchpad finger %d %s %.2f,%.2f\n", (unsigned long long)ms, e.gtouchpad.finger,
                        e.type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN ? "down" : "up", e.gtouchpad.x, e.gtouchpad.y);
                break;
            case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
                if (ms - last_sensor >= 500) {
                    last_sensor = ms;
                    sl_logf("[input-test] %6llu ms sensor %d %.2f %.2f %.2f\n", (unsigned long long)ms, e.gsensor.sensor,
                            e.gsensor.data[0], e.gsensor.data[1], e.gsensor.data[2]);
                }
                break;
            case SDL_EVENT_FINGER_DOWN:
            case SDL_EVENT_FINGER_UP:
                sl_logf("[input-test] %6llu ms screen touch %s (touch %llu) %.2f,%.2f\n", (unsigned long long)ms,
                        e.type == SDL_EVENT_FINGER_DOWN ? "down" : "up", (unsigned long long)e.tfinger.touchID,
                        e.tfinger.x, e.tfinger.y);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                sl_logf("[input-test] %6llu ms mouse down %.0f,%.0f\n", (unsigned long long)ms, e.button.x, e.button.y);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED:
            case SDL_EVENT_JOYSTICK_ADDED:
            case SDL_EVENT_JOYSTICK_REMOVED:
                sl_logf("[input-test] %6llu ms device event 0x%x id %u\n", (unsigned long long)ms, e.type, (unsigned)e.jdevice.which);
                break;
            default:
                break;
            }
        }
        if (dbg_raw_buttons != last_raw) {
            last_raw = dbg_raw_buttons;
            sl_logf("[input-test] raw sceCtrl buttons 0x%08x (port %d type %d)\n", last_raw, ctrl_port, ctrl_port_type);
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
            SDL_RenderDebugText(ren, 8, y, line); y += 24;
            SDL_RenderDebugText(ren, 8, y, "log: ux0:data/steamlink/log.txt");
            SDL_RenderPresent(ren);
        } else {
            SDL_Delay(5);
        }
    }
    sl_logf("[input-test] done\n");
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
