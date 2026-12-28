/*
 * host_mouse.c -- the mouse and a PC key layout, on the desktop hosts (Mac and
 * Windows). Android has its touch overlay instead (host_touch.c) and does not
 * build this file.
 *
 * The game reads one Xbox pad (the emulated USB host asks the toolkit's input
 * layer, src/input/xinput_device.c). Keys and mouse buttons are added to port
 * 0 of that pad through the layer's overlay hook, xbox_InputOverlayMerge,
 * after the real pad: buttons OR, a stick the keys deflect wins. A controller
 * keeps working beside the mouse and keys.
 *
 * Aiming is not done through the pad. The game turns the camera from the
 * right stick through a dead zone, a response curve, a speed that ramps up
 * over 0.4 s (to 3.25 times) and aim assist; a mouse fed through all that
 * turns slowly for small motions and runs away on a flick. So the mouse goes
 * to the camera directly: recomp_manual.c's sub_0008C8F0 (the player's look
 * and move input) takes the counts gathered here (punisher_mouse_take) and
 * adds them to the turn rates the game computed from the stick, scaled so
 * one count is a fixed angle. The game then turns the camera itself, inside
 * its own pitch limits. Where that function does not run (menus, pause,
 * movies) motion is dropped, so moving the mouse cannot scroll a menu or
 * turn the camera all at once when play resumes.
 *
 * The pointer. The game's window takes the mouse whenever it has the focus,
 * from the start, windowed or full screen (SDL relative mode: the pointer is
 * hidden and held in the window; on Windows SDL reads raw input then, so
 * there is no pointer acceleration; on the Mac the deltas are the ones macOS
 * reports). It gives it back only when the window loses the focus (Cmd-Tab,
 * Alt-Tab, minimising) and takes it again when the focus comes back. Esc is
 * the game's pause, not "let the mouse go".
 *
 * Which device is in use. The last one touched decides: a key, a mouse
 * button, the wheel or a real mouse movement make it the keyboard and mouse,
 * a controller's button or stick make it the controller. recomp_manual.c
 * shows the button prompts (the A of "A Select", the X of "Press X") for that
 * device: with the keyboard and mouse, the keys bound below.
 *
 * Settings (environment; the launcher writes them from settings.ini):
 *   PUNISHER_MOUSE=0            no mouse (keys still follow PUNISHER_KEYS;
 *                               the pointer is still hidden over the window)
 *   PUNISHER_MOUSE_SENS=1.0     sensitivity, a multiple of the default
 *                               (0.05 degree per count at 1.0)
 *   PUNISHER_MOUSE_SENS_Y=1.0   up/down sensitivity, a multiple of the above
 *   PUNISHER_MOUSE_ZOOM_SENS=1  fine aim: 1 moves the picture as far per
 *                               count as without zoom; 0.5 half that, ...
 *   PUNISHER_MOUSE_INVERT=1     mouse up looks down
 *   PUNISHER_KEYS=pc|pad        pc (default): the layout below; pad: the
 *                               toolkit's emulator layout (Z X C V = A B X Y,
 *                               I J K L = right stick, ...)
 *
 * PC layout: s_binds below. Keys go by position (scan codes), so on an AZERTY
 * keyboard W A S D is Z Q S D; the prompts take the key names from the
 * keyboard's layout. A key or button is bound twice, for play and for menus
 * (in menus the left button chooses and the right one and Esc go back); which
 * of the two a press is decided when it goes down, so a press that opens or
 * closes a menu does not turn into another button half way. A press shorter
 * than the game's frame is held for 50 ms so the game sees it.
 *
 * PUNISHER_MOUSE_TEST="<ms>:<cmd>[;<ms>:<cmd>...]" or @file feeds the same
 * path synthetic SDL events, for tests: times from the first poll of the pad,
 * the clock RECOMP_PAD_SCRIPT uses. Commands: m=dx,dy (relative motion),
 * b=l+ / b=l- (button l r m down/up), w=n (wheel), k=<SDL scancode name>+ / -
 * (a key), stick=rx,ry (the right stick, raw), pad=<hex buttons>[,<analog
 * index>] (a controller's buttons, seen as the real pad), log=<ms> (print the
 * look input and the camera every frame for that long), waitplay (hold the
 * timeline until play runs; later times count from there). With it set the
 * real mouse is never captured.
 */
#include <SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xinput_xbox.h"

/* ── Settings ────────────────────────────────────────────────────────── */

static int   s_init;
static int   s_mouse_on = 1;
static int   s_pc_keys = 1;
static float s_sens = 1.0f;
static float s_sens_y = 1.0f;
static float s_zoom_sens = 1.0f;
static int   s_invert;
static int   s_test;                 /* PUNISHER_MOUSE_TEST: never capture */
static SDL_Window *s_win;

/* Degrees of camera turn per mouse count at sensitivity 1. 0.05 is what a
 * PC shooter's default is near (Source's 0.022 at sensitivity ~2.3): 800 dpi
 * turns 360 degrees in about 23 cm. */
#define MOUSE_DEG_PER_COUNT 0.05f

