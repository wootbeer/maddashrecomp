/*
 * Android: the game's threads on fast cores (from Worms Armageddon Recomp's
 * perf.cpp, wootbeer/warecomp, ours).
 *
 * The game advances once a frame at 60 frames a second, so below 60 it
 * plays slowly. A frame is a chain of steps on several threads (the game's,
 * the renderer's, the sound's), each idle part of the time, and Android's
 * scheduler keeps such lightly loaded threads on its slow cores at low
 * clocks: in Worms Armageddon Recomp a mid-range phone (Adreno 619) fell
 * from 55 to 36 fps as the same work took longer, and these two changes
 * brought it close to 60. So every 10 seconds the threads that used at
 * least 2 % of a core over the last 10 s are told to Android through the
 * Performance Hint API (Android 13+, looked up at run time), with each
 * frame's working time against 16.7 ms; where a phone has no hint support
 * (its sessions fail), those threads are kept on its fastest cores (the
 * highest top clock; only where the cores differ). The log says which.
 *
 * Also one log line every 10 s with the busiest threads, for shared logs.
 *
 * mdr_android_perf_frame: the game thread, once a frame (D3DDevice_Present,
 * d3d_hle.c), with the time the frame worked (not its wait for the vblank).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <SDL3/SDL.h>

#include "android/android_perf.h"

#define MAX_THREADS  256
#define TARGET_NS    16666667LL     /* 60 fps */

typedef struct { int tid; long long ticks; char name[20]; } thread_time;
typedef struct { int tid; double percent; char name[20]; } thread_use;

