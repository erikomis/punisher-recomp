/*
 * The Punisher (Xbox, USA) - host entry point for the static recompilation.
 *
 * XBE facts (tools.xbe_parser, default.xbe from the retail disc):
 *   Title ID      0x54510018, built 2004-12-07, XDK 5849
 *   Base / image  0x00010000, 13.78 MB, 36 sections
 *   Entry point   0x001CAF64
 *   Kernel        152 imports, all routed by the toolkit's bridge
 *   Graphics      D3D8LTCG linked statically -> NV2A pushbuffers
 *
 * Threads (macOS, Android and Windows alike):
 *   process main thread   SDL window + event pump + presents
 *   "guest-main" pthread  host_main() below, then the recompiled entry point
 *
 * Environment:
 *   PUNISHER_GAME_DIR   folder holding the disc contents (default: game_files)
 *   PUNISHER_HDD_DIR    save/HDD folder (default: the toolkit's)
 *   PUNISHER_ISO        the disc image; its files are served under the game
 *                       folder without extracting (host files take priority)
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#if !defined(_WIN32)
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#endif
#if !defined(__APPLE__) && !defined(_WIN32)
#include <ucontext.h>   /* Darwin: <signal.h> already has ucontext_t */
#endif
#if defined(_WIN32)
#include <windows.h>
#define usleep(us) Sleep(((us) + 999) / 1000)
/* MinGW's CRT has _putenv_s; the POSIX names are not declared. */
static int setenv(const char *name, const char *value, int overwrite)
{
    if (!overwrite && getenv(name))
        return 0;
    return _putenv_s(name, value);
}
static int unsetenv(const char *name)
{
    return _putenv_s(name, "");
}
#endif

#include "kernel.h"
#include "xbox_memory_layout.h"
#include "video_player.h"   /* xbox_HostWindowMain */
#include "xiso_vfs.h"       /* disc files straight from the .iso */
#include "nv2a_backend.h"     /* nv2a_pb_set_semaphore_device */
#include "usb/ohci.h"        /* the emulated USB host (gamepad) */

#include <SDL.h>

#define PUNISHER_ENTRY_POINT  0x001CAF64u
#define PUNISHER_DEFAULT_DIR  "game_files"
#define PUNISHER_D3D_DEVICE_PTR 0x0032E928u  /* XDK D3D g_pDevice */
#define PUNISHER_D3D_BUSY_EVENT 0x1DCCu      /* device+: D3D's GPU-busy KEVENT */

#if !defined(RECOMP_REGS_BLOCK)   /* else xbox_memory_layout.h has them */
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
#endif
extern ptrdiff_t g_xbox_mem_offset;

extern void xbe_entry_point(void);
extern int  recomp_dispatch_init(void);
extern void xbox_path_init(const char *game_dir, const char *save_dir);
extern int  punisher_host_window_main(int (*guest_main)(void));

/* The emulated MCPX APU (xemu-derived). DirectSound drives it directly. */
typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);
extern MCPXAPUState *g_apu_state;

/* ── Crash report ─────────────────────────────────────────────────────── */
/* POSIX uses sigaction, an alternate signal stack and ucontext. On Windows
 * the trapped MMIO ranges (APU, AC'97, USB OHCI) are answered through a
 * vectored exception handler, like the toolkit's Win32 host template. */
#if defined(_WIN32)

static volatile int s_in_crash;