static int env_flag(const char *name, int dflt)
{
    const char *v = getenv(name);
    if (!v || !*v)
        return dflt;
    return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
}

static float env_float(const char *name, float dflt, float lo, float hi)
{
    const char *v = getenv(name);
    float f;
    if (!v || !*v)
        return dflt;
    f = (float)atof(v);
    return f >= lo && f <= hi ? f : dflt;
}

/* ── The bindings ────────────────────────────────────────────────────── */

/* A pad target: a digital button (the XBOX_GAMEPAD_* bit) or an analog one
 * (TA(XBOX_BUTTON_*)). */
#define TA(i)  (0x10000 << (i))
#define TD(b)  (b)
#define MB(n)  (-(n))                  /* a mouse button: MB(SDL_BUTTON_LEFT) ... */

typedef struct {
    int code;          /* SDL scan code, or MB(n) */
    int play, menu;    /* target in play / in a menu (0: nothing) */
} Bind;

/* Order matters for the prompts: a pad button is shown as the first entry
 * that presses it in that context. */
static const Bind s_binds[] = {
    /* The PC version's own defaults where the Xbox game has the action
     * (its readme: Space dodge, C crouch, Tab Slaughter Mode, left click or
     * left Ctrl fire, right click or Z alternate fire and throw, R reload,
     * 1 pistol, 2 rifle, G pick up, F fine aim, Q quick kill, E grab / use,
     * N release, F1 help, Esc menu). The Xbox bindings they land on, read
     * from the game's table: A use, B dodge, X quick kill, Y Slaughter Mode
     * / release / help, Black and White swap weapons, LT alternate fire and
     * the off-hand throw, RT fire, left stick click crouch, right stick
     * click fine aim, d-pad up / down pistol and next weapon, left / right
     * rifle. */
    { MB(SDL_BUTTON_LEFT),     TA(XBOX_BUTTON_RTRIGGER),      TA(XBOX_BUTTON_A) },
    { SDL_SCANCODE_ESCAPE,     TD(XBOX_GAMEPAD_START),        TA(XBOX_BUTTON_B) },
    { MB(SDL_BUTTON_RIGHT),    TA(XBOX_BUTTON_LTRIGGER),      TA(XBOX_BUTTON_B) },
    { SDL_SCANCODE_E,          TA(XBOX_BUTTON_A),             TA(XBOX_BUTTON_A) },
    { SDL_SCANCODE_R,          TA(XBOX_BUTTON_A),             0 },
    { SDL_SCANCODE_SPACE,      TA(XBOX_BUTTON_B),             TA(XBOX_BUTTON_B) },
    { SDL_SCANCODE_Q,          TA(XBOX_BUTTON_X),             TA(XBOX_BUTTON_X) },
    { SDL_SCANCODE_TAB,        TA(XBOX_BUTTON_Y),             TA(XBOX_BUTTON_Y) },
    { SDL_SCANCODE_N,          TA(XBOX_BUTTON_Y),             0 },
    { SDL_SCANCODE_F1,         TA(XBOX_BUTTON_Y),             0 },
    { SDL_SCANCODE_G,          TA(XBOX_BUTTON_BLACK),         TA(XBOX_BUTTON_BLACK) },
    { SDL_SCANCODE_X,          TA(XBOX_BUTTON_WHITE),         TA(XBOX_BUTTON_WHITE) },
    { SDL_SCANCODE_LCTRL,      TA(XBOX_BUTTON_RTRIGGER),      0 },
    { SDL_SCANCODE_Z,          TA(XBOX_BUTTON_LTRIGGER),      TA(XBOX_BUTTON_LTRIGGER) },
    { SDL_SCANCODE_F,          TD(XBOX_GAMEPAD_RIGHT_THUMB),  TD(XBOX_GAMEPAD_RIGHT_THUMB) },
    { MB(SDL_BUTTON_MIDDLE),   TD(XBOX_GAMEPAD_RIGHT_THUMB),  0 },
    { SDL_SCANCODE_C,          TD(XBOX_GAMEPAD_LEFT_THUMB),   TD(XBOX_GAMEPAD_LEFT_THUMB) },
    { SDL_SCANCODE_1,          TD(XBOX_GAMEPAD_DPAD_UP),      TD(XBOX_GAMEPAD_DPAD_UP) },
    { SDL_SCANCODE_2,          TD(XBOX_GAMEPAD_DPAD_LEFT),    TD(XBOX_GAMEPAD_DPAD_LEFT) },
    { SDL_SCANCODE_3,          TD(XBOX_GAMEPAD_DPAD_DOWN),    TD(XBOX_GAMEPAD_DPAD_DOWN) },
    { SDL_SCANCODE_4,          TD(XBOX_GAMEPAD_DPAD_RIGHT),   TD(XBOX_GAMEPAD_DPAD_RIGHT) },
    { SDL_SCANCODE_UP,         TD(XBOX_GAMEPAD_DPAD_UP),      TD(XBOX_GAMEPAD_DPAD_UP) },
    { SDL_SCANCODE_DOWN,       TD(XBOX_GAMEPAD_DPAD_DOWN),    TD(XBOX_GAMEPAD_DPAD_DOWN) },
    { SDL_SCANCODE_LEFT,       TD(XBOX_GAMEPAD_DPAD_LEFT),    TD(XBOX_GAMEPAD_DPAD_LEFT) },
    { SDL_SCANCODE_RIGHT,      TD(XBOX_GAMEPAD_DPAD_RIGHT),   TD(XBOX_GAMEPAD_DPAD_RIGHT) },
    { SDL_SCANCODE_RETURN,     TD(XBOX_GAMEPAD_START),        TD(XBOX_GAMEPAD_START) },
    { SDL_SCANCODE_KP_ENTER,   TD(XBOX_GAMEPAD_START),        TD(XBOX_GAMEPAD_START) },
    { SDL_SCANCODE_BACKSPACE,  TD(XBOX_GAMEPAD_BACK),         TD(XBOX_GAMEPAD_BACK) },
};
#define NBINDS ((int)(sizeof s_binds / sizeof s_binds[0]))

