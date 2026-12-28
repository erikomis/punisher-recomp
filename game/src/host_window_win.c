/*
 * The Windows host: SDL for the window, events and game controllers, and a
 * Vulkan surface that the Vulkan renderer (src/nv2a_vulkan) presents into from
 * its own thread. No SDL renderer and no OpenGL: SDL only owns the window.
 * It mirrors host_android.c / host_window_mac.m, which do the same with an
 * Android surface and a CAMetalLayer.
 *
 *   process main thread   this file: the window and the one event loop
 *   "guest-main" pthread  the boot sequence and the recompiled game
 *
 * Where things are. Everything lives under %APPDATA%\punisher-recomp:
 *   game_files\   the extracted disc (default.xbe and its data files)
 *   hdd\          saves (PUNISHER_HDD_DIR)
 *   shaders\      the renderer's shader and pipeline caches
 *   env.txt       optional NAME=value lines, as a shell's environment
 *   punisher.log  this run's log (stdout and stderr are redirected to it)
 * Any of these can be overridden from the environment before main() runs:
 * PUNISHER_DATA_DIR moves the whole folder and PUNISHER_LOG the log, which
 * is how punisher.sh (RecompLauncher) puts them in the launcher's data folder.
 *
 * The toolkit's xiso_vfs (disc files straight from an .iso) is POSIX-only,
 * so on Windows the disc contents have to be extracted into game_files\.
 * scripts/extract_xbe.py writes the XBE there from your own disc.
 */
#include <windows.h>   /* MultiByteToWideChar for UTF-8 paths; lean+no min/max */
#include <mmsystem.h>  /* timeBeginPeriod(1) for 1 ms Windows frame pacing */

#include <SDL.h>
#include <SDL_vulkan.h>
#include <SDL_syswm.h>    /* the HWND, for the quit test hook */
#include "keyboard_sdl.h"   /* SDL key/mouse events into the toolkit key table */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <direct.h>
#include <io.h>

/* From the toolkit's input library. Declared here rather than included: its
 * headers use the Win32 vocabulary, which is fine here, but keeping the list
 * short makes it clear what the host needs. */
void punisher_controllers_hints(void);
void punisher_controllers_init(void);
void punisher_controllers_event(const SDL_Event *ev);
int  punisher_quit_held(void);       /* Start+Back held 2 s */
void punisher_mouse_init(SDL_Window *win);            /* host_mouse.c */
void punisher_mouse_event(const SDL_Event *ev);
void punisher_mouse_fullscreen_changed(int fullscreen);
int  punisher_quit_test_poll(void);  /* host_quit.c: PUNISHER_QUIT_AFTER */
void punisher_quit_now(int code, const char *why, void (*save_caches)(void));
void punisher_instance_check(void);

static SDL_Window  *s_win;
static volatile int s_visible = 1;
static int          s_refresh_hz = 60;
static Uint32       s_guest_done_event;
static int        (*s_guest_main)(void);
static int          s_guest_rc;
static char         s_data[1024];

/* ── Hooks the Vulkan renderer looks up (weak there) ─────────────────── */

void *nv_window_sdl(void);
void *nv_window_sdl(void) { return s_win; }
int nv_window_visible(void);
int nv_window_visible(void) { return s_visible; }
int nv_window_refresh_hz(void);
int nv_window_refresh_hz(void) { return s_refresh_hz; }
void nv_window_wait_visible(void);
void nv_window_wait_visible(void) { }   /* no Android-style surface loss */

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
static void save_caches_on_quit(void)
{
    save_caches(1000);
}

/* Anti-aliasing and picture preferences, from the environment:
 * PUNISHER_MSAA (samples, default 2 -- 4x at 1080p/4K doubles VRAM bandwidth),
 * PUNISHER_SMAA (0/1, default 0), PUNISHER_WIDESCREEN (0/1, default 0). */
static int env_int(const char *name, int dflt)
{
    const char *v = getenv(name);
    return (v && *v) ? atoi(v) : dflt;
}
int nv_window_pref_msaa(void);
int nv_window_pref_msaa(void) { return env_int("PUNISHER_MSAA", 4); }
int nv_window_pref_smaa(void);
int nv_window_pref_smaa(void) { return env_int("PUNISHER_SMAA", 0); }
int nv_window_pref_widescreen(void);
int nv_window_pref_widescreen(void) { return env_int("PUNISHER_WIDESCREEN", 0); }

/* ── Environment and logging ──────────────────────────────────────────── */

/* MinGW has setenv(), but the CRT function is available on every Windows
 * toolchain and updates the environment that getenv and nv2a_gl's _environ
 * read. */
static void env_set(const char *name, const char *value, int force)
{
    if (!force && getenv(name))
        return;
    _putenv_s(name, value);
}

static void env_default_path(const char *name, const char *dir, const char *leaf)
{
    char v[1024];
    if (getenv(name))
        return;
    if (leaf)
        snprintf(v, sizeof v, "%s\\%s", dir, leaf);
    else
        snprintf(v, sizeof v, "%s", dir);
    env_set(name, v, 0);
}

