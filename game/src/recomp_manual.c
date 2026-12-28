/**
 * Manual function overrides and ICALL diagnostics
 *
 * This file provides:
 *   - recomp_lookup_manual()  : intercept specific Xbox VAs with hand-written code
 *   - recomp_icall_fail_log() : log when an indirect call target can't be resolved
 *   - ICALL trace ring buffer  : globals used by the RECOMP_ICALL macro
 *
 * The recomp pipeline generates an auto-dispatch table (recomp_lookup) that
 * resolves most function addresses. recomp_lookup_manual() is called FIRST,
 * giving you a chance to override any function with a custom implementation.
 *
 * Common reasons to add manual overrides:
 *   - Trace a function to understand call flow (wrap the generated version)
 *   - Fix a function the lifter translated incorrectly
 *   - Stub out a function that crashes (return early, set eax to a safe value)
 *   - Redirect a function to a native implementation (e.g., skip CRT init)
 *   - Intercept D3D/audio calls for custom rendering or sound
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>   /* ptrdiff_t */

/* ── ICALL trace ring buffer ───────────────────────────────── */

/*
 * These globals are written by the RECOMP_ICALL macro (defined in
 * recomp_types.h) every time an indirect call is dispatched. When a
 * crash occurs, the VEH handler or recomp_icall_fail_log() can dump
 * the last 16 call targets to help you trace what happened.
 *
 * The runtime owns them: xbox_kernel defines all three in
 * src/kernel/xbox_memory_layout.c, and recomp_types.h declares them extern.
 * Declare, do not define -- a definition here as well is a duplicate symbol,
 * and a project copied from this template failed to link on all three:
 *
 *   xbox_memory_layout.obj : error LNK2005: g_icall_count already defined
 *                            in recomp_manual.obj
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

typedef void (*recomp_func_t)(void);

/* ── Register state (defined in xbox_memory_layout.c) ──────── */

/* Thread-local, as everywhere: recomp_types.h (or recomp_regs.h with
 * RECOMP_REGS_BLOCK) declares it for any override that needs it. */
extern ptrdiff_t g_xbox_mem_offset;

/* ── Manual function overrides ─────────────────────────────── */

/*
 * Return a function pointer to override the given Xbox VA, or NULL
 * to fall through to the auto-generated dispatch table.
 *
 * This is called on every indirect call (RECOMP_ICALL) and every
 * direct call through the dispatch table, so keep it fast. A chain
 * of if-statements on uint32_t compiles to a simple comparison
 * sequence; for large override tables, consider a sorted array
 * with binary search.
 *
 * Examples of common override patterns:
 *
 *   // Trace wrapper: log entry/exit around the generated function
 *   extern void sub_00012345(void);
 *   static void traced_sub_00012345(void) {
 *       fprintf(stderr, "[TRACE] sub_00012345 entered, eax=0x%08X\n", g_eax);
 *       sub_00012345();
 *       fprintf(stderr, "[TRACE] sub_00012345 returned, eax=0x%08X\n", g_eax);
 *   }
 *
 *   // Stub: skip a function entirely (return 0 in eax)
 *   static void stub_00067890(void) {
 *       g_eax = 0;
 *   }
 *
 *   // Fix: replace a broken lifted function with correct C
 *   static void fixed_sub_000ABCDE(void) {
 *       // Read arguments from stack/registers per calling convention
 *       uint32_t arg1 = g_ecx;
 *       uint32_t arg2 = MEM32(g_esp + 4);
 *       // ... correct implementation ...
 *       g_eax = result;
 *   }
 */
/* ── D3D's waits for the GPU, done on the host ───────────────────────────────
 *
 * Two of XDK D3D's waits are spins, and a profile of gameplay had the title's
 * main thread in them for nine samples in ten -- a whole core burning (heat
 * and throttling on a phone) with the guest CPU lock held, so no other title
 * thread ran meanwhile:
 *
 *   sub_00323100  the flush before a kick: sets bit 16 of PFB 0x100410 and
 *                 spins until the GPU clears it. Nothing here needs flushing
 *                 (the pushbuffer is plain memory the executor reads), and
 *                 the bit was only cleared when the executor's thread next
 *                 polled -- up to a whole frame later while it presented.
 *   sub_00322C90  D3D_BlockOnTime, the wait for a fence: spins on the
 *                 semaphore at *(device+0x30), or patches a software method
 *                 into the pushbuffer and sleeps on the busy event.
 *
 * So the flush is a memory barrier, and the fence wait happens here first:
 * asleep on a condition variable the executor signals at every semaphore
 * release (nv2a_pb_fence_written), with the guest CPU given up as a kernel
 * wait gives it up. D3D's own wait then runs, finds the fence reached and
 * returns at once. A wake-up cannot be lost for long: each sleep is 1 ms at
 * most. If the GPU runs out of work with the fence still ahead, this returns
 * and D3D waits as it always did -- the kick watchdog's rescues (main.c)
 * cover that case as before.
 *
 * D3D leaves some fences unkicked (InsertFence's "no kickoff" flag) and on
 * the console something else kicks before the wait ends; here the wait kicks
 * through D3D's own KickOff first, on the title's thread, where the watchdog
 * used to push PUT from outside after 4 ms.
 *
 * The generated bodies are sub_X_gen: tools.recomp emits them under that name
 * for every sub_X this file defines (--exclude-manual game/src/recomp_manual.c).
 * PUNISHER_HOST_FENCE_WAIT=0 runs the title's own spins.
 * (The design is JSRF-Unleashed's xbox_nv2a_fence_wait, MIT.) */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "recomp_types.h"

extern void sub_00322C90_gen(void);     /* D3D_BlockOnTime(fence, flags), ret 8 */
extern void sub_00323100_gen(void);     /* the PFB flush */
extern void sub_003229A0(void);         /* InsertFence(flags), ret 4 */
extern void sub_00322F50(void);         /* KickOff, device in edx */
extern int  xbox_GuestCpuRelease(int kind, uint32_t where);
extern void xbox_GuestCpuAcquire(void);
extern void xbox_GuestCpuBlocked(void);

#define D3D_DEVICE_PTR 0x0032E928u

static pthread_mutex_t s_fence_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_fence_cv = PTHREAD_COND_INITIALIZER;
static int s_fence_waiting;
static unsigned long s_fence_waits, s_fence_left, s_fence_kicks;
static uint64_t s_fence_wait_ns, s_fence_win_t0;
static unsigned long s_fence_win_waits;

/* PUNISHER_FENCE_CALLERS=1: the wait time of each ten seconds split by who
 * asked -- the return address into D3D and the first code address above it
 * on the stack (the title's caller of that D3D call) -- for finding which
 * frame step stands waiting for the GPU. */
