/*
 * A few builder threads for a backend: programs and pipelines made off the
 * thread that draws (RECOMP_ASYNC_SHADERS).
 *
 * Making a program the first time the game draws with it -- its shaders
 * compiled, then a pipeline for each blend state it is drawn with -- took
 * 50 to 350 ms a frame on a player's Radeon whenever a scene was seen for
 * the first time: a visible stall. Here that work is a job. The thread that
 * draws hands it over and goes on; a draw whose pipeline is not ready yet is
 * left out for the frame or two it takes (where the front half says that is
 * safe: nv2a_backend.h, draw_hint), or waits for it (where not). A job that
 * no thread has started yet is then simply done by the one waiting, so a
 * draw that has to wait never waits behind other work.
 *
 * Header-only, with everything static: each backend that includes it has a
 * pool of its own, and the build needs no new source file.
 *
 * A job is a struct the backend owns, with an Nv2aJob first; it must stay
 * where it is until nvj_done() says it has finished (or nvj_wait() returns).
 * Its function runs exactly once, on a builder thread or on the waiter's.
 */
#ifndef NV2A_JOBS_H
#define NV2A_JOBS_H

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <unistd.h>
#endif

enum { NVJ_IDLE = 0, NVJ_QUEUED, NVJ_RUNNING, NVJ_DONE };

typedef struct Nv2aJob Nv2aJob;
typedef void (*Nv2aJobFn)(Nv2aJob *);
struct Nv2aJob {
    Nv2aJobFn  fn;
    atomic_int state;            /* NVJ_* */
    Nv2aJob   *next;             /* in the queue, under nvj_mu */
};

static pthread_mutex_t nvj_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  nvj_cv = PTHREAD_COND_INITIALIZER;       /* work to take */
static pthread_cond_t  nvj_done_cv = PTHREAD_COND_INITIALIZER;  /* a job finished */
static Nv2aJob        *nvj_head, *nvj_tail;
static int             nvj_nthreads;
static atomic_uint     nvj_ran_here, nvj_ran_there;   /* by a waiter / by a builder */

static void nvj_run(Nv2aJob *j, int here)
{
    j->fn(j);
    atomic_fetch_add(here ? &nvj_ran_here : &nvj_ran_there, 1);
    /* DONE under the lock, so that a waiter between its check and its wait
     * cannot miss the broadcast. The store is sequentially consistent: what
     * the job wrote is seen by whoever then reads DONE. */
    pthread_mutex_lock(&nvj_mu);
    atomic_store(&j->state, NVJ_DONE);
    pthread_cond_broadcast(&nvj_done_cv);
    pthread_mutex_unlock(&nvj_mu);
}

static void *nvj_main(void *arg)
{
    (void)arg;
    for (;;) {
        Nv2aJob *j;
        pthread_mutex_lock(&nvj_mu);
        while (!nvj_head) pthread_cond_wait(&nvj_cv, &nvj_mu);
        j = nvj_head;
        nvj_head = j->next;
        if (!nvj_head) nvj_tail = NULL;
        j->next = NULL;
        atomic_store(&j->state, NVJ_RUNNING);
        pthread_mutex_unlock(&nvj_mu);
        nvj_run(j, 0);
    }
    return NULL;
}

/* How many builders suit this machine: a third of its processors (the game
 * already keeps two or three busy: the guest, the walker, the device
 * thread), at least one and at most `max`. */
static int nvj_suggest(int max)
{
    long n;
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    n = (long)si.dwNumberOfProcessors;
#else
    n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    n = n / 3;
    if (n < 1) n = 1;
    if (n > max) n = max;
    return (int)n;
}

/* Start `n` builders, with `stack` bytes of stack each (0: the default).
 * Returns how many started; with none, every job runs when it is waited
 * for. Call once. */
static int nvj_start(int n, size_t stack)
{
    int i;
    for (i = 0; i < n; i++) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (stack) pthread_attr_setstacksize(&a, stack);
        if (pthread_create(&t, &a, nvj_main, NULL) == 0) nvj_nthreads++;
        pthread_attr_destroy(&a);
    }
    return nvj_nthreads;
}

/* Hand a job over. `fn` is set by the caller. */
static void nvj_submit(Nv2aJob *j)
{
    j->next = NULL;
    pthread_mutex_lock(&nvj_mu);
    atomic_store(&j->state, NVJ_QUEUED);
    if (nvj_tail) nvj_tail->next = j; else nvj_head = j;
    nvj_tail = j;
    pthread_cond_signal(&nvj_cv);
    pthread_mutex_unlock(&nvj_mu);
}

static int nvj_done(Nv2aJob *j) { return atomic_load(&j->state) == NVJ_DONE; }

/* Until the job has finished: done here and now if no builder has taken it
 * yet, otherwise waited for. A job that was never submitted returns at
 * once. */
