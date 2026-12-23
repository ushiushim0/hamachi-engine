#include "machine.h"
#include "codekeep.h"

#include <mach/mach_time.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dispatch.h"
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"

extern void hv_exit(void);
extern void hv_helper_entry(void);
extern void hv_helper_thunk(void);
extern void hv_chain_thunk(void);
extern void hv_ijc_thunk(void);
extern void hv_xjump_thunk(void);
extern void hv_cold_helper_thunk(void);
extern void hv_chain_idx_thunk(void);
extern void hv_ret_miss_thunk(void);
extern void hv_ijc_miss_thunk(void);

static int init_rest(HvMachine *m);

int hv_far_adrp;
int hv_cold_small;
int hv_memfast;
int hv_knob[HV_K_COUNT];
static const char *const hv_knob_names[HV_K_COUNT] = {"HV_NO_RAS", "HV_SUPERBLOCKS", "HV_GROUPS", "HV_WFI_SPIN", "HV_FLUSH", "HV_K1", "HV_K2", "HV_K3", "HV_TLBT", "HV_JIT_CAP", "HV_RECHECK", "HV_SYNC_WAIT", "HV_SWITCH_FLUSH", "HV_RANGE_DROP", "HV_MOVIMM", "HV_PREDSTAT", "HV_WALK_LOG", "HV_HOIST_CHECK", "HV_IJC_PAGES", "HV_DNS_PROXY", "HV_PERFMAP", "HV_SHARE", "HV_KEEP", "HV_SEGS", "HV_CODE_MASK", "HV_KEEP_SEGS", "HV_FAR_ADRP", "HV_IJC_HOT2", "HV_VCLOCK", "HV_COLD_SMALL", "HV_XREFILL", "HV_AHEAD", "HV_MEMFAST", "HV_ITOUCH", "HV_TLBI_WAIT", "HV_FALLTHRU", "HV_WARM", "HV_WARM_TRACE", "HV_JOIN"};

static void knobs_init(void) {
    for (int i = 0; i < HV_K_COUNT; i++)
        hv_knob[i] = getenv(hv_knob_names[i]) ? atoi(getenv(hv_knob_names[i])) : 0;
    if (getenv("HV_NO_RAS") && !*getenv("HV_NO_RAS")) hv_knob[HV_K_NO_RAS] = 1;
    /* On unless asked: Golden Gate on the phone (2026-11-08) ran 200 process spawns ~3% faster with it, and none
       of the checked skips (1 in 32 are checked, see sysreg.c) found an out-of-date entry. */
    if (!getenv("HV_SWITCH_FLUSH")) hv_knob[HV_K_SWITCHFLUSH] = 3;
    if (!getenv("HV_RANGE_DROP")) hv_knob[HV_K_RANGEDROP] = 256;
    if (!getenv("HV_IJC_PAGES")) hv_knob[HV_K_IJCPAGES] = 1;
    if (!getenv("HV_DNS_PROXY")) hv_knob[HV_K_DNSPROXY] = 1;
    /* On unless HV_SHARE=0: dyld and programs translated once for every process (Fold7 2026-12-12: 200 spawns 4.8-5.9 s
       -> 3.2-3.3 s, user retranslations 5-10K/s -> 100-300/s). */
    if (!getenv("HV_SHARE")) hv_knob[HV_K_SHARE] = 1;
    if (!getenv("HV_KEEP")) hv_knob[HV_K_KEEP] = 15; /* the kernel's code: 60-90 MB after a login (see hv_keep_layout) */
    if (!getenv("HV_SEGS")) hv_knob[HV_K_SEGS] = 8;
    /* Accesses on one base register share one TLB check (see Group in translate.c). Off before: the plain copies make
       code ~15% bigger and the region filled sooner; with segments that costs little, and on the phone (2026-12-13,
       spawn bench) it ran 10-15% fewer instructions and ~10% faster. */
    if (!getenv("HV_GROUPS")) hv_knob[HV_K_GROUPS] = 1;
    if (!getenv("HV_CODE_MASK")) hv_knob[HV_K_CODEMASK] = 1;
    if (!getenv("HV_KEEP_SEGS")) hv_knob[HV_K_KSEGS] = 4;
    /* Short cold parts through shared code. Fold7 2026-12-20, four apps opened three times from one saved desktop: 49.6 s
       against 51.6 s (means of 6 runs each), 3 % fewer cycles. */
    if (!getenv("HV_COLD_SMALL")) hv_knob[HV_K_COLD_SMALL] = 1;
    /* A chained user exit whose target page lost its TLB entry brings it back (hv_xjump_thunk) instead of looking the block
       up for good: up to 18 million lookups a second on the Fold7 (2026-12-21), 80-95 % of them for that. Same measure: 45.3 s
       against 47.0 s, 5 % fewer cycles (3 runs each, every one with it better than every one without). */
    if (!getenv("HV_XREFILL")) hv_knob[HV_K_XREFILL] = 1;
    /* Blocks go on past up to 8 conditional branches, end where other paths come in (1, 2), and the next one follows without
       a jump (4). Cycles in the scenes: 3-5 % less in code that is translated, 22 % fewer blocks (2026-12-23). */
    if (!getenv("HV_SUPERBLOCKS")) hv_knob[HV_K_SUPERBLOCKS] = 8;
    if (!getenv("HV_JOIN")) hv_knob[HV_K_JOIN] = 7;
    if (!getenv("HV_AHEAD")) hv_knob[HV_K_AHEAD] = 4; /* a miss also translates up to 4 likely successors in its page (HvAheadSite.likely): first launches -11 %, the usual job the same (8: -10 % and +2.5 %) */
    /* HV_WARM=48 (off): blocks at most that a miss makes from the list of what ran in earlier starts (warm.c). It halves the misses, but neither first
       launches nor a start got quicker by it (Fold7, 2026-12-22, docs/NEXT-ENGINE.md). */
    if (!getenv("HV_MEMFAST")) hv_knob[HV_K_MEMFAST] = 1; /* one LDP for tag and addend, TLB base in x27, page reuse in a block: usual job -7.5 % instructions, about -5 % time */
#ifdef __ANDROID__
    /* HV_TIMESCALE=percent (testing): the guest's clock, and every wait measured on it, at this share of real time. */
    if (getenv("HV_TIMESCALE") && atoi(getenv("HV_TIMESCALE")) > 0) hv_android_cnt_mult = hv_android_cnt_mult / 100 * (uint64_t)atoi(getenv("HV_TIMESCALE"));
#endif
}


int hv_knob_set(HvMachine *m, const char *name, int value) {
    for (int i = 0; i < HV_K_COUNT; i++)
        if (!strcmp(name, hv_knob_names[i])) {
            int old = hv_knob[i];
            if (i == HV_K_VCLOCK) {
                if (old != 0 && value == 0) {
                    uint64_t cur_g = hv_counter();
                    hv_knob[i] = value;
                    hv_clock_set(cur_g, 256);
                } else {
                    hv_knob[i] = value;
                    if (value != 0) hv_vclock_init();
                }
                __atomic_store_n(&m->vclock_wfi_ticks, 0, __ATOMIC_RELAXED);
            } else {
                hv_knob[i] = value;
            }
            __atomic_store_n(&m->flush_pending, 1, __ATOMIC_SEQ_CST);
            hv_machine_kick_all(m);
            return 1;
        }
    return 0;
}