static struct { uint32_t ret, up; unsigned long n; uint64_t ns; } s_fwc[24];
static int fence_callers_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("PUNISHER_FENCE_CALLERS"); on = e && *e == '1'; }
    return on;
}
static void fence_caller_note(uint32_t ret, uint32_t up, uint64_t ns)
{
    int i, slot = -1;
    for (i = 0; i < 24; i++) {
        if (s_fwc[i].n && s_fwc[i].ret == ret && s_fwc[i].up == up) { slot = i; break; }
        if (!s_fwc[i].n && slot < 0) slot = i;
    }
    if (slot < 0) return;
    s_fwc[slot].ret = ret; s_fwc[slot].up = up; s_fwc[slot].n++; s_fwc[slot].ns += ns;
}
static void fence_callers_report(double secs)
{
    int i, j;
    for (i = 0; i < 24; i++) {            /* most time first */
        int best = i;
        for (j = i + 1; j < 24; j++) if (s_fwc[j].ns > s_fwc[best].ns) best = j;
        if (best != i) { __typeof__(s_fwc[0]) x = s_fwc[i]; s_fwc[i] = s_fwc[best]; s_fwc[best] = x; }
        if (!s_fwc[i].n) break;
        fprintf(stderr, "[D3D]   fence caller %08X <- %08X: %.1f waits/s, %.1f ms/s\n",
                s_fwc[i].ret, s_fwc[i].up, s_fwc[i].n / secs, s_fwc[i].ns / 1e6 / secs);
    }
    memset(s_fwc, 0, sizeof s_fwc);
}

/* For the kick watchdog's freeze report (main.c): whether the title is inside
 * D3D_BlockOnTime right now, and for which fence. */
volatile uint32_t g_d3d_block_depth, g_d3d_block_fence;

static int host_fence_wait_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PUNISHER_HOST_FENCE_WAIT");
        on = !(e && *e == '0');
        fprintf(stderr, "[D3D] host-side fence wait %s (PUNISHER_HOST_FENCE_WAIT)\n",
                on ? "on" : "off: the title's own spins");
    }
    return on;
}

/* From the pushbuffer executor, after it stored a semaphore release. */
void nv2a_pb_fence_written(void)
{
    /* The release is stored before the flag is read, and a waiter raises the
     * flag before it reads the semaphore: one of the two sees the other. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&s_fence_waiting, __ATOMIC_RELAXED))
        return;
    pthread_mutex_lock(&s_fence_mu);
    pthread_cond_broadcast(&s_fence_cv);
    pthread_mutex_unlock(&s_fence_mu);
}

void sub_00323100(void)
{
    uint32_t dev, base;

    if (!host_fence_wait_on()) {
        sub_00323100_gen();
        return;
    }
    /* Registers as the routine leaves them, less the wait. */
    dev = MEM32(D3D_DEVICE_PTR);
    base = MEM32(dev + 0x1C28);
    g_eax = base;
    g_ecx = MEM32(base + 0x100410) | 0x10000u;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g_esp += 4;                                             /* ret */
}

/* ── One frame ahead instead of a full stop after every Present ──────────
 *
 * With the byte at 0xBA7BA1 set (cutscenes, menus and levels all set it),
 * the title follows each Present with InsertFence + BlockOnTime on that new
 * fence: it stands still until the GPU has finished the frame it just
 * handed over. On the console the GPU is done a moment later. Here the "GPU"
 * is the pushbuffer walk on another core, so the title's next frame cannot
 * start until the walk ends, and the two run one after the other: a frame
 * costs the title's work plus the walk's, where the two side by side would
 * cost the larger. On the tablet that is the in-engine cutscenes at 45-57
 * fps with the walk only two thirds busy.
 *
 * PUNISHER_FRAME_AHEAD=1 (the default on Android): at these 13 call sites
 * (each one a Present, the flag test, InsertFence(0) and BlockOnTime(fence,
 * 4) -- found by pattern in the lifted code), wait for the fence of the PREVIOUS frame instead. The
 * title then builds frame N+1 while frame N is walked, and never gets more
 * than one frame ahead of what it asked to have finished. D3D's own swap
 * throttle (the wait inside Present) still bounds the queue as on the
 * console. */
static const uint32_t k_after_present[] = {
    0x00095748u, 0x000BCA02u, 0x000C4C17u, 0x000CACB3u, 0x000CAD31u,
    0x00131860u, 0x001318DFu, 0x0016CEF3u, 0x0016FE03u, 0x00170055u,
    0x001C3299u, 0x001C330Au, 0x001C3354u,
};
static uint32_t s_ahead_prev;
static unsigned long s_ahead_n;
static int frame_ahead_on(void)
{
    static int on = -1;
    if (on < 0) {
        /* On by default on Android: on the tablet the cutscene's worst ten
         * seconds went from 54.7 to 57.8 fps with it, the picture the same.
         * Elsewhere off until measured. PUNISHER_FRAME_AHEAD=0/1 either way. */
        const char *e = getenv("PUNISHER_FRAME_AHEAD");
#if defined(__ANDROID__)
        on = !(e && *e == '0');
#else
        on = e && *e == '1';
#endif
        fprintf(stderr, "[D3D] after Present: %s (PUNISHER_FRAME_AHEAD)\n",
                on ? "wait for the frame before, one frame ahead"
                   : "wait for the frame just presented, as the title does");
    }
    return on;
}
static int after_present_site(uint32_t ret)
{
    unsigned i;
    for (i = 0; i < sizeof k_after_present / sizeof k_after_present[0]; i++)
        if (k_after_present[i] == ret) return 1;
    return 0;
}