static LONG CALLBACK win32_veh_handler(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t fault =
            (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];

        /* Trapped hardware registers (APU, AC'97, USB OHCI): decode the
         * faulting instruction, emulate the access and resume. */
        if (xbox_VehMmioFault(ep))
            return EXCEPTION_CONTINUE_EXECUTION;

        if (!__atomic_exchange_n(&s_in_crash, 1, __ATOMIC_SEQ_CST)) {
            fprintf(stderr,
                    "\n[CRASH] access violation at RIP=0x%llX, "
                    "fault addr=0x%llX (guest VA 0x%08X, %s)\n",
                    (unsigned long long)ep->ContextRecord->Rip,
                    (unsigned long long)fault,
                    (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset),
                    ep->ExceptionRecord->ExceptionInformation[0] ?
                        "write" : "read");
            fprintf(stderr,
                    "  guest regs: eax=%08X ecx=%08X edx=%08X ebx=%08X\n"
                    "              esi=%08X edi=%08X esp=%08X\n",
                    g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi, g_esp);
            fflush(stderr);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void install_crash_handler(void)
{
    AddVectoredExceptionHandler(1, win32_veh_handler);
}

#else

static volatile int s_in_crash;

static void crash_handler(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;

    static __thread int reporting;

    /* Trapped hardware registers (APU, AC'97, USB OHCI) resume the thread --
     * also while another thread is writing its crash report below. (They
     * used to be refused then, and the first such trap on any other thread,
     * a few per audio frame, ended the process with _exit before the report
     * had got past its first line: the crash never said where it was.) */
    if (xbox_PosixMmioFault(ucv, fault))
        return;

    if (reporting)                      /* the report itself faulted */
        _exit(128 + sig);
    if (__atomic_exchange_n(&s_in_crash, 1, __ATOMIC_SEQ_CST))
        for (;;) pause();               /* a second thread: let the first finish */
    reporting = 1;

    fprintf(stderr, "\n[CRASH] signal %d at host addr %p (guest VA 0x%08X)\n",
            sig, (void *)fault,
            (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset));
    {
        void *pc = NULL;
        Dl_info di;
#if defined(__APPLE__) && defined(__aarch64__)
        pc = (void *)((ucontext_t *)ucv)->uc_mcontext->__ss.__pc;
#elif defined(__ANDROID__) && defined(__aarch64__)
        pc = (void *)((ucontext_t *)ucv)->uc_mcontext.pc;
#endif
        if (pc && dladdr(pc, &di) && di.dli_sname)
            fprintf(stderr, "  in %s+0x%lX\n", di.dli_sname,
                    (unsigned long)((uintptr_t)pc - (uintptr_t)di.dli_saddr));
    }
    fprintf(stderr, "  guest regs: eax=%08X ecx=%08X edx=%08X ebx=%08X\n",
            g_eax, g_ecx, g_edx, g_ebx);
    fprintf(stderr, "              esi=%08X edi=%08X esp=%08X\n",
            g_esi, g_edi, g_esp);

    if (g_xbox_mem_offset && g_esp) {
        const uint32_t *sp =
            (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        int shown = 0;
        fprintf(stderr, "  guest stack (likely return addresses):\n");
        for (int i = 0; i < 256 && shown < 24; i++) {
            uint32_t v = sp[i];
            if (v >= 0x00012000u && v < 0x00338640u) {   /* code sections */
                fprintf(stderr, "    [esp+%-4d] 0x%08X\n", i * 4, v);
                shown++;
            }
        }
    }
    fflush(stderr);

    signal(sig, SIG_DFL);
    raise(sig);
}

#if defined(__ANDROID__) && defined(__aarch64__)
#include <sys/syscall.h>
/*
 * The hardware registers the title touches (APU, AC'97, USB) are trapped:
 * every access is a SIGSEGV that is decoded and emulated, a few thousand a
 * second in a cutscene full of voices. On Android the process's SIGSEGV
 * belongs to ART's signal chain, which handles each one -- signal masks set
 * and put back, its own fault manager asked first -- before it gets to the
 * handler above: a fifth of the title's thread in the opening cutscene.
 *
 * So the kernel's action for SIGSEGV becomes this, set with the raw system
 * call underneath the chain (sigaction would only be recorded by it). A
 * trapped register is answered here; any other fault goes to the action the
 * chain had installed, exactly as the kernel would have called it, so ART's
 * own faults and the crash report above are unchanged.
 * PUNISHER_FAST_SEGV=0 leaves the chain in front.
 */
struct punisher_ksigaction {
    void (*handler)(int, siginfo_t *, void *);
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
};
static struct punisher_ksigaction s_chain_segv;

static void fast_segv(int sig, siginfo_t *si, void *ucv)
{
    void (*h)(int, siginfo_t *, void *) = s_chain_segv.handler;
    if (xbox_PosixMmioFault(ucv, (uintptr_t)si->si_addr))
        return;
    if ((uintptr_t)h == (uintptr_t)SIG_DFL || (uintptr_t)h == (uintptr_t)SIG_IGN) {
        signal(sig, SIG_DFL);           /* returning re-faults and dies by it */
        return;
    }
    if (s_chain_segv.flags & SA_SIGINFO) h(sig, si, ucv);
    else ((void (*)(int))(void *)h)(sig);
}

static void install_fast_segv(void)
{
    struct punisher_ksigaction ksa;
    const char *v = getenv("PUNISHER_FAST_SEGV");
    if (v && *v == '0') return;
    memset(&ksa, 0, sizeof ksa);
    ksa.handler = fast_segv;
    ksa.flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    if (syscall(__NR_rt_sigaction, SIGSEGV, &ksa, &s_chain_segv, sizeof(uint64_t)) != 0) {
        fprintf(stderr, "  [BOOT] fast SIGSEGV path not installed\n");
        return;
    }
    fprintf(stderr, "  [BOOT] trapped registers answered ahead of ART's signal chain "
            "(PUNISHER_FAST_SEGV=0: off)\n");
}
#endif

static void install_crash_handler(void)
{
    static uint8_t altstack[256 * 1024];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };
    struct sigaction sa;

    sigaltstack(&ss, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
#if defined(__ANDROID__) && defined(__aarch64__)
    install_fast_segv();
#endif
}

#endif /* _WIN32 / POSIX */

/* ── Boot ─────────────────────────────────────────────────────────────── */

static int load_file(const char *path, void **out, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *data;

    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = size > 0 ? malloc((size_t)size) : NULL;
    if (!data || fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return 0;
    }
    fclose(f);
    *out = data;
    *out_size = (size_t)size;
    return 1;
}

#if !defined(_WIN32)
/* load_file for a file that is only in the mounted disc image. */
static int load_iso_file(const char *path, void **out, size_t *out_size)
{
    struct stat st;
    void *data;
    size_t got = 0;
    int fd;

    if (!xiso_vfs_mounted() || (fd = xiso_open(path, O_RDONLY)) < 0)
        return 0;
    if (xiso_fstat(fd, &st) != 0 || st.st_size <= 0
            || !(data = malloc((size_t)st.st_size))) {
        xiso_forget_fd(fd); close(fd);
        return 0;
    }
    while (got < (size_t)st.st_size) {
        ssize_t n = xiso_read(fd, (char *)data + got, (size_t)st.st_size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    xiso_forget_fd(fd); close(fd);
    if (got != (size_t)st.st_size) { free(data); return 0; }
    *out = data;
    *out_size = got;
    return 1;
}
#endif

/* ── Pushbuffer kick watchdog ─────────────────────────────────────────────
 *
 * D3D inserts some fences without kicking the pushbuffer (InsertFence's
 * "no kickoff" flag, sub_003229A0) and leaves the kick to a later call. When
 * the level loads, D3D_BlockOnTime (sub_00322C90) then waits for one of those
 * fences: it sees the fence close to the GPU's position and spins on the
 * semaphore (loc_00322DC0). On the console something else kicks in that
 * window; here nothing does, and the game hangs with GET == PUT, the
 * semaphore behind the fence counter, and D3D's write pointer past PUT.
 *
 * This watchdog does that kick. It writes PUT = D3D's write pointer only when
 * all of these hold for a few milliseconds:
 *   - the GPU is idle (GET == PUT),
 *   - D3D's write pointer is past PUT and inside its pushbuffer,
 *   - a fence older than the newest one has not been reached.
 * D3D moves its write pointer only after it has written a whole command, so
 * PUT never lands in the middle of one. PUNISHER_KICK_WATCHDOG=0 turns it off. */
#include <pthread.h>


/* The watchdog also ends two other waits that nothing else would, each seen
 * only with the GPU idle (GET == PUT) and nothing moving for a while:
 *
 *   - Everything submitted has run, yet the semaphore (or the kick latch at
 *     PGRAPH 0x400B10 that D3D compares it with) is behind the newest fence.
 *     The walk dropped the commands that carried the release -- it snaps to
 *     PUT when it loses its place (nv2a_pb_scan.c) -- and D3D_BlockOnTime
 *     spins on that word for good. The fence is reached by definition (GET ==
 *     PUT == write pointer), so the watchdog writes it.
 *   - A thread asleep on the busy event with every fence reached (below).
 *
 * And it reports: when D3D's pushbuffer state has not changed for three
 * seconds it prints the state once, so a freeze names itself in the log. */
static void *kick_watchdog(void *arg)
{
    uint8_t *mem = (uint8_t *)g_xbox_mem_offset;
    uint32_t last_wp = 0, last_put = 0, kicks = 0, wakes = 0, fixes = 0;
    uint32_t seen_wp = 0, seen_put = 0, seen_get = 0, seen_cnt = 0, seen_sem = 0;
    int stable = 0, idle = 0, lost = 0, quiet = 0, reports = 0;

    (void)arg;
    for (;;) {
        uint32_t dev, regs, wp, put, get, lo, hi, sem_va, sem, cnt, pgraph, latch;
        volatile uint32_t *put_reg, *latch_reg;
        int waited;

        usleep(4000);
        dev = *(volatile uint32_t *)(mem + PUNISHER_D3D_DEVICE_PTR);
        if (!dev)
            continue;
        regs = *(volatile uint32_t *)(mem + dev + 0x1C20);
        if (regs != 0xFD800000u)        /* D3D's no-GPU mode: not ours to kick */
            continue;
        wp = *(volatile uint32_t *)(mem + dev + 0x00);
        lo = *(volatile uint32_t *)(mem + dev + 0x24);
        hi = *(volatile uint32_t *)(mem + dev + 0x28);
        cnt = *(volatile uint32_t *)(mem + dev + 0x2C);
        sem_va = *(volatile uint32_t *)(mem + dev + 0x30);
        pgraph = *(volatile uint32_t *)(mem + dev + 0x934);   /* NV2A register base */
        if (!sem_va || pgraph != 0xFD000000u)
            continue;
        sem = *(volatile uint32_t *)(mem + sem_va);
        put_reg = (volatile uint32_t *)(mem + regs + 0x40);
        latch_reg = (volatile uint32_t *)(mem + pgraph + 0x400B10);
        put = *put_reg;
        get = *(volatile uint32_t *)(mem + regs + 0x44);
        latch = *latch_reg;
        waited = xbox_KeGuestEventWaited(dev + PUNISHER_D3D_BUSY_EVENT);

        /* The freeze report. Three seconds without any change is a freeze or
         * a long load; the line costs nothing in the second case. */
        if (wp == seen_wp && put == seen_put && get == seen_get &&
            cnt == seen_cnt && sem == seen_sem) {
            if (++quiet == 750 && reports++ < 6)
            {
                /* Whether the title sits in D3D's fence wait (recomp_manual.c):
                 * "not in BlockOnTime" with an idle, consistent pushbuffer
                 * means the freeze is somewhere other than D3D. */
                extern volatile uint32_t g_d3d_block_depth, g_d3d_block_fence;
                char where[48];
                if (g_d3d_block_depth)
                    snprintf(where, sizeof where, "in BlockOnTime(fence %X)",
                             g_d3d_block_fence);
                else
                    snprintf(where, sizeof where, "not in BlockOnTime");
                fprintf(stderr, "[KICK] watchdog: no pushbuffer activity for 3 s: "
                        "wp %08X PUT %08X GET %08X fence %X sem %X latch %08X "
                        "busy-event state %u waited %d, title %s\n", wp, put, get,
                        cnt - 2, sem, latch,
                        *(volatile uint32_t *)(mem + dev + PUNISHER_D3D_BUSY_EVENT + 4),
                        waited, where);
            }
        } else {
            seen_wp = wp; seen_put = put; seen_get = get;
            seen_cnt = cnt; seen_sem = sem;
            quiet = 0;
        }

        /* Everything kicked has run and every fence is reached, yet a thread
         * still sleeps on the busy event: the NO_OPERATION 5 it waits for was
         * patched in where the executor had already been. Wake it after a
         * while of idling (the title pushes a frame every 16 ms when alive). */
        if (get == put && (wp & 0x0FFFFFFFu) == put && sem == cnt - 2 && waited) {
            if (++idle == 13) {
                xbox_KeSetGuestEvent(dev + PUNISHER_D3D_BUSY_EVENT);
                if (wakes++ < 8)
                    fprintf(stderr, "[KICK] watchdog: GPU idle, busy event woken\n");
                idle = 0;
            }
        } else {
            idle = 0;
        }

        /* Everything submitted has run, but the newest fence's release (or
         * its latch) never arrived: write them, as the dropped commands would
         * have. 20 ms of this state is not a transient -- D3D raises the fence
         * counter only after it has moved its write pointer. */
        if (get == put && (wp & 0x0FFFFFFFu) == put &&
            (sem != cnt - 2 || ((latch ^ (sem << 2)) & 0x7Cu))) {
            if (++lost >= 5) {
                *(volatile uint32_t *)(mem + sem_va) = cnt - 2;
                *latch_reg = (latch & ~0x7Cu) | (((cnt - 2) << 2) & 0x7Cu);
                if (fixes++ < 16)
                    fprintf(stderr, "[KICK] watchdog: GPU idle at PUT %08X but fence %X "
                            "not released (sem %X, latch %08X): released\n",
                            put, cnt - 2, sem, latch);
                lost = 0;
            }
        } else {
            lost = 0;
        }

        if (get != put || (wp & 0x0FFFFFFFu) == put || wp < lo || wp >= hi ||
            (int32_t)(cnt - 2 - sem) <= 0) {
            stable = 0;
            continue;
        }
        if (wp != last_wp || put != last_put) {
            last_wp = wp;
            last_put = put;
            stable = 0;
            continue;
        }
        if (++stable < 2)
            continue;
        stable = 0;
        /* Only if PUT is still what the checks above saw. A plain store here
         * could land after a KickOff the title made in between and take PUT
         * BACK to the older write pointer: D3D would believe its commands
         * kicked while the GPU stops short of them (and, had the walk already
         * passed the new PUT, it would run a whole lap of stale ring to get
         * "back" to the old one). */
        if (!__atomic_compare_exchange_n((uint32_t *)put_reg, &put, wp & 0x0FFFFFFFu,
                                         0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            continue;
        if (kicks++ < 8)
            fprintf(stderr, "[KICK] watchdog: PUT %08X -> %08X (sem %X, fence %X)\n",
                    put, wp & 0x0FFFFFFFu, sem, cnt - 2);
    }
    return NULL;
}

/* D3D's busy event (device+0x1DCC). When the GPU is far behind a fence, D3D
 * patches NO_OPERATION 5 into the fence's slots and sleeps on this event; on
 * the console its GPU interrupt handler sets it when the GPU traps that
 * method. The pushbuffer executor calls this in the handler's place. */
static uint32_t d3d_busy_event(void)
{
    uint32_t dev = *(volatile uint32_t *)((uint8_t *)g_xbox_mem_offset +
                                          PUNISHER_D3D_DEVICE_PTR);
    return dev ? dev + PUNISHER_D3D_BUSY_EVENT : 0;
}

/* XDK D3D's recorded pushbuffers. D3D runs one by jumping into it, and the
 * recording ends in a JUMP that has to name this use's return address. Just
 * before the jump it pushes NO_OPERATION with value arg << 5 | code, which on
 * the console traps to its GPU interrupt handler (sub_003287E0) while the GPU
 * waits; codes 12, 13 and 14 end in sub_00321950, which writes the tail's
 * JUMP and copies the recording's fixups in. Unhandled, each tail kept the
 * return of an older use, so the walk replayed stale commands: the level's
 * frame never reached the screen. The executor calls this at the point in
 * the stream where the GPU would trap, so the patch lands before the walk
 * reaches the jump. (Same routine as UC2's, uc2-recomp recomp_manual.c.) */
#define D3D_FIXUPS_PENDING 0x0032C4D0u   /* counter codes 12 and 13 decrement */
#define D3D_FIXUP_TABLE    0x0032C6E4u   /* code 13's records, 20 bytes each */

static uint32_t g_rd(uint32_t va)
{
    return *(const volatile uint32_t *)((const uint8_t *)g_xbox_mem_offset + va);
}

static void g_wr(uint32_t va, uint32_t v)
{
    *(volatile uint32_t *)((uint8_t *)g_xbox_mem_offset + va) = v;
}

/* A guest address the fixups may touch: RAM or the contiguous window. */
static int g_ok(uint32_t va)
{
    return (va >= 0x00010000u && va < 0x04000000u) ||
           (va >= 0x80000000u && va < 0x84000000u);
}

static void d3d_apply_fixups(uint32_t rec)
{
    int guard = 0;

    do {
        uint32_t head, next, tail;

        if (!g_ok(rec) || !g_ok(rec + 0x10) || guard++ > 4096)
            return;
        head = g_rd(rec);
        tail = g_rd(rec + 8);
        if (g_ok(tail))
            g_wr(tail, (head & 0x0FFFFFFFu) + 1);          /* JUMP to the return */
        if (head & 0x20000000u) {
            uint32_t base = g_rd(rec + 0x10), q = g_rd(rec + 0xC), size;
            int n = 0;

            while (g_ok(q) && (size = g_rd(q)) != 0xFFFFFFFFu && n++ < 65536) {
                uint32_t dst = g_rd(q + 4) + base;
                if (size > 0x100000u || !g_ok(dst) || !g_ok(dst + size - 1))
                    break;
                memcpy((uint8_t *)g_xbox_mem_offset + dst,
                       (const uint8_t *)g_xbox_mem_offset + q + 8, size);
                q += 8 + size;
            }
        }
        next = g_rd(rec + 4);
        g_wr(rec + 4, 0xFFFFFFFFu);
        if (head & 0x80000000u)
            g_wr(rec, head & 0xBFFFFFFFu);
        rec = next;
    } while (rec + 1 > 1);                                  /* neither 0 nor -1 */
}

void nv2a_pb_software_method(uint32_t subch, uint32_t method, uint32_t param)
{
    static unsigned seen[32];
    uint32_t arg = param >> 5, code = param & 0x1F, ev;

    (void)subch; (void)method;
    switch (code) {
    case 5:                                   /* the fence wait's busy event */
        if ((ev = d3d_busy_event()) && xbox_KeSetGuestEvent(ev) && seen[5] < 4)
            fprintf(stderr, "[D3D] software method 5: busy event %08X set\n", ev);
        break;
    case 12:
        g_wr(D3D_FIXUPS_PENDING, g_rd(D3D_FIXUPS_PENDING) - 1);
        d3d_apply_fixups(arg | 0x80000000u);
        break;
    case 13:
        g_wr(D3D_FIXUPS_PENDING, g_rd(D3D_FIXUPS_PENDING) - 1);
        d3d_apply_fixups(arg * 20u + D3D_FIXUP_TABLE);
        break;
    case 14:
        d3d_apply_fixups(arg | 0x80000000u);
        break;
    default:
        if (!seen[code])
            fprintf(stderr, "[D3D] software method code %u first seen (value 0x%08X)\n",
                    code, param);
        break;
    }
    seen[code]++;
}

static void start_kick_watchdog(void)
{
    const char *e = getenv("PUNISHER_KICK_WATCHDOG");
    pthread_t t;

    if (e && !atoi(e))
        return;
    if (pthread_create(&t, NULL, kick_watchdog, NULL) == 0)
        pthread_detach(t);
}

static int host_main(void)
{
    const char *game_dir = getenv("PUNISHER_GAME_DIR");
    const char *hdd_dir = getenv("PUNISHER_HDD_DIR");
    char xbe_path[1024];
    void *xbe = NULL;
    size_t xbe_size = 0;

    if (!game_dir || !*game_dir)
        game_dir = PUNISHER_DEFAULT_DIR;
    if (hdd_dir && !*hdd_dir)
        hdd_dir = NULL;

    install_crash_handler();

#if !defined(_WIN32)
    /* The toolkit's XISO VFS is POSIX-only. On Windows the disc is extracted
     * into PUNISHER_GAME_DIR beforehand (see docs/WINDOWS_NOTES.md). Mounted
     * before default.xbe is read, so the image alone is enough: a phone that
     * has only punisher.iso in the app's folder used to quit at once. */
    {
        const char *iso = getenv("PUNISHER_ISO");
        struct stat ist;
        if (iso && *iso && stat(iso, &ist) == 0 && !xiso_vfs_mount(iso, game_dir))
            fprintf(stderr, "[BOOT] PUNISHER_ISO set but %s could not be mounted\n", iso);
    }
#endif
    snprintf(xbe_path, sizeof(xbe_path), "%s/default.xbe", game_dir);
    if (!load_file(xbe_path, &xbe, &xbe_size)
#if !defined(_WIN32)
        && !load_iso_file(xbe_path, &xbe, &xbe_size)
#endif
        ) {
        fprintf(stderr, "[FATAL] cannot read %s (set PUNISHER_GAME_DIR)\n",
                xbe_path);
#if defined(__ANDROID__)
        {
            char msg[1400];
            snprintf(msg, sizeof msg,
                     "The game files were not found.\n\n"
                     "Copy your own disc image of The Punisher (USA), renamed "
                     "punisher.iso, into this folder:\n%s\n\n"
                     "Os arquivos do jogo nao foram encontrados. Copie a sua "
                     "imagem do disco, com o nome punisher.iso, para a pasta acima.",
                     game_dir);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "The Punisher", msg, NULL);
        }
#endif
        return 1;
    }
    printf("[BOOT] XBE loaded: %zu bytes from %s\n", xbe_size, xbe_path);

    if (!xbox_MemoryLayoutInit(xbe, xbe_size)) {
        fprintf(stderr, "[FATAL] could not map the Xbox memory layout\n");
        free(xbe);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    printf("[BOOT] guest memory at offset 0x%llX\n",
           (unsigned long long)g_xbox_mem_offset);

    /* XDK D3D's fence wait (D3D_BlockOnTime, sub_00322C90) spins until the
     * GPU semaphore at *(device+0x30) reaches the fence written at
     * device+0x2C. The device pointer lives at 0x0032E928 in the D3D
     * section. Let the NV2A thread keep the "consumed" word in step. */
    /* The fence D3D waits on is the GPU semaphore at *(device+0x30). The
     * pushbuffer executor writes the title's own semaphore releases there as
     * it reaches them, so D3D sees real progress -- and does not reuse a
     * vertex buffer the GPU has not read yet. (The mirror, which writes
     * "everything submitted is done" at once, let D3D overwrite the menu
     * text's vertices before they were drawn: PUNISHER_FENCE_MIRROR=1.) */
    if (getenv("PUNISHER_FENCE_MIRROR") && atoi(getenv("PUNISHER_FENCE_MIRROR")))
        xbox_Nv2aMirrorFence(PUNISHER_D3D_DEVICE_PTR, 0x2C, 0x30);
    else
        nv2a_pb_set_semaphore_device(PUNISHER_D3D_DEVICE_PTR, 0x30);
    start_kick_watchdog();

    if (getenv("RECOMP_AC97_READY")) {
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n",
                g_apu_state ? "up" : "FAILED to initialise");
    }

    /* The pad: XInput is linked into the image and drives the MCPX OHCI
     * controllers itself, so a controller (or the keyboard) only reaches
     * the game through the emulated USB host and its gamepad. */
    xbox_OhciInit();

    xbox_kernel_init();
    xbox_path_init(game_dir, hdd_dir);
    xbox_kernel_bridge_init();
    g_esp = XBOX_STACK_TOP;

    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable; "
                        "indirect calls use the binary search\n");
    xbox_WatchdogStart();

    printf("[BOOT] entering the game at 0x%08X, esp=0x%08X\n",
           PUNISHER_ENTRY_POINT, g_esp);
    fflush(stdout);

    xbe_entry_point();

    printf("[BOOT] the game returned\n");
    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    free(xbe);
    return 0;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#if defined(__ANDROID__)
    /* The data folder, the log and the paths, before anything reads them. */
    {
        extern void punisher_android_paths(void);
        punisher_android_paths();
    }
#elif defined(_WIN32)
    /* %APPDATA%\punisher-recomp, env.txt and the log, before anything reads
     * them. The host owns the Vulkan window from here on. */
    {
        extern void punisher_win32_paths(void);
        punisher_win32_paths();
    }
#endif
    printf("=== The Punisher (Xbox) - static recompilation ===\n");

    /* The SDL presenter must not fall back to OpenGL. */
#if defined(__APPLE__)
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "metal");
#elif defined(__ANDROID__) || defined(_WIN32)
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "vulkan");
#endif
    /* The title writes pushbuffers; walk them. The DMA walk, not the segment
     * scan: D3D jumps out of its ring to side buffers mid-segment, and the
     * segment scan ends a segment at the first such JUMP, dropping the rest
     * -- fences included, which froze the game loading a mission. */
    setenv("RECOMP_PB_EXEC", "1", 0);
    setenv("RECOMP_PB_WALK", "dma", 0);
    /* Give freed memory back. Without it the toolkit keeps every contiguous
     * block the title ever frees: the menus' textures and frame buffers stay
     * taken, the 64 MB window runs out loading a mission, and the level's
     * 2.4 MB frame buffers are refused -- D3D then built the frame at
     * physical 0 and the level showed black. */
    setenv("RECOMP_HEAP_RECLAIM", "1", 0);
    /* What this title needs to run, each overridable from the environment:
     * the APU (DirectSound crashes without it), a 60 Hz vblank, title
     * kernel events and the guest lock. And contiguous memory kept off the
     * image's physical pages, as the console's kernel does: this XBE's .data
     * runs to 14 MB, DirectSound points voices at sound buffers inside it,
     * and with a framebuffer handed out at the same physical numbers the APU
     * played the framebuffer -- full-scale noise over every movie. */
    setenv("RECOMP_AC97_READY", "1", 0);
    setenv("RECOMP_VBLANK", "paced", 0);
    setenv("RECOMP_TITLE_KEVENTS", "1", 0);
    setenv("RECOMP_GUEST_LOCK", "1", 0);
    /* The one-CPU DISPATCH gate. XAPI raises to DISPATCH_LEVEL around its
     * USB request queues to keep its own DPC out, and without the gate the
     * DPC runs on the timer thread beside that code: a rumble request
     * (XInputSetState) was lost between the two, its status stayed
     * ERROR_IO_PENDING and the title, which spins on that status when the
     * pause menu opens, hung there. */
    setenv("RECOMP_DISPATCH_GATE", "1", 0);
    setenv("RECOMP_CONTIG_AVOID_IMAGE", "1", 0);
    setenv("RECOMP_USB", "1", 0);          /* emulated USB host ...        */
    setenv("RECOMP_USB_PADS", "1", 0);     /* ... with one pad on port 0   */
    setenv("RECOMP_KEYBOARD", "1", 0);     /* keyboard merged onto that pad */
    /* [PATH]/[FILE]/[READ] print one line per translated path, open and
     * read: a level streaming its packs wrote ~1 MB/min of log. Failed
     * opens still print. Set RECOMP_FILE_TRACE=1 for the full trace. */
    setenv("RECOMP_FILE_TRACE", "0", 0);
    /* PUNISHER_WIDESCREEN=0/1, the name the hosts and env.txt use, is the
     * front-end's RECOMP_WIDESCREEN (which wins when both are set). Without
     * this only RECOMP_WIDESCREEN was read, outside the launcher's script. */
    {
        const char *w = getenv("PUNISHER_WIDESCREEN");
        if (w && *w)
            setenv("RECOMP_WIDESCREEN", w, 0);
    }

    /* PUNISHER_RES: internal resolution, by the height it reaches at least
     * -- 480p, 720p, 1080p, 1440p, 4k (2160p), or a plain multiplier "x3".
     * The title draws 640x480; the GPU renders it at a whole multiple of
     * that (RECOMP_GL_SCALE), so 1080p is x3 (1920x1440) and 4k is x5
     * (3200x2400). Default 1080p on the Mac, 720p elsewhere. */
    if (!getenv("RECOMP_GL_SCALE")) {
        const char *r = getenv("PUNISHER_RES");
        long lines, scale;
        char buf[8];
#if defined(__APPLE__) || defined(_WIN32)
        if (!r) r = "1080p";
#else
        if (!r) r = "720p";
#endif
        if (r[0] == 'x' || r[0] == 'X') scale = strtol(r + 1, NULL, 10);
        else {
            lines = (r[0] == '4' && (r[1] == 'k' || r[1] == 'K')) ? 2160
                  : (r[0] == '8' && (r[1] == 'k' || r[1] == 'K')) ? 4320
                  : strtol(r, NULL, 10);
            scale = (lines + 479) / 480;
        }
        if (scale < 1) scale = 1;
        if (scale > 8) scale = 8;
        snprintf(buf, sizeof buf, "%ld", scale);
        setenv("RECOMP_GL_SCALE", buf, 1);
        printf("[VIDEO] internal resolution %ldx%ld (PUNISHER_RES=%s)\n",
               640 * scale, 480 * scale, r);
    }
#if defined(__APPLE__) || defined(__ANDROID__) || defined(_WIN32)
    /* The GPU front-end (src/nv2a_gl) draws with Metal (Mac) or Vulkan
     * (Android, Windows) into our window.
     * RECOMP_GL=0 falls back to the toolkit's CPU rasteriser + SDL window. */
    {
        const char *gl = getenv("RECOMP_GL");
        if (!gl || strcmp(gl, "0") != 0) {
            extern int punisher_host_window_main(int (*)(void));
            setenv("RECOMP_GL", "1", 1);
            return punisher_host_window_main(host_main);
        }
        unsetenv("RECOMP_GL");
    }
#endif
#if defined(_WIN32)
    /* No POSIX host loop in the toolkit: the SDL/Vulkan host owns the main
     * thread either way (the CPU rasteriser's GDI window is opened by the
     * toolkit itself if RECOMP_FB_WINDOW is set). */
    setenv("RECOMP_FB_WINDOW", "1", 0);
    return punisher_host_window_main(host_main);
#else
    setenv("RECOMP_FB_WINDOW", "1", 0);
    return xbox_HostWindowMain(host_main);
#endif
}
