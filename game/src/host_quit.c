/*
 * host_quit.c -- how every host ends the process, shared by the Mac, Windows
 * and Android windows, and the test hook that quits through that same path.
 *
 *   punisher_instance_check()  Windows: before the window opens. Another copy
 *                              of the game that is still running is shown and
 *                              this one leaves (exit code 44, "already
 *                              running"); one stuck while closing is ended.
 *   punisher_quit_test_poll()  each turn of a host's event loop (the test
 *                              hook below): what to do, if anything.
 *   punisher_quit_now()        the end: never returns.
 *
 * Why. The lifted code cannot be stopped mid-flight, so quitting has always
 * been exit() with the game still running on its own thread. On Windows
 * exit() ends in ExitProcess, which first kills every other thread wherever
 * it is -- the renderer inside the graphics driver, the audio thread inside
 * XAudio2 -- and then runs each DLL's detach code; one that waits on a lock a
 * killed thread held never returns. The window stays as a hung ghost, or the
 * process lingers with no window at all, holding the save files and the
 * audio device, and the next start is refused ("already running") or finds
 * its files taken. So on Windows the process now ends with TerminateProcess
 * after what has to be kept is kept, and everywhere a watchdog ends it
 * outright if quitting takes more than a few seconds.
 *
 * What is kept: the host's caches (the callback: the Vulkan pipeline cache),
 * the title's own writes -- quitting waits up to 2 s for a quiet moment on
 * the emulated hard disk (xbox_FileWriteIdle), so a save or a utility-drive
 * cache file being written is not cut off half-way -- and the log, which is
 * unbuffered. The toolkit's exit report (the missing-file summary) runs here,
 * since TerminateProcess skips atexit.
 *
 * Test hook: PUNISHER_QUIT_AFTER=<seconds> quits that long after the window
 * opened, through the path a player uses. PUNISHER_QUIT_HOW says which:
 * "window" (default: the window is closed the way the system closes it --
 * WM_CLOSE on Windows, performClose: on the Mac), "cmdq" (the Mac's Cmd+Q:
 * NSApp terminate:), or "chord" (Start+Back held, as host_controllers.c
 * reports it).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <SDL.h>
#if defined(_WIN32)
#include <windows.h>
#include <tlhelp32.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

uint32_t xbox_FileWriteIdle(uint32_t *running);     /* toolkit kernel_file.c */
void recomp_exit_hook_run(const char *why);          /* toolkit platform/ */

#define QUIT_SETTLE_MAX_MS   2000   /* longest wait for the title's writes */
#define QUIT_QUIET_MS         300   /* this long without a write is "quiet" */
#define QUIT_WATCHDOG_MS     6000   /* then the process ends regardless */

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    usleep(ms * 1000u);
#endif
}

static void hard_end(int code)
{
    fflush(NULL);
#if defined(_WIN32)
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#endif
    _exit(code);
}

/* ── Watchdog ─────────────────────────────────────────────────────────── */

static int s_quit_code;

static void watchdog_fire(void)
{
    fprintf(stderr, "[QUIT] still here %d s after quitting: ending the process now\n",
            QUIT_WATCHDOG_MS / 1000);
    hard_end(s_quit_code);
}

#if defined(_WIN32)
static DWORD WINAPI watchdog_main(LPVOID arg)
{
    (void)arg;
    Sleep(QUIT_WATCHDOG_MS);
    watchdog_fire();
    return 0;
}
static void watchdog_start(void)
{
    HANDLE t = CreateThread(NULL, 64 * 1024, watchdog_main, NULL, 0, NULL);
    if (t)
        CloseHandle(t);
}
#else
static void *watchdog_main(void *arg)
{
    (void)arg;
    sleep_ms(QUIT_WATCHDOG_MS);
    watchdog_fire();
    return NULL;
}
static void watchdog_start(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, watchdog_main, NULL) == 0)
        pthread_detach(t);
}
#endif

/* ── The end ──────────────────────────────────────────────────────────── */

#if defined(_WIN32)
/* Seen by a copy started while this one is closing (punisher_instance_check):
 * it waits for this one instead of taking it for a running game. */
static void announce_quitting(void)
{
    wchar_t name[64];
    _snwprintf(name, 64, L"Local\\punisher-recomp-quitting-%lu",
             (unsigned long)GetCurrentProcessId());
    CreateEventW(NULL, TRUE, TRUE, name);     /* kept until the process ends */
}
#endif

void punisher_quit_now(int code, const char *why, void (*save_caches)(void));
void punisher_quit_now(int code, const char *why, void (*save_caches)(void))
{
    static volatile int once;
    uint32_t idle, running = 0, waited = 0;

    if (__atomic_exchange_n(&once, 1, __ATOMIC_SEQ_CST))
        for (;;) sleep_ms(1000);          /* the first caller ends it */
    s_quit_code = code;
    watchdog_start();
#if defined(_WIN32)
    announce_quitting();
#endif
    fprintf(stderr, "[QUIT] %s\n", why ? why : "quitting");

    if (save_caches)
        save_caches();

    /* The title keeps running until the process ends: let a write in
     * progress finish. */
    for (;;) {
        idle = xbox_FileWriteIdle(&running);
        if ((!running && idle >= QUIT_QUIET_MS) || waited >= QUIT_SETTLE_MAX_MS)
            break;
        sleep_ms(20);
        waited += 20;
    }
    if (waited >= QUIT_SETTLE_MAX_MS)
        fprintf(stderr, "[QUIT] the game was still writing to its hard disk after "
                "%u ms (%u call(s) under way): leaving anyway\n", waited, running);
    else if (waited)
        fprintf(stderr, "[QUIT] waited %u ms for the game's hard disk writes to finish\n",
                waited);

    recomp_exit_hook_run("window");       /* the toolkit's exit report */
    fprintf(stderr, "[QUIT] the process ends (code %d)\n", code);
    fflush(NULL);
#if defined(_WIN32)
    /* Not exit(): see the top of this file. */
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    _exit(code);
#else
    /* exit() as before, so atexit reports still run; the watchdog ends the
     * process if anything in it hangs. */
    exit(code);
#endif
}

