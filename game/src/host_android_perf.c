/*
 * What the game asks of Android for a steady frame rate: the busy threads on
 * the big cores, and an ADPF performance-hint session that tells the system
 * how much CPU each frame takes, so it raises the clocks before the game
 * falls behind rather than after.
 *
 * After the ideas of takedawn's src/video/android_perf.c (MIT), done from
 * outside: no thread registers itself. A watcher thread reads every thread
 * of the process from /proc/self/task each 2 s, and the ones that used more
 * than a fifth of a core since the last look count as hot:
 *
 *   big cores  a hot thread may run on the big cores only (cpu_capacity, or
 *              cpuinfo_max_freq, at least 60 % of the largest). Left alone,
 *              the scheduler parks a busy audio or pushbuffer thread on a
 *              little core, where it sets the pace for everything.
 *   prime core the hottest thread -- the pushbuffer walker, busy most of
 *              every frame and the one that sets the frame rate -- gets the
 *              fastest core to itself (the largest cpu_capacity; cpu7 at
 *              3.2 GHz on a Snapdragon 8-class part), and the other hot
 *              threads keep off it. Left to the scheduler, the walker sat on
 *              the middle cluster below its top clock while the prime core
 *              idled at 0.6-1.7 GHz.
 *   ADPF       one APerformanceHint session (API 33) for the hot threads,
 *              with a 16.67 ms target. Every 16.67 ms it is told the most CPU
 *              any of them used in that time -- their own CPU time, so a
 *              thread that sleeps or waits asks for nothing. A thread busy
 *              for the whole window cannot report more than the window, which
 *              reads as "on target" exactly when it is falling behind; such a
 *              window is reported as a fifth over the target instead.
 *
 * PUNISHER_BIGCORES=0 / PUNISHER_ADPF=0 turn those off, for A/B. The prime
 * core and the late-window report are opt-in, PUNISHER_PRIME=1 and
 * PUNISHER_ADPF_SAT=1: measured on the tablet, the prime core was capped
 * below the middle cluster and the report only added heat.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <android/api-level.h>

#define MAX_THREADS 128
#define MAX_HOT     8
#define TARGET_NS   16666667ll

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
static APerformanceHintManager *(*ph_get)(void);
static APerformanceHintSession *(*ph_create)(APerformanceHintManager *, const int32_t *,
                                             size_t, int64_t);
static int (*ph_report)(APerformanceHintSession *, int64_t);
static int (*ph_set_threads)(APerformanceHintSession *, const int32_t *, size_t);
static void (*ph_close)(APerformanceHintSession *);

static cpu_set_t s_big, s_prime, s_rest;   /* rest: the big cores but the prime */
static int s_nbig, s_nprime, s_nrest, s_ncpu;
static int s_prime_tid;                     /* the thread on the prime core */
static int s_adpf_sat;                      /* report a full window as late */

/* where: 0 not placed, 1 big cores, 2 big cores but the prime, 3 prime */
struct task { int tid; long long ticks; double busy; int seen, hot, where; clockid_t clock; };
static struct task s_tasks[MAX_THREADS];

static int env_on(const char *name)
{
    const char *v = getenv(name);
    return !(v && v[0] == '0');
}

static long read_long(const char *path)
{
    FILE *f = fopen(path, "r");
    long v = -1;
    if (f) {
        if (fscanf(f, "%ld", &v) != 1)
            v = -1;
        fclose(f);
    }
    return v;
}

/* The big cores: capacity (or max frequency) at least 60 % of the largest. */
static void find_big_cores(void)
{
    long cap[64], max = 0;
    char path[128];

    s_ncpu = (int)sysconf(_SC_NPROCESSORS_CONF);
    if (s_ncpu > 64) s_ncpu = 64;
    for (int c = 0; c < s_ncpu; c++) {
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
        cap[c] = read_long(path);
        if (cap[c] <= 0) {
            snprintf(path, sizeof path,
                     "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
            cap[c] = read_long(path);
        }
        if (cap[c] > max) max = cap[c];
    }
    CPU_ZERO(&s_big);
    CPU_ZERO(&s_prime);
    CPU_ZERO(&s_rest);
    for (int c = 0; c < s_ncpu; c++)
        if (max > 0 && cap[c] * 10 >= max * 6) {
            CPU_SET(c, &s_big);
            s_nbig++;
            if (cap[c] == max) { CPU_SET(c, &s_prime); s_nprime++; }
            else               { CPU_SET(c, &s_rest);  s_nrest++; }
        }
    fprintf(stderr, "[ANDROID-PERF] %d cores, %d big:", s_ncpu, s_nbig);
    for (int c = 0; c < s_ncpu; c++)
        if (CPU_ISSET(c, &s_big)) fprintf(stderr, " %d%s", c, CPU_ISSET(c, &s_prime) ? "*" : "");
    fprintf(stderr, " (* prime)\n");
}

static long long task_ticks(int tid)
{
    char path[64], buf[512], *p;
    unsigned long long ut = 0, st = 0;
    FILE *f;

    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    if (!(f = fopen(path, "r")))
        return -1;
    if (!fgets(buf, sizeof buf, f)) { fclose(f); return -1; }
    fclose(f);
    /* After the ")" that ends the name: state is field 3; utime, stime are
     * 14 and 15. */
    if (!(p = strrchr(buf, ')')))
        return -1;
    if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu",
               &ut, &st) != 2)
        return -1;
    return (long long)(ut + st);
}