int hv_machine_init(HvMachine *m, size_t jit_bytes) {
    /* The knobs on this path too: Android (host/vm.c with no jit_rx) comes here, and without it its HV_* settings
       were ignored and HV_SWITCH_FLUSH's default (2) was off. */
    knobs_init();
    memset(m, 0, sizeof *m);
    m->fix = hv_fix_wanted && hv_jit_region_open_at(&m->jit, jit_bytes, HV_FIX_JIT) == 0;
    if (!m->fix && hv_jit_region_open(&m->jit, jit_bytes) != 0) return -1;
    return init_rest(m);
}

int hv_machine_init_jit(HvMachine *m, void *rx, void *rw, size_t jit_bytes) {
    knobs_init();
    memset(m, 0, sizeof *m);
    if (hv_jit_region_attach(&m->jit, rx, rw, jit_bytes) != 0) return -1;
    return init_rest(m);
}

int hv_cold_small_alloc(HvMachine *m) {
    if (!m->slot_target) m->slot_target = hv_tab_alloc(m, m->max_slots, sizeof *m->slot_target, 1);
    if (!m->cold_sites) m->cold_sites = hv_tab_alloc(m, m->max_cold_sites, sizeof(HvColdSite), 1);
    if (!m->grp_patches) m->grp_patches = hv_tab_alloc(m, HV_MAX_GRP_PATCHES, sizeof *m->grp_patches, 1);
    if (!m->slot_target || !m->cold_sites || !m->grp_patches) return -1;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) m->cpus[i]->slot_target_ptr = (uint64_t)(uintptr_t)m->slot_target;
    return 0;
}

void hv_machine_new_id(HvMachine *m) {
    static uint64_t next_machine_id;
    m->id = __atomic_add_fetch(&next_machine_id, 1, __ATOMIC_RELAXED);
}

static int init_rest(HvMachine *m) {
    /* The TLB layout (cpu.h): HV_TLBT from the environment here too, so the Mac tool and the tests can pick it. */
    hv_knob[HV_K_TLBT] = getenv("HV_TLBT") ? atoi(getenv("HV_TLBT")) : 1; /* table-major unless asked: 9-20% faster in 5 of 6 paired rounds of the mix */
    hv_tlb_tmajor = hv_knob[HV_K_TLBT] != 0;
    /* HV_MOVIMM=1: constants built in registers instead of loaded from the pool (translate.c put_lit). Off: no
       measured gain (Mac mix 24.1 s either way, 2026-11-08); the tests pass with it on (HV_MOVIMM=1 make test). */
    hv_knob[HV_K_MOVIMM] = getenv("HV_MOVIMM") ? atoi(getenv("HV_MOVIMM")) : 0;
    /* On unless asked: the Mac bench (2026-11-08) posted 130-400 raced remote drops/s with it against 710-1370
       without (most walks a drop met were of other pages), and the phone's login storm waits up to 24% of a CPU. */
    hv_knob[HV_K_WALKLOG] = getenv("HV_WALK_LOG") ? atoi(getenv("HV_WALK_LOG")) : 1;
    if (getenv("HV_HOIST_CHECK")) hv_knob[HV_K_HOIST] = atoi(getenv("HV_HOIST_CHECK"));
    /* HV_STATS=<seconds>: the counters of print_stats (dispatch.c) every so often, for the app too (the tool has --stats). */
    if (getenv("HV_STATS")) m->stats_interval = atoi(getenv("HV_STATS"));
    /* On unless asked: a code change used to drop every CPU's whole branch cache (~100/s with JavaScriptCore's JIT
       on the Mac bench, 300-390K refills/s after); now only the page's targets (Mac 2026-11-09: resets 195 -> 2/s,
       a JIT check of 200 recompiled functions correct; bench times the same within noise). */
    hv_knob[HV_K_IJCPAGES] = getenv("HV_IJC_PAGES") ? atoi(getenv("HV_IJC_PAGES")) : 1;
    hv_knob[HV_K_DNSPROXY] = getenv("HV_DNS_PROXY") ? atoi(getenv("HV_DNS_PROXY")) : 1;
    /* So the tests can run the translator these ways too (the iOS and --phone paths read them in knobs_init). */
    if (getenv("HV_JOIN")) hv_knob[HV_K_JOIN] = atoi(getenv("HV_JOIN"));
    if (getenv("HV_SUPERBLOCKS")) hv_knob[HV_K_SUPERBLOCKS] = atoi(getenv("HV_SUPERBLOCKS"));
    /* The exact check for an access in a page's last 15 bytes, in the access's out-of-line path (code size only):
       on the phone, Golden Gate's boot and login send 80-240K such accesses a second to the helper without it. It
       costs ~13% of the code (Mac 2026-11-09: 296-300 against 259-261 bytes a block), and the phone's code cache
       fills every 40-60 s: worth a phone A/B (HV_RECHECK 0 vs 1 over a login), not a Mac one (~7K such accesses/s). */
    hv_knob[HV_K_RECHECK] = getenv("HV_RECHECK") ? atoi(getenv("HV_RECHECK")) : 1;
    hv_cold_small = hv_knob[HV_K_COLD_SMALL] != 0;
    hv_far_adrp = (hv_knob[HV_K_FAR_ADRP] != 0) || hv_cold_small;
    hv_memfast = hv_knob[HV_K_MEMFAST] != 0;
    hv_machine_new_id(m);
    if (m->fix) { /* translated code reads the guest's clock too */
        uint64_t *at = hv_tab_alloc(m, 1, 4096, 0);
        if (!at) return -1;
        at[0] = hv_counter_offset;
        *(HvVclock *)(void *)&at[8] = hv_vclock;
        hv_counter_offset_at = &at[0], hv_vclock_at = (HvVclock *)(void *)&at[8];
    }
    if (hv_knob[HV_K_VCLOCK]) hv_vclock_init();
    /* As many blocks as the region holds (a block is at least ~160 bytes of
       code), so the region filling, not this table, is what flushes; two
       chainable exits each at most. Untouched entries cost nothing. */
    size_t bytes = m->jit.capacity * sizeof(uint32_t);
    m->max_blocks = (uint32_t)(bytes / 160 < 4096 ? 4096 : bytes / 160);
    m->max_slots = m->max_blocks * 2;
    m->max_cold_sites = m->max_blocks * 2;
    if (hv_cold_small && hv_cold_small_alloc(m) != 0) return -1;
    m->blocks = hv_tab_alloc(m, m->max_blocks, sizeof(HvBlock), 1);
    if (!m->blocks) return -1;
    m->stop_pc = ~0ull;
    m->stop_pc2 = ~0ull;
    m->chain = 1;
    m->slots = hv_tab_alloc(m, m->max_slots, sizeof *m->slots, 1);
    m->slot_site = hv_tab_alloc(m, m->max_slots, sizeof *m->slot_site, 1);
    m->slot_stub = hv_tab_alloc(m, m->max_slots, sizeof *m->slot_stub, 1);
    m->slot_cond = hv_tab_alloc(m, m->max_slots, sizeof *m->slot_cond, 1);
    m->slot_xa = hv_tab_alloc(m, m->max_slots, sizeof *m->slot_xa, 1);
    m->slot_xpa = hv_tab_alloc(m, m->max_slots, sizeof *m->slot_xpa, 1);
    m->xnext = hv_tab_alloc(m, m->max_slots, sizeof *m->xnext, 1);
    if (!m->slots || !m->slot_site || !m->slot_stub || !m->slot_cond || !m->slot_xa || !m->slot_xpa || !m->xnext) return -1;
    pthread_mutex_init(&m->big_mu, NULL);
    pthread_cond_init(&m->big_cv, NULL);
    pthread_mutexattr_t ra;
    pthread_mutexattr_init(&ra);
    pthread_mutexattr_settype(&ra, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->dev_mu, &ra);
    pthread_mutex_init(&m->tr_mu, NULL);
    pthread_mutex_init(&m->prot_mu, NULL);
    pthread_mutex_init(&m->stw_mu, NULL);
    pthread_cond_init(&m->stw_cv, NULL);
    for (int i = 0; i < HV_MAX_CPUS; i++) { /* untouched pages cost nothing, so every CPU gets its tables now */
        HvPerCpu *p = &m->percpu[i];
        p->ijc = calloc(HV_IJC_TABLES * HV_IJC_TABLE_BYTES / 8, 8);
        p->ucode = calloc(1u << HV_UCODE_BITS, 8);
        p->cid_chunks = calloc(65536, sizeof *p->cid_chunks);
        if (!p->ijc || !p->ucode || !p->cid_chunks) return -1;
        for (int k = 0; k < HV_STASHES; k++) {
            p->stash[k].slot = calloc(HV_STASH_CAP, sizeof *p->stash[k].slot);
            p->stash[k].ent = calloc(HV_STASH_CAP, sizeof *p->stash[k].ent);
            if (!p->stash[k].slot || !p->stash[k].ent) return -1;
        }
        pthread_mutex_init(&p->wake_mu, NULL);
        pthread_cond_init(&p->wake_cv, NULL);
        pthread_mutex_init(&p->req_mu, NULL);
    }
    hv_keep_layout(m); /* HV_KEEP: the keep area at the region's top */
    return 0;
}

