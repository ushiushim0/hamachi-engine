/* Short pieces of a real macOS run ("scenes"), cut out once and replayed in seconds: no boot, no login, no waiting for the
   desktop to calm down, no disk, GPU or network.

     scene cut <suspended.state> <out> [exceptions]    make a scene from a suspended Mac
     scene run <scene> [-n warm runs] [-q]             replay it: cold (nothing translated) once, then warm
     scene where <trail> <trail>                       where two runs with HV_SCENE_TRAIL=<file> part

   A scene is the CPUs' registers, the interrupt controller and the pages of guest memory that get touched from there on.
   One thread runs the CPUs in turn, each until it waits (WFI, WFE) or has had TURN exceptions. The counter moves only when it is read
   (hv_counter_step), and when every CPU sleeps it jumps to the next timer: nobody ever waits. Interrupts come between
   turns only. So every engine must go through the same instructions: a hash of the registers at every exception and of
   the memory at the end says whether it did, and the CPU's cycle counter how much work that took.

   Not in it: CPUs at the same time (locks, shootdowns), the GPU, the video decoder, the disk (reads never come back),
   memory pressure, heat. For those, a whole Mac.

   A scene holds pages of macOS and of the test Mac's memory: it stays on the phone, never in git. */
#include "../host/state.c"

#include "dispatch.h"
#include "mmu.h"

#include <asm/unistd.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

#define PG HV_STATE_PAGE
#define MAGIC "HVSCENE3"

typedef struct {
    char magic[8];
    uint32_t ncpus, npages, nzero, cpus_len, gic_len, why;
    uint64_t ram_size, counter, limit;
    uint64_t exceptions, hash_regs, hash_mem; /* what the cutting run came to */
} Head;

static HvMachine m;
#ifdef HV_STUDY
static int pass;
#endif
static HvCpu *cpus;
static uint8_t *ram;
static Head h;
static uint8_t *cpus_blob, *gic_blob;
static uint64_t nturns, njumps;
static uint32_t *pages, *zeros; /* touched pages: with contents before the run, and blank */
static uint8_t *before;         /* the contents, in the order of pages */
static uint64_t nexc, hash;
static uint64_t nmmio_r, nmmio_w, mmio_seen[16];
static int nseen;

static void die(const char *what) {
    fprintf(stderr, "scene: %s: %s\n", what, strerror(errno));
    exit(2);
}

static inline uint64_t mix(uint64_t s, uint64_t v) {
    s = (s ^ v) * 0x9e3779b97f4a7c15ull;
    return s ^ s >> 29;
}

/* After every exception taken: the registers into the hash; at the last one, stop. */
static uint64_t *trail; /* HV_SCENE_TRAIL: the hash after each, to find where two engines part */
#define TURN 300 /* exceptions, then it is the next CPU's turn */
#define TURN_OVER 2
static uint32_t turn_exc;
static void on_exception(HvCpu *c) {
    if (c->halted) return;
    uint64_t s = hash;
    for (int i = 0; i < 31; i++) s = mix(s, c->x[i]);
    s = mix(s, c->elr_el1), s = mix(s, c->spsr_el1), s = mix(s, c->esr_el1), s = mix(s, c->sp_el0), s = mix(s, c->pc);
    hash = s;
    if (trail) {
        uint64_t *t = trail + 1 + nexc * 4;
        t[0] = s, t[1] = c->elr_el1, t[2] = c->esr_el1, t[3] = hv_counter_value;
        trail[0] = nexc + 1;
    }
    if (++nexc >= h.limit) c->halted = 1;
    else if (++turn_exc >= TURN) c->halted = TURN_OVER;
}

