/* Android's performance hints (ADPF, APerformanceHint, API 33) for the threads the Mac waits on.

   The guest's CPUs are threads that run translated code flat out while the Mac has work and sleep in
   WFI when it has none. The kernel's governor sees each one's load only after it has run a while on
   whatever core it was on, and on a phone that is often a slow core at a low clock: a burst of the
   Mac's work (a window opening, a spawn) starts there. A hint session tells the governor how long
   each period's work took against a target, so it moves the threads to faster cores and raises
   their clocks while the work is late, and lets them go when it is not.

   One session holds the guest's CPU threads (registered as they start, hv_adpf_add_self) and the
   GPU's (found by name: hengevm.pvg, hengevm.display, hengevm.gpuwait, metal2vulkan-*). Every
   period (16.7 ms) it reports the most CPU time any of them used in it, against a target of three
   quarters of the period: a CPU busy all the period reports more than the target, an idle one
   little. Threads are rescanned every two seconds and the session's set updated when it changes
   (setThreads, API 34; a new session before). A device that refuses the whole set gets half of it,
   down to one thread, CPU threads first.

   Idea after iDroid's gpu/host/frame_hint.hpp (tiann/iDroid): there a session over the GPU host's
   threads took a phone's Home Screen drag from 83-93 to 100-109 frames a second.

   HV_ADPF=0 turns it off at start; the knob HV_ADPF (Native.knob) turns it off and on while the
   Mac runs (off closes the session). */
#include "adpf.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;

static struct {
    APerformanceHintManager *(*get_manager)(void);
    APerformanceHintSession *(*create)(APerformanceHintManager *, const int32_t *, size_t, int64_t);
    int (*report)(APerformanceHintSession *, int64_t);
    int (*set_threads)(APerformanceHintSession *, const int32_t *, size_t);
    void (*close)(APerformanceHintSession *);
} api;

#define MAX_TIDS 64
#define PERIOD_NS 16666667ll

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t cpu_tids[16];
static int ncpu_tids;
static volatile int enabled = 1;
static int started;

/* Which of the phone's cores run the guest's CPUs. Left to the kernel, the threads wander every few seconds between the two
   fastest cores and the rest, which share no L2 cache (Snapdragon 8 Elite), and translated code needs a lot of it.
   HV_AFFINITY (also a knob of the running Mac, without a flush):
   0 anywhere; 1 the cores below the fastest kind, whichever; 2 the same, a core each; 3 guest CPUs 0 and 1 on the fastest
   kind, the others below; 4 as 3, a core each. */
static int affinity = -1;

static void place(int i) {
    int n = (int)sysconf(_SC_NPROCESSORS_CONF), freq[64] = {0}, top = 0, fast[64], slow[64], nf = 0, ns = 0;
    if (n > 64) n = 64;
    for (int c = 0; c < n; c++) {
        char p[96];
        snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        FILE *f = fopen(p, "r");
        if (f) {
            if (fscanf(f, "%d", &freq[c]) != 1) freq[c] = 0;
            fclose(f);
        }
        if (freq[c] > top) top = freq[c];
    }
    for (int c = 0; c < n; c++)
        if (freq[c] == top) fast[nf++] = c;
        else slow[ns++] = c;
    cpu_set_t set;
    CPU_ZERO(&set);
    int on_fast = affinity >= 3 && i < nf && i < 2, one = affinity == 2 || affinity == 4;
    const int *l = on_fast ? fast : slow;
    int k = on_fast ? nf : ns, j = affinity == 4 && !on_fast ? i - (nf < 2 ? nf : 2) : i;
    if (affinity <= 0 || !ns) {
        for (int c = 0; c < n; c++) CPU_SET(c, &set);
    } else if (one) CPU_SET(l[j % k], &set);
    else
        for (int c = 0; c < k; c++) CPU_SET(l[c], &set);
    int r = sched_setaffinity(cpu_tids[i], sizeof set, &set);
    fprintf(stderr, "hayate: guest CPU %d (thread %d): affinity %d, %d fast and %d other cores%s\n", i, cpu_tids[i], affinity, nf, ns,
            r ? ": refused" : "");
}