__thread HvCpu *hv_self;

void hv_dev_lock(HvMachine *m) {
    if (pthread_mutex_trylock(&m->dev_mu) == 0) return;
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
    pthread_mutex_lock(&m->dev_mu);
    if (m->stats_interval) {
        m->stats.dev_waits++;
        m->stats.dev_wait_ticks += mach_absolute_time() - t0;
    }
}

void hv_dev_unlock(HvMachine *m) {
    pthread_mutex_unlock(&m->dev_mu);
}

static uint64_t post_locked_done(HvCpu *target, HvPerCpu *p) {
    uint64_t seq = __atomic_add_fetch(&p->req_seq, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&p->req_mu);
    __atomic_store_n(&target->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory"); /* a WFE waiting in place (wfe() in dispatch.c) sees it now */
    if (target->m->stats_interval) target->m->stats.kick_src[0]++;
    return seq;
}

uint64_t hv_cpu_post_tlbi(HvCpu *target, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    if (p->nreq < sizeof p->req / sizeof p->req[0]) {
        p->req[p->nreq].op1 = op1, p->req[p->nreq].crn = crn, p->req[p->nreq].crm = crm, p->req[p->nreq].op2 = op2;
        p->req[p->nreq].xt = xt;
        p->nreq++;
    } else {
        p->req_flags |= HV_REQ_TLB_ALL; /* too many queued: drop everything instead */
    }
    return post_locked_done(target, p);
}

/* Code changed in a page whose blocks were cached as branch targets at VA page v (| 2), or v = 1: only the return
   predictions. Too many queued: the whole branch cache instead. */
uint64_t hv_cpu_post_ijc_page(HvCpu *target, uint64_t v) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    if (p->nijc_page < sizeof p->ijc_page / sizeof p->ijc_page[0]) p->ijc_page[p->nijc_page++] = v;
    else p->req_flags |= HV_REQ_IJC_RESET;
    return post_locked_done(target, p);
}

uint64_t hv_cpu_post(HvCpu *target, uint32_t flags) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    p->req_flags |= flags;
    return post_locked_done(target, p);
}

/* HV_SYNC_WAIT: a CPU waiting for another's acknowledgement sleeps (after a short spin) instead of
   spinning and yielding, so a host core is free for the CPU it waits on: the phone has two fast cores
   for three guest CPUs, the display and the app. The kernel's compare-and-wait on a 32-bit word. */
extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);
#define HV_UL_COMPARE_AND_WAIT 1u
#define HV_ULF_WAKE_ALL 0x100u
#define HV_ULF_NO_ERRNO 0x1000000u

/* Wake whoever sleeps on p's ack_seq (it moved, or p stopped using its TLB). */
static void ack_wake(HvPerCpu *p) {
    if (__atomic_load_n(&p->ack_waiters, __ATOMIC_SEQ_CST))
        __ulock_wake(HV_UL_COMPARE_AND_WAIT | HV_ULF_WAKE_ALL | HV_ULF_NO_ERRNO, &p->ack_seq, 0);
}

void hv_cpu_ack_wake(HvCpu *cpu) {
    if (cpu->pc_state) ack_wake(cpu->pc_state);
}

void hv_cpu_process_requests(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    uint64_t seq = __atomic_load_n(&p->req_seq, __ATOMIC_ACQUIRE);
    if (seq == __atomic_load_n(&p->ack_seq, __ATOMIC_RELAXED)) return;
    static __thread struct { uint32_t op1, crn, crm, op2; uint64_t xt; } q[64];
    static __thread uint64_t pages[16];
    pthread_mutex_lock(&p->req_mu);
    seq = p->req_seq;
    uint32_t flags = p->req_flags, n = p->nreq, npages = p->nijc_page;
    memcpy(q, p->req, n * sizeof q[0]);
    memcpy(pages, p->ijc_page, npages * sizeof pages[0]);
    p->req_flags = 0;
    p->nreq = 0;
    p->nijc_page = 0;
    pthread_mutex_unlock(&p->req_mu);
    if (flags & HV_REQ_TLB_ALL) {
        cpu->m->stats.flush_why[7]++;
        hv_tlb_flush(cpu);
    } else {
        for (uint32_t i = 0; i < n; i++) hv_tlbi_apply(cpu, q[i].op1, q[i].crn, q[i].crm, q[i].op2, q[i].xt, 0);
    }
    if (flags & HV_REQ_IJC_RESET) {
        hv_ijc_reset(cpu, 0);
        hv_ijc_reset(cpu, 1);
    } else {
        for (uint32_t i = 0; i < npages; i++) hv_ijc_drop_code_page(cpu, pages[i]);
    }
    __atomic_store_n(&p->ack_seq, seq, __ATOMIC_RELEASE);
    ack_wake(p);
}

