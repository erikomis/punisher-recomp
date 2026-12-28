/*
 * The Android host: SDL for the window, events and game controllers, and a
 * Vulkan surface that the Vulkan renderer (src/nv2a_vulkan) presents into from
 * its own thread. No SDL renderer and no OpenGL ES: SDL only owns the window.
 * It mirrors host_window_mac.m, which does the same with a CAMetalLayer.
 *
 *   SDL's main thread    this file: the window and the one event loop
 *   "guest-main" thread  the boot sequence and the recompiled game
 *
 * Where things are. Everything lives in the app's external files folder,
 * /storage/emulated/0/Android/data/<package>/files (no storage permission is
 * needed there, and `adb push` reaches it):
 *   punisher.iso   your own disc image (PUNISHER_ISO)
 *   default.xbe    the executable, as scripts/extract_xbe.py writes it
 *   hdd/           saves (PUNISHER_HDD_DIR)
 *   shaders/       the renderer's shader and pipeline caches
 *   env.txt        optional NAME=value lines, as a shell's environment
 *   punisher.log   this run's log (stderr also goes to logcat, tag Punisher)
 * Any of these can be overridden from the environment before SDL_main runs.
 */
#include <SDL.h>
#include <SDL_vulkan.h>
#include <android/log.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

void xbox_InputSetMainPump(int on);
void xbox_InputSdlInit(void);
void xbox_InputSdlEvent(const SDL_Event *ev);
void punisher_controllers_hints(void);
void punisher_controllers_init(void);
void punisher_controllers_event(const SDL_Event *ev);
int  punisher_quit_held(void);       /* Start+Back held 2 s */
int  punisher_quit_test_poll(void);  /* host_quit.c: PUNISHER_QUIT_AFTER */
void punisher_quit_now(int code, const char *why, void (*save_caches)(void));

/* SDL_AndroidSendMessage command (SDL's user range starts at 0x8000);
 * PunisherActivity.COMMAND_QUIT is the same number. */
#define PUNISHER_ANDROID_QUIT 0x8001

static SDL_Window   *s_win;
static volatile int  s_visible = 1;
static int           s_refresh_hz = 60;
static Uint32        s_guest_done_event;
static int         (*s_guest_main)(void);
static int           s_guest_rc;

/* ── Hooks the Vulkan renderer looks up (weak there) ─────────────────── */

void *nv_window_sdl(void);
void *nv_window_sdl(void) { return s_win; }
int nv_window_visible(void);
int nv_window_visible(void) { return s_visible; }
int nv_window_refresh_hz(void);
int nv_window_refresh_hz(void) { return s_refresh_hz; }
void nv_window_wait_visible(void);
void nv_window_wait_visible(void)
{
    /* The surface is gone while the app is in the background: wait for it
     * rather than present into nothing. */
    while (!s_visible)
        SDL_Delay(50);
}

/* The Vulkan pipeline cache (nv2a_vulkan.c), written at the end of the next
 * frame. Quitting waits up to wait_ms for it, so the pipelines made since the
 * last 60 s save are there next time and are not built again mid-game. */
unsigned nv_vk_cache_save(void);
int nv_vk_cache_saved(unsigned ticket);
static void save_caches(Uint32 wait_ms)
{
    unsigned t = nv_vk_cache_save();
    Uint32 t0 = SDL_GetTicks();
    while (!nv_vk_cache_saved(t) && SDL_GetTicks() - t0 < wait_ms)
        SDL_Delay(5);
}

/* Quitting: the pipeline cache, then the activity closed first
 * (PunisherActivity.onUnhandledMessage), so the game leaves the screen and
 * the recents list instead of the system finding a dead process behind a
 * live task; the UI thread gets a moment to do it. */
static void quit_save_and_close(void)
{
    save_caches(1000);
    if (SDL_AndroidSendMessage(PUNISHER_ANDROID_QUIT, 0) == 0)
        SDL_Delay(300);
}

static int env_int(const char *name, int dflt)
{
    const char *v = getenv(name);
    return (v && *v) ? atoi(v) : dflt;
}
int nv_window_pref_msaa(void);
/* Default 4x MSAA at 720p on Android (with 16x AF) for maximum visual
 * quality at 60 FPS; users can select 1 or 2 via env.txt (PUNISHER_MSAA). */
int nv_window_pref_msaa(void) { return env_int("PUNISHER_MSAA", 4); }
int nv_window_pref_smaa(void);
int nv_window_pref_smaa(void) { return env_int("PUNISHER_SMAA", 0); }
int nv_window_pref_widescreen(void);
int nv_window_pref_widescreen(void) { return env_int("PUNISHER_WIDESCREEN", 0); }

/* ── Log: stderr and stdout to logcat, and to a file ─────────────────── */

static FILE *s_logfile;

