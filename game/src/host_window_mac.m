/*
 * The Mac window: SDL for the window, events and game controllers, and a
 * CAMetalLayer that the Metal renderer (src/nv2a_metal) presents into from
 * its own thread. No SDL renderer and no OpenGL: SDL only owns the NSWindow.
 *
 *   process main thread   this file: the window and the one event loop
 *   "guest-main" pthread  the boot sequence and the recompiled game
 *
 * The renderer finds the layer through the weak nv_window_* hooks it
 * declares (nv_window_metal_layer and friends), defined here.
 *
 * Knobs: PUNISHER_WINDOW_SCALE (window size as a multiple of 640x480,
 * default 2), RECOMP_FULLSCREEN=1, RECOMP_PRESENT_VSYNC=0.
 */
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <AppKit/AppKit.h>

#include <SDL.h>
#include <SDL_metal.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

/* From the toolkit's input library. Declared here rather than included: its
 * headers bring the Win32 vocabulary, whose BOOL collides with Objective-C's. */
void xbox_InputSetMainPump(int on);
void xbox_InputSdlInit(void);
void xbox_InputSdlEvent(const SDL_Event *ev);
void punisher_controllers_hints(void);
void punisher_controllers_init(void);
void punisher_controllers_event(const SDL_Event *ev);
int  punisher_quit_held(void);       /* Start+Back held 2 s */
void punisher_mouse_init(SDL_Window *win);            /* host_mouse.c */
void punisher_mouse_event(const SDL_Event *ev);
void punisher_mouse_fullscreen_changed(int fullscreen);
int  punisher_quit_test_poll(void);  /* host_quit.c: PUNISHER_QUIT_AFTER */
void punisher_quit_now(int code, const char *why, void (*save_caches)(void));

static SDL_Window   *s_win;
static CAMetalLayer *s_layer;
static volatile int  s_visible = 1;
static int           s_refresh_hz = 60;
static Uint32        s_guest_done_event;
static int         (*s_guest_main)(void);
static int           s_guest_rc;

/* ── Hooks the Metal renderer looks up (weak there) ──────────────────── */

void *nv_window_metal_layer(void);
void *nv_window_metal_layer(void) { return (__bridge void *)s_layer; }
int nv_window_visible(void);
int nv_window_visible(void) { return s_visible; }
int nv_window_refresh_hz(void);
int nv_window_refresh_hz(void) { return s_refresh_hz; }
void nv_window_wait_visible(void);
void nv_window_wait_visible(void) { }

/* Anti-aliasing and picture preferences, from the environment:
 * PUNISHER_MSAA (samples, default 4), PUNISHER_SMAA (0/1, default 0),
 * PUNISHER_WIDESCREEN (0/1, default 0). RECOMP_GL_MSAA / RECOMP_GL_SMAA
 * still override these. */
static int env_int(const char *name, int dflt)
{
    const char *v = getenv(name);
    return (v && *v) ? atoi(v) : dflt;
}
int nv_window_pref_msaa(void);
/* Default 4x MSAA on Mac (with 16x AF) for maximum visual quality;
 * users can lower via PUNISHER_MSAA=2 or 1. */
int nv_window_pref_msaa(void) { return env_int("PUNISHER_MSAA", 4); }
int nv_window_pref_smaa(void);
int nv_window_pref_smaa(void) { return env_int("PUNISHER_SMAA", 0); }
int nv_window_pref_widescreen(void);
int nv_window_pref_widescreen(void) { return env_int("PUNISHER_WIDESCREEN", 0); }

/* ── Layer ────────────────────────────────────────────────────────────── */

static void layer_fit(void)
{
    int w = 0, h = 0;
    if (!s_layer || !s_win)
        return;
    SDL_Metal_GetDrawableSize(s_win, &w, &h);
    if (w > 0 && h > 0) {
        CGSize sz = CGSizeMake(w, h);
        if (!CGSizeEqualToSize(s_layer.drawableSize, sz))
            s_layer.drawableSize = sz;
    }
}