void hv_cpu_sync(HvCpu *self, HvCpu *target, uint64_t seq) {
    HvPerCpu *t = target->pc_state, *s = self ? self->pc_state : NULL;
    HvMachine *mm = target->m;
    uint64_t t0 = mm->stats_interval ? mach_absolute_time() : 0;
    if (s) {
        __atomic_store_n(&s->tlb_live, 0, __ATOMIC_SEQ_CST); /* others need not wait for this one meanwhile */
        ack_wake(s);
    }
    int sleep = hv_knob[HV_K_SYNCWAIT];
    for (uint32_t spins = 0;; spins++) {
        uint64_t ack = __atomic_load_n(&t->ack_seq, __ATOMIC_ACQUIRE);
        if (ack >= seq) break;
        if (!__atomic_load_n(&t->tlb_live, __ATOMIC_SEQ_CST)) break; /* parked: it does the work before it runs again */
        if (self) hv_cpu_process_requests(self);
        if (sleep && spins >= 64) {
            __atomic_add_fetch(&t->ack_waiters, 1, __ATOMIC_SEQ_CST);
            /* Asleep until ack_seq's low word moves or 100 us pass (a missed wake costs no more than that). */
            if (__atomic_load_n(&t->ack_seq, __ATOMIC_SEQ_CST) == ack && __atomic_load_n(&t->tlb_live, __ATOMIC_SEQ_CST))
                __ulock_wait(HV_UL_COMPARE_AND_WAIT | HV_ULF_NO_ERRNO, &t->ack_seq, (uint32_t)ack, 100);
            __atomic_sub_fetch(&t->ack_waiters, 1, __ATOMIC_SEQ_CST);
        } else if (spins > 200) {
            sched_yield();
        }
    }
    if (s) {
        __atomic_store_n(&s->tlb_live, 1, __ATOMIC_SEQ_CST);
        hv_cpu_process_requests(self); /* anything that came in while we were not live */
    }
    if (mm->stats_interval) {
        mm->stats.syncs++;
        mm->stats.sync_ticks += mach_absolute_time() - t0;
    }
}

void hv_big_lock(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    uint64_t me = m->big_next++;
    while (m->big_serving != me) pthread_cond_wait(&m->big_cv, &m->big_mu);
    pthread_mutex_unlock(&m->big_mu);
}

void hv_big_unlock(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    m->big_serving++;
    pthread_cond_broadcast(&m->big_cv);
    pthread_mutex_unlock(&m->big_mu);
}

void hv_big_yield(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    int waiting = m->big_next - m->big_serving > 1;
    pthread_mutex_unlock(&m->big_mu);
    if (!waiting) return;
    hv_big_unlock(m);
    hv_big_lock(m);
}

/* Make cpu leave its block at its next checked exit (and end an in-place WFE wait). */
void hv_cpu_kick(HvCpu *cpu) {
    __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

/* Return tables: nothing to return to. A tag is never 0: salts are not, and no VA has their bits. */
void hv_ret_clear(HvCpu *cpu) {
    memset(cpu->ret_tab, 0, sizeof cpu->ret_tab);
    cpu->ret_salt[0] = cpu->ret_salt[1] = 1ull << 48;
}

void hv_cpu_wake(HvCpu *cpu) {
    __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
    if (cpu->m->stats_interval) cpu->m->stats.kick_src[1]++;
    HvPerCpu *p = cpu->pc_state;
    pthread_mutex_lock(&p->wake_mu);
    p->wake_pending = 1;
    pthread_cond_signal(&p->wake_cv);
    pthread_mutex_unlock(&p->wake_mu);
}

void hv_machine_kick_all(HvMachine *m) {
    if (m->stats_interval) m->stats.kick_src[2]++;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) __atomic_store_n(&m->cpus[i]->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

/* Device work is for CPU 0, which polls the devices. */
void hv_machine_wake(HvMachine *m) {
    if (m->stats_interval) m->stats.kick_src[3]++;
    if (m->cpu) hv_cpu_wake(m->cpu);
}

void hv_machine_free(HvMachine *m) {
    hv_jit_region_close(&m->jit);
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        free(m->percpu[i].ijc);
        free(m->percpu[i].ucode);
    }
    hv_clock_home();
    hv_tab_free_all(m);
}

int hv_machine_add_ram(HvMachine *m, uint64_t pa, uint64_t size, void *host, int readonly) {
    if (m->nram == HV_MAX_RAM) return -1;
    HvRam *r = &m->ram[m->nram++];
    r->pa = pa;
    r->size = size;
    r->host = host;
    r->readonly = readonly;
    size_t pages = (size + (1u << HV_TLB_PAGE_BITS) - 1) >> HV_TLB_PAGE_BITS;
    if (pages >= HV_XPA_PAGES) { /* slot_xpa holds the page in 28 bits */
        m->nram--;
        return -1;
    }
    r->pages_log2 = 0;
    while ((1ull << r->pages_log2) < pages) r->pages_log2++;
    /* A power of two, so translated code bounds-checks a page index with one shift (IC IVAU). */
    r->code_pages = hv_tab_alloc(m, (size_t)1 << r->pages_log2, 1, 1);
    if (!m->main_ram || size > m->main_ram->size) m->main_ram = r;
    r->page_gen = hv_tab_alloc(m, pages, sizeof *r->page_gen, 1);
    r->npages = pages;
    r->whint = hv_tab_alloc(m, pages * HV_MAX_CPUS, sizeof *r->whint, 0);
    r->ijc_va = hv_tab_alloc(m, pages, sizeof *r->ijc_va, 0);
    r->xhead = hv_tab_alloc(m, pages, sizeof *r->xhead, 1);
    r->cva = hv_tab_alloc(m, pages, sizeof *r->cva, 1);
    r->code_mask = hv_tab_alloc(m, pages, sizeof *r->code_mask, 1);
    r->code_wstart = hv_tab_alloc(m, pages, sizeof *r->code_wstart, 1);
    r->code_wend = hv_tab_alloc(m, pages, sizeof *r->code_wend, 1);
    r->code_spared = hv_tab_alloc(m, pages, sizeof *r->code_spared, 1);
    return r->code_pages && r->page_gen && r->whint && r->ijc_va && r->xhead && r->cva && r->code_mask && r->code_wstart && r->code_wend && r->code_spared ? 0 : -1;
}

int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name) {
    if (m->nmmio == HV_MAX_MMIO) return -1;
    m->mmio[m->nmmio++] = (HvMmio){pa, size, opaque, read, write, name, 0};
    return 0;
}

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa) {
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if (pa - r->pa < r->size) return r;
    }
    return NULL;
}

uint32_t *hv_smc_counts;
uint64_t *hv_smc_last;
uint64_t hv_smc_pages, hv_smc_cpu, hv_smc_dma;