static FILE *win_fopen(const char *path, const char *mode)
{
    wchar_t wp[2048], wm[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 2048))
        return NULL;
    if (!MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8))
        return NULL;
    return _wfopen(wp, wm);
}

/* An environment variable in UTF-8, as win_fopen and the shader cache take
 * paths: getenv gives the ANSI code page, which can't hold every name. */
static const char *env_utf8(const char *name, char *buf, size_t size)
{
    wchar_t wn[64], wv[1024];
    DWORD n;
    if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 64))
        return NULL;
    n = GetEnvironmentVariableW(wn, wv, 1024);
    if (!n || n >= 1024)
        return NULL;
    if (!WideCharToMultiByte(CP_UTF8, 0, wv, -1, buf, (int)size, NULL, NULL))
        return NULL;
    return buf;
}

static FILE *s_logfile;

static void log_start(const char *dir)
{
    char path[1024], buf[1024];
    const char *log = env_utf8("PUNISHER_LOG", buf, sizeof buf);
    if (log && *log)
        snprintf(path, sizeof path, "%s", log);
    else
        snprintf(path, sizeof path, "%s\\punisher.log", dir);
    s_logfile = win_fopen(path, "w");
    if (!s_logfile)
        return;
    setvbuf(s_logfile, NULL, _IONBF, 0);
    /* The game, the toolkit and the renderer all write to stderr. Keep the
     * console too, for a run from a terminal. */
    _dup2(_fileno(s_logfile), 1);
    _dup2(_fileno(s_logfile), 2);
}

/* env.txt in the data folder stands in for a shell's environment: one
 * NAME=value per line (# starts a comment). Read before the defaults are
 * set, so it wins. */
