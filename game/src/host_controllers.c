/*
 * host_controllers.c -- every kind of controller as the Xbox pad.
 *
 * The game reads one Xbox controller through the emulated USB host, which
 * asks the toolkit's input layer (src/input/xinput_device.c), which reads an
 * SDL GameController. SDL's GameController layer is what makes the brand not
 * matter: Xbox (One / Series / 360), PlayStation (DualShock 4, DualSense,
 * DualShock 3), Switch Pro and Joy-Con pairs, 8BitDo, Stadia, Luna, MFi and
 * most generic USB/Bluetooth pads all arrive as the same A/B/X/Y layout.
 * This file only sets that layer up well, and is shared by the Mac, Android
 * and Windows hosts.
 *
 *   punisher_controllers_hints()  before SDL_Init
 *   punisher_controllers_init()   after it
 *   punisher_controllers_event()  for each event, after the input layer's
 *   punisher_quit_held()          each turn of the event loop: 1 = quit now
 *
 * Quitting. The game has no "exit" of its own (an Xbox title never ends), and
 * a full-screen window has no close button, so every host takes one gesture:
 * Start and Back held together for two seconds -- on any controller, on the
 * keyboard (Enter + Backspace, the keys that are Start and Back) or on the
 * Android touch overlay. The system's own ways still work too: closing the
 * window, Alt+F4 on Windows, Cmd+Q on the Mac.
 *
 * Mapping of the Xbox pad onto a modern one (positional, so a PlayStation
 * Cross is Xbox A and a Nintendo B -- the bottom button -- is too):
 *   A B X Y            bottom / right / left / top face button
 *   Black / White      LB / RB  (L1 / R1)
 *   triggers           LT / RT  (L2 / R2), analog
 *   Start / Back       Start / Back  (Options / Share-Create, + / -)
 *   sticks, clicks, d-pad as they are
 *
 * PUNISHER_CONTROLLER_DB=<file>: extra SDL mappings (gamecontrollerdb.txt
 * format) for a pad SDL does not know; a gamecontrollerdb.txt next to the
 * game data is read too.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL.h>

/* Every call here that reads SDL's device list -- SDL_NumJoysticks, a device
 * index, opening by index -- holds SDL's joystick lock, as the input layer
 * (xinput_device.c) does on the USB thread. With sdl2-compat (what Homebrew's
 * "sdl2" is now: SDL2 over SDL3) SDL_NumJoysticks frees the cached list and
 * fetches a new one on every call, so two threads in it at once free the
 * same list twice: "pointer being freed was not allocated", an abort a
 * minute or so into some runs, from the event loop's Start+Back check racing
 * the USB thread's pad poll. */

static const char *pad_kind(SDL_GameController *c)
{
#if SDL_VERSION_ATLEAST(2, 0, 12)
    switch (SDL_GameControllerGetType(c)) {
    case SDL_CONTROLLER_TYPE_XBOX360:      return "Xbox 360";
    case SDL_CONTROLLER_TYPE_XBOXONE:      return "Xbox One/Series";
    case SDL_CONTROLLER_TYPE_PS3:          return "PlayStation 3";
    case SDL_CONTROLLER_TYPE_PS4:          return "PlayStation 4";
#if SDL_VERSION_ATLEAST(2, 0, 14)
    case SDL_CONTROLLER_TYPE_PS5:          return "PlayStation 5";
#endif
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: return "Switch Pro";
    default: break;
    }
#endif
    return "generic";
}

void punisher_controllers_hints(void)
{
    /* Keep reading the pad when the window is not focused (a second
     * monitor, an overlay): a game paused by a lost focus is no fun. */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    /* PlayStation pads through HIDAPI, with rumble and the extended
     * reports (needed for DualSense rumble at all). */
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
#ifdef SDL_HINT_JOYSTICK_HIDAPI_PS5
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
#endif
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_XBOX, "1");
    /* Nintendo layouts by position, not by label: the bottom button is
     * Xbox A on every pad. */
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
#ifdef SDL_HINT_JOYSTICK_HIDAPI_COMBINE_JOY_CONS
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_COMBINE_JOY_CONS, "1");
#endif
}