void hv_invalidate_code(HvMachine *m, uint64_t pa) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r) return;
    uint64_t pg = (pa - r->pa) >> HV_TLB_PAGE_BITS;
    if (!r->code_pages[pg]) return;
    /* Blocks remember the generation they were made under; a stale one is
       retranslated the next time it is looked up. The block running now may
       finish with the old code, as it would with a real instruction pipeline. */
    __atomic_store_n(&r->code_mask[pg], 0, __ATOMIC_SEQ_CST); /* before the generation: a block made under the new one marks its own */
    r->code_pages[pg] = 0;
    __atomic_add_fetch(&r->page_gen[pg], 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&m->stats.flush_smc, 1, __ATOMIC_RELAXED);
    if (hv_self && hv_self->pc_state) hv_self->pc_state->smc_seq++;
    if (m->stats_interval) m->stats.smc_by[!hv_self ? 2 : hv_self->el ? 1 : 0]++;
    if (hv_smc_counts && pg < hv_smc_pages) {
        hv_smc_counts[pg]++;
        uint64_t caller = hv_self ? hv_self->pc : 0;
        hv_smc_last[pg] = caller;
        if (hv_self) hv_smc_cpu++;
        else hv_smc_dma++;
    }
    /* Exits from other pages chained into the stale blocks go back to their stub
       (whose next chain finds the new translation). Under the translation lock,
       as chaining them is: one that saw the old generation is done by now. */
    pthread_mutex_lock(&m->tr_mu);
    uint32_t tpa = hv_xpa_pack((uint32_t)(r - m->ram) + 1, pg);
    uint32_t next = r->xhead[pg];
    r->xhead[pg] = 0;
    while (next) {
        uint32_t idx = next - 1;
        next = m->xnext[idx];
        if (m->slot_xpa[idx] != tpa) continue;
        m->slot_xpa[idx] = 0;
        m->nxchained--;
        __atomic_store_n(&m->slots[idx], 0, __ATOMIC_RELEASE);
        uint32_t *site = hv_jit_at(m, m->slot_site[idx]);
        if (site) {
            uint32_t insn = 0x14000000u | (uint32_t)((hv_jit_at(m, m->slot_stub[idx]) - site) & 0x3ffffff); /* back to its stub */
            hv_jit_write(&m->jit, site, &insn, 4);
            hv_jit_finish_m(m, site, 1);
        }
        /* HV_FAR_ADRP: unchaining runs without STW, so a CPU could still be between adrp and add.
           Mark slot_xa with an unaligned sentinel so chain() never re-chains and overwrites far[0..1]
           until the owning segment is emptied under STW. */
        if (hv_far_adrp) __atomic_store_n(&m->slot_xa[idx], 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&m->tr_mu);
    /* The indirect-branch cache may lead into the stale blocks: drop those entries (or, without HV_IJC_PAGES, the
       whole cache), here at once and on the other CPUs before they next leave a block (their cache lookups and
       chained exits check exit_req first). Which entries: the page's blocks were cached under one VA page (ijc_va,
       read after the generation went up; a fill notes its page before checking the generation, see
       hv_ijc_fill_checked), so only that page's; under none, only the return predictions go; under several, all. */
    uint64_t v = __atomic_exchange_n(&r->ijc_va[pg], 0, __ATOMIC_SEQ_CST);
    if (!hv_knob[HV_K_IJCPAGES]) v = ~0ull;
    if (m->stats_interval) m->stats.code_ijc[!v ? 0 : v == ~0ull ? 2 : 1]++;
    if (!v) v = 1;
    for (int i = 0; i < m->ncpus; i++) {
        HvCpu *c = m->cpus[i];
        if (!c) continue;
        /* Only a CPU may reset its own cache; from any other thread (a device,
           or no CPU running yet) it is a request, or a running CPU could read a
           half-written entry and jump into the wrong code. */
        if (c == hv_self) {
            if (v == ~0ull) {
                hv_ijc_reset(c, 0);
                hv_ijc_reset(c, 1);
            } else {
                hv_ijc_drop_code_page(c, v);
            }
        } else if (v == ~0ull) {
            hv_cpu_post(c, HV_REQ_IJC_RESET);
        } else {
            hv_cpu_post_ijc_page(c, v);
        }
    }
    m->stats.reset_why[4]++;
    /* Make a running chain leave (chains stay patched: see chain() in dispatch.c). */
    hv_machine_kick_all(m);
}

/* What a page holds, so that a change shows: each word changes its lane's sum one to one. */
uint64_t hv_page_sum(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)(const void *)page;
    uint64_t a = 1, b = 2, c = 3, d = 4;
    const uint64_t K = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < (1u << HV_TLB_PAGE_BITS) / 8; i += 4) {
        a = (a ^ __atomic_load_n(w + i, __ATOMIC_RELAXED)) * K;
        b = (b ^ __atomic_load_n(w + i + 1, __ATOMIC_RELAXED)) * K;
        c = (c ^ __atomic_load_n(w + i + 2, __ATOMIC_RELAXED)) * K;
        d = (d ^ __atomic_load_n(w + i + 3, __ATOMIC_RELAXED)) * K;
    }
    return a ^ (b << 16 | b >> 48) ^ (c << 32 | c >> 32) ^ (d << 48 | d >> 16);
}

static void code_protect(HvMachine *m, HvCpu *self, HvRam *ram, uint64_t pg);