static void *log_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[1024], line[1024];
    size_t used = 0;
    ssize_t n;

    while ((n = read(fd, buf, sizeof buf)) > 0) {
        if (s_logfile)
            fwrite(buf, 1, (size_t)n, s_logfile);
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n' || used == sizeof line - 1) {
                line[used] = 0;
                __android_log_write(ANDROID_LOG_INFO, "Punisher", line);
                used = 0;
            } else {
                line[used++] = buf[i];
            }
        }
    }
    return NULL;
}

static void log_start(const char *dir)
{
    int p[2];
    pthread_t th;
    char path[1024];

    snprintf(path, sizeof path, "%s/punisher.log", dir);
    s_logfile = fopen(path, "w");
    if (pipe(p) != 0)
        return;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    dup2(p[1], 1);
    dup2(p[1], 2);
    if (pthread_create(&th, NULL, log_thread, (void *)(intptr_t)p[0]) == 0)
        pthread_detach(th);
}

/* ── Paths ────────────────────────────────────────────────────────────── */

static void set_default_path(const char *name, const char *dir, const char *leaf)
{
    char v[1024];
    if (getenv(name))
        return;
    snprintf(v, sizeof v, "%s%s%s", dir, leaf ? "/" : "", leaf ? leaf : "");
    setenv(name, v, 0);
}

static const char *data_dir(void)
{
    const char *d = SDL_AndroidGetExternalStoragePath();
    if (!d)
        d = SDL_AndroidGetInternalStoragePath();
    return d ? d : ".";
}

/* env.txt in the data folder stands in for a shell's environment: one
 * NAME=value per line (# starts a comment), e.g. PUNISHER_RES=1080p or
 * RECOMP_MUTE=1. It is read before the defaults are set, so it wins. */