/* The wheel, a notch at a time: the d-pad's up (pistol) and down (next
 * weapon), as in menus. */
static const int s_wheel_up   = TD(XBOX_GAMEPAD_DPAD_UP);
static const int s_wheel_down = TD(XBOX_GAMEPAD_DPAD_DOWN);

/* ── State shared with the pad poll (USB thread) and the game ─────────── */

#define STRETCH_MS 50u

static atomic_int s_captured;
static atomic_int s_acc_x, s_acc_y;         /* counts not yet taken */
static atomic_int s_wheel;                  /* steps not yet turned into presses */
static atomic_int s_test_stick_on, s_test_rx, s_test_ry;
static atomic_int s_test_pad_on, s_test_pad_dig, s_test_pad_an;
static atomic_uint s_cam_seen;              /* SDL ticks of the last camera hook call */
static atomic_int s_kbm = 1;                /* last device: 1 keyboard/mouse, 0 controller */
static atomic_int s_label_gen;              /* bumped when the labels change */

/* Keys and mouse buttons: down now, when the press began, and whether it
 * began in a menu. */
#define NCODES (SDL_NUM_SCANCODES + 8)
static volatile unsigned char s_held[NCODES];
static volatile unsigned char s_in_menu[NCODES];
static volatile unsigned s_press_t[NCODES];

static int code_slot(int code)
{
    return code >= 0 ? code : SDL_NUM_SCANCODES + (-code & 7);
}

static void release_all(void)
{
    memset((void *)s_held, 0, sizeof s_held);
    memset((void *)s_press_t, 0, sizeof s_press_t);
    atomic_store(&s_acc_x, 0);
    atomic_store(&s_acc_y, 0);
    atomic_store(&s_wheel, 0);
}

static void set_device(int kbm)
{
    if (atomic_exchange(&s_kbm, kbm) != kbm && s_test)
        fprintf(stderr, "[MOUSE] last device: %s\n", kbm ? "keyboard/mouse" : "controller");
}

static int has_focus(void)
{
    return s_win && (SDL_GetWindowFlags(s_win) & SDL_WINDOW_INPUT_FOCUS);
}

static void capture(int on)
{
    if (s_test || !s_win)
        return;
    if (!s_mouse_on) {
        /* No mouse aiming: still no pointer over the game. */
        SDL_ShowCursor(on ? SDL_DISABLE : SDL_ENABLE);
        return;
    }
    if (on == atomic_load(&s_captured))
        return;
    if (SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE) != 0 && on) {
        fprintf(stderr, "[MOUSE] relative mode unavailable: %s\n", SDL_GetError());
        SDL_ShowCursor(SDL_DISABLE);
        return;
    }
    atomic_store(&s_captured, on);
    atomic_store(&s_acc_x, 0);
    atomic_store(&s_acc_y, 0);
    fprintf(stderr, "[MOUSE] %s\n", on ? "captured: the pointer is hidden (Cmd/Alt-Tab gives it back)"
                                        : "released (the window lost the focus)");
}

/* ── The game's side (recomp_manual.c, on the game's thread) ──────────── */

/* The camera hook asked for the mouse in the last few frames: play runs. */
static int camera_live(void)
{
    unsigned seen = atomic_load(&s_cam_seen);
    return seen && SDL_GetTicks() - seen < 150;
}

int punisher_mouse_in_play(void);
int punisher_mouse_in_play(void)
{
    return camera_live();
}

/* The mouse motion since the last call, in degrees, sensitivity and invert
 * applied: yaw positive to the right, pitch positive up. 0 when there is
 * none. Calling it is also how this file knows the camera hook runs. */
int punisher_mouse_take(float *yaw_deg, float *pitch_deg);
int punisher_mouse_take(float *yaw_deg, float *pitch_deg)
{
    int x, y;
    float k;

    atomic_store(&s_cam_seen, SDL_GetTicks() | 1u);
    if (!s_init || !s_mouse_on) {
        *yaw_deg = *pitch_deg = 0.f;
        return 0;
    }
    x = atomic_exchange(&s_acc_x, 0);
    y = atomic_exchange(&s_acc_y, 0);
    k = MOUSE_DEG_PER_COUNT * s_sens;
    *yaw_deg = (float)x * k;
    *pitch_deg = (float)(s_invert ? y : -y) * k * s_sens_y;   /* SDL's y grows downwards */
    return x || y;
}