void punisher_controllers_init(void)
{
    const char *db = getenv("PUNISHER_CONTROLLER_DB");
    const char *dir = getenv("PUNISHER_GAME_DIR");
    char path[1024];
    int n;

    if (db && *db) {
        n = SDL_GameControllerAddMappingsFromFile(db);
        fprintf(stderr, "[PAD] %s: %d mappings%s\n", db, n < 0 ? 0 : n,
                n < 0 ? " (could not read it)" : "");
    }
    if (dir && *dir) {
        snprintf(path, sizeof path, "%s/gamecontrollerdb.txt", dir);
        n = SDL_GameControllerAddMappingsFromFile(path);
        if (n > 0)
            fprintf(stderr, "[PAD] %s: %d mappings\n", path, n);
    }
    SDL_LockJoysticks();
    n = SDL_NumJoysticks();
    SDL_UnlockJoysticks();
    fprintf(stderr, "[PAD] %d controller(s) at start%s\n", n < 0 ? 0 : n,
            n > 0 ? "" : "; keyboard is the pad until one is connected");
}

/* ── Quitting: Start + Back held for two seconds ─────────────────────── */

#define QUIT_HOLD_MS 2000

#if defined(__ANDROID__)
int punisher_touch_quit_chord(void);     /* host_touch.c: BACK and START down */
#endif

static int quit_chord_down(void)
{
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    int i, n, held = 0;

    if (k && (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_KP_ENTER])
          && k[SDL_SCANCODE_BACKSPACE])
        return 1;
    SDL_LockJoysticks();
    n = SDL_NumJoysticks();
    for (i = 0; i < n && !held; i++) {
        SDL_GameController *c;
        if (!SDL_IsGameController(i))
            continue;
        c = SDL_GameControllerFromInstanceID(SDL_JoystickGetDeviceInstanceID(i));
        if (c && SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START)
              && SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK))
            held = 1;
    }
    SDL_UnlockJoysticks();
    if (held)
        return 1;
#if defined(__ANDROID__)
    if (punisher_touch_quit_chord())
        return 1;
#endif
    return 0;
}

/* On the main thread, from the event loop, which wakes at least every
 * 100 ms: the hold is timed to that. */
int punisher_quit_held(void)
{
    static Uint32 since;
    Uint32 now = SDL_GetTicks();

    if (!quit_chord_down()) {
        if (since)
            fprintf(stderr, "[QUIT] Start+Back let go: playing on\n");
        since = 0;
        return 0;
    }
    if (!since) {
        since = now ? now : 1;
        fprintf(stderr, "[QUIT] Start+Back held: quitting in %d s\n",
                QUIT_HOLD_MS / 1000);
        return 0;
    }
    if (now - since < QUIT_HOLD_MS)
        return 0;
    fprintf(stderr, "[QUIT] Start+Back held for %d s: quitting\n",
            QUIT_HOLD_MS / 1000);
    return 1;
}

static void controllers_event_locked(const SDL_Event *ev);

void punisher_controllers_event(const SDL_Event *ev)
{
    switch (ev->type) {
    case SDL_CONTROLLERDEVICEADDED: case SDL_CONTROLLERDEVICEREMOVED:
    case SDL_JOYDEVICEADDED:
        SDL_LockJoysticks();
        controllers_event_locked(ev);
        SDL_UnlockJoysticks();
        break;
    default:
        break;
    }
}

static void controllers_event_locked(const SDL_Event *ev)
{
    if (ev->type == SDL_CONTROLLERDEVICEADDED) {
        SDL_GameController *c = SDL_GameControllerOpen(ev->cdevice.which);
        if (!c) return;
        fprintf(stderr, "[PAD] connected: %s (%s)\n",
                SDL_GameControllerName(c) ? SDL_GameControllerName(c) : "?",
                pad_kind(c));
#if SDL_VERSION_ATLEAST(2, 0, 14)
        /* The DualShock 4 / DualSense light bar: Punisher red. */
        if (SDL_GameControllerHasLED(c))
            SDL_GameControllerSetLED(c, 0xC0, 0x00, 0x00);
#endif
        /* Not closed: SDL refcounts opens, and the input layer holds its
         * own; this one is dropped when the device goes. */
    } else if (ev->type == SDL_CONTROLLERDEVICEREMOVED) {
        SDL_GameController *c = SDL_GameControllerFromInstanceID(ev->cdevice.which);
        fprintf(stderr, "[PAD] disconnected\n");
        if (c) SDL_GameControllerClose(c);
    } else if (ev->type == SDL_JOYDEVICEADDED
               && !SDL_IsGameController(ev->jdevice.which)) {
        char guid[64];
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(ev->jdevice.which),
                                  guid, sizeof guid);
        fprintf(stderr, "[PAD] %s is a joystick SDL has no mapping for (GUID %s);"
                        " add one with PUNISHER_CONTROLLER_DB\n",
                SDL_JoystickNameForIndex(ev->jdevice.which)
                    ? SDL_JoystickNameForIndex(ev->jdevice.which) : "a device",
                guid);
    }
}