static void read_env_file(const char *dir)
{
    char path[1024], line[1024];
    FILE *f;

    snprintf(path, sizeof path, "%s/env.txt", dir);
    if (!(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof line, f)) {
        char *eq, *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
            *--end = 0;
        if (line[0] == '#' || !(eq = strchr(line, '=')) || eq == line)
            continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "[ANDROID] env.txt: %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

/* ── Guest thread ─────────────────────────────────────────────────────── */

static void *guest_thread(void *arg)
{
    SDL_Event ev;
    (void)arg;
    s_guest_rc = s_guest_main();
    memset(&ev, 0, sizeof ev);
    ev.type = s_guest_done_event;
    SDL_PushEvent(&ev);
    return NULL;
}

static int start_guest(void)
{
    pthread_attr_t attr;
    pthread_t th;
    int rc;

    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);   /* lifted code recurses natively */
    rc = pthread_create(&th, &attr, guest_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        return 0;
    pthread_detach(th);
    return 1;
}

static void note_refresh(void)
{
    SDL_DisplayMode m;
    int d = s_win ? SDL_GetWindowDisplayIndex(s_win) : 0;
    if (d >= 0 && SDL_GetCurrentDisplayMode(d, &m) == 0 && m.refresh_rate > 0)
        s_refresh_hz = m.refresh_rate;
}

/* ── Main loop ────────────────────────────────────────────────────────── */

/* Called from main() (main.c) once the environment defaults are set. On
 * Android the paths have to be known before that, so main.c calls
 * punisher_android_paths() first thing. */
void punisher_android_paths(void);
void punisher_android_paths(void)
{
    const char *dir = data_dir();
    char hdd[1024];

    mkdir(dir, 0755);
    log_start(dir);
    set_default_path("PUNISHER_GAME_DIR", dir, NULL);
    set_default_path("PUNISHER_ISO", dir, "punisher.iso");
    snprintf(hdd, sizeof hdd, "%s/hdd", dir);
    mkdir(hdd, 0755);
    set_default_path("PUNISHER_HDD_DIR", hdd, NULL);
    /* Create data/ with the app's own UID so adb-pushed overlay mods (e.g.
     * PT-BR tables.vpp) are always readable under Android FUSE storage. */
    snprintf(hdd, sizeof hdd, "%s/data", dir);
    mkdir(hdd, 0755);
    /* The renderer keeps its shader and pipeline caches under
     * <JSRF_SAVE_DIR>/shaders (the front-end's name for it). */
    set_default_path("JSRF_SAVE_DIR", dir, NULL);
    fprintf(stderr, "[ANDROID] data folder %s\n", dir);
    read_env_file(dir);
    /* Optional language switch (PUNISHER_LANG=en vs pt-br): swap data/ and
     * data.ptbr_off/ in O(1) so users can toggle PT-BR and English freely. */
    {
        const char *lang = getenv("PUNISHER_LANG");
        char d_on[1024], d_off[1024], vpp_on[1024], vpp_off[1024];
        struct stat st;
        snprintf(d_on, sizeof d_on, "%s/data", dir);
        snprintf(d_off, sizeof d_off, "%s/data.ptbr_off", dir);
        snprintf(vpp_on, sizeof vpp_on, "%s/tables.vpp", d_on);
        snprintf(vpp_off, sizeof vpp_off, "%s/tables.vpp", d_off);
        if (lang && (strcmp(lang, "en") == 0 || strcmp(lang, "EN") == 0)) {
            if (stat(vpp_on, &st) == 0 && stat(d_off, &st) != 0) {
                if (rename(d_on, d_off) == 0)
                    mkdir(d_on, 0755);
            }
            fprintf(stderr, "[ANDROID] language: English (original)\n");
        } else {
            if (stat(vpp_off, &st) == 0) {
                rmdir(d_on); /* remove empty placeholder if present */
                rename(d_off, d_on);
            }
            fprintf(stderr, "[ANDROID] language: %s\n",
                    stat(vpp_on, &st) == 0 ? "PT-BR" : "English (no PT-BR overlay installed)");
        }
    }
}

int punisher_host_window_main(int (*guest_main)(void));
int punisher_host_window_main(int (*guest_main)(void))
{
    int quit = 0, done = 0, w = 0, h = 0;
    static int s_entered;

    /* Once a process. SDL's activity runs SDL_main again when a new activity
     * starts in a process an earlier one left alive, and the game's memory,
     * threads and kernel state are still the first run's: it would show a
     * black screen. PunisherActivity starts a fresh process before that
     * happens; this is the backstop. */
    if (s_entered++) {
        fprintf(stderr, "[ANDROID] the game was started again in a process where it "
                "already ran: ending the process (start it again)\n");
        SDL_AndroidSendMessage(PUNISHER_ANDROID_QUIT, 0);
        SDL_Delay(300);
        _exit(0);
    }

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    /* The game keeps running while a controller's buttons are the only
     * input: do not let the screen dim under it. */
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
    /* Back button: Xbox BACK through the input layer, not "quit the app". */
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    /* The accelerometer is not a pad: keep it out of the controller list. */
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
    punisher_controllers_hints();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[WINDOW] SDL video unavailable (%s); running headless\n",
                SDL_GetError());
        return guest_main();
    }
    s_win = SDL_CreateWindow("The Punisher", SDL_WINDOWPOS_UNDEFINED,
                             SDL_WINDOWPOS_UNDEFINED, 0, 0,
                             SDL_WINDOW_FULLSCREEN | SDL_WINDOW_VULKAN |
                             SDL_WINDOW_ALLOW_HIGHDPI);
    if (!s_win) {
        fprintf(stderr, "[WINDOW] no window (%s); running headless\n", SDL_GetError());
        return guest_main();
    }
    SDL_Vulkan_GetDrawableSize(s_win, &w, &h);
    note_refresh();
    fprintf(stderr, "[WINDOW] Vulkan window %dx%d, %d Hz\n", w, h, s_refresh_hz);

    s_guest_done_event = SDL_RegisterEvents(1);
    s_guest_main = guest_main;
    xbox_InputSetMainPump(1);
    xbox_InputSdlInit();
    punisher_controllers_init();
    {
        extern void punisher_android_perf_start(void);
        punisher_android_perf_start();     /* big cores, ADPF */
    }
    if (!start_guest()) {
        fprintf(stderr, "[WINDOW] cannot start the guest thread\n");
        return 1;
    }

    while (!quit && !done) {
        SDL_Event ev;
        int test;
        if (punisher_quit_held()) {
            quit = 2;
            break;
        }
        /* The test hook (PUNISHER_QUIT_AFTER in env.txt): the Start+Back
         * hold, or the activity finished as the system finishes it -- that
         * comes back here as SDL_QUIT, from SDLActivity.onDestroy. */
        if ((test = punisher_quit_test_poll()) == 3) {
            quit = 2;
            break;
        } else if (test) {
            SDL_AndroidSendMessage(PUNISHER_ANDROID_QUIT, 0);
        }
        if (!SDL_WaitEventTimeout(&ev, 100))
            continue;
        do {
            xbox_InputSdlEvent(&ev);
            punisher_controllers_event(&ev);
            switch (ev.type) {
            case SDL_QUIT:
                quit = 1;
                break;
            case SDL_APP_WILLENTERBACKGROUND:
                /* Android may end the process from here without a word
                 * (swiped from recents, low memory): keep what was built. */
                save_caches(0);
                s_visible = 0;
                break;
            case SDL_APP_DIDENTERBACKGROUND:
                s_visible = 0;
                break;
            case SDL_APP_DIDENTERFOREGROUND:
                s_visible = 1;
                break;
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_SIZE_CHANGED
                        || ev.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED)
                    note_refresh();
                break;
            default:
                if (ev.type == s_guest_done_event)
                    done = 1;
                break;
            }
        } while (SDL_PollEvent(&ev));
    }
    /* Leaving ends the process: lifted code cannot be stopped mid-flight.
     * host_quit.c lets a save being written finish, and ends the process
     * outright if leaving hangs: a process left alive would be reused by the
     * next start (see s_entered). */
    punisher_quit_now(done ? s_guest_rc : 0,
                      done ? "the game returned" : quit == 2
                      ? "Start+Back held: quitting" : "the activity is closing: quitting",
                      quit ? quit_save_and_close : NULL);
    return 0;
}