void hv_adpf_add_self(void) {
    pthread_mutex_lock(&lock);
    if (ncpu_tids < (int)(sizeof cpu_tids / sizeof *cpu_tids)) {
        cpu_tids[ncpu_tids++] = gettid();
        if (affinity < 0) affinity = getenv("HV_AFFINITY") ? atoi(getenv("HV_AFFINITY")) : 0;
        if (affinity > 0) place(ncpu_tids - 1);
    }
    pthread_mutex_unlock(&lock);
}

void hv_affinity_set(int mode) {
    pthread_mutex_lock(&lock);
    affinity = mode;
    for (int i = 0; i < ncpu_tids; i++) place(i);
    pthread_mutex_unlock(&lock);
}

void hv_adpf_set(int on) {
    enabled = on;
    fprintf(stderr, "hayate: adpf %s\n", on ? "on" : "off");
}

static int gpu_thread(const char *comm) {
    /* Persistent GPU pipeline threads only; exclude transient shader/handler threads (metal2vulkan-ha/pi)
       whose creation/exit churn forces repeated ADPF setThreads Binder IPCs. */
    return !strncmp(comm, "hengevm.pvg", 11) || !strncmp(comm, "hengevm.display", 15) ||
           !strncmp(comm, "hengevm.gpuwait", 15) || !strncmp(comm, "metal2vulkan-sc", 15) ||
           !strncmp(comm, "metal2vulkan-qu", 15);
}

/* The threads to hint: the guest's CPUs first, then the GPU's. */
static int scan(int32_t *out) {
    int n = 0;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < ncpu_tids && n < MAX_TIDS; i++) out[n++] = cpu_tids[i];
    pthread_mutex_unlock(&lock);
    DIR *d = opendir("/proc/self/task");
    if (!d) return n;
    struct dirent *e;
    while ((e = readdir(d)) && n < MAX_TIDS) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[64], comm[32] = {0};
        snprintf(path, sizeof path, "/proc/self/task/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t k = read(fd, comm, sizeof comm - 1);
        close(fd);
        if (k <= 0) continue;
        comm[strcspn(comm, "\n")] = 0;
        if (gpu_thread(comm)) out[n++] = atoi(e->d_name);
    }
    closedir(d);
    return n;
}