static void seen(uint64_t pa) {
    for (int i = 0; i < nseen; i++)
        if (mmio_seen[i] == pa) return;
    if (nseen < 16) mmio_seen[nseen++] = pa;
}
static uint64_t mmio_read(void *o, uint64_t off, unsigned n) {
    (void)n;
    uint64_t pa = (uint64_t)(uintptr_t)o + off;
    nmmio_r++, seen(pa);
    return pa == VMAPPLE_UART + 0x18 ? 0x90 : 0; /* the serial port: nothing came in, all is sent */
}
static void mmio_write(void *o, uint64_t off, uint64_t v, unsigned n) {
    (void)n;
    uint64_t pa = (uint64_t)(uintptr_t)o + off;
    if (pa == VMAPPLE_UART) { /* the kernel has something to say: a panic, or that the GPU does not answer */
        static int say = -1; /* HV_SCENE_SERIAL */
        if (say < 0) say = getenv("HV_SCENE_SERIAL") != NULL;
        if (say) fputc((int)(v & 0xff), stderr);
    }
    nmmio_w++, seen(pa);
}

/* ---- the machine ---- */

/* The guest set or masked a timer: its interrupt line at once, as in the real machine. */
static void timer_set(HvMachine *mm, HvCpu *c) {
    hv_timer_update(mm->gic, c);
}