/* Each of the process's threads' CPU time (user + system, clock ticks). */
static int read_thread_times(thread_time *out, int max)
{
    DIR *dir = opendir("/proc/self/task");
    struct dirent *e;
    int n = 0;

    if (!dir)
        return 0;
    while (n < max && (e = readdir(dir)) != NULL) {
        int tid = atoi(e->d_name);
        char path[64], line[512];
        FILE *f;
        size_t len;
        const char *open, *close;
        unsigned long long ut = 0, st = 0;

        if (tid <= 0)
            continue;
        snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
        if (!(f = fopen(path, "r")))
            continue;
        len = fread(line, 1, sizeof line - 1, f);
        fclose(f);
        line[len] = 0;
        /* the name is in parentheses and may hold spaces */
        open = strchr(line, '(');
        close = strrchr(line, ')');
        if (!open || !close || close < open)
            continue;
        if (sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
            continue;
        out[n].tid = tid;
        out[n].ticks = (long long)(ut + st);
        snprintf(out[n].name, sizeof out[n].name, "%.*s", (int)(close - open - 1), open + 1);
        n++;
    }
    closedir(dir);
    return n;
}

static int cmp_use(const void *a, const void *b)
{
    double d = ((const thread_use *)b)->percent - ((const thread_use *)a)->percent;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

/* Each thread's use of one core (percent) since the last call, busiest
 * first. */
static int thread_uses(thread_use *use, double window_s)
{
    static thread_time before[MAX_THREADS], now[MAX_THREADS];
    static int nbefore;
    double ticks_per_s = (double)sysconf(_SC_CLK_TCK);
    int n = read_thread_times(now, MAX_THREADS);

    for (int i = 0; i < n; i++) {
        long long was = 0;
        for (int j = 0; j < nbefore; j++)
            if (before[j].tid == now[i].tid) {
                was = before[j].ticks;
                break;
            }
        use[i].tid = now[i].tid;
        use[i].percent = 100.0 * (double)(now[i].ticks - was) / ticks_per_s / window_s;
        memcpy(use[i].name, now[i].name, sizeof use[i].name);
    }
    memcpy(before, now, sizeof(thread_time) * (size_t)n);
    nbefore = n;
    qsort(use, (size_t)n, sizeof *use, cmp_use);
    return n;
}

/* ── Performance Hint API (Android 13+; setThreads 14+) ──────────────── */

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
static APerformanceHintManager *(*hint_manager_fn)(void);
static APerformanceHintSession *(*hint_create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
static int (*hint_report)(APerformanceHintSession *, int64_t);
static int (*hint_set_threads)(APerformanceHintSession *, const pid_t *, size_t);
static void (*hint_close)(APerformanceHintSession *);
static APerformanceHintManager *hint_manager;
static APerformanceHintSession *hint_session;
static int32_t hint_tids[16];
static int hint_ntids;
static bool hint_looked_up, hint_failed;

static void hint_look_up(void)
{
    void *lib = dlopen("libandroid.so", RTLD_NOW);
    int64_t (*rate)(APerformanceHintManager *);

    hint_looked_up = true;
    if (!lib)
        return;
    hint_manager_fn = (APerformanceHintManager *(*)(void))dlsym(lib, "APerformanceHint_getManager");
    hint_create = (APerformanceHintSession *(*)(APerformanceHintManager *, const int32_t *, size_t, int64_t))
        dlsym(lib, "APerformanceHint_createSession");
    hint_report = (int (*)(APerformanceHintSession *, int64_t))dlsym(lib, "APerformanceHint_reportActualWorkDuration");
    hint_set_threads = (int (*)(APerformanceHintSession *, const pid_t *, size_t))dlsym(lib, "APerformanceHint_setThreads");
    hint_close = (void (*)(APerformanceHintSession *))dlsym(lib, "APerformanceHint_closeSession");
    rate = (int64_t (*)(APerformanceHintManager *))dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos");
    if (hint_manager_fn && hint_create && hint_report && hint_close)
        hint_manager = hint_manager_fn();
    if (hint_manager && rate)       /* -1: no hint support underneath (sessions fail) */
        SDL_Log("perf: performance hints: preferred update rate %lld ns", (long long)rate(hint_manager));
    else if (!hint_manager)
        SDL_Log("perf: performance hints: not available on this Android version");
}

static int cmp_tid(const void *a, const void *b)
{
    return *(const int32_t *)a - *(const int32_t *)b;
}

/* The threads that used at least 2 % of a core, at most 16. */
static void hint_update(const thread_use *use, int n)
{
    int32_t want[16];
    int nwant = 0;

    if (!hint_looked_up)
        hint_look_up();
    if (!hint_manager)
        return;
    for (int i = 0; i < n && nwant < 16; i++)
        if (use[i].percent >= 2.0)
            want[nwant++] = use[i].tid;
    qsort(want, (size_t)nwant, sizeof *want, cmp_tid);
    if (!nwant || (nwant == hint_ntids && !memcmp(want, hint_tids, sizeof *want * (size_t)nwant)))
        return;
    if (hint_session && hint_set_threads && hint_set_threads(hint_session, (const pid_t *)want, (size_t)nwant) == 0) {
        memcpy(hint_tids, want, sizeof want);
        hint_ntids = nwant;
        return;
    }
    if (hint_session) {
        hint_close(hint_session);
        hint_session = NULL;
    }
    hint_session = hint_create(hint_manager, want, (size_t)nwant, TARGET_NS);
    if (hint_session) {
        memcpy(hint_tids, want, sizeof want);
        hint_ntids = nwant;
        SDL_Log("perf: performance hints: on, %d threads, 16.7 ms frames", nwant);
    } else {
        hint_ntids = 0;
        if (!hint_failed)
            SDL_Log("perf: performance hints: the session couldn't be made (not supported by this phone)");
        hint_failed = true;
        hint_manager = NULL;
    }
}

/* ── The fast cores, where hints aren't supported ─────────────────────── */

static cpu_set_t fast_set;
static int fast_count;
static bool fast_looked_up;
static int moved[64], nmoved;

static void fast_look_up(void)
{
    long khz[64] = { 0 }, best = 0;
    int ncpus = 0;
    char list[256] = "";

    fast_looked_up = true;
    CPU_ZERO(&fast_set);
    for (int cpu = 0; cpu < 64; cpu++) {
        char path[96];
        FILE *f;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        if (!(f = fopen(path, "r")))
            continue;
        if (fscanf(f, "%ld", &khz[cpu]) == 1 && khz[cpu] > 0) {
            ncpus++;
            if (khz[cpu] > best)
                best = khz[cpu];
        } else {
            khz[cpu] = 0;
        }
        fclose(f);
    }
    for (int cpu = 0; cpu < 64; cpu++)
        if (khz[cpu] && khz[cpu] == best) {
            CPU_SET(cpu, &fast_set);
            fast_count++;
            snprintf(list + strlen(list), sizeof list - strlen(list), "%s%d", list[0] ? "," : "", cpu);
        }
    if (fast_count == 0 || fast_count == ncpus) {
        fast_count = 0;             /* all alike (or unknown): nothing to do */
        return;
    }
    SDL_Log("perf: fast cores: cpu %s of %d (%ld MHz)", list, ncpus, best / 1000);
}

static void fast_move(const thread_use *use, int n)
{
    int newly = 0;

    if (!fast_looked_up)
        fast_look_up();
    if (!fast_count)
        return;
    for (int i = 0; i < n && nmoved < (int)SDL_arraysize(moved); i++) {
        bool done = false;
        if (use[i].percent < 2.0)
            continue;
        for (int k = 0; k < nmoved; k++)
            done |= moved[k] == use[i].tid;
        if (!done && sched_setaffinity(use[i].tid, sizeof fast_set, &fast_set) == 0) {
            moved[nmoved++] = use[i].tid;
            newly++;
        }
    }
    if (newly)
        SDL_Log("perf: fast cores: %d more threads kept there (%d in all)", newly, nmoved);
}

void mdr_android_perf_frame(uint64_t work_ns)
{
    static thread_use use[MAX_THREADS];
    static Uint64 window_start, last;
    Uint64 now = SDL_GetTicksNS();
    double window_s;
    int n;

    if (!window_start || now - last > 2000000000ull) {
        /* the first frame, or after a long pause (the options open, the
         * app in the background): a new window, the threads' times anew */
        thread_uses(use, 1.0);
        window_start = last = now;
        return;
    }
    last = now;
    if (hint_session)
        hint_report(hint_session, (int64_t)work_ns);
    window_s = (double)(now - window_start) / 1e9;
    if (window_s < 10.0)
        return;
    n = thread_uses(use, window_s);
    {
        char text[256] = "";
        for (int i = 0; i < n && i < 8 && use[i].percent >= 5.0; i++)
            snprintf(text + strlen(text), sizeof text - strlen(text), "%s%s %.0f%%", i ? ", " : "",
                     use[i].name, use[i].percent);
        SDL_Log("perf: busiest threads: %s", text[0] ? text : "none over 5%");
    }
    hint_update(use, n);
    if (!hint_session)
        fast_move(use, n);
    window_start = now;
}