/* Fine aim's own factor (PUNISHER_MOUSE_ZOOM_SENS), on top of the zoom's. */
float punisher_mouse_zoom_sens(void);
float punisher_mouse_zoom_sens(void)
{
    return s_zoom_sens;
}

/* 1 while the keyboard and mouse were used last (prompts show keys). */
int punisher_input_kbm(void);
int punisher_input_kbm(void)
{
    return s_init && s_pc_keys && atomic_load(&s_kbm);
}

/* PUNISHER_MOUSE_TEST log=<ms>: until then the camera hook prints each frame. */
static atomic_uint s_log_until;
int punisher_mouse_logging(void);
int punisher_mouse_logging(void)
{
    unsigned until = atomic_load(&s_log_until);
    return until && (int)(until - SDL_GetTicks()) > 0;
}

/* ── Prompt labels ───────────────────────────────────────────────────── */

/* The game's button numbers (its binding table, sub_000A2EA0): A B X Y Black
 * White LT RT, d-pad up down left right, Start, Back, left and right stick
 * clicks. */
static const int s_game_button[16] = {
    TA(XBOX_BUTTON_A), TA(XBOX_BUTTON_B), TA(XBOX_BUTTON_X), TA(XBOX_BUTTON_Y),
    TA(XBOX_BUTTON_BLACK), TA(XBOX_BUTTON_WHITE), TA(XBOX_BUTTON_LTRIGGER), TA(XBOX_BUTTON_RTRIGGER),
    TD(XBOX_GAMEPAD_DPAD_UP), TD(XBOX_GAMEPAD_DPAD_DOWN), TD(XBOX_GAMEPAD_DPAD_LEFT),
    TD(XBOX_GAMEPAD_DPAD_RIGHT), TD(XBOX_GAMEPAD_START), TD(XBOX_GAMEPAD_BACK),
    TD(XBOX_GAMEPAD_LEFT_THUMB), TD(XBOX_GAMEPAD_RIGHT_THUMB),
};

/* [context: 0 play, 1 menu][game button] -> at most 3 characters (Latin-1,
 * the game's font), "" for none. Written on the main thread, read on the
 * game's: s_label_gen tells it to read again. */
static char s_label[2][16][4];

/* A key's name for a prompt, at most 3 characters: a letter or digit in
 * brackets ("[E]"), else a short name ("SPC", "TAB"). */
static void key_label(int code, char out[4])
{
    static const struct { int sc; const char *s; } named[] = {
        { SDL_SCANCODE_SPACE, "SPC" }, { SDL_SCANCODE_TAB, "TAB" }, { SDL_SCANCODE_ESCAPE, "ESC" },
        { SDL_SCANCODE_RETURN, "ENT" }, { SDL_SCANCODE_KP_ENTER, "ENT" },
        { SDL_SCANCODE_BACKSPACE, "BKS" }, { SDL_SCANCODE_LCTRL, "CTL" },
        { SDL_SCANCODE_RCTRL, "CTL" }, { SDL_SCANCODE_LSHIFT, "SHF" }, { SDL_SCANCODE_RSHIFT, "SHF" },
        { SDL_SCANCODE_LALT, "ALT" }, { SDL_SCANCODE_UP, "UP" }, { SDL_SCANCODE_DOWN, "DN" },
        { SDL_SCANCODE_LEFT, "LT" }, { SDL_SCANCODE_RIGHT, "RT" }, { SDL_SCANCODE_F1, "F1" },
    };
    const char *name;
    unsigned c;

    out[0] = 0;
    if (code < 0) {
        snprintf(out, 4, "%s", code == MB(SDL_BUTTON_LEFT) ? "LMB"
                              : code == MB(SDL_BUTTON_RIGHT) ? "RMB" : "MMB");
        return;
    }
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++)
        if (named[i].sc == code) {
            snprintf(out, 4, "%s", named[i].s);
            return;
        }
    /* The key's name in the keyboard's layout (Q on AZERTY's A position). */
    name = SDL_GetKeyName(SDL_GetKeyFromScancode((SDL_Scancode)code));
    if (!name || !*name)
        name = SDL_GetScancodeName((SDL_Scancode)code);
    c = (unsigned char)name[0];
    if (c >= 0xC0 && c < 0xE0 && name[1] && !name[2])        /* one Latin-1 letter in UTF-8 */
        c = ((c & 0x1F) << 6) | ((unsigned char)name[1] & 0x3F);
    else if (name[0] && name[1])
        c = 0;
    if (c >= 0x20 && c < 0x100 && c != 0x7F) {
        if (c < 0x80)
            c = (unsigned)toupper((int)c);
        out[0] = '[';
        out[1] = (char)c;
        out[2] = ']';
        out[3] = 0;
        return;
    }
    snprintf(out, 4, "%.3s", SDL_GetScancodeName((SDL_Scancode)code));
}