static void make_machine(int prot) {
    /* what the app sets (hayate_jni.c) */
    setenv("HV_SWITCH_FLUSH", "3", 0), setenv("HV_SYNC_WAIT", "1", 0), setenv("HV_RANGE_DROP", "256", 0), setenv("HV_KEEP", "28", 0);
    size_t jit = (size_t)(getenv("HV_JIT_MB") ? atoi(getenv("HV_JIT_MB")) : 1280) << 20;
    if (hv_machine_init(&m, jit) != 0) die("no machine");
    m.chain = getenv("HV_SCENE_NOCHAIN") == NULL;
    m.exc_hook = on_exception;
    m.timer_tick = timer_set;
    ram = mmap(NULL, h.ram_size, prot, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (ram == MAP_FAILED) die("guest memory");
    if (hv_machine_add_ram(&m, VMAPPLE_MEM, h.ram_size, ram, 0) != 0) die("guest memory");
    if (!hv_gicv3_create(&m, VMAPPLE_GIC_DIST, VMAPPLE_GIC_REDIST)) die("interrupt controller");
    hv_machine_add_mmio(&m, 0, VMAPPLE_MEM, NULL, mmio_read, mmio_write, "low");
    uint64_t top = VMAPPLE_MEM + h.ram_size;
    hv_machine_add_mmio(&m, top, (1ull << 40) - top, (void *)(uintptr_t)top, mmio_read, mmio_write, "high");
    cpus = mmap(NULL, h.ncpus * sizeof *cpus, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (cpus == MAP_FAILED) die("CPUs");
}

/* The registers as they were; cold: no translation either. */
static void set_cpus(int cold) {
    for (uint32_t i = 0; i < h.ncpus; i++) hv_cpu_reset_index(&cpus[i], &m, i);
    HvStateReader r;
    hv_sread_init(&r, cpus_blob, h.cpus_len);
    if (hv_sread_u32(&r) != h.ncpus) die("the CPUs' part");
    for (uint32_t i = 0; i < h.ncpus; i++)
        if (hv_cpu_load(&cpus[i], &r, 0) != 0) die("the CPUs' part");
    if (cold) hv_machine_reset_after_load(&m);
    for (uint32_t i = 0; i < h.ncpus; i++) {
        hv_tlb_flush(&cpus[i]);
        cpus[i].halted = 0;
    }
    hv_sread_init(&r, gic_blob, h.gic_len);
    if (hv_gicv3_load(m.gic, &r, 0) != 0) die("the interrupt controller's part");
    hv_gicv3_update(m.gic);
    hv_counter_value = h.counter;
    nexc = nturns = njumps = 0, hash = 0x5ce7e;
}

/* The counter value at which one of its timers fires (~0: none). */
static uint64_t next_timer(const HvCpu *c) {
    uint64_t v = (c->cntv_ctl & 3) == 1 ? c->cntv_cval + c->cntvoff : ~0ull, p = (c->cntp_ctl & 3) == 1 ? c->cntp_cval : ~0ull;
    return v < p ? v : p;
}

static volatile int timed_out;

/* The CPUs in turn until the last exception, or until nothing will ever happen again. */
static int run_all(void) {
    uint32_t asleep = 0;
    for (uint32_t i = 0;; i = (i + 1) % h.ncpus) {
        HvCpu *c = &cpus[i];
        int wfe = 0;
        if (!c->off) {
            hv_timer_update(m.gic, c);
            turn_exc = 0;
            int why = hv_run(c);
            if (why == HV_EXIT_HALT && c->halted == TURN_OVER) {
                c->halted = 0, asleep = 0, nturns++;
                continue;
            }
            if (why != HV_EXIT_WFI) return why;
            nturns++;
            uint64_t pa;
            uint32_t insn = 0;
            if (!hv_mmu_access(c, c->pc - 4, HV_ACC_EXEC, (int)c->el, &pa)) hv_phys_read(&m, pa, &insn, 4);
            wfe = insn == 0xd503205fu;
        }
        asleep = wfe ? 0 : asleep + 1;
        if (asleep < h.ncpus) continue;
        int pending = 0;
        uint64_t next = ~0ull;
        for (uint32_t k = 0; k < h.ncpus; k++) {
            if (cpus[k].off) continue;
            if (m.percpu[k].irq_line || m.percpu[k].fiq_line) pending = 1;
            uint64_t t = next_timer(&cpus[k]);
            if (t < next) next = t;
        }
        asleep = 0;
        if (pending) continue;
        if (next == ~0ull) return HV_EXIT_WFI;
        if (next > hv_counter_value) hv_counter_value = next, njumps++;
    }
}

static uint64_t page_hash(uint32_t pg) {
    const uint64_t *p = (const uint64_t *)(ram + (uint64_t)pg * PG);
    uint64_t a = pg, b = 1, c = 2, d = 3;
    for (size_t i = 0; i < PG / 8; i += 4) {
        a = (a ^ p[i]) * 0x9e3779b97f4a7c15ull, b = (b ^ p[i + 1]) * 0xbf58476d1ce4e5b9ull;
        c = (c ^ p[i + 2]) * 0x94d049bb133111ebull, d = (d ^ p[i + 3]) * 0xd6e8feb86659fd93ull;
        a ^= a >> 32, b ^= b >> 32, c ^= c >> 32, d ^= d >> 32;
    }
    return mix(mix(mix(a, b), c), d);
}
/* Order does not matter: the cutting run has its pages in another one. */
static uint64_t memory_hash(void) {
    uint64_t s = 0;
    for (uint32_t i = 0; i < h.npages; i++) s += page_hash(pages[i]);
    for (uint32_t i = 0; i < h.nzero; i++) s += page_hash(zeros[i]);
    return s;
}

static void on_alarm(int sig) {
    (void)sig;
    timed_out = 1;
    for (uint32_t i = 0; i < h.ncpus; i++) {
        cpus[i].halted = 5;
        __atomic_store_n(&cpus[i].exit_req, 1, __ATOMIC_SEQ_CST);
    }
}

static const char *why_name(int r) {
    return timed_out ? "TIME OUT" : r == HV_EXIT_HALT ? "limit" : r == HV_EXIT_WFI ? "idle" : "STUCK";
}

/* ---- cutting ---- */

static uint64_t *where; /* each page's place in the state file; 0: blank */
static uint8_t *touched;
static int state_fd;
static uint32_t ntouched;
#define PAGES_MAX 20000 /* 312 MB: a scene is loaded, compared and put back in a moment */

static void on_segv(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uint64_t off = (uint64_t)((uint8_t *)si->si_addr - ram);
    if (!ram || off >= h.ram_size || touched[off / PG]) { /* a real one */
        signal(sig, SIG_DFL);
        return;
    }
    uint64_t pg = off / PG;
    if (mprotect(ram + pg * PG, PG, PROT_READ | PROT_WRITE) != 0) {
        static const char s[] = "scene: too many pieces of memory\n";
        (void)!write(2, s, sizeof s - 1);
        _exit(2);
    }
    if (where[pg] && pread(state_fd, ram + pg * PG, PG, (off_t)where[pg]) != PG) _exit(3);
    touched[pg] = 1;
    if (++ntouched == PAGES_MAX) h.limit = nexc + 1; /* large enough: it ends at the next exception */
}

static int cut(const char *path, const char *out, uint64_t limit) {
    int fd = open(path, O_RDONLY | O_CLOEXEC), direct = 0;
    if (fd < 0) die(path);
    state_fd = fd;
    struct stat st;
    fstat(fd, &st);
    static uint8_t hb[HV_STATE_ALIGN] __attribute__((aligned(4096)));
    StateHeader sh;
    if (pread(fd, hb, sizeof hb, 0) != sizeof hb || decode_header(hb, &sh) != 0) die("not a suspended state");
    uint8_t *sec = NULL, *tbl = NULL;
    RamChunkDesc *ch = NULL;
    RamRunDesc *ru = NULL;
    if (read_aligned_blob(fd, &sec, (size_t)sh.sections_len, sh.sections_off, &direct) != 0) die("sections");
    if (read_aligned_blob(fd, &tbl, (size_t)sh.ram_table_len, sh.ram_table_off, &direct) != 0) die("memory table");
    if (decode_and_validate_ram_table(tbl, (size_t)sh.ram_table_len, &sh, (uint64_t)st.st_size, &ch, &ru) != 0) die("memory table");

    memcpy(h.magic, MAGIC, 8);
    h.ncpus = sh.ncpus, h.ram_size = sh.ram_size, h.limit = limit;
    HvStateReader r;
    hv_sread_init(&r, sec, (size_t)sh.sections_len);
    while (r.pos < r.len && !r.err) {
        char name[HV_STATE_SEC_NAME];
        hv_sread_bytes(&r, name, sizeof name);
        (void)hv_sread_u32(&r), (void)hv_sread_u32(&r);
        uint64_t len = hv_sread_u64(&r);
        if (r.err || len > r.len - r.pos) break;
        if (!strcmp(name, "cpus")) {
            cpus_blob = malloc(len), h.cpus_len = (uint32_t)len;
            memcpy(cpus_blob, sec + r.pos, len);
        } else if (!strcmp(name, "gicv3")) {
            gic_blob = malloc(len), h.gic_len = (uint32_t)len;
            memcpy(gic_blob, sec + r.pos, len);
        } else if (!strcmp(name, "clock")) memcpy(&h.counter, sec + r.pos, 8);
        r.pos += len;
    }
    if (!cpus_blob || !gic_blob) die("no CPUs in the state");

    size_t n = h.ram_size / PG;
    where = calloc(n, sizeof *where), touched = calloc(n, 1);
    for (uint32_t c = 0; c < sh.ram_chunk_count; c++) {
        uint64_t at = ch[c].data_off;
        for (uint32_t j = 0; j < ch[c].run_count; j++) {
            const RamRunDesc *q = &ru[ch[c].first_run + j];
            for (uint32_t k = 0; k < q->page_count; k++, at += PG) where[q->start_page + k] = at;
        }
    }

    stack_t ss = {.ss_sp = malloc(1 << 18), .ss_size = 1 << 18};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
    sa.sa_sigaction = on_segv;
    sigaction(SIGSEGV, &sa, NULL), sigaction(SIGBUS, &sa, NULL);
    make_machine(PROT_NONE);
    hv_counter_step = 24;
    set_cpus(1);
    for (uint32_t i = 0; i < h.ncpus; i++) printf("cpu %u: el%u pc %llx%s\n", i, cpus[i].el, (unsigned long long)cpus[i].pc, cpus[i].off ? " off" : "");
    alarm(20);
    int why = run_all();
    alarm(0);
    h.why = (uint32_t)why, h.exceptions = nexc, h.hash_regs = hash;
    pages = malloc(ntouched * sizeof *pages), zeros = malloc(ntouched * sizeof *zeros);
    for (size_t i = 0; i < n; i++)
        if (touched[i]) {
            if (where[i]) pages[h.npages++] = (uint32_t)i;
            else zeros[h.nzero++] = (uint32_t)i;
        }
    h.hash_mem = memory_hash();
    printf("%s after %llu exceptions, %llu turns, %llu jumps, %.1f ms of guest time, %d blocks; %u pages (%u MB) and %u blank ones; mmio %llu reads %llu writes at", why_name(why),
           (unsigned long long)nexc, (unsigned long long)nturns, (unsigned long long)njumps, (double)(hv_counter_value - h.counter) / 24e3, m.nblocks, h.npages, h.npages / 64, h.nzero, (unsigned long long)nmmio_r, (unsigned long long)nmmio_w);
    for (int i = 0; i < nseen; i++) printf(" %llx", (unsigned long long)mmio_seen[i]);
    printf("\n");
    if (timed_out || why != HV_EXIT_HALT)
        for (uint32_t i = 0; i < h.ncpus; i++)
            printf("cpu %u: el%u pc %llx lr %llx esr %llx elr %llx daif %llx\n", i, cpus[i].el, (unsigned long long)cpus[i].pc, (unsigned long long)cpus[i].x[30],
                   (unsigned long long)cpus[i].esr_el1, (unsigned long long)cpus[i].elr_el1, (unsigned long long)cpus[i].daif);
    if (timed_out || (why != HV_EXIT_HALT && why != HV_EXIT_WFI)) {
        printf("no scene\n");
        return 1;
    }

    FILE *f = fopen(out, "wb");
    if (!f) die(out);
    fwrite(&h, sizeof h, 1, f);
    fwrite(cpus_blob, 1, h.cpus_len, f);
    fwrite(gic_blob, 1, h.gic_len, f);
    fwrite(pages, sizeof *pages, h.npages, f);
    fwrite(zeros, sizeof *zeros, h.nzero, f);
    static uint8_t buf[PG];
    for (uint32_t i = 0; i < h.npages; i++) {
        if (pread(fd, buf, PG, (off_t)where[pages[i]]) != PG) die("memory");
        fwrite(buf, 1, PG, f);
    }
    if (fclose(f) != 0) die(out);
    return 0;
}

/* ---- replaying ---- */

static int perf_open(uint64_t config) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.type = PERF_TYPE_HARDWARE, a.size = sizeof a, a.config = config, a.disabled = 1, a.exclude_kernel = 1, a.exclude_hv = 1;
    return (int)syscall(__NR_perf_event_open, &a, 0, -1, -1, 0);
}
static uint64_t perf_read(int fd) {
    uint64_t v = 0;
    if (fd < 0 || read(fd, &v, 8) != 8) return 0;
    return v;
}

static int run_scene(const char *path, int warm, int quiet) {
    FILE *f = fopen(path, "rb");
    if (!f || fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, MAGIC, 8) != 0) die(path);
    cpus_blob = malloc(h.cpus_len), gic_blob = malloc(h.gic_len), pages = malloc(h.npages * sizeof *pages + 4), zeros = malloc(h.nzero * sizeof *zeros + 4);
    before = mmap(NULL, (size_t)h.npages * PG + PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (fread(cpus_blob, 1, h.cpus_len, f) != h.cpus_len || fread(gic_blob, 1, h.gic_len, f) != h.gic_len || fread(pages, sizeof *pages, h.npages, f) != h.npages ||
        fread(zeros, sizeof *zeros, h.nzero, f) != h.nzero || fread(before, PG, h.npages, f) != h.npages)
        die("a short scene");
    fclose(f);
    make_machine(PROT_READ | PROT_WRITE);
    for (uint32_t i = 0; i < h.npages; i++) memcpy(ram + (uint64_t)pages[i] * PG, before + (size_t)i * PG, PG);
    for (uint32_t i = 0; i < h.nzero; i++) memset(ram + (uint64_t)zeros[i] * PG, 0, PG); /* there, so no page fault is timed */
    hv_counter_step = 24;
    int trail_fd = getenv("HV_SCENE_TRAIL") ? open(getenv("HV_SCENE_TRAIL"), O_RDWR | O_CREAT | O_TRUNC, 0600) : -1;
    if (trail_fd >= 0) { /* a file from the start: there even if the engine crashes */
        size_t len = (h.limit * 4 + 1) * 8;
        if (ftruncate(trail_fd, (off_t)len) != 0) die("the trail");
        trail = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, trail_fd, 0);
        if (trail == MAP_FAILED) die("the trail");
    }
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
    int cyc = perf_open(PERF_COUNT_HW_CPU_CYCLES), ins = perf_open(PERF_COUNT_HW_INSTRUCTIONS), bad = 0;
    double best_c = 1e18, best_i = 0, best_ms = 1e18, cold_c = 0, cold_ms = 0, cold_i = 0;
    signal(SIGALRM, on_alarm);
    for (int k = 0; k <= warm; k++) {
        if (k)
            for (uint32_t i = 0; i < h.npages + h.nzero; i++) {
                uint32_t pg = i < h.npages ? pages[i] : zeros[i - h.npages];
                uint8_t *p = ram + (uint64_t)pg * PG;
                if (i < h.npages ? !memcmp(p, before + (size_t)i * PG, PG) : !page_is_nonzero(p, PG)) continue;
                if (i < h.npages) memcpy(p, before + (size_t)i * PG, PG);
                else memset(p, 0, PG);
                hv_invalidate_code(&m, VMAPPLE_MEM + (uint64_t)pg * PG);
            }
        set_cpus(k == 0);
#ifdef HV_STUDY
        pass = k; /* regions.c */
#endif
        if (!k) hv_flush_blocks(&m); /* writes the engine's tables once: a Mac that has run for a while has them all in memory */
        timed_out = 0;
        alarm(12); /* a scene takes less than a second: lost its way */
        struct timespec t0, t1;
        ioctl(cyc, PERF_EVENT_IOC_RESET, 0), ioctl(ins, PERF_EVENT_IOC_RESET, 0);
        ioctl(cyc, PERF_EVENT_IOC_ENABLE, 0), ioctl(ins, PERF_EVENT_IOC_ENABLE, 0);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
        int why = run_all();
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t1);
        ioctl(cyc, PERF_EVENT_IOC_DISABLE, 0), ioctl(ins, PERF_EVENT_IOC_DISABLE, 0);
        alarm(0);
        double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
        double c = (double)perf_read(cyc) / 1e6, i = (double)perf_read(ins) / 1e6;
        int regs = hash == h.hash_regs && nexc == h.exceptions && (uint32_t)why == h.why, mem = memory_hash() == h.hash_mem;
        if (!regs || !mem) bad++;
        if (!k) cold_c = c, cold_ms = ms, cold_i = i;
        else if (c < best_c) best_c = c, best_i = i, best_ms = ms;
        if (!quiet || !regs || !mem) {
            printf("  %s %s: %7.1f ms %8.1f Mcycles %8.1f Minsns, %s after %llu exceptions, %d blocks, registers %s, memory %s\n", name, k ? "warm" : "cold", ms, c, i,
                   why_name(why), (unsigned long long)nexc, m.nblocks, regs ? "ok" : "DIFFER", mem ? "ok" : "DIFFERS");
            if (!k) { /* chain slots go with the code: out of them first means exits that never chain */
                uint64_t sl = 0, sc = 0, w = 0, wc = 0;
                for (uint32_t q = 0; q < m.nseg; q++) sl += m.seg_nslots[q], sc += m.seg_slots, wc += m.seg_words;
                for (uint32_t q = 0; q < m.nkseg; q++) sl += m.kseg_nslots[q], sc += m.kseg_slots, wc += m.kseg_words;
                w = m.seg_used + m.keep_used;
                printf("  %s: %.1f words a chain slot (%.1f to share)\n", name, (double)w / (double)(sl ? sl : 1), (double)wc / (double)sc);
            }
        }
        if (timed_out) break;
    }
    if (best_ms > 1e17) best_c = best_ms = 0;
    if (trail) { /* and what each page came to */
        uint32_t n = h.npages + h.nzero;
        uint64_t *a = malloc(n * 16 + 16);
        for (uint32_t i = 0; i < n; i++) a[i * 2] = i < h.npages ? pages[i] : zeros[i - h.npages], a[i * 2 + 1] = page_hash((uint32_t)a[i * 2]);
        off_t at = (off_t)(nexc * 4 + 1) * 8;
        if (ftruncate(trail_fd, at) != 0 || pwrite(trail_fd, a, n * 16, at) != (ssize_t)(n * 16)) die("the trail");
    }
    printf("%-14s cold %8.1f Mcycles %7.1f ms %8.1f Minsns | warm %8.1f Mcycles %7.1f ms %8.1f Minsns | %s\n", name, cold_c, cold_ms, cold_i, best_c, best_ms, best_i,
           bad ? "WRONG" : "same result");
    return bad != 0;
}