static struct task *task_slot(int tid)
{
    struct task *free_slot = NULL;
    for (int i = 0; i < MAX_THREADS; i++) {
        if (s_tasks[i].tid == tid) return &s_tasks[i];
        if (!s_tasks[i].tid && !free_slot) free_slot = &s_tasks[i];
    }
    if (free_slot) {
        memset(free_slot, 0, sizeof *free_slot);
        free_slot->tid = tid;
        free_slot->ticks = -1;
        /* A thread's CPU-time clock, by tid (the kernel's encoding:
         * CPUCLOCK_SCHED | CPUCLOCK_PERTHREAD). */
        free_slot->clock = (clockid_t)((~(unsigned)tid << 3) | 6);
    }
    return free_slot;
}

static void place(struct task *t, int where)
{
    const cpu_set_t *set = where == 3 ? &s_prime : where == 2 ? &s_rest : &s_big;
    if (t->where == where)
        return;
    if (sched_setaffinity(t->tid, sizeof *set, set) == 0)
        t->where = where;
}

/* Look over the threads: who is hot, pin them, return the hot tids. */
static int scan(int big, int prime, int32_t *hot, long hz, double secs)
{
    struct task *hottest = NULL;
    /* A prime core is worth a thread of its own only if one stands apart:
     * a single core holding the prime, and big cores besides it. */
    int use_prime = big && prime && s_nprime == 1 && s_nrest > 0
                    && s_nbig > 0 && s_nbig < s_ncpu;

    DIR *d = opendir("/proc/self/task");
    struct dirent *e;
    int n = 0;

    if (!d)
        return 0;
    for (int i = 0; i < MAX_THREADS; i++)
        s_tasks[i].seen = 0;
    while ((e = readdir(d))) {
        int tid = atoi(e->d_name);
        struct task *t;
        long long ticks;
        if (tid <= 0 || !(t = task_slot(tid)))
            continue;
        t->seen = 1;
        ticks = task_ticks(tid);
        if (ticks < 0)
            continue;
        if (t->ticks >= 0) {
            t->busy = (double)(ticks - t->ticks) / (double)hz / secs;
            t->hot = t->busy > 0.2;
        }
        t->ticks = ticks;
        if (t->hot && n < MAX_HOT)
            hot[n++] = tid;
        if (t->hot && (!hottest || t->busy > hottest->busy))
            hottest = t;
    }
    closedir(d);
    /* The prime core goes to the hottest thread if it is busy most of the
     * time (over 60 %), and moves only when another one is clearly hotter:
     * the walker and its neighbours trade places by a few percent from one
     * look to the next, and each move costs the moved thread its cache. */
    if (use_prime && hottest && hottest->busy > 0.6 && hottest->tid != s_prime_tid) {
        struct task *cur = NULL;
        for (int i = 0; i < MAX_THREADS; i++)
            if (s_tasks[i].tid && s_tasks[i].tid == s_prime_tid) cur = &s_tasks[i];
        if (!cur || !cur->seen || hottest->busy > cur->busy + 0.15) {
            s_prime_tid = hottest->tid;
            fprintf(stderr, "[ANDROID-PERF] prime core for tid %d (%.0f%% busy)\n",
                    hottest->tid, hottest->busy * 100.0);
        }
    }
    if (big && s_nbig > 0 && s_nbig < s_ncpu)
        for (int i = 0; i < MAX_THREADS; i++) {
            struct task *t = &s_tasks[i];
            if (!t->tid || !t->seen)
                continue;
            if (use_prime && t->tid == s_prime_tid)
                place(t, 3);
            else if (t->hot || t->where)
                place(t, use_prime ? 2 : 1);
        }
    for (int i = 0; i < MAX_THREADS; i++)
        if (s_tasks[i].tid && !s_tasks[i].seen)
            s_tasks[i].tid = 0;          /* gone */
    return n;
}