static void build_labels(void)
{
    for (int ctx = 0; ctx < 2; ctx++)
        for (int b = 0; b < 16; b++) {
            s_label[ctx][b][0] = 0;
            for (int i = 0; i < NBINDS; i++) {
                int t = ctx ? s_binds[i].menu : s_binds[i].play;
                if (t == s_game_button[b] && (s_mouse_on || s_binds[i].code >= 0)) {
                    key_label(s_binds[i].code, s_label[ctx][b]);
                    break;
                }
            }
        }
    atomic_fetch_add(&s_label_gen, 1);
}

/* The label of the game's button <button> in play (menu 0) or a menu (1),
 * in out (at most 3 characters and a NUL). Returns the labels' generation,
 * which changes when the keyboard's layout does. */
int punisher_prompt_label(int button, int menu, char out[4]);
int punisher_prompt_label(int button, int menu, char out[4])
{
    out[0] = 0;
    if (button >= 0 && button < 16)
        memcpy(out, s_label[menu ? 1 : 0][button], 4);
    return atomic_load(&s_label_gen);
}

/* ── Events (the main thread) ────────────────────────────────────────── */

static void press(int code, int down)
{
    int k = code_slot(code);
    if (down) {
        if (!s_held[k]) {
            s_in_menu[k] = (unsigned char)!camera_live();
            s_press_t[k] = SDL_GetTicks() | 1u;
        }
        s_held[k] = 1;
        set_device(1);
    } else {
        s_held[k] = 0;
    }
}

void punisher_mouse_event(const SDL_Event *ev);
void punisher_mouse_event(const SDL_Event *ev)
{
    int b;

    if (!s_init)
        return;
    switch (ev->type) {
    case SDL_MOUSEMOTION:
        if (!atomic_load(&s_captured) && !s_test)
            break;
        {
            /* A real movement (not a sensor's twitch) makes the mouse the
             * device in use. */
            static int moved;
            moved += abs(ev->motion.xrel) + abs(ev->motion.yrel);
            if (moved > 8) {
                moved = 0;
                set_device(1);
            }
        }
        /* Only while the camera takes it: motion made in a menu or a movie
         * would otherwise turn the camera all at once when play resumes. */
        if (!camera_live()) {
            if (s_test)
                fprintf(stderr, "[MOUSE] motion %d,%d dropped: the camera is not running\n",
                        ev->motion.xrel, ev->motion.yrel);
            break;
        }
        atomic_fetch_add(&s_acc_x, ev->motion.xrel);
        atomic_fetch_add(&s_acc_y, ev->motion.yrel);
        break;
    case SDL_MOUSEBUTTONDOWN:
        if (!s_mouse_on)
            break;
        if (!atomic_load(&s_captured) && !s_test && has_focus()) {
            capture(1);           /* not taken yet (relative mode refused at first) */
            break;
        }
        b = ev->button.button;
        if (b >= 1 && b <= 5)
            press(MB(b), 1);
        break;
    case SDL_MOUSEBUTTONUP:
        b = ev->button.button;
        if (b >= 1 && b <= 5)
            press(MB(b), 0);
        break;
    case SDL_MOUSEWHEEL:
        if (atomic_load(&s_captured) || s_test) {
            /* Whole notches from the precise amount: a trackpad sends
             * fractions, and sdl2-compat leaves the integer y at 0 on an
             * event that was pushed rather than read from a device. */
            static float part;
            float y = (float)ev->wheel.y;
            int steps, pend;
#if SDL_VERSION_ATLEAST(2, 0, 18)
            if (ev->wheel.preciseY != 0.f)
                y = ev->wheel.preciseY;
#endif
#if SDL_VERSION_ATLEAST(2, 0, 4)
            if (ev->wheel.direction == SDL_MOUSEWHEEL_FLIPPED)
                y = -y;           /* "natural" scrolling: back to the hand's direction */
#endif
            part += y;
            steps = (int)part;
            part -= (float)steps;
            /* At most three steps waiting, so a long trackpad swipe does not
             * keep going after the hand stops. */
            pend = atomic_load(&s_wheel) + steps;
            if (pend > 3) pend = 3;
            if (pend < -3) pend = -3;
            atomic_store(&s_wheel, pend);
            set_device(1);
        }
        break;
    case SDL_KEYDOWN:
        /* Cmd+key is the Mac's shortcut, not a game key (the toolkit's
         * keyboard_sdl.c does the same). */
        if (ev->key.keysym.mod & KMOD_GUI)
            break;
        /* Alt+Enter is the window's full-screen toggle, not Start. */
        if ((ev->key.keysym.mod & KMOD_ALT)
                && (ev->key.keysym.scancode == SDL_SCANCODE_RETURN
                    || ev->key.keysym.scancode == SDL_SCANCODE_KP_ENTER))
            break;
        if (ev->key.keysym.scancode < SDL_NUM_SCANCODES)
            press(ev->key.keysym.scancode, 1);
        break;
    case SDL_KEYUP:
        if (ev->key.keysym.scancode < SDL_NUM_SCANCODES)
            press(ev->key.keysym.scancode, 0);
        break;
#if SDL_VERSION_ATLEAST(2, 0, 4)
    case SDL_KEYMAPCHANGED:
        build_labels();
        break;
#endif
    case SDL_WINDOWEVENT:
        switch (ev->window.event) {
        case SDL_WINDOWEVENT_FOCUS_LOST:
        case SDL_WINDOWEVENT_MINIMIZED:
        case SDL_WINDOWEVENT_HIDDEN:
            capture(0);
            release_all();
            break;
        case SDL_WINDOWEVENT_FOCUS_GAINED:
            capture(1);
            break;
        }
        break;
    }
}