/* Two engines' trails (HV_SCENE_TRAIL): the first exception that is not the same, or the pages that are not. */
static uint64_t *load_trail(const char *path, uint64_t *words) {
    FILE *f = fopen(path, "rb");
    if (!f) die(path);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint64_t *t = malloc((size_t)n + 8);
    if (n < 8 || fread(t, 1, (size_t)n, f) != (size_t)n) die("a short trail");
    fclose(f);
    *words = (uint64_t)n / 8;
    return t;
}
static int where_differ(const char *a, const char *b) {
    uint64_t na, nb, i, *x = load_trail(a, &na), *y = load_trail(b, &nb);
    uint64_t n = x[0] < y[0] ? x[0] : y[0];
    for (i = 0; i < n && !memcmp(x + 1 + i * 4, y + 1 + i * 4, 32); i++) {}
    if (i < n || x[0] != y[0]) {
        printf("%s has %llu exceptions, %s %llu; the same up to number %llu\n", a, (unsigned long long)x[0], b, (unsigned long long)y[0], (unsigned long long)i);
        for (uint64_t k = i > 2 ? i - 2 : 0; k <= i + 1; k++)
            for (int w = 0; w < 2; w++) {
                const uint64_t *r = (w ? y : x) + 1 + k * 4;
                if (k < (w ? y : x)[0])
                    printf("%8llu %s: from %llx, esr %llx, counter %llx%s\n", (unsigned long long)k, w ? b : a, (unsigned long long)r[1], (unsigned long long)r[2],
                           (unsigned long long)r[3], k >= i ? "" : " (same)");
            }
        return 1;
    }
    uint64_t bad = 0;
    for (i = 1 + n * 4; i + 1 < na && i + 1 < nb; i += 2)
        if (x[i + 1] != y[i + 1] && bad++ < 10) printf("page %llx is another\n", (unsigned long long)(VMAPPLE_MEM + x[i] * PG));
    if (na != nb) printf("(one of them did not get to the end)\n");
    printf(bad ? "all %llu exceptions the same, %llu pages not\n" : "all %llu exceptions the same, and all pages\n", (unsigned long long)n, (unsigned long long)bad);
    return bad != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 4 && !strcmp(argv[1], "cut")) {
        signal(SIGALRM, on_alarm);
        return cut(argv[2], argv[3], argc > 4 ? strtoull(argv[4], NULL, 0) : 20000);
    }
    if (argc >= 3 && !strcmp(argv[1], "run")) {
        int warm = 3, quiet = 0;
        for (int i = 3; i < argc; i++)
            if (!strcmp(argv[i], "-q")) quiet = 1;
            else if (!strcmp(argv[i], "-n") && i + 1 < argc) warm = atoi(argv[++i]);
        return run_scene(argv[2], warm, quiet);
    }
    if (argc >= 4 && !strcmp(argv[1], "where")) return where_differ(argv[2], argv[3]);
    fprintf(stderr, "scene cut <state> <out> [exceptions] | scene run <scene> [-n warm] [-q] | scene where <trail> <trail>\n");
    return 2;
}