/* ── Test hook ────────────────────────────────────────────────────────── */

int punisher_quit_test_poll(void);
int punisher_quit_test_poll(void)
{
    static int state;                     /* 0 unread, 1 armed, 2 off, 3 fired */
    static Uint32 due;
    static int how;                       /* 1 window, 2 cmdq, 3 chord */
    if (state == 0) {
        const char *a = getenv("PUNISHER_QUIT_AFTER");
        const char *h = getenv("PUNISHER_QUIT_HOW");
        double s = a && *a ? atof(a) : 0.0;
        state = 2;
        if (s > 0.0) {
            due = SDL_GetTicks() + (Uint32)(s * 1000.0);
            how = h && !strcmp(h, "chord") ? 3 : h && !strcmp(h, "cmdq") ? 2 : 1;
            state = 1;
            fprintf(stderr, "[QUIT] test: quitting in %.0f s (%s)\n", s,
                    how == 3 ? "Start+Back" : how == 2 ? "Cmd+Q" : "closing the window");
        }
    }
    if (state != 1 || (Sint32)(SDL_GetTicks() - due) < 0)
        return 0;
    state = 3;
    fprintf(stderr, "[QUIT] test: %s now\n",
            how == 3 ? "Start+Back held" : how == 2 ? "Cmd+Q" : "closing the window");
    return how;   /* the host acts: 1 close its window, 2 Cmd+Q, 3 quit now */
}

/* ── One copy at a time (Windows) ─────────────────────────────────────── */

#if defined(_WIN32)
typedef struct { DWORD pid; HWND win; } find_win;

static BOOL CALLBACK find_win_cb(HWND w, LPARAM lp)
{
    find_win *f = (find_win *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == f->pid && IsWindowVisible(w) && !GetWindow(w, GW_OWNER)) {
        f->win = w;
        return FALSE;
    }
    return TRUE;
}

static int is_quitting(DWORD pid)
{
    wchar_t name[64];
    HANDLE e;
    _snwprintf(name, 64, L"Local\\punisher-recomp-quitting-%lu", (unsigned long)pid);
    e = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (e)
        CloseHandle(e);
    return e != NULL;
}

void punisher_instance_check(void);
void punisher_instance_check(void)
{
    wchar_t self[MAX_PATH], *base;
    PROCESSENTRY32W pe;
    HANDLE snap;
    DWORD me = GetCurrentProcessId();
    int others = 0;

    /* By the program's name rather than a named mutex alone: a copy of an
     * older version, which made none, is the one most likely to be stuck. */
    if (!GetModuleFileNameW(NULL, self, MAX_PATH))
        return;
    base = wcsrchr(self, L'\\');
    base = base ? base + 1 : self;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    pe.dwSize = sizeof pe;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        HANDLE p;
        find_win f;
        int quitting, hung;
        if (pe.th32ProcessID == me || _wcsicmp(pe.szExeFile, base) != 0)
            continue;
        p = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
                        FALSE, pe.th32ProcessID);
        if (!p)
            continue;
        others++;
        f.pid = pe.th32ProcessID;
        f.win = NULL;
        EnumWindows(find_win_cb, (LPARAM)&f);
        quitting = is_quitting(f.pid);
        hung = f.win && !SendMessageTimeoutW(f.win, WM_NULL, 0, 0,
                                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, NULL);
        if (!quitting && !hung) {
            /* A game that is really running: show it, and leave this one. */
            fprintf(stderr, "[WIN32] The Punisher is already running (pid %lu): "
                    "this copy leaves\n", (unsigned long)f.pid);
            if (f.win) {
                ShowWindow(f.win, SW_RESTORE);
                SetForegroundWindow(f.win);
            }
            MessageBoxW(NULL,
                L"The Punisher is already running.\n\n"
                L"O The Punisher j\u00e1 est\u00e1 aberto.",
                L"The Punisher", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
            CloseHandle(p);
            CloseHandle(snap);
            fflush(NULL);
            TerminateProcess(GetCurrentProcess(), 44);
        }
        /* Closing (this version says so) or hung (an older one stuck in
         * ExitProcess): give it a moment, then end it. */
        fprintf(stderr, "[WIN32] an earlier copy of the game (pid %lu) is %s: "
                "waiting for it\n", (unsigned long)f.pid,
                quitting ? "still closing" : "not responding");
        if (WaitForSingleObject(p, 5000) == WAIT_TIMEOUT) {
            fprintf(stderr, "[WIN32] it did not end by itself: ending it\n");
            TerminateProcess(p, 1);
            if (WaitForSingleObject(p, 5000) == WAIT_TIMEOUT)
                fprintf(stderr, "[WIN32] pid %lu could not be ended: its files may "
                        "still be in use\n", (unsigned long)f.pid);
        } else {
            fprintf(stderr, "[WIN32] it has ended\n");
        }
        CloseHandle(p);
    }
    CloseHandle(snap);
    if (!others)
        fprintf(stderr, "[WIN32] no other copy of the game is running\n");
}
#else
void punisher_instance_check(void);
void punisher_instance_check(void) { }
#endif