static void debug_slaughter_fx(void);
void sub_00322C90(void)
{
    uint32_t dev = host_fence_wait_on() ? MEM32(D3D_DEVICE_PTR) : 0;
    uint32_t entry_esp = g_esp, entry_ret = MEM32(g_esp);

    debug_slaughter_fx();

    if (dev && after_present_site(entry_ret) && frame_ahead_on()) {
        uint32_t t = MEM32(g_esp + 4), prev = s_ahead_prev;
        s_ahead_prev = t;
        s_ahead_n++;
        if ((s_ahead_n & (s_ahead_n - 1)) == 0 && s_ahead_n >= 64)
            fprintf(stderr, "[D3D] after Present: %lu waits moved one frame back\n", s_ahead_n);
        if (!prev) {                    /* nothing earlier to wait for */
            g_esp += 12;                /* ret 8 */
            return;
        }
        MEM32(g_esp + 4) = prev;        /* the caller's argument, popped by ret 8 */
    }
    g_d3d_block_fence = MEM32(g_esp + 4);
    __atomic_fetch_add(&g_d3d_block_depth, 1, __ATOMIC_RELAXED);

    if (dev && MEM32(dev + 0x1C20) == 0xFD800000u && MEM32(dev + 0x30)) {
        uint32_t t = MEM32(g_esp + 4), now;
        volatile uint32_t *sem, *put = &MEM32(0xFD800040u), *get = &MEM32(0xFD800044u);

        /* Asked about the fence not yet handed out, D3D inserts it (and
         * kicks) before it waits: so does this, and D3D's own code below
         * then finds it inserted. */
        if (t == MEM32(dev + 0x2C)) {
            PUSH32(g_esp, 0);
            PUSH32(g_esp, 0x00322CBFu);
            sub_003229A0();
        }
        now = MEM32(dev + 0x2C);
        sem = &MEM32(MEM32(dev + 0x30));
#define FENCE_AHEAD() ((uint32_t)(now - t) < (uint32_t)(now - *sem))
        if (FENCE_AHEAD()) {
            int held, idle = 0;
            uint64_t wait_t0;

            /* Unkicked commands (the fence may be among them), and D3D is
             * writing to the ring itself (bit 2 of +8: a recording). */
            if (!(MEM32(dev + 8) & 4u) && (MEM32(dev) & 0x0FFFFFFFu) != *put) {
                g_edx = dev;
                PUSH32(g_esp, 0x00322CBFu);
                sub_00322F50();
                s_fence_kicks++;
            }
            held = xbox_GuestCpuRelease(0 /* XBOX_GUEST_CPU_KERNEL */, 0);
            xbox_GuestCpuBlocked();
            pthread_mutex_lock(&s_fence_mu);
            s_fence_waits++;
            __atomic_fetch_add(&s_fence_waiting, 1, __ATOMIC_SEQ_CST);
            { struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
              wait_t0 = (uint64_t)t0.tv_sec * 1000000000ull + (uint64_t)t0.tv_nsec; }
            while (FENCE_AHEAD()) {
                struct timespec ts;

                /* The GPU has nothing left and the fence is still ahead, three
                 * times running: D3D's to sort out (and the watchdog's). */
                if (*get == *put) {
                    if (++idle >= 3) {
                        s_fence_left++;
                        break;
                    }
                } else {
                    idle = 0;
                }
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 1000000L;
                if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
                pthread_cond_timedwait(&s_fence_cv, &s_fence_mu, &ts);
            }
            __atomic_fetch_sub(&s_fence_waiting, 1, __ATOMIC_SEQ_CST);
            /* How long the title stood waiting for the GPU, said every ten
             * seconds: most of a frame means the pushbuffer's walk is what
             * the frame waits on; little means the title's own work is. */
            { struct timespec t1; uint64_t n;
              clock_gettime(CLOCK_MONOTONIC, &t1);
              n = (uint64_t)t1.tv_sec * 1000000000ull + (uint64_t)t1.tv_nsec;
              s_fence_wait_ns += n - wait_t0; s_fence_win_waits++;
              if (fence_callers_on()) {
                  uint32_t up = 0, k;
                  for (k = 3; k < 48 && !up; k++) {
                      uint32_t v = MEM32(entry_esp + 4 * k);
                      if (v >= 0x00011000u && v < 0x00330000u) up = v;
                  }
                  fence_caller_note(entry_ret, up, n - wait_t0);
              }
              if (!s_fence_win_t0) s_fence_win_t0 = n;
              if (n - s_fence_win_t0 >= 10000000000ull) {
                  fprintf(stderr, "[D3D] fence: %.1f waits/s, %.1f ms/s waiting for the GPU\n",
                          s_fence_win_waits * 1e9 / (double)(n - s_fence_win_t0),
                          s_fence_wait_ns * 1e3 / (double)(n - s_fence_win_t0));
                  if (fence_callers_on()) fence_callers_report((n - s_fence_win_t0) / 1e9);
                  s_fence_win_t0 = n; s_fence_wait_ns = 0; s_fence_win_waits = 0;
              } }
            if ((s_fence_waits & (s_fence_waits - 1)) == 0 && s_fence_waits >= 1024)
                fprintf(stderr, "[D3D] host fence waits: %lu so far, %lu left to D3D, "
                        "%lu kicked here\n", s_fence_waits, s_fence_left, s_fence_kicks);
            pthread_mutex_unlock(&s_fence_mu);
            if (held)
                xbox_GuestCpuAcquire();
        }
#undef FENCE_AHEAD
    }
    sub_00322C90_gen();
    __atomic_fetch_sub(&g_d3d_block_depth, 1, __ATOMIC_RELAXED);
}

/* PUNISHER_DEBUG_SLAUGHTER_FX=<from>:<to> (seconds since the first call): the
 * Slaughter-mode screen filter forced on over that stretch of a run, the way
 * the title's own "do_slaughter_effect" console command does it -- the flag
 * at 0xBA476D, which the frame (sub_0008F4B0) tests once there is a player
 * (0xBA7A08) and then copies the back buffer into its effect texture and
 * draws it back through the gradient (sub_00176150). For checking the
 * renderer's side of the effect without a save inside a mission. Off unless
 * the variable is set. */
static void debug_slaughter_fx(void)
{
    static int on = -1, state;
    static double from, to;
    static struct timespec t0;
    struct timespec now;
    double t;

    if (on < 0) {
        const char *e = getenv("PUNISHER_DEBUG_SLAUGHTER_FX");
        on = (e && sscanf(e, "%lf:%lf", &from, &to) == 2) ? 1 : 0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
    }
    if (!on) return;
    clock_gettime(CLOCK_MONOTONIC, &now);
    t = (double)(now.tv_sec - t0.tv_sec) + (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
    if (t >= from && t < to) {
        if (MEM32(0xBA7A08u)) {
            if (state != 1)
                fprintf(stderr, "[DEBUG] slaughter filter forced on at %.1f s (player %08X)\n",
                        t, MEM32(0xBA7A08u));
            state = 1;
            MEM8(0xBA476Du) = 1;
        }
    } else if (state == 1) {
        state = 2;
        MEM8(0xBA476Du) = 0;
        fprintf(stderr, "[DEBUG] slaughter filter released at %.1f s\n", t);
    }
}

/* ── The title's rumble update: a transfer that never completes ──────────────
 *
 * sub_00188900 sends each pad its rumble (XInputSetState into the
 * XINPUT_FEEDBACK at 0x7CA648 + port * 0x46: dwStatus at +0, hEvent at +4)
 * and returns 1 only when no port's dwStatus is ERROR_IO_PENDING; pausing,
 * sub_00023E70 calls it in a loop until it does. A transfer the USB host
 * model lost (ohci.c had such a race) left the status pending for good, and
 * the game froze on the pause with the picture still up.
 *
 * The race is fixed; this is the net under it. A status that has been pending
 * for over a second of host time -- a control transfer takes a few
 * milliseconds -- is completed here as XAPI would have (status 0), once per
 * occurrence and with a line in the log, so the title goes on and the loss is
 * still visible. PUNISHER_RUMBLE_TIMEOUT=0 turns it off. */
extern void sub_00188900_gen(void);
void sub_00188900(void)
{
    static int on = -1;
    static struct timespec since[4];
    static int pending[4];
    static unsigned said;
    int port;

    if (on < 0) {
        const char *e = getenv("PUNISHER_RUMBLE_TIMEOUT");
        on = !(e && *e == '0');
    }
    for (port = 0; on && port < 4; port++) {
        uint32_t fb = 0x007CA648u + (uint32_t)port * 0x46u;
        struct timespec now;

        if (MEM32(fb) != 0x3E5u) {
            pending[port] = 0;
            continue;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (!pending[port]) {
            pending[port] = 1;
            since[port] = now;
        } else if ((now.tv_sec - since[port].tv_sec) * 1000L
                   + (now.tv_nsec - since[port].tv_nsec) / 1000000L > 1000L) {
            if (said++ < 16)
                fprintf(stderr, "[XINPUT] rumble transfer on port %d pending for over 1 s "
                        "(hEvent %08X): completed here\n", port, MEM32(fb + 4));
            if (said <= 4) {
                extern void xbox_OhciDebugDump(const char *why);
                xbox_OhciDebugDump("rumble transfer overdue");
            }
            MEM32(fb) = 0;                              /* ERROR_SUCCESS */
            pending[port] = 0;
        }
    }
    sub_00188900_gen();
}

/* ── Native D3DX math ────────────────────────────────────────────────────
 *
 * sub_002921A6 is D3DXMatrixMultiply(pOut, pM1, pM2), stdcall, ret 12: the
 * busiest function the title's main thread runs in gameplay (13% of it on
 * the Snapdragon, every bone and object transform goes through it). Lifted,
 * each of its 64 multiplies is an x87 stack push, a TLS round trip and a
 * guest-memory load; here it is 32 loads, the arithmetic and 16 stores.
 *
 * The result is the lifted body's, bit for bit: each product rounded by
 * RECOMP_FP_PC, summed in the order the x87 code sums them,
 * (p0 + p2) + (p1 + p3), and stored as float. All of M1 and M2 is read
 * before anything is written, which covers the title's three aliasing cases
 * (pOut == pM1, pOut == pM2, both) that the original handles by path.
 * PUNISHER_NATIVE_MATH=0 runs the lifted body instead; =check runs both and
 * logs any difference. */
#include <string.h>
extern void sub_002921A6_gen(void);

static int native_math_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("PUNISHER_NATIVE_MATH");
        on = !v || !*v ? 1 : *v == '0' ? 0 : strcmp(v, "check") == 0 ? 2 : 1;
    }
    return on;
}