/* Alt+Enter changed the window: the mouse stays the game's while focused. */
void punisher_mouse_fullscreen_changed(int fullscreen);
void punisher_mouse_fullscreen_changed(int fullscreen)
{
    (void)fullscreen;
    if (s_init && has_focus())
        capture(1);
}

/* ── Into the pad (the USB thread, each poll of port 0) ──────────────── */

static int down(int code, unsigned now, int *menu)
{
    int k = code_slot(code);
    unsigned t = s_press_t[k];
    *menu = s_in_menu[k];
    return s_held[k] || (t && now - t < STRETCH_MS);
}

static void apply(int target, WORD *dig, unsigned char an[8])
{
    if (target >= 0x10000) {
        for (int i = 0; i < 8; i++)
            if (target & TA(i))
                an[i] = 255;
    } else {
        *dig |= (WORD)target;
    }
}

static void merge_stick(SHORT *dst, int v)
{
    if (abs(v) > abs((int)*dst))
        *dst = (SHORT)v;
}

/* A controller in use: a button, a trigger or a stick well off centre. */
static int pad_active(const XBOX_GAMEPAD *g)
{
    if (g->wButtons)
        return 1;
    for (int i = 0; i < 8; i++)
        if (g->bAnalogButtons[i] > 48)
            return 1;
    return abs(g->sThumbLX) > 12000 || abs(g->sThumbLY) > 12000
        || abs(g->sThumbRX) > 12000 || abs(g->sThumbRY) > 12000;
}

int xbox_InputOverlayMerge(XBOX_INPUT_STATE *s);

static void test_start_clock(void);

int xbox_InputOverlayMerge(XBOX_INPUT_STATE *s)
{
    XBOX_GAMEPAD *g = &s->Gamepad;
    int lx = 0, ly = 0, menu;
    WORD dig = 0;
    unsigned char an[8] = {0};
    unsigned now;

    if (!s_init)
        return 0;
    if (s_test) {
        test_start_clock();
        if (atomic_load(&s_test_pad_on)) {        /* stands for a controller's report */
            int a = atomic_load(&s_test_pad_an);
            g->wButtons |= (WORD)atomic_load(&s_test_pad_dig);
            if (a >= 0 && a < 8)
                g->bAnalogButtons[a] = 255;
        }
    }
    if (pad_active(g))
        set_device(0);
    now = SDL_GetTicks();

    if (s_pc_keys) {
        for (int i = 0; i < NBINDS; i++) {
            if (s_binds[i].code < 0 && !s_mouse_on)
                continue;
            if (down(s_binds[i].code, now, &menu))
                apply(menu ? s_binds[i].menu : s_binds[i].play, &dig, an);
        }
        if (down(SDL_SCANCODE_W, now, &menu)) ly += 32767;
        if (down(SDL_SCANCODE_S, now, &menu)) ly -= 32767;
        if (down(SDL_SCANCODE_D, now, &menu)) lx += 32767;
        if (down(SDL_SCANCODE_A, now, &menu)) lx -= 32767;
        if (lx && ly) {                 /* a diagonal is no faster */
            lx = lx * 23170 / 32767;
            ly = ly * 23170 / 32767;
        }
    } else if (s_mouse_on) {
        /* The emulator layout has the keys; the mouse buttons are ours. */
        for (int i = 0; i < NBINDS; i++)
            if (s_binds[i].code < 0 && down(s_binds[i].code, now, &menu))
                apply(menu ? s_binds[i].menu : s_binds[i].play, &dig, an);
    }

    /* The wheel: one step is a press held for three polls and let go for
     * three (a press the title's edge detection cannot miss). */
    {
        static int phase, dir;
        if (phase == 0) {
            int w = atomic_load(&s_wheel);
            if (w) {
                dir = w > 0 ? 1 : -1;
                atomic_fetch_sub(&s_wheel, dir);
                phase = 6;
            }
        }
        if (phase > 0) {
            if (phase > 3)
                apply(dir > 0 ? s_wheel_up : s_wheel_down, &dig, an);
            phase--;
        }
    }

    if (s_test) {
        /* What the keys and buttons press, each time it changes. */
        static unsigned long last = ~0ul;
        unsigned long sig = dig ^ ((unsigned long)lx * 7u) ^ ((unsigned long)ly * 131u);
        for (int i = 0; i < 8; i++)
            sig = sig * 31u + an[i];
        if (sig != last) {
            last = sig;
            fprintf(stderr, "[MOUSE] pad: buttons 0x%04X A%u B%u X%u Y%u Bk%u W%u LT%u RT%u"
                    " LS %d,%d\n", dig, an[0], an[1], an[2], an[3], an[4], an[5], an[6],
                    an[7], lx, ly);
        }
    }
    g->wButtons |= dig;
    for (int i = 0; i < 8; i++)
        if (an[i] > g->bAnalogButtons[i])
            g->bAnalogButtons[i] = an[i];
    merge_stick(&g->sThumbLX, lx);
    merge_stick(&g->sThumbLY, ly);
    if (atomic_load(&s_test_stick_on)) {
        g->sThumbRX = (SHORT)atomic_load(&s_test_rx);
        g->sThumbRY = (SHORT)atomic_load(&s_test_ry);
    }
    /* Port 0 is there with no pad at all: the keys are a pad. */
    return 1;
}