/* A thread's CPU time (Linux's per-thread CPU clock of a tid of this process: MAKE_THREAD_CPUCLOCK(tid, SCHED)). */
static int64_t cpu_ns(int32_t tid) {
    clockid_t c = (clockid_t)((~(unsigned)tid) << 3 | 6);
    struct timespec ts;
    if (clock_gettime(c, &ts) != 0) return -1;
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

static int same(const int32_t *a, int na, const int32_t *b, int nb) {
    return na == nb && !memcmp(a, b, sizeof *a * (size_t)na);
}

static void *adpf_thread(void *unused) {
    (void)unused;
    pthread_setname_np(pthread_self(), "hengevm.adpf");
    APerformanceHintManager *mgr = api.get_manager();
    if (!mgr) {
        fprintf(stderr, "hayate: adpf: no hint manager\n");
        return NULL;
    }
    APerformanceHintSession *s = NULL;
    int32_t want[MAX_TIDS], held[MAX_TIDS];
    int nwant = 0, nheld = 0, cap = MAX_TIDS;
    int64_t last[MAX_TIDS];
    int64_t next_scan = 0, t = now_ns(), reports = 0, late = 0;
    for (;;) {
        t += PERIOD_NS;
        struct timespec ts = {.tv_sec = t / 1000000000ll, .tv_nsec = t % 1000000000ll};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        int64_t now = now_ns();
        if (now - t > 4 * PERIOD_NS) t = now; /* asleep a while (the device dozed): start the periods again */
        if (!enabled) {
            if (s) api.close(s), s = NULL, nheld = 0;
            continue;
        }
        if (now >= next_scan) {
            next_scan = now + (s && nwant > ncpu_tids ? 5000000000ll : 2000000000ll);
            int32_t found[MAX_TIDS];
            int n = scan(found);
            if (n > cap) n = cap;
            if (!same(found, n, want, nwant) || !s) {
                memcpy(want, found, sizeof *found * (size_t)n);
                nwant = n;
                int ok = 0;
                while (nwant > 0 && !ok) {
                    if (s && api.set_threads) {
                        ok = api.set_threads(s, want, (size_t)nwant) == 0;
                        if (!ok) {
                            /* Re-scan once in case a transient metal2vulkan-* worker exited between scan and setThreads. */
                            int n2 = scan(found);
                            if (n2 > cap) n2 = cap;
                            if (n2 > 0 && n2 != nwant) {
                                memcpy(want, found, sizeof *found * (size_t)n2);
                                nwant = n2;
                                ok = api.set_threads(s, want, (size_t)nwant) == 0;
                            }
                        }
                    } else {
                        if (s) api.close(s);
                        s = api.create(mgr, want, (size_t)nwant, PERIOD_NS * 3 / 4);
                        ok = s != NULL;
                    }
                    if (!ok) cap = nwant = nwant / 2; /* refused: fewer threads, the CPUs' first */
                }
                if (ok) {
                    if (nwant == cap && cap < MAX_TIDS) cap = MAX_TIDS;
                    memcpy(held, want, sizeof *want * (size_t)nwant);
                    nheld = nwant;
                    for (int i = 0; i < nheld; i++) last[i] = cpu_ns(held[i]);
                    fprintf(stderr, "hayate: adpf session of %d threads\n", nheld);
                } else {
                    fprintf(stderr, "hayate: adpf: the device refuses a session\n");
                    if (s) api.close(s), s = NULL;
                    nheld = 0;
                    next_scan = now + 30000000000ll;
                }
            }
        }
        if (!s || !nheld) continue;
        int64_t most = 0;
        for (int i = 0; i < nheld; i++) {
            int64_t c = cpu_ns(held[i]);
            if (c < 0) continue; /* gone: the next scan drops it */
            if (last[i] >= 0 && c > last[i] && c - last[i] > most) most = c - last[i];
            last[i] = c;
        }
        if (most < 1000) most = 1000; /* a report must be positive */
        api.report(s, most);
        reports++;
        if (most > PERIOD_NS * 3 / 4) late++;
        if (reports % 3600 == 0)
            fprintf(stderr, "hayate: adpf %lld reports, %lld%% over target\n", (long long)reports,
                    (long long)(late * 100 / reports));
    }
    return NULL;
}

void hv_adpf_start(void) {
    if (started) return;
    started = 1;
    const char *e = getenv("HV_ADPF");
    if (e && !atoi(e)) enabled = 0;
    void *h = dlopen("libandroid.so", RTLD_NOW);
    if (!h) return;
    api.get_manager = (APerformanceHintManager * (*)(void)) dlsym(h, "APerformanceHint_getManager");
    api.create = (APerformanceHintSession * (*)(APerformanceHintManager *, const int32_t *, size_t, int64_t))
        dlsym(h, "APerformanceHint_createSession");
    api.report = (int (*)(APerformanceHintSession *, int64_t))dlsym(h, "APerformanceHint_reportActualWorkDuration");
    api.set_threads = (int (*)(APerformanceHintSession *, const int32_t *, size_t))dlsym(h, "APerformanceHint_setThreads");
    api.close = (void (*)(APerformanceHintSession *))dlsym(h, "APerformanceHint_closeSession");
    if (!api.get_manager || !api.create || !api.report || !api.close) {
        fprintf(stderr, "hayate: adpf: no APerformanceHint (API 33)\n");
        return;
    }
    pthread_t th;
    pthread_create(&th, NULL, adpf_thread, NULL);
    pthread_detach(th);
}