void sub_002921A6(void)
{
    uint32_t out, pa, pb;
    double a[16], b[16];
    float r[16];
    int i, j;

    if (!native_math_on()) {
        sub_002921A6_gen();
        return;
    }
    out = MEM32(g_esp + 4);
    pa  = MEM32(g_esp + 8);
    pb  = MEM32(g_esp + 12);
    for (i = 0; i < 16; i++) {
        a[i] = MEMF(pa + (uint32_t)i * 4u);
        b[i] = MEMF(pb + (uint32_t)i * 4u);
    }
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++) {
            double p0 = RECOMP_FP_PC(a[i * 4 + 0] * b[0 * 4 + j]);
            double p1 = RECOMP_FP_PC(a[i * 4 + 1] * b[1 * 4 + j]);
            double p2 = RECOMP_FP_PC(a[i * 4 + 2] * b[2 * 4 + j]);
            double p3 = RECOMP_FP_PC(a[i * 4 + 3] * b[3 * 4 + j]);
            double s02 = RECOMP_FP_PC(p0 + p2);
            double s13 = RECOMP_FP_PC(p1 + p3);
            r[i * 4 + j] = (float)RECOMP_FP_PC(s02 + s13);
        }
    if (native_math_on() == 2) {
        /* PUNISHER_NATIVE_MATH=check: run the lifted body too and compare,
         * bit for bit. It pops the arguments itself. */
        static unsigned long calls, bad;
        sub_002921A6_gen();
        calls++;
        for (i = 0; i < 16; i++) {
            float g = MEMF(out + (uint32_t)i * 4u);
            if (memcmp(&g, &r[i], 4) != 0) {
                if (bad++ < 20)
                    fprintf(stderr, "[NATIVE] D3DXMatrixMultiply mismatch "
                            "[%d] lifted %.9g native %.9g\n", i, g, r[i]);
                break;
            }
        }
        if ((calls & (calls - 1)) == 0 && calls >= 1024)
            fprintf(stderr, "[NATIVE] D3DXMatrixMultiply check: %lu calls, "
                    "%lu mismatched\n", calls, bad);
        return;
    }
    for (i = 0; i < 16; i++)
        MEMF(out + (uint32_t)i * 4u) = r[i];
    g_eax = out;          /* returns pOut */
    g_esp += 16;          /* return address + 3 arguments */
    g_seh_ebp = g_ebp;    /* as the lifted epilogue leaves it */
}

/* ── The camera in widescreen ────────────────────────────────────────────
 *
 * sub_001722B0 sets the 3D view up (position in eax; orientation, field of
 * view in degrees and a flag on the stack, the caller's to pop). From
 * t = tan(fov * 1.11 / 2) and a = height * pixel aspect / width it scales the
 * view matrix the title culls with (x by 1/300t, y by 1/300ta, at 0xD43E2C)
 * and builds the projection D3D gets (sub_00171FB0: m00 = 1/t, m11 = 1/ta).
 *
 * The pixel aspect is a global, 0xBA7B9C: 1 on a 4:3 set, and 0.75 on a set
 * the dashboard calls widescreen (sub_00176ED0, XGetVideoFlags bit 0) -- the
 * console's own 16:9, the 640x480 frame holding a picture meant to be
 * stretched. That one keeps the width of the view and cuts its top and bottom
 * off. The port's widescreen keeps the height and adds to the sides: the
 * pixel aspect times s (nv2a_wide_squeeze, 0.75 at 16:9) as the console
 * does, and the field of view opened so that t becomes t/s -- m11 and the y
 * scale are then what they were, m00 and the x scale s times it. Culling,
 * picking rays (sub_00171E20) and whatever else reads those globals follow,
 * as they do on a widescreen console.
 *
 * Both are put back after the call, with the field of view the title keeps at
 * 0x519CCC. A view that is not the whole screen (a clip window, another
 * target) is the title's and is left alone. With widescreen off this is the
 * lifted body and nothing else. PUNISHER_WIDE_CAMERA=0: as before. */
#include <math.h>
extern void sub_001722B0_gen(void);
/* The field of view the title asked for its last full-screen view (fine aim
 * zooms it from 60 to 35 degrees); sub_0008C8F0's mouse turn reads it. */
static float s_view_fov;
int   nv2a_wide_scene(void);
float nv2a_wide_squeeze(void);

void sub_001722B0(void)
{
    static int on = -1;
    static unsigned said;
    const uint32_t sp = g_esp;
    float fov, eff, wfov, asp, s;
    double k, t, w;

    if (on < 0) {
        const char *e = getenv("PUNISHER_WIDE_CAMERA");
        on = !(e && *e == '0');
    }
    if (MEM32(0xD43B68u) == MEM32(0xD43B58u) && MEM32(0xD43B6Cu) == MEM32(0xD43B5Cu))
        s_view_fov = MEMF(sp + 8);
    if (!on || !nv2a_wide_scene()) {
        sub_001722B0_gen();
        return;
    }
    s   = nv2a_wide_squeeze();
    fov = MEMF(sp + 8);
    asp = MEMF(0xBA7B9Cu);
    /* The field of view the body will use: with 0xBA7BC4 set it adds 70 and
     * clamps to 1..179 first. */
    eff = fov;
    if (MEM8(0xBA7BC4u)) {
        eff = fov + 70.0f;
        if (eff < 1.0f) eff = 1.0f;
        else if (eff > 179.0f) eff = 179.0f;
    }
    k = (double)MEMF(0x381678u) * (double)MEMF(0x38EA84u) * 0.5;   /* degrees to the half angle */
    t = tan((double)eff * k);
    w = atan(t / (double)s) / k;
    wfov = (float)(MEM8(0xBA7BC4u) ? w - 70.0 : w);
    if (!(s > 0.2f && s < 0.999f) || !(eff > 0.0f) || !((double)eff * k < 1.5)
        || !(w > 1.0 && w < 179.0)
        || MEM32(0xD43B68u) != MEM32(0xD43B58u) || MEM32(0xD43B6Cu) != MEM32(0xD43B5Cu)) {
        if (said < 8) {
            said++;
            fprintf(stderr, "[WIDECAM] view left alone: fov %.2f (%.2f), clip %ux%u of %ux%u, "
                    "squeeze %.3f, from %08X\n", (double)fov, (double)eff,
                    MEM32(0xD43B68u), MEM32(0xD43B6Cu), MEM32(0xD43B58u), MEM32(0xD43B5Cu),
                    (double)s, MEM32(sp));
        }
        sub_001722B0_gen();
        return;
    }
    if (said < 8) {
        said++;
        fprintf(stderr, "[WIDECAM] fov %.2f -> %.2f, pixel aspect %.4f -> %.4f (squeeze %.3f), "
                "from %08X\n", (double)eff, w, (double)asp, (double)(asp * s), (double)s, MEM32(sp));
    }
    MEMF(sp + 8)    = wfov;
    MEMF(0xBA7B9Cu) = asp * s;
    sub_001722B0_gen();
    MEMF(sp + 8)    = fov;
    MEMF(0xBA7B9Cu) = asp;
    MEMF(0x519CCCu) = eff;
}

