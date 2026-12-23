/* The memory balloon driven by the phone's free memory (HV_BALLOON_AUTO).

   A guest given 4 GB fills it all with its file cache, and Android sees every page of it as the app's: it
   compresses them into zram and, short of memory, its low-memory killer ends the whole machine (Fold7
   2026-12-13: killed in the foreground during a video, the phone's MemAvailable ~1 GB). Here, when the phone
   runs short, the guest is asked through its balloon (devices/virtio_balloon.c) to hand pages back, which
   macOS takes from its cache first; the pages it hands over are punched out of the RAM file and are the
   phone's again. With room to spare the guest is given them back, a step at a time.

   Translated code goes first (hv_machine_shed). It is as large as the guest's hot memory (Fold7: 1.2 GB and as much again of
   tables), and most of it ran once. MemAvailable does not show when it is time: a film stood still for a third of the time
   with 0.9 to 1.2 GB "available" (2026-12-23), our own pages coming back out of zram at 50 MB/s. Those are this process's
   major faults, which it may read: HV_SHED_FAULTS of them a second, two seconds in a row, and a segment goes (0: never).

   HV_BALLOON_LOW / HV_BALLOON_HIGH: the phone's MemAvailable (MB) under which the balloon grows and over
   which it shrinks. HV_BALLOON_KEEP: MB the guest keeps whatever happens. */
#include "balloon_auto.h"
#include "dispatch.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MB (1ull << 20)

static HvVirtioBalloon *balloon;
static HvMachine *machine;
static uint64_t ram_bytes;
static uint64_t trim_boost_bytes;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t env_mb(const char *name, uint64_t dflt) {
    const char *v = getenv(name);
    return (v && *v ? (uint64_t)atoll(v) : dflt) * MB;
}

/* The phone's MemAvailable in bytes, or 0 if it cannot be read. */
static uint64_t mem_available(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[128];
    uint64_t kb = 0;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "MemAvailable:", 13)) {
            kb = strtoull(line + 13, NULL, 10);
            break;
        }
    fclose(f);
    return kb << 10;
}

/* This process's major faults so far: pages read back from zram or a file. */
static uint64_t major_faults(void) {
    char s[1024];
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return 0;
    size_t n = fread(s, 1, sizeof s - 1, f);
    fclose(f);
    s[n] = 0;
    const char *p = strrchr(s, ')'); /* the name may hold anything; the state is field 3, majflt 12 */
    for (int i = 2; p && i < 12; i++) p = strchr(p + 1, ' ');
    return p ? strtoull(p + 1, NULL, 10) : 0;
}

static uint64_t total_ram_bytes(void) {
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    return (pages > 0 && psz > 0) ? (uint64_t)pages * (uint64_t)psz : 0;
}