void hv_code_protect(HvMachine *m, HvCpu *self, HvRam *ram, uint64_t pg) {
    /* One CPU at a time, and the others wait for it: a page is safe to read only once every TLB has been seen to. */
    pthread_mutex_lock(&m->prot_mu);
    if (__atomic_load_n(&ram->code_pages[pg], __ATOMIC_ACQUIRE) != HV_CODE_PAGE) {
        __atomic_store_n(&ram->code_pages[pg], HV_CODE_PAGE_SOON, __ATOMIC_SEQ_CST); /* before the TLBs: see the end of tlb_fill */
        code_protect(m, self, ram, pg);
        uint8_t soon = HV_CODE_PAGE_SOON; /* or 0 by now: written meanwhile, so what is made from it is out of date already */
        __atomic_compare_exchange_n(&ram->code_pages[pg], &soon, HV_CODE_PAGE, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&m->prot_mu);
}

static void code_protect(HvMachine *m, HvCpu *self, HvRam *ram, uint64_t pg) {
    m->stats.code_protects++;
    uint32_t could = 0; /* CPUs whose translated code could write it until now */
    for (int i = 0; i < m->ncpus; i++) /* in every CPU's TLB, or a write from another CPU goes unnoticed */
        if (m->cpus[i] && hv_tlb_protect_code_page(m->cpus[i], ram, pg) && m->cpus[i] != self) could |= 1u << i;
    if (!could) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* A parked CPU has no store under way, those it made were there before active went, and it sees its tag gone when it
       is back (unpark: active, then stw_active, then the TLB). It must not be asked either: it can sleep for milliseconds,
       and the pages that become code meanwhile would fill its list. */
    for (int i = 0; i < m->ncpus; i++)
        if ((could >> i & 1) && !__atomic_load_n(&m->cpus[i]->pc_state->active, __ATOMIC_SEQ_CST)) could &= ~(1u << i);
    if (!could) return;
    uint64_t sum = hv_page_sum(ram->host + (pg << HV_TLB_PAGE_BITS)); /* before the caller reads its code */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (int i = 0; i < m->ncpus; i++) {
        if (!(could >> i & 1)) continue;
        HvPerCpu *p = m->cpus[i]->pc_state;
        const uint32_t max = sizeof p->code_check / sizeof p->code_check[0];
        pthread_mutex_lock(&p->req_mu);
        if (p->ncode_check < max) {
            p->code_check[p->ncode_check].ram = ram;
            p->code_check[p->ncode_check].pg = pg;
            p->code_check[p->ncode_check].sum = sum;
        }
        if (p->ncode_check <= max) __atomic_store_n(&p->ncode_check, p->ncode_check + 1, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&p->req_mu);
        __atomic_store_n(&m->cpus[i]->exit_req, 1, __ATOMIC_SEQ_CST);
        __asm__ volatile("sev" ::: "memory");
        if (!__atomic_load_n(&p->active, __ATOMIC_SEQ_CST)) hv_cpu_wake(m->cpus[i]); /* asleep by now: not milliseconds later */
    }
}

void hv_code_checks(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    HvMachine *m = cpu->m;
    if (!__atomic_load_n(&p->ncode_check, __ATOMIC_SEQ_CST)) return; /* after active went, for a CPU that parks */
    __typeof__(p->code_check[0]) q[16];
    const uint32_t max = sizeof p->code_check / sizeof p->code_check[0];
    for (uint32_t n, left = 1; left;) { /* the last ones first, a few at a time: the lock is not held for the sums */
        pthread_mutex_lock(&p->req_mu);
        left = p->ncode_check;
        if (left > max) {
            __atomic_fetch_or(&m->flush_pending, 1, __ATOMIC_SEQ_CST), left = max;
            hv_machine_kick_all(m);
        }
        n = left < 16 ? left : 16;
        left -= n;
        memcpy(q, &p->code_check[left], n * sizeof q[0]);
        __atomic_store_n(&p->ncode_check, left, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&p->req_mu);
        for (uint32_t i = 0; i < n; i++) {
            if (hv_page_sum(q[i].ram->host + (q[i].pg << HV_TLB_PAGE_BITS)) == q[i].sum) continue;
            m->stats.code_late++;
            hv_invalidate_code(m, q[i].ram->pa + (q[i].pg << HV_TLB_PAGE_BITS));
        }
    }
}

void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r || !len || pa + len - r->pa > r->size) return;
    uint64_t first = (pa - r->pa) >> HV_TLB_PAGE_BITS, last = (pa + len - 1 - r->pa) >> HV_TLB_PAGE_BITS;
    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* the data, then the look: a page that becomes code meanwhile sees the data or is seen here */
    for (uint64_t pg = first; pg <= last; pg++)
        if (__atomic_load_n(&r->code_pages[pg], __ATOMIC_ACQUIRE)) hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS));
}

HvMmio *hv_mmio_lookup(HvMachine *m, uint64_t pa) {
    for (int i = 0; i < m->nmmio; i++) {
        HvMmio *d = &m->mmio[i];
        if (pa - d->pa < d->size) return d;
    }
    return NULL;
}

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r || pa + len - r->pa > r->size) return NULL;
    return r->host + (pa - r->pa);
}

/* Guest RAM (p) to or from a buffer. An aligned access of up to 8 bytes is one access, as the guest's instruction
   makes it: memcpy may store a word as two that overlap, and the second undoes what another CPU wrote between. */
static void ram_load(void *buf, const void *p, unsigned len) {
#define ONE(T) case sizeof(T): if (!((uintptr_t)p & (sizeof(T) - 1))) { T v = __atomic_load_n((const T *)p, __ATOMIC_RELAXED); memcpy(buf, &v, sizeof v); return; } break;
    switch (len) { ONE(uint16_t) ONE(uint32_t) ONE(uint64_t) }
#undef ONE
    memcpy(buf, p, len);
}

static void ram_store(void *p, const void *buf, unsigned len) {
#define ONE(T) case sizeof(T): if (!((uintptr_t)p & (sizeof(T) - 1))) { T v; memcpy(&v, buf, sizeof v); __atomic_store_n((T *)p, v, __ATOMIC_RELAXED); return; } break;
    switch (len) { ONE(uint16_t) ONE(uint32_t) ONE(uint64_t) }
#undef ONE
    memcpy(p, buf, len);
}

/* MMIO is accessed in naturally sized pieces of at most 8 bytes. */
int hv_phys_read(HvMachine *m, uint64_t pa, void *buf, unsigned len) {
    void *p = hv_phys_ptr(m, pa, len);
    if (p) {
        ram_load(buf, p, len);
        return 0;
    }
    HvMmio *d = hv_mmio_lookup(m, pa);
    if (!d || len > 8) return -1;
    if (!d->self_locked) hv_dev_lock(m);
    uint64_t v = d->read ? d->read(d->opaque, pa - d->pa, len) : 0;
    if (!d->self_locked) hv_dev_unlock(m);
    memcpy(buf, &v, len);
    if (m->log >= 3)
        fprintf(stderr, "mmio read  %s+%llx size %u = %llx pc %llx\n", d->name, (unsigned long long)(pa - d->pa), len,
                (unsigned long long)v, (unsigned long long)m->access_pc);
    return 0;
}

int hv_phys_write(HvMachine *m, uint64_t pa, const void *buf, unsigned len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (r && pa + len - r->pa <= r->size) {
        if (r->readonly) return 0; /* ROM: writes are ignored */
        uint64_t off = pa - r->pa;
        uint64_t first = off >> HV_TLB_PAGE_BITS, last = (off + len - 1) >> HV_TLB_PAGE_BITS;
        int counted = 0;
        for (uint64_t pg = first; pg <= last; pg++)
            if (r->code_pages[pg]) { /* a write to a page with code: drop its translations, unless it misses them */
                if (first == last && hv_knob[HV_K_CODEMASK]) {
                    __atomic_add_fetch(&r->code_wstart[pg], 1, __ATOMIC_SEQ_CST); /* then the mask: see lookup in dispatch.c */
                    counted = 1;
                    if (!(__atomic_load_n(&r->code_mask[pg], __ATOMIC_SEQ_CST) & hv_code_bits(off, len)) &&
                        __atomic_add_fetch(&r->code_spared[pg], 1, __ATOMIC_RELAXED) <= 64) {
                        if (m->stats_interval) m->stats.code_writes_spared++;
                        continue;
                    }
                }
                hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS));
            }
        if (m->watch_pa && m->watch_pa - pa < len) {
            uint64_t v = 0;
            memcpy(&v, (const uint8_t *)buf + (m->watch_pa - pa), len - (m->watch_pa - pa) < 8 ? len - (m->watch_pa - pa) : 8);
            fprintf(stderr, "hengevm: watch: write to pa %llx = %llx (%u bytes at pa %llx) by pc %llx\n",
                    (unsigned long long)m->watch_pa, (unsigned long long)v, len, (unsigned long long)pa,
                    (unsigned long long)m->access_pc);
        }
        ram_store(r->host + off, buf, len);
        if (counted) {
            __atomic_add_fetch(&r->code_wend[first], 1, __ATOMIC_SEQ_CST);
        } else { /* a page that became code since the look above */
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            for (uint64_t pg = first; pg <= last; pg++)
                if (__atomic_load_n(&r->code_pages[pg], __ATOMIC_RELAXED)) hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS));
        }
        return 0;
    }
    HvMmio *d = hv_mmio_lookup(m, pa);
    if (!d || len > 8) return -1;
    uint64_t v = 0;
    memcpy(&v, buf, len);
    if (m->log >= 3)
        fprintf(stderr, "mmio write %s+%llx size %u = %llx pc %llx\n", d->name, (unsigned long long)(pa - d->pa), len,
                (unsigned long long)v, (unsigned long long)m->access_pc);
    if (!d->self_locked) hv_dev_lock(m);
    if (d->write) d->write(d->opaque, pa - d->pa, v, len);
    if (!d->self_locked) hv_dev_unlock(m);
    return 0;
}