/* ── The mouse turns the camera ──────────────────────────────────────────
 *
 * sub_0008C8F0 is the player's look and move input, once a frame in play
 * (the player object in eax, the output at [esp+4], [player+0x200]+0x23C):
 * out+0 is the pitch rate (stick up is negative), out+4 the yaw rate (stick
 * right is positive), out+0xC..0x14 the move vector. It reads the right
 * stick through sub_001890A0 (dead zone and curve), scales it (0.6 for yaw,
 * 0.3 for pitch), ramps it up while the stick is held (to 3.25 times over
 * 0.4 s), applies the weapon's and aim assist's factors (sub_0008C3F0) and
 * the invert options. The game then turns the camera by 2 * rate * dt
 * radians a frame, dt being the frame time at 0x38EBF8 (measured: two
 * 0.5 s full pushes turned 79.50 degrees for a summed rate * dt of 0.694).
 *
 * The mouse is added after all that, to the rates the function wrote: an
 * angle of a radians this frame is a rate of a / (2 dt). So a count is
 * always the same angle, whatever the frame time, with no ramp, dead zone or
 * assist on it; a pad's stick, if one is held too, adds its own turn as
 * before. The game's pitch limits (+-1 radian) hold, as they act on the
 * angle after the rate. Outside play (menus, pause, movies) this function is
 * not called, host_mouse.c sees that and drops the motion.
 *
 * Fine aim (the right stick click) zooms the view from 60 to 35 degrees and
 * leaves the stick's speed as it was (measured: 79.6 degrees per 0.5 s push
 * both ways). For the mouse a count is made smaller by the zoom, by
 * tan(fov/2) / tan(30 degrees) (0.546 at 35), so a count moves the picture
 * as far in fine aim as out of it -- the usual PC zoom sensitivity -- times
 * PUNISHER_MOUSE_ZOOM_SENS. Only a view narrower than 60 degrees counts as a
 * zoom.
 *
 * PUNISHER_MOUSE_TEST log=<ms> prints a [LOOK] line a frame here: the rates
 * the game computed, the mouse angle, the rates sent on, the move vector and
 * the camera matrix at 0xBA7F60. */
extern void sub_0008C8F0_gen(void);
#if defined(__ANDROID__)
static int punisher_mouse_take(float *yaw_deg, float *pitch_deg)
{
    *yaw_deg = *pitch_deg = 0.f;
    return 0;
}
static int punisher_mouse_logging(void) { return 0; }
static float punisher_mouse_zoom_sens(void) { return 1.0f; }
static int punisher_input_kbm(void) { return 0; }
static int punisher_mouse_in_play(void) { return 1; }
static int punisher_prompt_label(int button, int menu, char out[4])
{
    (void)button; (void)menu;
    out[0] = 0;
    return 0;
}
#else
int punisher_mouse_take(float *yaw_deg, float *pitch_deg);    /* host_mouse.c */
int punisher_mouse_logging(void);
float punisher_mouse_zoom_sens(void);
int punisher_input_kbm(void);
int punisher_mouse_in_play(void);
int punisher_prompt_label(int button, int menu, char out[4]);
#endif

void sub_0008C8F0(void)
{
    const uint32_t obj = g_eax;
    const uint32_t out = MEM32(g_esp + 4);
    const float k = 0.017453292f;          /* degrees to radians */
    float dt, yaw = 0.f, pitch = 0.f, y0, p0;

    sub_0008C8F0_gen();
    y0 = MEMF(out + 4u);
    p0 = MEMF(out);
    dt = MEMF(0x38EBF8u);
    if (dt > 1e-4f && dt < 0.5f && punisher_mouse_take(&yaw, &pitch)) {
        if (s_view_fov > 1.0f && s_view_fov < 59.5f) {
            const float zoom = tanf(s_view_fov * k * 0.5f) / 0.57735027f    /* tan 30 deg */
                             * punisher_mouse_zoom_sens();
            yaw *= zoom;
            pitch *= zoom;
        }
        MEMF(out + 4u) = y0 + yaw * k / (2.0f * dt);
        MEMF(out)      = p0 - pitch * k / (2.0f * dt);
    }
    if (punisher_mouse_logging()) {
        struct timespec ts;
        const uint32_t m = 0xBA7F60u;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        fprintf(stderr, "[LOOK] t=%lu dt=%.4f stick %.4f %.4f mouse %.3f %.3f out %.4f %.4f"
                " move %.3f %.3f %.3f fov %.2f obj %08X m %.5f %.5f %.5f | %.5f %.5f %.5f | %.5f %.5f %.5f\n",
                (unsigned long)ts.tv_sec * 1000ul + (unsigned long)(ts.tv_nsec / 1000000),
                (double)dt, (double)y0, (double)p0, (double)yaw, (double)pitch,
                (double)MEMF(out + 4u), (double)MEMF(out),
                (double)MEMF(out + 0xCu), (double)MEMF(out + 0x10u), (double)MEMF(out + 0x14u),
                (double)s_view_fov, obj, (double)MEMF(m), (double)MEMF(m + 4u), (double)MEMF(m + 8u),
                (double)MEMF(m + 0x10u), (double)MEMF(m + 0x14u), (double)MEMF(m + 0x18u),
                (double)MEMF(m + 0x20u), (double)MEMF(m + 0x24u), (double)MEMF(m + 0x28u));
    }
}