static uint64_t clamp_u64(uint64_t v, uint64_t lo, uint64_t hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static uint64_t default_keep_mb(uint64_t guest_bytes) {
    uint64_t guest_mb = guest_bytes / MB;
    if (guest_mb <= 1536) return guest_mb;
    uint64_t keep = (guest_mb * 65) / 100;
    if (keep < 1536) keep = 1536;
    if (guest_mb >= 3584 && keep < 2560) keep = 2560;
    return keep;
}

static uint64_t default_low_mb(void) {
    uint64_t total = total_ram_bytes();
    /* Trigger only under genuine memory pressure (8% of RAM, clamped 700..950 MB),
       not when the device still has ~1.5 GB free during normal macOS usage. */
    return total ? clamp_u64((total * 8) / 100 / MB, 700, 950) : 800;
}

static void *balloon_thread(void *arg) {
    (void)arg;
    pthread_setname_np(pthread_self(), "hengevm.balloon");
    uint64_t dflt_low = default_low_mb();
    uint64_t dflt_high = dflt_low + 700;
    uint64_t dflt_keep = default_keep_mb(ram_bytes);
    const uint64_t low = env_mb("HV_BALLOON_LOW", dflt_low), high = env_mb("HV_BALLOON_HIGH", dflt_high);
    const uint64_t keep = env_mb("HV_BALLOON_KEEP", dflt_keep), step = 128 * MB;
    const uint64_t most = ram_bytes > keep ? ram_bytes - keep : 0;
    uint64_t target = 0;
    const char *sf = getenv("HV_SHED_FAULTS");
    const uint64_t shed_at = sf && *sf ? strtoull(sf, NULL, 10) : 8000;
    uint64_t faults = major_faults();
    int slow = 0, rest = 0;
    const int ahead_set = getenv("HV_AHEAD") != NULL, ahead = hv_knob[HV_K_AHEAD];
    fprintf(stderr, "hayate: balloon: automatic (grows under %llu MB free, shrinks over %llu MB; at most %llu MB)\n",
            (unsigned long long)(low / MB), (unsigned long long)(high / MB), (unsigned long long)(most / MB));
    for (;;) {
        struct timespec ts = {1, 0}; /* 1 s */
        nanosleep(&ts, NULL);
        uint64_t f1 = major_faults(), df = f1 - faults;
        faults = f1;
        slow = df >= shed_at ? slow + 1 : 0;
        if (rest > 0) rest--;
        else if (shed_at && slow >= 2) {
            int left = hv_machine_shed(machine);
            if (left > 0) {
                fprintf(stderr, "hayate: balloon: %llu pages read back in a second: the oldest of %d translated segments goes\n", (unsigned long long)df, left + HV_SHED_KEEP);
                rest = 5;
            }
        }
        uint64_t avail = mem_available();
        if (!avail) continue;
        /* Blocks made ahead are about a third of all; with 1 instead of 4 a film's first minute kept its pictures and 190 MB less. */
        if (!ahead_set && avail < low + 600 * MB) hv_knob[HV_K_AHEAD] = 1;
        else if (!ahead_set && avail > high) hv_knob[HV_K_AHEAD] = ahead;
        uint64_t actual = hv_virtio_balloon_actual(balloon);
        pthread_mutex_lock(&mu);
        uint64_t boost = trim_boost_bytes;
        uint64_t want = target;
        /* Grow once caught up, or immediately up to actual + boost when Android signals critical trim. */
        if (boost > 0) {
            uint64_t urgent = actual + boost;
            if (urgent > most) urgent = most;
            if (urgent > want) want = urgent;
            if (avail > high) trim_boost_bytes = 0;
        }
        if (avail < low && want < most && actual + 64 * MB >= want) want = want + step < most ? want + step : most;
        else if (avail > high && want && !boost) want = want > step ? want - step : 0;
        if (want != target) {
            target = want;
            pthread_mutex_unlock(&mu);
            fprintf(stderr, "hayate: balloon: phone %llu MB free, guest handed over %llu MB: asking for %llu MB\n",
                    (unsigned long long)(avail / MB), (unsigned long long)(actual / MB), (unsigned long long)(target / MB));
            hv_virtio_balloon_set_target(balloon, target);
        } else {
            pthread_mutex_unlock(&mu);
        }
    }
    return NULL;
}

void hv_balloon_auto_trim(int level) {
    if (!balloon) return;
    /* ComponentCallbacks2: RUNNING_LOW=10, RUNNING_CRITICAL=15, UI_HIDDEN=20, BACKGROUND=40, COMPLETE=80 */
    uint64_t avail = mem_available();
    uint64_t low = env_mb("HV_BALLOON_LOW", default_low_mb());
    if (level < 15 && avail && avail >= low + 256 * MB) return;
    uint64_t bump = level >= 15 ? 256 * MB : level >= 10 ? 128 * MB : 0;
    if (!bump) return;
    hv_machine_shed(machine);
    pthread_mutex_lock(&mu);
    if (bump > trim_boost_bytes) trim_boost_bytes = bump;
    uint64_t target = hv_virtio_balloon_actual(balloon) + bump;
    uint64_t keep = env_mb("HV_BALLOON_KEEP", default_keep_mb(ram_bytes));
    uint64_t most = ram_bytes > keep ? ram_bytes - keep : 0;
    if (target > most) target = most;
    pthread_mutex_unlock(&mu);
    fprintf(stderr, "hayate: balloon: Android trim level %d (avail %llu MB) -> asking for %llu MB\n",
            level, (unsigned long long)(avail / MB), (unsigned long long)(target / MB));
    hv_virtio_balloon_set_target(balloon, target);
}

void hv_balloon_auto_start(HvVirtioBalloon *b, uint64_t guest_ram, HvMachine *m) {
    static int started;
    if (!b || started) return;
    started = 1;
    balloon = b;
    machine = m;
    ram_bytes = guest_ram;
    pthread_t t;
    if (pthread_create(&t, NULL, balloon_thread, NULL) == 0) pthread_detach(t);
}