static void read_env_file(const char *dir)
{
    char path[1024], line[1024];
    FILE *f;

    snprintf(path, sizeof path, "%s\\env.txt", dir);
    if (!(f = win_fopen(path, "r")))
        return;
    while (fgets(line, sizeof line, f)) {
        char *eq, *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
            *--end = 0;
        if (line[0] == '#' || !(eq = strchr(line, '=')) || eq == line)
            continue;
        *eq = 0;
        env_set(line, eq + 1, 1);
        fprintf(stderr, "[WIN32] env.txt: %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

/* ── Paths ────────────────────────────────────────────────────────────── */

void punisher_win32_paths(void);
void punisher_win32_paths(void)
{
    char buf[1024];
    const char *own = env_utf8("PUNISHER_DATA_DIR", buf, sizeof buf);
    char *pref = (own && *own) ? NULL : SDL_GetPrefPath(NULL, "punisher-recomp");
    char hdd[1024], shaders[1024];
    size_t n;

    /* No organisation folder, as on the Mac (~/Library/Application Support/
     * punisher-recomp): SDL returns %APPDATA%\punisher-recomp\ in UTF-8, which is what the
     * renderer's UTF-8 shader cache paths expect. Drop the trailing slash. */
    if (own && *own) {
        snprintf(s_data, sizeof s_data, "%s", own);
    } else if (pref) {
        snprintf(s_data, sizeof s_data, "%s", pref);
        SDL_free(pref);
    } else
        snprintf(s_data, sizeof s_data, "punisher-recomp-data");
    n = strlen(s_data);
    while (n > 3 && (s_data[n - 1] == '\\' || s_data[n - 1] == '/'))
        s_data[--n] = 0;
    _mkdir(s_data);
    log_start(s_data);

    env_default_path("PUNISHER_GAME_DIR", s_data, "game_files");
    snprintf(hdd, sizeof hdd, "%s\\hdd", s_data);
    _mkdir(hdd);
    env_default_path("PUNISHER_HDD_DIR", hdd, NULL);
    /* The renderer keeps its shader and pipeline caches under
     * <JSRF_SAVE_DIR>/shaders (the front-end's name for it). */
    snprintf(shaders, sizeof shaders, "%s\\shaders", s_data);
    _mkdir(shaders);
    env_default_path("JSRF_SAVE_DIR", s_data, NULL);
    fprintf(stderr, "[WIN32] data folder %s\n", s_data);
    read_env_file(s_data);
}

/* ── Guest thread ─────────────────────────────────────────────────────── */

static void *guest_thread(void *arg)
{
    SDL_Event ev;
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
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

static void end_timer_period(void)
{
    timeEndPeriod(1);
}

int punisher_host_window_main(int (*guest_main)(void));
int punisher_host_window_main(int (*guest_main)(void))
{
    const char *e;
    int scale = 2, quit = 0, done = 0, w = 0, h = 0, ww, wh;
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;

    /* 1 ms Win32 scheduler timer granularity so 60 FPS waits do not jitter
     * on the default 15.6 ms system clock. */
    if (timeBeginPeriod(1) == TIMERR_NOERROR)
        atexit(end_timer_period);

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "0");
    if (getenv("RECOMP_HEADLESS") && *getenv("RECOMP_HEADLESS") != '0')
        return guest_main();

    /* Another copy still running: a game is shown and this one leaves; one
     * stuck while closing (an older version's exit) is ended (host_quit.c). */
    punisher_instance_check();

    e = getenv("PUNISHER_WINDOW_SCALE");
    if (e && atoi(e) >= 1 && atoi(e) <= 8)
        scale = atoi(e);
    if ((e = getenv("RECOMP_FULLSCREEN")) && *e && *e != '0')
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    /* The window opens in the picture's shape: 4:3, or 16:9 when the
     * widescreen picture is on (main.c turns PUNISHER_WIDESCREEN into this). */
    wh = 480 * scale;
    ww = 640 * scale;
    if ((e = getenv("RECOMP_WIDESCREEN")) && *e && *e != '0')
        ww = wh * 16 / 9;

    punisher_controllers_hints();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[WINDOW] SDL video unavailable (%s); running headless\n",
                SDL_GetError());
        return guest_main();
    }
    s_win = SDL_CreateWindow("The Punisher", SDL_WINDOWPOS_CENTERED,
                             SDL_WINDOWPOS_CENTERED, ww, wh, flags);
    if (!s_win) {
        fprintf(stderr, "[WINDOW] no Vulkan window (%s); running headless\n", SDL_GetError());
        return guest_main();
    }
    {
        extern void punisher_set_window_icon(SDL_Window *win);   /* host_icon.c */
        punisher_set_window_icon(s_win);
    }
    SDL_Vulkan_GetDrawableSize(s_win, &w, &h);
    note_refresh();
    fprintf(stderr, "[WINDOW] Vulkan window %dx%d (drawable %dx%d, %d Hz)\n",
            ww, wh, w, h, s_refresh_hz);

    s_guest_done_event = SDL_RegisterEvents(1);
    s_guest_main = guest_main;
    /* The toolkit's Windows input backend reads XInput directly, so there is
     * no SDL main-thread pump flag to set; keyboard_sdl.c's event handler
     * still feeds the shared key table from our SDL events. */
    xbox_InputSdlInit();
    punisher_controllers_init();
    punisher_mouse_init(s_win);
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
        /* The test hook quits the ways a player does: WM_CLOSE (the close
         * button, Alt+F4) or the Start+Back hold. */
        if ((test = punisher_quit_test_poll()) == 3) {
            quit = 2;
            break;
        } else if (test) {
            SDL_SysWMinfo wm;
            SDL_VERSION(&wm.version);
            if (SDL_GetWindowWMInfo(s_win, &wm) && wm.subsystem == SDL_SYSWM_WINDOWS)
                PostMessageW(wm.info.win.window, WM_CLOSE, 0, 0);
        }
        if (!SDL_WaitEventTimeout(&ev, 100))
            continue;
        do {
            xbox_InputSdlEvent(&ev);
            punisher_mouse_event(&ev);
            punisher_controllers_event(&ev);
            if (ev.type == SDL_QUIT)
                quit = 1;
            else if (ev.type == s_guest_done_event)
                done = 1;
            else if (ev.type == SDL_WINDOWEVENT) {
                switch (ev.window.event) {
                case SDL_WINDOWEVENT_SIZE_CHANGED:
                case SDL_WINDOWEVENT_RESIZED:
                case SDL_WINDOWEVENT_DISPLAY_CHANGED:
                    SDL_Vulkan_GetDrawableSize(s_win, &w, &h);
                    note_refresh();
                    break;
                case SDL_WINDOWEVENT_MINIMIZED:
                case SDL_WINDOWEVENT_HIDDEN:
                    s_visible = 0;
                    break;
                case SDL_WINDOWEVENT_RESTORED:
                case SDL_WINDOWEVENT_SHOWN:
                case SDL_WINDOWEVENT_EXPOSED:
                    s_visible = 1;
                    break;
                default:
                    break;
                }
            } else if (ev.type == SDL_KEYDOWN && ev.key.keysym.sym == SDLK_RETURN
                       && (ev.key.keysym.mod & KMOD_ALT)) {
                Uint32 fs = SDL_GetWindowFlags(s_win) & SDL_WINDOW_FULLSCREEN_DESKTOP;
                SDL_SetWindowFullscreen(s_win, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                punisher_mouse_fullscreen_changed(!fs);
            }
        } while (SDL_PollEvent(&ev));
    }
    /* Closing the window ends the process: lifted code cannot be stopped
     * mid-flight. Not exit(): ExitProcess can hang in a DLL's detach code
     * and leave the process behind (host_quit.c). */
    punisher_quit_now(done ? s_guest_rc : 0,
                      done ? "the game returned" : quit == 2
                      ? "Start+Back held: quitting" : "the window was closed: quitting",
                      quit ? save_caches_on_quit : NULL);
    return 0;
}