/* ── Button prompts for the keyboard and mouse ───────────────────────────
 *
 * The title shows a pad button as one character of its fonts: 0x82 is the A
 * button's picture, 0x85 B, and so on (the font atlas holds the pictures).
 * Every prompt takes that character from one of fourteen tiny strings in
 * .rdata: sub_000A2EA0 turns a button number of the binding table into one
 * of them (for "$PRESS_GRAB$", "Press %s" with the button bound to the
 * action), and the menus' legends ("A Select  B Back") draw two of them
 * directly. So while the keyboard and mouse are in use (host_mouse.c says
 * which device was used last) those strings hold the bound key instead --
 * "[E]", "SPC", "LMB", at most three characters, which is the room each one
 * has -- and with a controller their picture again. Since every prompt is
 * made from them, a prompt's text and width are worked out from the same
 * string, and lines and centring stay right.
 *
 * Prompts in play and in menus can differ: in a menu the left mouse button
 * is A and Esc is B (host_mouse.c's bindings), so the legend reads "LMB
 * Select  ESC Back", while in play A is E. A prompt formatted in play keeps
 * the play keys while the message box it is in stands (they work there too).
 *
 * The strings that name a trigger or a stick click in words ("Pull the Right
 * Trigger", #25 to #29 and #644 of strings.tbl, in English or the PT-BR
 * mod's Portuguese) are rewritten in place to "Press LMB" and the like when
 * the new text fits, and put back for a controller; any other text in those
 * places (another language, another version) is left alone.
 *
 * The strings are checked once against the bytes the retail XBE has; if any
 * differs nothing is touched. The swap runs on the game's thread, from the
 * token expander (sub_0009C6D0) and the two text drawers (sub_00178940,
 * sub_00178B70), so it is in place before a prompt is formatted or drawn. */
extern void sub_0009C6D0_gen(void);     /* "$PRESS_GRAB$" and the like into text */
extern void sub_00178940_gen(void);     /* draws a string */
extern void sub_00178B70_gen(void);     /* draws a string, the other way */

static const uint32_t s_glyph_at[16] = {
    0x3752D4u, 0x3752DCu, 0x3752D0u, 0x3752D8u, 0x3752C8u, 0x3752CCu, 0x3752E4u, 0x3752E0u,
    0x374E60u, 0x374E50u, 0x374E40u, 0x374E30u, 0, 0, 0x3752ECu, 0x3752E8u,
};
static const uint8_t s_glyph_char[16] = {
    0x82, 0x85, 0x83, 0x84, 0x86, 0x87, 0x88, 0x8A, 0x8D, 0x8E, 0x90, 0x8F, 0, 0, 0x89, 0x8B,
};

/* strings.tbl entries that name a button in words: number, the game's
 * button, the English and the PT-BR text, and how to say it with a key. */
typedef struct {
    int n, button;
    const char *en, *pt, *en_new, *pt_new;
    uint32_t at;            /* where the text is (0: not found or not ours) */
    int pt_lang;
    char orig[48];
} PromptText;
static PromptText s_texts[] = {
    { 25, 7,  "Pull the Right Trigger", "Puxe o Gatilho Direito", "Press %s", "Pressione %s", 0, 0, "" },
    { 26, 6,  "Pull the Left Trigger", "Puxe o Gatilho Esquerdo", "Press %s", "Pressione %s", 0, 0, "" },
    { 27, 15, "Click the Right Thumbstick", "Clique no Anal\xF3gico Direito", "Press %s", "Pressione %s", 0, 0, "" },
    { 28, 14, "Click the Left Thumbstick", "Clique no Anal\xF3gico Esquerdo", "Press %s", "Pressione %s", 0, 0, "" },
    { 29, 9,  "Press the down directional button", "Pressione o direcional para baixo", "Press %s", "Pressione %s", 0, 0, "" },
    { 644, 6, "Pull and hold the Left Trigger", "Segure o Gatilho Esquerdo", "Hold %s", "Segure %s", 0, 0, "" },
};
#define STRINGS_TABLE 0x477DC0u         /* pointers to strings.tbl's texts; [24] is 0x477E20 */
#define STRINGS_COUNT 0x4789C8u         /* how many were read (the expander checks > 24) */

static int guest_str_eq(uint32_t at, const char *s)
{
    size_t i;
    for (i = 0; s[i]; i++)
        if (MEM8(at + (uint32_t)i) != (uint8_t)s[i])
            return 0;
    return MEM8(at + (uint32_t)i) == 0;
}

static void guest_str_put(uint32_t at, const char *s, size_t room)
{
    size_t i;
    for (i = 0; i + 1 < room && s[i]; i++)
        MEM8(at + (uint32_t)i) = (uint8_t)s[i];
    for (; i < room; i++)
        MEM8(at + (uint32_t)i) = 0;
}

static void prompt_sync(void)
{
    static int ok = -1, applied = -1, gen_seen = -1, texts_found;
    int mode, gen;
    char lab[4];

    if (ok < 0) {
        ok = 1;
        for (int b = 0; b < 16; b++)
            if (s_glyph_at[b] && (MEM8(s_glyph_at[b]) != s_glyph_char[b] || MEM8(s_glyph_at[b] + 1u)
                                  || MEM8(s_glyph_at[b] + 2u) || MEM8(s_glyph_at[b] + 3u)))
                ok = 0;
        fprintf(stderr, "[PROMPT] button pictures %s\n", ok ? "found: keys are shown for the keyboard"
                : "not as expected: prompts left alone");
    }
    if (!ok)
        return;
    /* The texts in words: once strings.tbl is in (it is read at the start). */
    if (!texts_found && MEM32(STRINGS_COUNT) > 24u && MEM32(STRINGS_COUNT) < 20000u) {
        texts_found = 1;
        for (size_t i = 0; i < sizeof s_texts / sizeof s_texts[0]; i++) {
            PromptText *t = &s_texts[i];
            uint32_t p;
            if ((uint32_t)t->n >= MEM32(STRINGS_COUNT))
                continue;
            p = MEM32(STRINGS_TABLE + 4u * (uint32_t)t->n);
            if (p < 0x10000u || p >= 0x08000000u)
                continue;
            if (guest_str_eq(p, t->en)) t->pt_lang = 0;
            else if (guest_str_eq(p, t->pt)) t->pt_lang = 1;
            else continue;
            t->at = p;
            snprintf(t->orig, sizeof t->orig, "%s", t->pt_lang ? t->pt : t->en);
            texts_found++;
        }
        fprintf(stderr, "[PROMPT] %d of %d button names in words found in strings.tbl\n",
                texts_found - 1, (int)(sizeof s_texts / sizeof s_texts[0]));
    }
    mode = punisher_input_kbm() ? (punisher_mouse_in_play() ? 1 : 2) : 0;
    gen = punisher_prompt_label(0, 0, lab);
    if (mode == applied && gen == gen_seen)
        return;
    applied = mode;
    gen_seen = gen;
    for (int b = 0; b < 16; b++) {
        if (!s_glyph_at[b])
            continue;
        lab[0] = 0;
        if (mode)
            punisher_prompt_label(b, mode == 2, lab);
        if (lab[0])
            guest_str_put(s_glyph_at[b], lab, 4);
        else {
            char g[2] = { (char)s_glyph_char[b], 0 };
            guest_str_put(s_glyph_at[b], g, 4);
        }
    }
    for (size_t i = 0; i < sizeof s_texts / sizeof s_texts[0]; i++) {
        PromptText *t = &s_texts[i];
        size_t room;
        char text[64];
        if (!t->at)
            continue;
        room = strlen(t->orig) + 1;
        lab[0] = 0;
        if (mode)
            punisher_prompt_label(t->button, mode == 2, lab);
        if (lab[0])
            snprintf(text, sizeof text, t->pt_lang ? t->pt_new : t->en_new, lab);
        if (lab[0] && strlen(text) < room)
            guest_str_put(t->at, text, room);
        else
            guest_str_put(t->at, t->orig, room);
    }
    if (getenv("PUNISHER_MOUSE_TEST")) {
        char a[5], b[5], x[5], y[5], rt[5];
        for (int i = 0; i < 4; i++) {
            a[i] = (char)MEM8(0x3752D4u + (uint32_t)i); b[i] = (char)MEM8(0x3752DCu + (uint32_t)i);
            x[i] = (char)MEM8(0x3752D0u + (uint32_t)i); y[i] = (char)MEM8(0x3752D8u + (uint32_t)i);
            rt[i] = (char)MEM8(0x3752E0u + (uint32_t)i);
        }
        a[4] = b[4] = x[4] = y[4] = rt[4] = 0;
        fprintf(stderr, "[PROMPT] %s: A=\"%s\" B=\"%s\" X=\"%s\" Y=\"%s\" RT=\"%s\" (texts in words: %d)\n",
                mode == 0 ? "controller pictures" : mode == 1 ? "keys (play)" : "keys (menu)",
                mode ? a : "pic", mode ? b : "pic", mode ? x : "pic", mode ? y : "pic",
                mode ? rt : "pic", texts_found ? texts_found - 1 : 0);
    }
}