void hv_cpu_reset(HvCpu *cpu, HvMachine *m) {
    hv_cpu_reset_index(cpu, m, 0);
}

void hv_cpu_reset_index(HvCpu *cpu, HvMachine *m, uint32_t index) {
    /* Everything but m and pc_state: other CPUs' TLBIs read those of a CPU
       being started (PSCI CPU_ON) at any time. */
    _Static_assert(offsetof(HvCpu, m) < offsetof(HvCpu, pc_state), "HvCpu layout");
    size_t a = offsetof(HvCpu, m), b = offsetof(HvCpu, pc_state);
    memset(cpu, 0, a);
    memset((char *)cpu + a + sizeof cpu->m, 0, b - a - sizeof cpu->m);
    memset((char *)cpu + b + sizeof cpu->pc_state, 0, sizeof *cpu - b - sizeof cpu->pc_state);
    cpu->m = m;
    cpu->index = index;
    cpu->pc_state = &m->percpu[index];
    m->cpus[index] = cpu;
    if (m->ncpus <= (int)index) m->ncpus = (int)index + 1;
    if (index == 0) m->cpu = cpu;
    HvPerCpu *p = cpu->pc_state;
    /* Ids start over, so entries tagged with the old ones must go. */
    for (int t = 0; t < HV_IJC_TABLES; t++)
        if (p->ijc_tables_used >> t & 1) memset(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8), 0, HV_IJC_TABLE_BYTES);
    p->ijc_tables_used = 0;
    memset(p->ijc_keyed, 0, sizeof p->ijc_keyed);
    p->ijc_keyed_count = 0;
    memset(p->ijc_pages, 0, sizeof p->ijc_pages);
    memset(p->ijc_hint, 0, sizeof p->ijc_hint);
    memset(p->jc, 0, sizeof p->jc);
    cpu->ijc = (uint64_t)(uintptr_t)p->ijc;
    cpu->lines_ptr = (uint64_t)(uintptr_t)&p->irq_line;
    for (int t = 0; t < HV_IJC_TABLES; t++) cpu->ijc_tab[t] = (uint64_t)(uintptr_t)(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8));
    hv_ret_clear(cpu);
    cpu->next_cid = 1;
    cpu->kernel_gen = 1;
    cpu->ijc_salt[1] = 1ull << 48; /* tags of an all-zero table never match */
    hv_ijc_switch(cpu);
    cpu->exit_routine = (uint64_t)hv_exit;
    cpu->helper_routine = (uint64_t)hv_helper_entry;
    cpu->helper_thunk = (uint64_t)hv_helper_thunk;
    cpu->chain_thunk = (uint64_t)hv_chain_thunk;
    cpu->ijc_thunk = (uint64_t)hv_ijc_thunk;
    cpu->xjump_thunk = (uint64_t)hv_xjump_thunk;
    cpu->slots_ptr = (uint64_t)(uintptr_t)m->slots;
    cpu->slot_target_ptr = (uint64_t)(uintptr_t)m->slot_target;
    cpu->cold_helper_thunk = (uint64_t)(uintptr_t)hv_cold_helper_thunk;
    cpu->chain_idx_thunk = (uint64_t)(uintptr_t)hv_chain_idx_thunk;
    cpu->ret_miss_thunk = (uint64_t)(uintptr_t)hv_ret_miss_thunk;
    cpu->ijc_miss_thunk = (uint64_t)(uintptr_t)hv_ijc_miss_thunk;
    cpu->jit_base = (uint64_t)(uintptr_t)m->jit.base;
    cpu->el = 1;
    cpu->spsel = 1;
    cpu->daif = HV_PSTATE_DAIF;
    cpu->excl_addr = ~0ull;
    /* Architectural reset value has the MMU and caches off; RES1 bits set. */
    cpu->sctlr_el1 = 0x30d00800;
    cpu->nkernel_fills = HV_KERNEL_FILLS + 1; /* nothing is logged yet: make every entry invalid */
    hv_tlb_flush(cpu);
    hv_cpu_sync_tlb_base(cpu);
}

int hv_cpu_save(const HvCpu *cpu, HvStateBuf *b) {
    if (!cpu || !b) return -1;
    for (int i = 0; i < 31; i++) hv_sbuf_u64(b, cpu->x[i]);
    hv_sbuf_u64(b, cpu->sp);
    hv_sbuf_u64(b, cpu->pc);
    hv_sbuf_u64(b, cpu->nzcv);
    for (int i = 0; i < 32; i++) {
        hv_sbuf_u64(b, (uint64_t)cpu->v[i]);
        hv_sbuf_u64(b, (uint64_t)(cpu->v[i] >> 64));
    }
    hv_sbuf_u64(b, cpu->fpcr);
    hv_sbuf_u64(b, cpu->fpsr);
    hv_sbuf_u64(b, cpu->tpidr_el0);
    hv_sbuf_u64(b, cpu->tpidrro_el0);
    hv_sbuf_u64(b, cpu->tpidr_el1);
    hv_sbuf_u64(b, cpu->elr_el1);
    hv_sbuf_u64(b, cpu->spsr_el1);
    hv_sbuf_u64(b, cpu->sp_el0);
    hv_sbuf_u64(b, cpu->daif);
    hv_sbuf_u64(b, cpu->sp_el1);
    hv_sbuf_u64(b, cpu->pstate_extra);
    hv_sbuf_u64(b, cpu->sctlr_el1);
    hv_sbuf_u64(b, cpu->esr_el1);
    hv_sbuf_u64(b, cpu->far_el1);
    hv_sbuf_u32(b, cpu->spsel);
    hv_sbuf_u64(b, cpu->tcr_el1);
    hv_sbuf_u64(b, cpu->ttbr0_el1);
    hv_sbuf_u64(b, cpu->ttbr1_el1);
    hv_sbuf_u64(b, cpu->par_el1);
    hv_sbuf_u64(b, cpu->contextidr_el1);
    hv_sbuf_u64(b, cpu->cpacr_el1);
    hv_sbuf_u64(b, cpu->vbar_el1);
    hv_sbuf_u64(b, cpu->cntkctl_el1);
    hv_sbuf_u32(b, cpu->el);
    hv_sbuf_u64(b, cpu->mair_el1);
    hv_sbuf_u64(b, cpu->amair_el1);
    hv_sbuf_u64(b, cpu->afsr0_el1);
    hv_sbuf_u64(b, cpu->afsr1_el1);
    hv_sbuf_u64(b, cpu->mdscr_el1);
    hv_sbuf_u64(b, cpu->csselr_el1);
    hv_sbuf_u64(b, cpu->actlr_el1);
    hv_sbuf_u64(b, cpu->cntv_ctl);
    hv_sbuf_u64(b, cpu->cntv_cval);
    hv_sbuf_u64(b, cpu->cntp_ctl);
    hv_sbuf_u64(b, cpu->cntp_cval);
    hv_sbuf_u64(b, cpu->cntvoff);
    hv_sbuf_u64(b, cpu->mpidr);
    hv_sbuf_u32(b, cpu->index);
    hv_sbuf_u64(b, cpu->icount);
    hv_sbuf_i32(b, (int32_t)cpu->halted);
    hv_sbuf_i32(b, (int32_t)cpu->off);
    return b->err ? -1 : 0;
}