/* ── PUNISHER_MOUSE_TEST: synthetic input on a timeline ──────────────── */

typedef struct { unsigned at; char cmd[56]; } TestStep;
static TestStep *s_steps;
static int s_nsteps;
static atomic_uint s_test_t0;
static pthread_mutex_t s_test_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_test_cv = PTHREAD_COND_INITIALIZER;

static void test_start_clock(void)
{
    if (!atomic_load(&s_test_t0)) {
        unsigned zero = 0;
        unsigned now = SDL_GetTicks();
        if (atomic_compare_exchange_strong(&s_test_t0, &zero, now ? now : 1u)) {
            pthread_mutex_lock(&s_test_mu);
            pthread_cond_signal(&s_test_cv);
            pthread_mutex_unlock(&s_test_mu);
        }
    }
}

static void test_parse(const char *text)
{
    const char *p = text;
    int cap = 0;

    while (*p) {
        char *end;
        size_t n;
        unsigned long at;

        while (*p == ';' || *p == ',' || *p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
            p++;
        if (*p == '#') {                       /* comment to end of line */
            while (*p && *p != '\n')
                p++;
            continue;
        }
        if (!*p)
            break;
        at = strtoul(p, &end, 10);
        if (end == p || *end != ':') {
            fprintf(stderr, "[MOUSE] test: entry without <ms>: at \"%.20s\"\n", p);
            break;
        }
        p = end + 1;
        n = strcspn(p, ";\n\r");
        if (s_nsteps == cap) {
            cap = cap ? cap * 2 : 64;
            s_steps = realloc(s_steps, (size_t)cap * sizeof *s_steps);
        }
        s_steps[s_nsteps].at = (unsigned)at;
        snprintf(s_steps[s_nsteps].cmd, sizeof s_steps[s_nsteps].cmd, "%.*s", (int)n, p);
        s_nsteps++;
        p += n;
    }
}

static void push_motion(int dx, int dy)
{
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_MOUSEMOTION;
    e.motion.timestamp = SDL_GetTicks();
    e.motion.xrel = dx;
    e.motion.yrel = dy;
    SDL_PushEvent(&e);
}

static void test_run(const char *cmd, unsigned t)
{
    SDL_Event e;
    int a, b;

    fprintf(stderr, "[MOUSE] test t=%u %s\n", t, cmd);
    memset(&e, 0, sizeof e);
    if (sscanf(cmd, "m=%d,%d", &a, &b) == 2) {
        push_motion(a, b);
    } else if (strncmp(cmd, "b=", 2) == 0 && cmd[2] && (cmd[3] == '+' || cmd[3] == '-')) {
        e.type = cmd[3] == '+' ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
        e.button.button = cmd[2] == 'l' ? SDL_BUTTON_LEFT : cmd[2] == 'r' ? SDL_BUTTON_RIGHT
                        : SDL_BUTTON_MIDDLE;
        e.button.state = cmd[3] == '+' ? SDL_PRESSED : SDL_RELEASED;
        SDL_PushEvent(&e);
    } else if (sscanf(cmd, "w=%d", &a) == 1) {
        e.type = SDL_MOUSEWHEEL;
        e.wheel.y = a;
#if SDL_VERSION_ATLEAST(2, 0, 18)
        e.wheel.preciseY = (float)a;
#endif
        SDL_PushEvent(&e);
    } else if (strncmp(cmd, "k=", 2) == 0) {
        char name[40];
        size_t n = strlen(cmd + 2);
        int down;
        SDL_Scancode sc;
        if (n < 2 || n >= sizeof name)
            return;
        down = cmd[2 + n - 1] == '+';
        snprintf(name, sizeof name, "%.*s", (int)(n - 1), cmd + 2);
        sc = SDL_GetScancodeFromName(name);
        if (sc == SDL_SCANCODE_UNKNOWN) {
            fprintf(stderr, "[MOUSE] test: no key \"%s\"\n", name);
            return;
        }
        e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
        e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
        e.key.keysym.scancode = sc;
        e.key.keysym.sym = SDL_GetKeyFromScancode(sc);
        SDL_PushEvent(&e);
    } else if (sscanf(cmd, "stick=%d,%d", &a, &b) == 2) {
        atomic_store(&s_test_rx, a);
        atomic_store(&s_test_ry, b);
        atomic_store(&s_test_stick_on, a || b);
    } else if (strncmp(cmd, "pad=", 4) == 0) {
        unsigned dig = 0;
        int an = -1;
        if (sscanf(cmd + 4, "%x,%d", &dig, &an) < 1)
            dig = 0;
        atomic_store(&s_test_pad_dig, (int)dig);
        atomic_store(&s_test_pad_an, an);
        atomic_store(&s_test_pad_on, dig || an >= 0);
    } else if (strcmp(cmd, "waitplay") == 0) {
        /* test_thread waits */
    } else if (sscanf(cmd, "log=%d", &a) == 1) {
        atomic_store(&s_log_until, (SDL_GetTicks() + (unsigned)a) | 1u);
    } else {
        fprintf(stderr, "[MOUSE] test: unknown command \"%s\"\n", cmd);
    }
}

static void *test_thread(void *arg)
{
    unsigned t0;
    (void)arg;
    pthread_mutex_lock(&s_test_mu);
    while (!(t0 = atomic_load(&s_test_t0)))
        pthread_cond_wait(&s_test_cv, &s_test_mu);
    pthread_mutex_unlock(&s_test_mu);
    for (int i = 0; i < s_nsteps; i++) {
        int now;
        while ((now = (int)(SDL_GetTicks() - t0)) < (int)s_steps[i].at)
            SDL_Delay((int)s_steps[i].at - now > 2 ? 1 : 0);
        test_run(s_steps[i].cmd, (unsigned)now);
        if (strcmp(s_steps[i].cmd, "waitplay") == 0) {
            /* Until the camera runs (at most 10 minutes); the next steps keep
             * their distance from this one, counted from then. */
            unsigned start = SDL_GetTicks();
            while (!camera_live() && SDL_GetTicks() - start < 600000u)
                SDL_Delay(5);
            t0 = SDL_GetTicks() - s_steps[i].at;
            fprintf(stderr, "[MOUSE] test: play runs, %u ms after waitplay\n",
                    SDL_GetTicks() - start);
        }
    }
    return NULL;
}

static void test_load(const char *spec)
{
    pthread_t th;

    if (spec[0] == '@') {
        FILE *f = fopen(spec + 1, "rb");
        char *buf;
        long n;
        if (!f) {
            fprintf(stderr, "[MOUSE] test: cannot open %s\n", spec + 1);
            return;
        }
        fseek(f, 0, SEEK_END);
        n = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = calloc(1, (size_t)n + 1);
        if (buf && fread(buf, 1, (size_t)n, f) == (size_t)n)
            test_parse(buf);
        free(buf);
        fclose(f);
    } else {
        test_parse(spec);
    }
    fprintf(stderr, "[MOUSE] test: %d step(s); the real mouse is left alone\n", s_nsteps);
    if (s_nsteps && pthread_create(&th, NULL, test_thread, NULL) == 0)
        pthread_detach(th);
}

/* ── Start ───────────────────────────────────────────────────────────── */

/* Before the guest starts (it reads RECOMP_KEYBOARD on every poll). */
void punisher_mouse_init(SDL_Window *win);
void punisher_mouse_init(SDL_Window *win)
{
    const char *v;

    s_win = win;
    s_mouse_on = env_flag("PUNISHER_MOUSE", 1);
    s_invert = env_flag("PUNISHER_MOUSE_INVERT", 0);
    s_sens = env_float("PUNISHER_MOUSE_SENS", 1.0f, 0.01f, 20.f);
    s_sens_y = env_float("PUNISHER_MOUSE_SENS_Y", 1.0f, 0.05f, 20.f);
    s_zoom_sens = env_float("PUNISHER_MOUSE_ZOOM_SENS", 1.0f, 0.05f, 20.f);
    v = getenv("PUNISHER_KEYS");
    s_pc_keys = !(v && (strcmp(v, "pad") == 0 || strcmp(v, "emulator") == 0));
    /* The PC layout replaces the toolkit's emulator map, which would
     * otherwise press its own buttons for the same keys (C, E, Q, X, Z). */
    if (s_pc_keys) {
#if defined(_WIN32)
        _putenv_s("RECOMP_KEYBOARD", "0");
#else
        setenv("RECOMP_KEYBOARD", "0", 1);
#endif
    }
    v = getenv("PUNISHER_MOUSE_TEST");
    s_test = v && *v;
    /* A controller plugged in at the start is the device in use until a key
     * or the mouse is touched. */
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i))
            atomic_store(&s_kbm, 0);
    build_labels();
    s_init = 1;
    fprintf(stderr, "[MOUSE] mouse %s (sensitivity %.2f, up/down x%.2f, fine aim x%.2f%s), %s keys,"
            " prompts for the %s\n", s_mouse_on ? "on" : "off", (double)s_sens, (double)s_sens_y,
            (double)s_zoom_sens, s_invert ? ", inverted" : "", s_pc_keys ? "PC" : "pad-emulator",
            atomic_load(&s_kbm) ? "keyboard and mouse" : "controller");
    if (s_test)
        test_load(v);
#if SDL_VERSION_ATLEAST(2, 0, 4)
    /* Mouse motion as raw counts in relative mode (no OS acceleration, no
     * warping on Windows). */
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_MODE_WARP, "0");
#endif
    if (has_focus())
        capture(1);
}