/* The binding table once, for the log (PUNISHER_MOUSE_TEST): the button of
 * each action, [0xBA7A08]+0x224, 16 bytes an action from +0x28. */
static void bindings_dump(void)
{
    static int done;
    uint32_t base;
    if (done || !getenv("PUNISHER_MOUSE_TEST") || !punisher_mouse_in_play())
        return;
    done = 1;
    base = MEM32(0xBA7A08u);
    if (base < 0x10000u || base >= 0x08000000u)
        return;
    base += 0x224u;
    for (uint32_t a = 0; a < 40; a++) {
        uint32_t e = base + 0x28u + a * 16u;
        fprintf(stderr, "[BIND] action %2u: %08X %08X %08X %08X\n", a,
                MEM32(e), MEM32(e + 4u), MEM32(e + 8u), MEM32(e + 12u));
    }
}

void sub_0009C6D0(void)
{
    prompt_sync();
    sub_0009C6D0_gen();
}

void sub_00178940(void)
{
    prompt_sync();
    bindings_dump();
    sub_00178940_gen();
}

void sub_00178B70(void)
{
    prompt_sync();
    sub_00178B70_gen();
}

/* ── The HUD at the screen's edges, in widescreen ────────────────────────
 *
 * Widescreen draws every 2D overlay into the middle 4:3 of the wide screen
 * (the front end squeezes them about the centre, so they keep their shape).
 * Menus, messages and subtitles are compositions centred on the screen and
 * belong there. The HUD's corner pieces do not: the health and Slaughter
 * cluster and the persona at the bottom left, the weapon box at the bottom
 * right, the score, the timer and the counter at the top, the damage
 * indicators at the sides (hud.tbl's coordinates, on a 640x480 screen).
 *
 * All of the title's 2D goes through one place: the emitters write XYZRHW
 * vertices (64 bytes each) into a locked dynamic buffer at *0x519E94 and
 * sub_00179E60 draws the 0x519E88 of them. So the functions that draw those
 * pieces are wrapped, and a batch submitted from inside one of them that
 * lies wholly to one side of the screen's centre (by 32 pixels or more) is
 * marked for the front end: every x plus 16384 for the right edge, plus
 * 32768 for the left (NV2A_WIDE_MARK_RIGHT / _LEFT in nv2a_gl.c). The draw
 * reaches the render thread later, and the mark travels in it. There the
 * mark comes off, the piece is squeezed like any overlay and then carried to
 * its edge of the wide screen -- as far from it as the piece is from the 4:3
 * screen's edge on the console -- and its clip rectangle goes with it (the
 * filled part of the health bar is drawn clipped to the level it stands at).
 * Text is one batch per glyph, so a string is never judged as a whole: only
 * where it is drawn from tells a HUD number from a subtitle.
 *
 * Everything drawn from anywhere else stays where it was, and with
 * widescreen off nothing is marked. PUNISHER_WIDE_HUD=0: the HUD in the
 * middle 4:3, as before. */
extern void sub_00179E60_gen(void);     /* draws the 2D batch just written */
extern void sub_0009EFE0_gen(void);     /* health, armour and Slaughter cluster */
extern void sub_0009E4F0_gen(void);     /* the persona's head and its background */
extern void sub_000A15E0_gen(void);     /* weapon box: icon, ammunition, reserve */
extern void sub_000A1B80_gen(void);     /* the same with a human shield held */
extern void sub_000A1FD0_gen(void);     /* weapon box, third case */
extern void sub_000A23F0_gen(void);     /* weapon box, fourth case */
extern void sub_000A09A0_gen(void);     /* combo and score display */
extern void sub_000979F0_gen(void);     /* countdown timer */
extern void sub_0008DB60_gen(void);     /* punishment mode counter */
extern void sub_000A0550_gen(void);     /* damage indicators */

static int s_hud_piece;                 /* inside one of the wrapped functions */

static int wide_hud_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("PUNISHER_WIDE_HUD");
        on = !(e && *e == '0');
    }
    return on;
}

/* Written out one by one: the lifter finds a wrapper by its definition
 * (tools/recomp/manual_scan.py) and by the _gen declaration above. */
void sub_0009EFE0(void)
{
    s_hud_piece++; sub_0009EFE0_gen(); s_hud_piece--;
}
void sub_0009E4F0(void)
{
    s_hud_piece++; sub_0009E4F0_gen(); s_hud_piece--;
}
void sub_000A15E0(void)
{
    s_hud_piece++; sub_000A15E0_gen(); s_hud_piece--;
}
void sub_000A1B80(void)
{
    s_hud_piece++; sub_000A1B80_gen(); s_hud_piece--;
}
void sub_000A1FD0(void)
{
    s_hud_piece++; sub_000A1FD0_gen(); s_hud_piece--;
}
void sub_000A23F0(void)
{
    s_hud_piece++; sub_000A23F0_gen(); s_hud_piece--;
}
void sub_000A09A0(void)
{
    s_hud_piece++; sub_000A09A0_gen(); s_hud_piece--;
}
void sub_000979F0(void)
{
    s_hud_piece++; sub_000979F0_gen(); s_hud_piece--;
}
void sub_0008DB60(void)
{
    s_hud_piece++; sub_0008DB60_gen(); s_hud_piece--;
}
void sub_000A0550(void)
{
    s_hud_piece++; sub_000A0550_gen(); s_hud_piece--;
}