int hv_cpu_load(HvCpu *cpu, HvStateReader *r, int dry_run) {
    if (!cpu || !r) return -1;
    uint64_t x[31];
    for (int i = 0; i < 31; i++) x[i] = hv_sread_u64(r);
    uint64_t sp = hv_sread_u64(r);
    uint64_t pc = hv_sread_u64(r);
    uint64_t nzcv = hv_sread_u64(r);
    __uint128_t v[32];
    for (int i = 0; i < 32; i++) {
        uint64_t lo = hv_sread_u64(r);
        uint64_t hi = hv_sread_u64(r);
        v[i] = (__uint128_t)lo | ((__uint128_t)hi << 64);
    }
    uint64_t fpcr = hv_sread_u64(r);
    uint64_t fpsr = hv_sread_u64(r);
    uint64_t tpidr_el0 = hv_sread_u64(r);
    uint64_t tpidrro_el0 = hv_sread_u64(r);
    uint64_t tpidr_el1 = hv_sread_u64(r);
    uint64_t elr_el1 = hv_sread_u64(r);
    uint64_t spsr_el1 = hv_sread_u64(r);
    uint64_t sp_el0 = hv_sread_u64(r);
    uint64_t daif = hv_sread_u64(r);
    uint64_t sp_el1 = hv_sread_u64(r);
    uint64_t pstate_extra = hv_sread_u64(r);
    uint64_t sctlr_el1 = hv_sread_u64(r);
    uint64_t esr_el1 = hv_sread_u64(r);
    uint64_t far_el1 = hv_sread_u64(r);
    uint32_t spsel = hv_sread_u32(r);
    uint64_t tcr_el1 = hv_sread_u64(r);
    uint64_t ttbr0_el1 = hv_sread_u64(r);
    uint64_t ttbr1_el1 = hv_sread_u64(r);
    uint64_t par_el1 = hv_sread_u64(r);
    uint64_t contextidr_el1 = hv_sread_u64(r);
    uint64_t cpacr_el1 = hv_sread_u64(r);
    uint64_t vbar_el1 = hv_sread_u64(r);
    uint64_t cntkctl_el1 = hv_sread_u64(r);
    uint32_t el = hv_sread_u32(r);
    uint64_t mair_el1 = hv_sread_u64(r);
    uint64_t amair_el1 = hv_sread_u64(r);
    uint64_t afsr0_el1 = hv_sread_u64(r);
    uint64_t afsr1_el1 = hv_sread_u64(r);
    uint64_t mdscr_el1 = hv_sread_u64(r);
    uint64_t csselr_el1 = hv_sread_u64(r);
    uint64_t actlr_el1 = hv_sread_u64(r);
    uint64_t cntv_ctl = hv_sread_u64(r);
    uint64_t cntv_cval = hv_sread_u64(r);
    uint64_t cntp_ctl = hv_sread_u64(r);
    uint64_t cntp_cval = hv_sread_u64(r);
    uint64_t cntvoff = hv_sread_u64(r);
    uint64_t mpidr = hv_sread_u64(r);
    uint32_t index = hv_sread_u32(r);
    uint64_t icount = hv_sread_u64(r);
    int32_t halted = hv_sread_i32(r);
    int32_t off = hv_sread_i32(r);
    if (r->err || el > 1 || spsel > 1 || index != cpu->index || (off != 0 && off != 1)) return -1;
    if (dry_run) return 0;
    for (int i = 0; i < 31; i++) cpu->x[i] = x[i];
    cpu->sp = sp;
    cpu->pc = pc;
    cpu->nzcv = nzcv;
    for (int i = 0; i < 32; i++) cpu->v[i] = v[i];
    cpu->fpcr = fpcr;
    cpu->fpsr = fpsr;
    cpu->tpidr_el0 = tpidr_el0;
    cpu->tpidrro_el0 = tpidrro_el0;
    cpu->tpidr_el1 = tpidr_el1;
    cpu->elr_el1 = elr_el1;
    cpu->spsr_el1 = spsr_el1;
    cpu->sp_el0 = sp_el0;
    cpu->daif = daif;
    cpu->sp_el1 = sp_el1;
    cpu->pstate_extra = pstate_extra;
    cpu->sctlr_el1 = sctlr_el1;
    cpu->esr_el1 = esr_el1;
    cpu->far_el1 = far_el1;
    cpu->spsel = spsel;
    cpu->tcr_el1 = tcr_el1;
    cpu->ttbr0_el1 = ttbr0_el1;
    cpu->ttbr1_el1 = ttbr1_el1;
    cpu->par_el1 = par_el1;
    cpu->contextidr_el1 = contextidr_el1;
    cpu->cpacr_el1 = cpacr_el1;
    cpu->vbar_el1 = vbar_el1;
    cpu->cntkctl_el1 = cntkctl_el1;
    cpu->el0_cnt = (uint32_t)(cntkctl_el1 & 3);
    cpu->el = el;
    cpu->mair_el1 = mair_el1;
    cpu->amair_el1 = amair_el1;
    cpu->afsr0_el1 = afsr0_el1;
    cpu->afsr1_el1 = afsr1_el1;
    cpu->mdscr_el1 = mdscr_el1;
    cpu->csselr_el1 = csselr_el1;
    cpu->actlr_el1 = actlr_el1;
    cpu->cntv_ctl = cntv_ctl;
    cpu->cntv_cval = cntv_cval;
    cpu->cntp_ctl = cntp_ctl;
    cpu->cntp_cval = cntp_cval;
    cpu->cntvoff = cntvoff;
    cpu->mpidr = mpidr;
    cpu->index = index;
    cpu->icount = icount;
    cpu->halted = halted;
    cpu->off = off;
    cpu->excl_addr = ~0ull;
    cpu->excl_size = 0;
    cpu->excl_val[0] = 0;
    cpu->excl_val[1] = 0;
    hv_cpu_sync_tlb_base(cpu);
    return 0;
}