static int64_t thread_cpu_ns(int tid)
{
    struct task *t = task_slot(tid);
    struct timespec ts;
    if (!t || clock_gettime(t->clock, &ts) != 0)
        return -1;
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static void *perf_thread(void *arg)
{
    int big = env_on("PUNISHER_BIGCORES"), adpf = env_on("PUNISHER_ADPF");
    /* Both off unless asked: on the TB390FU the prime core (cpu7) stayed
     * capped at 1.67 GHz under load, slower than the middle cluster the
     * walker left (52 -> 44 fps on the heaviest frame), and reporting full
     * windows as late ran it hotter (99.5 C peak against 83). */
    const char *pv = getenv("PUNISHER_PRIME"), *sv = getenv("PUNISHER_ADPF_SAT");
    int prime = pv && pv[0] == '1';
    long hz = sysconf(_SC_CLK_TCK);
    APerformanceHintManager *mgr = NULL;
    APerformanceHintSession *session = NULL;
    int32_t hot[MAX_HOT], session_tids[MAX_HOT];
    int nhot = 0, nsession = 0;
    int64_t last_cpu[MAX_HOT] = { 0 };
    struct timespec next;
    int tick = 0;
    (void)arg;
    s_adpf_sat = sv && sv[0] == '1';

    if (hz <= 0) hz = 100;
    find_big_cores();
    if (adpf && android_get_device_api_level() >= 33) {
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            ph_get = dlsym(lib, "APerformanceHint_getManager");
            ph_create = dlsym(lib, "APerformanceHint_createSession");
            ph_report = dlsym(lib, "APerformanceHint_reportActualWorkDuration");
            ph_set_threads = dlsym(lib, "APerformanceHint_setThreads");
            ph_close = dlsym(lib, "APerformanceHint_closeSession");
        }
        if (ph_get && ph_create && ph_report && ph_close)
            mgr = ph_get();
        fprintf(stderr, "[ANDROID-PERF] ADPF %s\n", mgr ? "available" : "not available");
    }
    fprintf(stderr, "[ANDROID-PERF] big-core placement %s\n",
            big && s_nbig > 0 && s_nbig < s_ncpu ? "on" : "off");

    clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        /* Every 2 s (120 ticks of 16.67 ms): who is hot. */
        if (tick % 120 == 0) {
            nhot = scan(big, prime, hot, hz, tick ? 2.0 : 1.0);
            if (mgr && nhot > 0) {
                int same = nhot == nsession;
                for (int i = 0; same && i < nhot; i++)
                    same = hot[i] == session_tids[i];
                if (!same) {
                    if (session && ph_set_threads
                            && ph_set_threads(session, hot, (size_t)nhot) == 0) {
                        /* kept the session, new threads */
                    } else {
                        if (session) ph_close(session);
                        session = ph_create(mgr, hot, (size_t)nhot, TARGET_NS);
                    }
                    memcpy(session_tids, hot, sizeof(int32_t) * (size_t)nhot);
                    nsession = nhot;
                    for (int i = 0; i < nhot; i++)
                        last_cpu[i] = thread_cpu_ns(hot[i]);
                    if (tick == 0 || !session)
                        fprintf(stderr, "[ANDROID-PERF] ADPF session for %d threads: %s\n",
                                nhot, session ? "ok" : "refused");
                }
            }
        }
        /* Every frame: the most CPU one hot thread used in it. */
        if (session && nsession > 0) {
            int64_t worst = 0;
            for (int i = 0; i < nsession; i++) {
                int64_t c = thread_cpu_ns(session_tids[i]);
                if (c >= 0 && last_cpu[i] > 0 && c - last_cpu[i] > worst)
                    worst = c - last_cpu[i];
                if (c >= 0) last_cpu[i] = c;
            }
            /* Busy the whole window: behind, not on target (see the top). */
            if (s_adpf_sat && worst >= TARGET_NS * 95 / 100)
                worst = TARGET_NS * 6 / 5;
            if (worst > 0)
                ph_report(session, worst);
        }
        tick++;
        next.tv_nsec += TARGET_NS;
        while (next.tv_nsec >= 1000000000l) { next.tv_nsec -= 1000000000l; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    return NULL;
}

void punisher_android_perf_start(void);
void punisher_android_perf_start(void)
{
    pthread_t th;
    if (pthread_create(&th, NULL, perf_thread, NULL) == 0) {
        pthread_setname_np(th, "punisher-perf");
        pthread_detach(th);
    }
}