void sub_00179E60(void)
{
    if (s_hud_piece > 0 && wide_hud_on() && nv2a_wide_scene()) {
        const uint32_t v = MEM32(0x519E94u), n = MEM32(0x519E88u);
        const float s = nv2a_wide_squeeze();
        const float c = 0.5f * (float)MEM32(0xD43B58u);
        /* XYZRHW, on the whole 640x480 screen, a sane count. */
        if (v && n >= 3 && n <= 4096 && (MEM32(0x519E8Cu) & 0xEu) == 4u
            && s > 0.2f && s < 0.999f && MEM32(0xBA7C0Cu) == 0x40u
            && MEM32(0xD43B58u) == 640u && MEM32(0xD43B5Cu) == 480u) {
            float lo = 1e30f, hi = -1e30f, d = 0.0f;
            uint32_t i;
            for (i = 0; i < n; i++) {
                float x = MEMF(v + i * 0x40u);
                if (x < lo) lo = x;
                if (x > hi) hi = x;
            }
            if (lo >= c + 32.0f && hi < 4096.0f)       d = 16384.0f;   /* NV2A_WIDE_MARK_RIGHT */
            else if (hi <= c - 32.0f && lo > -4096.0f) d = 32768.0f;   /* NV2A_WIDE_MARK_LEFT */
            if (d != 0.0f)
                for (i = 0; i < n; i++)
                    MEMF(v + i * 0x40u) = MEMF(v + i * 0x40u) + d;
            { static unsigned said;
              if (said < 24) {
                  said++;
                  fprintf(stderr, "[WIDEHUD] %u vertices, x %.1f..%.1f y %.1f: %s\n",
                          n, (double)lo, (double)hi, (double)MEMF(v + 4u),
                          d == 16384.0f ? "to the right edge" : d != 0.0f ? "to the left edge" : "left centred"); } }
        }
    }
    sub_00179E60_gen();
}

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    /*
     * TODO: Add your overrides here. Examples:
     *
     * if (xbox_va == 0x00012345) return traced_sub_00012345;
     * if (xbox_va == 0x00067890) return stub_00067890;
     * if (xbox_va == 0x000ABCDE) return fixed_sub_000ABCDE;
     */

    (void)xbox_va;
    return (recomp_func_t)0;
}

/* ── ICALL failure logging ─────────────────────────────────── */

/*
 * Called when RECOMP_ICALL cannot resolve a target address.
 * This usually means one of:
 *   - A vtable dispatch to an address not in the dispatch table
 *   - A function pointer loaded from uninitialized or corrupt memory
 *   - A kernel thunk address that the bridge doesn't handle
 *
 * During early bring-up you will see many of these. Most are harmless
 * (the ICALL macro pops the dummy return address and continues).
 * Focus on the ones that cause crashes or incorrect behavior.
 */
void recomp_icall_fail_log(uint32_t va)
{
    fprintf(stderr, "[ICALL] Failed to resolve VA 0x%08X (total calls: %llu)\n",
            va, (unsigned long long)g_icall_count);

    /* Dump last 16 call targets from the ring buffer */
    fprintf(stderr, "  Recent ICALL targets:\n");
    for (int i = 0; i < 16; i++) {
        int idx = (g_icall_trace_idx - 16 + i) & 15;
        if (g_icall_trace[idx])
            fprintf(stderr, "    [%2d] 0x%08X\n", i, g_icall_trace[idx]);
    }
    fflush(stderr);
}

/* An indirect call whose target is not code: a null or wild function pointer.
 *
 * Skipping these is right -- calling a data address is worse -- but skipping
 * them *silently* is not. They almost always arrive inside a loop, so the
 * symptom is a hang with no output rather than a diagnosable null vtable call.
 *
 * Rate-limited per address: a spin can produce millions of these, and the
 * useful information is which addresses occur, not how often.
 */
void recomp_icall_not_code_log(uint32_t va)
{
    enum { SLOTS = 16 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
    }
    hits[i]++;
    /* Report at 1, 10, 100, 1000 ... rather than once. A single line says a
     * wild pointer was skipped; the progression says it is being skipped in a
     * loop, which is the difference between a curiosity and the reason the
     * title is hung. */
    {
        uint64_t n = hits[i];
        while (n >= 10 && n % 10 == 0)
            n /= 10;
        if (n != 1)
            return;
    }
    fprintf(stderr, "[ICALL] target 0x%08X is not code -- skipped %llu time(s) "
                    "(null or wild function pointer, at call #%llu)\n",
            va, (unsigned long long)hits[i],
            (unsigned long long)g_icall_count);
    fflush(stderr);
}

/* ── Untranslated instructions ───────────────────────────────────────────
 *
 * The lifter emits RECOMP_UNIMPL(text, va) at every instruction it has no
 * translation for, in place of the bare comment it used to leave. The
 * instruction is still a no-op; this only stops the omission being silent.
 * RECOMP_UNIMPL_TRAP=1 aborts at the first hit, at the guest address of the
 * cause rather than wherever the damage surfaces.
 *
 * cli and sti are translated here. The title has three pairs, each around a
 * few memory accesses with no branch or call between them: 0x003363CD..DE
 * (an object's fields and the APU's sample counter, read together, on every
 * frame), 0x001CC8EC..F3 (a code patch) and 0x001CF40D..14 (a GDT entry).
 * On the console cli keeps out every interrupt, and with it every DPC and
 * thread switch, until sti. Here that is a raise to HIGH_LEVEL and the lower
 * back to where the thread was: the kernel's one-CPU gate holds DPCs off and
 * interrupts posted meanwhile run at the lower, as they run at sti on the
 * console. Kept per thread, nested, and a stray sti does nothing.
 * RECOMP_CLI=0 leaves them as no-ops, as before. */
#include <stdlib.h>

extern unsigned char xbox_KfRaiseIrql(unsigned char new_irql);
extern void          xbox_KfLowerIrql(unsigned char new_irql);
#if defined(_MSC_VER)
#define CLI_TLS __declspec(thread)
#else
#define CLI_TLS __thread
#endif
static CLI_TLS int           t_cli_depth;
static CLI_TLS unsigned char t_cli_irql;

static int cli_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_CLI"); on = !(e && *e == '0'); }
    return on;
}

void recomp_unimpl(const char *text, uint32_t va)
{
    static int printed, trap = -1;
    int stop;
    int is_cli = text[0] == 'c' && text[1] == 'l' && text[2] == 'i' && !text[3];
    int is_sti = text[0] == 's' && text[1] == 't' && text[2] == 'i' && !text[3];

    if ((is_cli || is_sti) && cli_on()) {
        static int said;
        if (!said) {
            said = 1;
            fprintf(stderr, "[CLI] cli/sti translated: a raise to HIGH_LEVEL until sti "
                            "(first at 0x%08X; RECOMP_CLI=0 for the old no-op)\n", va);
        }
        if (is_cli) {
            if (t_cli_depth++ == 0) t_cli_irql = xbox_KfRaiseIrql(31 /* HIGH_LEVEL */);
        } else if (t_cli_depth > 0 && --t_cli_depth == 0) {
            xbox_KfLowerIrql(t_cli_irql);
        }
        return;
    }

    if (trap < 0) { const char *e = getenv("RECOMP_UNIMPL_TRAP"); trap = e && *e && *e != '0'; }
    stop = trap;
    if (printed < 50 || stop) {
        printed++;
        fprintf(stderr,
                "[UNIMPL] untranslated instruction REACHED: `%s` at 0x%08X"
                " (a no-op; set RECOMP_UNIMPL_TRAP=1 to stop here)\n",
                text, va);
        fflush(stderr);
    }
    if (stop) abort();
}