static void note_refresh(void)
{
    SDL_DisplayMode m;
    int d = SDL_GetWindowDisplayIndex(s_win);
    if (d >= 0 && SDL_GetCurrentDisplayMode(d, &m) == 0 && m.refresh_rate > 0)
        s_refresh_hz = m.refresh_rate;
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
    struct rlimit rl;
    size_t stack = 64u << 20;          /* lifted code recurses natively */
    qos_class_t qos;
    int rel, rc;

    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY
            && rl.rlim_cur > stack)
        stack = (size_t)rl.rlim_cur;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    /* Keep the guest on the performance cores, like the thread it leaves. */
    if (pthread_get_qos_class_np(pthread_self(), &qos, &rel) == 0
            && qos != QOS_CLASS_UNSPECIFIED)
        pthread_attr_set_qos_class_np(&attr, qos, rel);
    else
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
    rc = pthread_create(&th, &attr, guest_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        return 0;
    pthread_detach(th);
    return 1;
}

/* ── Main loop ────────────────────────────────────────────────────────── */

int punisher_host_window_main(int (*guest_main)(void));
int punisher_host_window_main(int (*guest_main)(void))
{
    const char *e;
    int scale = 2, quit = 0, done = 0;
    Uint32 flags = SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI;
    SDL_MetalView view;

    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (getenv("RECOMP_HEADLESS") && *getenv("RECOMP_HEADLESS") != '0')
        return guest_main();

    e = getenv("PUNISHER_WINDOW_SCALE");
    if (e && atoi(e) >= 1 && atoi(e) <= 8)
        scale = atoi(e);
    if ((e = getenv("RECOMP_FULLSCREEN")) && *e && *e != '0')
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    punisher_controllers_hints();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "[WINDOW] SDL video unavailable (%s); running headless\n",
                SDL_GetError());
        return guest_main();
    }
    s_win = SDL_CreateWindow("The Punisher", SDL_WINDOWPOS_CENTERED,
                             SDL_WINDOWPOS_CENTERED, 640 * scale, 480 * scale, flags);
    {
        extern void punisher_set_window_icon(SDL_Window *win);   /* host_icon.c */
        punisher_set_window_icon(s_win);
    }
    view = s_win ? SDL_Metal_CreateView(s_win) : NULL;
    s_layer = view ? (__bridge CAMetalLayer *)SDL_Metal_GetLayer(view) : nil;
    if (!s_layer) {
        fprintf(stderr, "[WINDOW] no Metal layer (%s); running headless\n", SDL_GetError());
        if (s_win)
            SDL_DestroyWindow(s_win);
        return guest_main();
    }
    s_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    s_layer.framebufferOnly = YES;
    e = getenv("RECOMP_PRESENT_VSYNC");
    s_layer.displaySyncEnabled = (e && e[0] == '0') ? NO : YES;
    {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        s_layer.colorspace = cs;
        CGColorSpaceRelease(cs);
    }
    layer_fit();
    note_refresh();
    fprintf(stderr, "[WINDOW] Metal window %dx%d (drawable %.0fx%.0f, %d Hz)\n",
            640 * scale, 480 * scale, s_layer.drawableSize.width,
            s_layer.drawableSize.height, s_refresh_hz);

    s_guest_done_event = SDL_RegisterEvents(1);
    s_guest_main = guest_main;
    xbox_InputSetMainPump(1);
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
        /* The test hook quits the ways a player does: the window's close
         * button, Cmd+Q, or the Start+Back hold. */
        if ((test = punisher_quit_test_poll()) == 3) {
            quit = 2;
            break;
        } else if (test == 1) {
            NSWindow *w = NSApp.keyWindow ?: NSApp.windows.firstObject;
            [w performClose:nil];
        } else if (test == 2) {
            [NSApp terminate:nil];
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
                    layer_fit();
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
                layer_fit();
                punisher_mouse_fullscreen_changed(!fs);
            }
        } while (SDL_PollEvent(&ev));
    }
    /* Closing the window ends the process: lifted code cannot be stopped
     * mid-flight. host_quit.c lets a save being written finish first. */
    punisher_quit_now(done ? s_guest_rc : 0,
                      done ? "the game returned" : quit == 2
                      ? "Start+Back held: quitting" : "the window was closed: quitting", NULL);
    return 0;
}