static void nvj_wait(Nv2aJob *j)
{
    int st = atomic_load(&j->state);
    if (st == NVJ_DONE || st == NVJ_IDLE) return;
    pthread_mutex_lock(&nvj_mu);
    if (atomic_load(&j->state) == NVJ_QUEUED) {
        Nv2aJob *p = NULL, *q = nvj_head;
        while (q && q != j) { p = q; q = q->next; }
        if (q) {
            if (p) p->next = j->next; else nvj_head = j->next;
            if (nvj_tail == j) nvj_tail = p;
            j->next = NULL;
        }
        atomic_store(&j->state, NVJ_RUNNING);
        pthread_mutex_unlock(&nvj_mu);
        nvj_run(j, 1);
        return;
    }
    while (atomic_load(&j->state) != NVJ_DONE) pthread_cond_wait(&nvj_done_cv, &nvj_mu);
    pthread_mutex_unlock(&nvj_mu);
}

/* RECOMP_ASYNC_SHADERS: unset or 1, on; 0, off (everything built where it
 * is first needed, as before). */
static int nvj_async_wanted(void)
{
    const char *v = getenv("RECOMP_ASYNC_SHADERS");
    return !(v && v[0] == '0');
}

/*
 * The last whole picture held on screen while most of a frame is missing.
 *
 * A draw left out while its pipeline is built costs a frame or two of one
 * object. But a scene's first frame, or a cut to a new camera, can be nearly
 * all new draws, and then the frame shown would be nearly empty -- 4275 of
 * 4276 draws left out in a measured run, and 451 of 454 for ten frames after
 * it -- a black flash where the old code froze. So a frame that left out at
 * least half of its draws (and eight or more) is not shown: the picture
 * shown before it stays up instead, for up to NVJ_HOLD_MAX frames, the way
 * a stall used to look but shorter, and with the game, its sound and its
 * timing running on meanwhile.
 *
 * The backend calls nvj_hold_pick in present, on the thread that draws, with
 * its counters of draws handed to it and draws left out; it gets back the
 * target to show. The earlier picture is the other display buffer, still
 * whole at the moment it is copied (the title is drawing into this one); it
 * is copied once into a target of its own, kept while the hold lasts. With
 * one buffer (or SMAA's one output) there is nothing whole to show, and the
 * frame is shown as it is. RECOMP_ASYNC_HOLD=0: never held.
 */
#define NVJ_HOLD_MAX 30
typedef struct {
    uint64_t skip0;              /* the counters at the last present */
    uint64_t draws0;
    uint32_t last, lw, lh;       /* the whole picture shown last, and its size */
    uint32_t hold, hw, hh;       /* the copy of it shown meanwhile */
    int      run;                /* frames held in a row */
    uint64_t held, events;       /* frames held, holds begun */
} NvjHold;

static int nvj_hold_wanted(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("RECOMP_ASYNC_HOLD");
        on = !(v && v[0] == '0');
    }
    return on;
}

typedef uint32_t (*NvjTargetNew)(uint32_t pw, uint32_t ph);
typedef void     (*NvjTargetFree)(uint32_t rt);
typedef void     (*NvjTargetCopy)(uint32_t src, uint32_t sx, uint32_t sy, uint32_t dst,
                                  uint32_t dx, uint32_t dy, uint32_t w, uint32_t h);

static uint32_t nvj_hold_pick(NvjHold *H, uint32_t rt, uint32_t pw, uint32_t ph,
                              uint64_t skipped, uint64_t draws,
                              NvjTargetNew tnew, NvjTargetFree tfree, NvjTargetCopy tcopy)
{
    uint64_t sk = skipped - H->skip0, dr = draws - H->draws0;
    int bad = sk >= 8 && sk * 2 >= dr;
    H->skip0 = skipped; H->draws0 = draws;
    if (bad && H->run < NVJ_HOLD_MAX && nvj_hold_wanted()) {
        if (!H->hold) {
            if (!H->last || H->last == rt || H->lw != pw || H->lh != ph) goto show;
            H->hold = tnew(pw, ph);
            if (!H->hold) goto show;
            H->hw = pw; H->hh = ph;
            tcopy(H->last, 0, 0, H->hold, 0, 0, pw, ph);
            H->events++;
            if (H->events <= 100)
                fprintf(stderr, "[ASYNC] the last picture held: %llu of %llu draws left out while "
                        "their pipelines are built\n", (unsigned long long)sk, (unsigned long long)dr);
        }
        H->run++;
        H->held++;
        return H->hold;
    }
show:
    if (!bad) {
        if (H->hold) { tfree(H->hold); H->hold = 0; }
        H->run = 0;
        H->last = rt; H->lw = pw; H->lh = ph;
    }
    return rt;
}

#endif /* NV2A_JOBS_H */
