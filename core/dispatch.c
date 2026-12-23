#include "dispatch.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <string.h>
#ifdef __linux__
#include <sys/mman.h>
#endif
#include <unistd.h>

#include "exception.h"
#include "memop.h"
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"
#include "warm.h"
#include "emulate.h"

/* The translation statistics' record of code translated before (lookup): emptied by a full flush. */
static uint64_t seen_va[1 << 20], seen_vapa[1 << 20], seen_pa[1 << 20];
/* --stats: blocks segment flushes dropped, by VA, PA and flags, in this ring of segments and the last (dropped[cur & 1]) */
static uint64_t dropped[2][1 << 20];
static uint32_t dropped_cur, dropped_flushes;
static uint32_t dropped_hash(uint64_t va, uint64_t pa, uint32_t flags) {
    return (uint32_t)((((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull ^ pa * 0xc2b2ae3d27d4eb4full) >> 38);
}
/* First-translation bitmap for dyld shared-region blocks (2^24 bits = 2 MB): blocks re-executed
   after a segment rotation are promoted to the keep area while headroom remains for EL1 kernel code. */
static uint64_t seen_sr[1 << 18];

/* The layout (HvMachine.nseg): HV_SEGS segments (each at least 4 MB; 1 if there is no room: the whole region but the
   keep area emptied at once), then the keep area, the top HV_KEEP percent (0: none, the kernel's code in segments). */
void hv_keep_layout(HvMachine *m) {
    size_t cap = (m->jit.limit && m->jit.limit < m->jit.capacity ? m->jit.limit : m->jit.capacity) & ~(size_t)1;
    int pct = hv_knob[HV_K_KEEP], nseg = hv_knob[HV_K_SEGS];
    size_t keep = pct > 0 && pct < 90 && cap >= (64u << 18) ? (cap / 100 * (size_t)pct) & ~(size_t)1 : 0;
    size_t rest = cap - keep;
    if (nseg < 1) nseg = 1;
    if (nseg > HV_MAX_SEGS) nseg = HV_MAX_SEGS;
    while (nseg > 1 && rest / (size_t)nseg < (1u << 20)) nseg--; /* 4 MB */
    m->nseg = (uint32_t)nseg;
    m->seg_words = (rest / (size_t)nseg) & ~(size_t)1;
    m->seg_cur = 0;
    m->seg_used = 0;
    m->seg_filled = 0;
    memset(m->seg_nslots, 0, sizeof m->seg_nslots);
    m->keep_base = (size_t)nseg * m->seg_words;
    m->keep_end = keep ? cap : m->keep_base;
    m->keep_used = 0;
    uint32_t kslots = keep ? (uint32_t)((uint64_t)m->max_slots * (uint64_t)pct / 100) : 0;
    m->seg_slots = (m->max_slots - kslots) / (uint32_t)nseg;
    /* HV_KEEP_SEGS: the keep area in segments of its own (each at least 4 MB) */
    int nk = hv_knob[HV_K_KSEGS];
    if (nk < 1) nk = 1;
    if (nk > HV_MAX_KSEGS) nk = HV_MAX_KSEGS;
    while (nk > 1 && keep / (size_t)nk < (1u << 20)) nk--;
    m->nkseg = (uint32_t)nk;
    m->kseg_cur = 0;
    m->kseg_words = (keep / (size_t)nk) & ~(size_t)1;
    m->kseg_slots = (m->max_slots - (uint32_t)nseg * m->seg_slots) / (uint32_t)nk;
    m->kseg_filled = 0;
    memset(m->kseg_nslots, 0, sizeof m->kseg_nslots);
    uint32_t kcs = keep ? (uint32_t)((uint64_t)m->max_cold_sites * (uint64_t)pct / 100) : 0;
    m->seg_csites = (m->max_cold_sites - kcs) / (uint32_t)nseg;
    m->kseg_csites = (m->max_cold_sites - (uint32_t)nseg * m->seg_csites) / (uint32_t)nk;
    memset(m->seg_ncsites, 0, sizeof m->seg_ncsites);
    memset(m->kseg_ncsites, 0, sizeof m->kseg_ncsites);
}

/* Empty the next segment, to fill it now. Every other CPU is parked. The blocks there go, and every way into them
   from the blocks that stay: branch caches and return tables (all of them, by their salts), and chained exits, which
   go back to their stubs. */
static void discard_slice(void *base, size_t elemsz, size_t lo_i, size_t hi_i, size_t pg) {
#ifdef __linux__
    if (!base || hi_i <= lo_i) return;
    size_t a0 = (lo_i * elemsz + pg - 1) & ~(pg - 1);
    size_t a1 = (hi_i * elemsz) & ~(pg - 1);
    if (a1 > a0) madvise((uint8_t *)base + a0, a1 - a0, MADV_DONTNEED);
#else
    (void)base, (void)elemsz, (void)lo_i, (void)hi_i, (void)pg;
#endif
}

static size_t host_page_size(void) {
    long pg = sysconf(_SC_PAGESIZE);
    return pg > 0 ? (size_t)pg : 4096;
}

/* Empty a segment (keep: of the keep area) before it is filled again. Every other CPU is parked. */
static void empty_segment(HvMachine *m, int keep, uint32_t s) {
    const uint32_t *lo = m->jit.base + (keep ? m->keep_base + (size_t)s * m->kseg_words : (size_t)s * m->seg_words);
    const uint32_t *hi = lo + (keep ? m->kseg_words : m->seg_words);
#define IN_SEG(p) ((const uint32_t *)(p) >= lo && (const uint32_t *)(p) < hi)
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_clear(m->cpus[i]);
            memset(m->percpu[i].jc, 0, sizeof m->percpu[i].jc);
        }
    /* The slots in use outside this segment's range: [start, end) pairs. */
    uint32_t rng[HV_MAX_SEGS + HV_MAX_KSEGS][2], nr = 0;
    for (uint32_t k = 0; k < m->nseg; k++)
        if (keep || k != s) {
            uint32_t n = m->seg_nslots[k] < m->seg_slots ? m->seg_nslots[k] : m->seg_slots;
            rng[nr][0] = k * m->seg_slots, rng[nr][1] = k * m->seg_slots + n, nr++;
        }
    uint32_t kb = m->nseg * m->seg_slots;
    for (uint32_t k = 0; k < m->nkseg; k++)
        if (!keep || k != s) {
            uint32_t n = m->kseg_nslots[k] < m->kseg_slots ? m->kseg_nslots[k] : m->kseg_slots;
            rng[nr][0] = kb + k * m->kseg_slots, rng[nr][1] = kb + k * m->kseg_slots + n, nr++;
        }
    for (uint32_t r = 0; r < nr; r++)
        for (uint32_t i = rng[r][0]; i < rng[r][1]; i++) {
            uint64_t t = m->slots[i];
            /* chain() claims each slot via CAS 0 -> b->code (and xa slots under tr_mu), so site/cond always match slots[i]. */
            if (!t || !IN_SEG(t)) continue;
            uint32_t *site = hv_jit_at(m, m->slot_site[i]), *stub = hv_jit_at(m, m->slot_stub[i]), *cond = hv_jit_at(m, m->slot_cond[i]);
            m->slots[i] = 0;
            m->slot_xpa[i] = 0;
            uint32_t *starts[2] = {NULL, NULL};
            size_t lens[2] = {0, 0};
            int nclean = 0;
            if (site && stub) {
                uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
                hv_jit_write(&m->jit, site, &insn, 4);
                starts[nclean] = site;
                lens[nclean++] = 1;
            }
            if (cond && site) {
                uint32_t insn = *cond;
                if (hv_branch_retarget(&insn, site - cond)) {
                    hv_jit_write(&m->jit, cond, &insn, 4);
                    starts[nclean] = cond;
                    lens[nclean++] = 1;
                }
            }
            if (nclean) hv_jit_finish_ranges_m(m, starts, lens, nclean);
        }
    /* The lists of cross-page chains into each page, again from the slots still chained. */
    for (int i = 0; i < m->nram; i++) memset(m->ram[i].xhead, 0, m->ram[i].npages * sizeof *m->ram[i].xhead);
    m->nxchained = 0;
    for (uint32_t r = 0; r < nr; r++)
        for (uint32_t i = rng[r][0]; i < rng[r][1]; i++) {
            if (!m->slot_xpa[i] || !m->slots[i]) continue;
            HvRam *ram = hv_xpa_ram(m, m->slot_xpa[i]);
            uint32_t pg = hv_xpa_pg(m->slot_xpa[i]);
            m->xnext[i] = ram->xhead[pg];
            ram->xhead[pg] = i + 1;
            m->nxchained++;
        }
    if (keep) m->kseg_nslots[s] = 0, m->kseg_ncsites[s] = 0;
    else m->seg_nslots[s] = 0, m->seg_ncsites[s] = 0;
    /* The blocks that stay, packed, and the hash made again from them.
       Keep segment pages resident (no STW fallocate punch-hole / MADV_DONTNEED) so reuse avoids TLB shootdowns and minor faults. */
    int n = 0;
    if (m->stats_interval && !keep && ++dropped_flushes % m->nseg == 0) dropped_cur ^= 1, memset(dropped[dropped_cur], 0, sizeof dropped[0]);
    for (int i = 0; i < m->nblocks; i++)
        if (!IN_SEG(m->blocks[i].code)) m->blocks[n++] = m->blocks[i];
        else if (m->stats_interval) {
            uint32_t d = dropped_hash(m->blocks[i].va, m->blocks[i].pa, m->blocks[i].flags);
            dropped[dropped_cur][d >> 6] |= 1ull << (d & 63);
        }
    m->nblocks = n;
    memset(m->hash, 0, sizeof m->hash);
    for (int i = 0; i < n; i++) {
        HvBlock *b = &m->blocks[i];
        uint32_t h = hv_block_hash(b->va, b->pa, b->flags);
        b->next = m->hash[h];
        m->hash[h] = b;
    }
    /* HV_COLD_SMALL: prune cross-segment de-group redirects touching this segment. */
    if (m->grp_patches && m->ngrp_patches) {
        uint32_t cs_lo = keep ? m->nseg * m->seg_csites + s * m->kseg_csites : s * m->seg_csites;
        uint32_t cs_hi = cs_lo + (keep ? m->kseg_csites : m->seg_csites);
        uint32_t np = 0;
        for (uint32_t i = 0; i < m->ngrp_patches; i++) {
            struct HvGrpPatch p = m->grp_patches[i];
            if (p.cs_idx >= cs_lo && p.cs_idx < cs_hi) continue; /* old_B and its HvColdSite were emptied */
            uint32_t *tgt = hv_jit_at(m, p.target_off);
            if (tgt && IN_SEG(tgt)) {
                if (p.b_off) {
                    uint32_t *bs = hv_jit_at(m, p.b_off);
                    if (bs) {
                        hv_jit_write(&m->jit, bs, &p.orig_insn, 4);
                        hv_jit_finish_m(m, bs, 1);
                    }
                }
                if (m->cold_sites && p.cs_idx < m->max_cold_sites) {
                    HvColdSite *cs = &m->cold_sites[p.cs_idx];
                    cs->join_off = 0;
                    cs->meta &= ~((0x7fu << 9) | (1u << 29));
                }
                continue;
            }
            m->grp_patches[np++] = p;
        }
        m->ngrp_patches = np;
    }
#undef IN_SEG
}

void hv_flush_segment(HvMachine *m) {
    uint32_t s = (m->seg_cur + 1) % m->nseg;
    m->stats.block_flushes++;
    m->stats.flush_segment++;
    __atomic_add_fetch(&m->jit_gen, 1, __ATOMIC_SEQ_CST); /* threads' chunks are in the old segment */
    m->seg_filled |= 1ull << m->seg_cur;
    m->seg_cur = s;
    m->seg_used = 0;
    if (!(m->seg_filled >> s & 1)) { /* nothing there yet */
        m->seg_nslots[s] = 0;
        m->seg_ncsites[s] = 0;
        return;
    }
    empty_segment(m, 0, s);
}

/* The phone is short of memory (android/host/balloon_auto.c): the segment filled longest ago goes now, not when its turn
   comes, and its memory goes back: its code, its share of the tables and the end of the block table. What was still in
   use there is translated again, into the segment being filled. The others and the keep area stay. */
static int shed_segment(HvMachine *m, uint32_t stay) {
    uint32_t s = m->nseg, live = 0;
    for (uint32_t k = m->nseg - 1; k; k--) { /* the last found is the oldest */
        uint32_t t = (m->seg_cur + k) % m->nseg;
        if (m->seg_filled >> t & 1) s = t, live++;
    }
    if (s == m->nseg || live <= stay) return 0;
    m->stats.block_flushes++;
    m->stats.flush_shed++;
    __atomic_add_fetch(&m->jit_gen, 1, __ATOMIC_SEQ_CST);
    size_t before = (size_t)m->nblocks, pg = host_page_size();
    uint32_t sl = s * m->seg_slots, sh = sl + m->seg_slots;
    empty_segment(m, 0, s);
    m->seg_filled &= ~(1ull << s);
    hv_jit_region_discard(&m->jit, (size_t)s * m->seg_words, m->seg_words);
    discard_slice(m->blocks, sizeof *m->blocks, (size_t)m->nblocks, before, pg);
    discard_slice(m->slots, sizeof *m->slots, sl, sh, pg);
    discard_slice(m->slot_site, sizeof *m->slot_site, sl, sh, pg);
    discard_slice(m->slot_stub, sizeof *m->slot_stub, sl, sh, pg);
    discard_slice(m->slot_cond, sizeof *m->slot_cond, sl, sh, pg);
    discard_slice(m->slot_xa, sizeof *m->slot_xa, sl, sh, pg);
    discard_slice(m->slot_xpa, sizeof *m->slot_xpa, sl, sh, pg);
    discard_slice(m->xnext, sizeof *m->xnext, sl, sh, pg);
    if (m->slot_target) discard_slice(m->slot_target, sizeof *m->slot_target, sl, sh, pg);
    if (m->cold_sites) discard_slice(m->cold_sites, sizeof(HvColdSite), (size_t)s * m->seg_csites, (size_t)(s + 1) * m->seg_csites, pg);
    return 1;
}

void hv_code_drop_old(HvMachine *m, int stay) {
    if (stay < 0) return;
    while (__atomic_load_n(&m->list_reader, __ATOMIC_SEQ_CST)) usleep(200); /* hv_warm_save is reading the blocks */
    pthread_mutex_lock(&m->tr_mu);
    while (shed_segment(m, (uint32_t)stay)) {}
    pthread_mutex_unlock(&m->tr_mu);
}

int hv_machine_shed(HvMachine *m) {
    uint32_t live = 0;
    pthread_mutex_lock(&m->tr_mu);
    for (uint32_t t = 0; t < m->nseg; t++) live += t != m->seg_cur && (m->seg_filled >> t & 1);
    if (live > HV_SHED_KEEP) __atomic_fetch_or(&m->flush_pending, 8, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&m->tr_mu);
    if (live <= HV_SHED_KEEP) return 0;
    hv_machine_kick_all(m);
    return (int)(live - HV_SHED_KEEP);
}

/* The keep area is full: on to its next segment. Its hot code, gone with the oldest, is kept again as it is
   translated again (seen_sr; the kernel's always), so what stays there is what is in use now, not what was at boot. */
void hv_flush_keep_segment(HvMachine *m) {
    uint32_t s = (m->kseg_cur + 1) % m->nkseg;
    m->stats.block_flushes++;
    m->stats.flush_keep++;
    __atomic_add_fetch(&m->jit_gen, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&m->keep_gen, 1, __ATOMIC_SEQ_CST); /* threads' keep chunks are in the old one */
    m->kseg_filled |= 1ull << m->kseg_cur;
    m->kseg_cur = s;
    m->keep_used = 0;
    if (s == 0) memset(seen_sr, 0, sizeof seen_sr); /* once round: what is hot is seen again */
    if (!(m->kseg_filled >> s & 1)) {
        m->kseg_nslots[s] = 0;
        m->kseg_ncsites[s] = 0;
        return;
    }
    empty_segment(m, 1, s);
}

void hv_flush_blocks(HvMachine *m) {
    /* Every other CPU is parked (stop_the_world): the one moment the TLB layout can change. */
    if ((hv_knob[HV_K_TLBT] != 0) != hv_tlb_tmajor) {
        hv_tlb_tmajor = hv_knob[HV_K_TLBT] != 0;
        for (int i = 0; i < m->ncpus; i++)
            if (m->cpus[i]) {
                m->cpus[i]->nkernel_fills = HV_KERNEL_FILLS + 1; /* the logs hold slots of the old layout: clear it all */
                hv_tlb_flush(m->cpus[i]);
            }
    }
    hv_cold_small = hv_knob[HV_K_COLD_SMALL] != 0; /* safe to switch only under STW */
    hv_far_adrp = (hv_knob[HV_K_FAR_ADRP] != 0) || hv_cold_small;
    hv_memfast = hv_knob[HV_K_MEMFAST] != 0;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) hv_cpu_sync_tlb_base(m->cpus[i]);
    if (hv_cold_small && hv_cold_small_alloc(m) != 0) {
        hv_cold_small = 0;
        hv_far_adrp = hv_knob[HV_K_FAR_ADRP] != 0;
    }
    m->stats.block_flushes++;
    m->stats.flush_all++;
    __atomic_add_fetch(&m->jit_gen, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_clear(m->cpus[i]); /* they point at code that is going */
            memset(m->percpu[i].jc, 0, sizeof m->percpu[i].jc);
        }
    memset(m->hash, 0, sizeof m->hash);
    memset(seen_sr, 0, sizeof seen_sr);
    if (m->stats_interval) memset(seen_va, 0, sizeof seen_va), memset(seen_vapa, 0, sizeof seen_vapa), memset(seen_pa, 0, sizeof seen_pa);
    m->nblocks = 0;
    m->nslots = 0;
    m->nxchained = 0;
    m->ngrp_patches = 0;
    for (int i = 0; i < m->nram; i++) memset(m->ram[i].xhead, 0, m->ram[i].npages * sizeof *m->ram[i].xhead);
    for (int i = 0; i < m->nram; i++) /* HV_SHARE: pages pick their canonical VA afresh */
        if (m->ram[i].cva) memset(m->ram[i].cva, 0, m->ram[i].npages * sizeof *m->ram[i].cva);
    hv_jit_reset(&m->jit);
    m->jit.limit = hv_knob[HV_K_JITCAP] > 0 ? ((size_t)hv_knob[HV_K_JITCAP] << 20) / sizeof(uint32_t) : 0; /* MB of it to use (testing) */
    __atomic_add_fetch(&m->keep_gen, 1, __ATOMIC_SEQ_CST);
    hv_keep_layout(m);
    /* HV_JIT_POISON: nothing old is left to run, so a stale pointer faults where it is used. */
    static int poison = -1;
    if (poison < 0) poison = getenv("HV_JIT_POISON") != NULL;
    m->gen_checks = poison;
    if (poison) {
        size_t bytes = (size_t)m->jit.capacity * 4;
        uint32_t *rw = (uint32_t *)((uint8_t *)m->jit.base + m->jit.rw_diff);
        for (size_t i = 0; i < bytes / 4; i++) rw[i] = 0;
        hv_jit_finish_m(m, m->jit.base, m->jit.capacity);
    } else {
        hv_jit_region_discard(&m->jit, 0, m->jit.capacity);
        size_t pg = host_page_size();
        discard_slice(m->blocks, sizeof *m->blocks, 0, m->max_blocks, pg);
        discard_slice(m->slots, sizeof *m->slots, 0, m->max_slots, pg);
        discard_slice(m->slot_site, sizeof *m->slot_site, 0, m->max_slots, pg);
        discard_slice(m->slot_stub, sizeof *m->slot_stub, 0, m->max_slots, pg);
        discard_slice(m->slot_cond, sizeof *m->slot_cond, 0, m->max_slots, pg);
        discard_slice(m->slot_xa, sizeof *m->slot_xa, 0, m->max_slots, pg);
        discard_slice(m->slot_xpa, sizeof *m->slot_xpa, 0, m->max_slots, pg);
        discard_slice(m->xnext, sizeof *m->xnext, 0, m->max_slots, pg);
        if (m->slot_target) discard_slice(m->slot_target, sizeof *m->slot_target, 0, m->max_slots, pg);
        if (m->cold_sites) discard_slice(m->cold_sites, sizeof(HvColdSite), 0, m->max_cold_sites, pg);
    }
}

/* Parked: not running guest code, nor using its TLB, so other CPUs need not
   wait for it (TLBIs, a flush). It catches up with requests on the way back. */
static void park(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    hv_fp_leave(cpu);
    __atomic_store_n(&p->tlb_live, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
    hv_cpu_ack_wake(cpu); /* a CPU asleep waiting for this one's acknowledgement need not wait any more */
}

static void unpark(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    HvMachine *m = cpu->m;
    /* A flush rewrites every CPU's branch caches and their salts, taking "parked"
       to mean nobody is using them. So not back while one runs: hv_cpu_process_requests
       below may reach them, and a salt read before the flush and stored after it
       brings the entries of dropped translations back to life. */
    for (;;) {
        __atomic_store_n(&p->active, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) break;
        __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_lock(&m->stw_mu);
        while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
        pthread_mutex_unlock(&m->stw_mu);
    }
    hv_fp_enter(cpu);
    __atomic_store_n(&p->tlb_live, 1, __ATOMIC_SEQ_CST);
    hv_cpu_process_requests(cpu); /* what came in while it was parked */
}

/* Variant for callers holding m->big_lock: never wait on stw_cv while holding big_lock. */
static void unpark_with_big_lock(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    HvMachine *m = cpu->m;
    if (!m->big_lock_on) {
        unpark(cpu);
        return;
    }
    for (;;) {
        __atomic_store_n(&p->active, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) break;
        __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
        hv_big_unlock(m);
        pthread_mutex_lock(&m->stw_mu);
        while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
        pthread_mutex_unlock(&m->stw_mu);
        hv_big_lock(m);
    }
    hv_fp_enter(cpu);
    __atomic_store_n(&p->tlb_live, 1, __ATOMIC_SEQ_CST);
    hv_cpu_process_requests(cpu);
}

static uint32_t block_flags(HvCpu *cpu) {
    uint32_t flags = cpu->el ? HV_BLOCK_EL1 : 0;
    if (cpu->el && cpu->spsel) flags |= HV_BLOCK_SPX;
    if (cpu->el && (cpu->pstate_extra & HV_PSTATE_PAN)) flags |= HV_BLOCK_PAN;
    uint32_t fpen = (cpu->cpacr_el1 >> 20) & 3;
    if (fpen == 0 || fpen == 2 || (fpen == 1 && cpu->el == 0)) flags |= HV_BLOCK_FPOFF;
    return flags;
}


/* Finding a block is lock-free (blocks are only ever added, with a release
   store, until a flush, which stops every CPU); making one takes the
   translation lock. Returns NULL if the translations must all be dropped first
   (m->flush_pending is set: the dispatcher does that, then tries again). */
#define hash_of hv_block_hash
#define find hv_block_find
/* HV_BLOCK_DUMP=file: every 64th (HV_BLOCK_DUMP_EVERY) translated block (guest and host words) for
   bench/hvdis.py, to see what the translator makes of real code. */
static void block_dump(const HvBlock *b, const uint32_t *code) {
    static FILE *f;
    static int on = -1;
    static uint32_t count, every = 64; /* HV_BLOCK_DUMP_EVERY: the sampling */
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (on < 0) {
        const char *path = getenv("HV_BLOCK_DUMP");
        on = path && (f = fopen(path, "wb")) != NULL;
        if (getenv("HV_BLOCK_DUMP_EVERY")) every = (uint32_t)atoi(getenv("HV_BLOCK_DUMP_EVERY"));
        if (!every) every = 1;
    }
    if (!on || __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED) % every) return;
    uint64_t head[3] = {b->va, b->ninsns, 0};
    const uint32_t *w = b->code;
    uint32_t n = hv_translate_last_words();
    head[2] = n;
    pthread_mutex_lock(&mu);
    fwrite(head, 8, 3, f);
    fwrite(code, 4, b->ninsns, f);
    fwrite(w, 4, n, f);
    fflush(f);
    pthread_mutex_unlock(&mu);
}

static int ahead_queue_has(const uint64_t *q, uint32_t qn, uint64_t v) {
    for (uint32_t i = 0; i < qn; i++)
        if ((q[i] & ~1ull) == v) return 1;
    return 0;
}

static HvBlock *lookup(HvCpu *cpu, uint64_t va, uint64_t pa, uint32_t flags, const uint32_t *code, uint32_t avail) {
    HvMachine *m = cpu->m;
    uint32_t j = (uint32_t)((va >> 2) ^ (va >> 18) ^ ((uint64_t)flags << 13)) & ((1u << HV_JC_BITS) - 1);
    __typeof__(cpu->pc_state->jc[0]) *jc = cpu->pc_state->jc;
    HvBlock *c = jc[j].va == va ? jc[j].b : NULL;
    if (c && c->pa == pa && c->flags == flags && hv_block_ram(m, c)->page_gen[c->pg] == c->gen) {
        hv_note_ahead_used(m, c);
        return c;
    }
    HvRam *ram = hv_ram_lookup(m, pa);
    uint64_t pg = (pa - ram->pa) >> HV_TLB_PAGE_BITS;
    /* HV_SHARE: dyld and programs, slid elsewhere in each process, keyed and translated at their page's canonical VA */
    uint64_t kva = hv_share_va(ram, pg, va, pa, flags);
    uint32_t h = hash_of(kva, pa, flags);
    uint32_t gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
    HvBlock *b = find(m, h, kva, pa, flags, gen);
    if (b) {
        hv_note_ahead_used(m, b);
        jc[j].va = va, jc[j].b = b;
        return b;
    }
    int stale = 0; /* --stats: held still, made before its page was written */
    if (m->stats_interval)
        for (HvBlock *o = __atomic_load_n(&m->hash[h], __ATOMIC_ACQUIRE); o && !stale; o = __atomic_load_n(&o->next, __ATOMIC_ACQUIRE))
            stale = o->va == kva && o->pa == pa && o->flags == flags;

    if (m->stats_interval) __atomic_fetch_add(&m->stats.lookup_misses, 1, __ATOMIC_RELAXED);
    int want = 0; /* what to flush if this fails: 1 everything, 2 on to the next segment, 0 what is pending already */
    if (m->flush_pending) goto flush_unlocked;
    int hot_sr = 0;
    if (!(flags & HV_BLOCK_EL1) && va >= 0x180000000ull && va < 0x400000000ull && m->keep_end > m->keep_base) {
        uint32_t hs = (uint32_t)((((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull ^ pa * 0xc2b2ae3d27d4eb4full) >> 40);
        uint64_t bit = 1ull << (hs & 63);
        if (__atomic_fetch_or(&seen_sr[hs >> 6], bit, __ATOMIC_RELAXED) & bit) {
            /* With one keep segment it is never emptied but all at once: leave the kernel's code a third of it. */
            if (m->nkseg > 1 || (m->keep_used < (m->kseg_words / 100) * 68 && m->kseg_nslots[0] < (uint32_t)((uint64_t)m->kseg_slots * 68 / 100)))
                hot_sr = 1;
        }
    }
    /* Not for the shared region's hot code: the list knows nothing of the keep area, where that belongs. */
    if (!hot_sr && m->warm && hv_knob[HV_K_WARM] > 0 && hv_warm_stream(cpu, (int)(ram - m->ram), (uint32_t)pg, va, kva, flags) > 0 &&
        (b = find(m, h, kva, pa, flags, __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE)))) {
        hv_note_ahead_used(m, b);
        jc[j].va = va, jc[j].b = b;
        return b;
    }
    int keep = ((flags & HV_BLOCK_EL1) || hot_sr) && m->keep_end > m->keep_base; /* kernel + hot dyld shared cache */
    int shared = hv_share_ok(ram, va, pa, flags);
    int ahead_max = (m->chain && !m->trace) ? hv_knob[HV_K_AHEAD] : 0;
    if (ahead_max < 0) ahead_max = 0;
    if (ahead_max > HV_AHEAD_MAX) ahead_max = HV_AHEAD_MAX;
    int mask_code = hv_knob[HV_K_CODEMASK];

retry_lookup:
    gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
    /* Writes to this page must take the slow path from now on so we notice them:
       before its code is read (so a write after that, or the IC IVAU after it,
       invalidates what we make), and without the lock (it may scan every CPU's
       TLB; two CPUs doing it at once is harmless). */
    if (__atomic_load_n(&ram->code_pages[pg], __ATOMIC_ACQUIRE) != HV_CODE_PAGE) hv_code_protect(m, cpu, ram, pg);
    /* HV_CODE_MASK: writes to this page that miss its code leave its blocks (hv_phys_write); one running while this
       block is made may have changed what it reads, so they are counted first (before the mask: see below). */
    uint32_t we0 = mask_code ? __atomic_load_n(&ram->code_wend[pg], __ATOMIC_ACQUIRE) : 0;
    uint32_t ws0 = mask_code ? __atomic_load_n(&ram->code_wstart[pg], __ATOMIC_ACQUIRE) : 0;

    if ((ahead_max > 0 || (hv_knob[HV_K_JOIN] & 8)) && !(mask_code && ws0 != we0)) {
        static __thread HvBlock batch_blocks[1 + HV_AHEAD_MAX];
        static __thread HvAheadBatch ahead_batch;
        static __thread uint32_t *pm_hot[1 + HV_AHEAD_MAX], *pm_cold[1 + HV_AHEAD_MAX];
        static __thread uint32_t pm_nhot[1 + HV_AHEAD_MAX], pm_ncold[1 + HV_AHEAD_MAX];
        uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
        uint64_t page_va = va & ~page_mask, page_pa = pa & ~page_mask;
        uint64_t safe_va_lo = va, safe_va_hi = va + 4ull * avail;
        int table = !(flags & HV_BLOCK_EL1) ? 0 : (flags & HV_BLOCK_PAN) ? 2 : 1;
        const HvTlbEntry *te = hv_tlb_ent(cpu, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
        if (page_pa >= ram->pa && page_pa + page_mask + 1 - ram->pa <= ram->size &&
            __atomic_load_n(&te->exec_tag, __ATOMIC_RELAXED) == hv_exec_key(page_va, te->addend) &&
            (uint64_t)te->addend == (uint64_t)(uintptr_t)(ram->host + (page_pa - ram->pa)) - page_va) {
            safe_va_lo = page_va;
            safe_va_hi = page_va + page_mask + 1;
        }
        int64_t slide = (int64_t)(va - kva);
        int do_pm = hv_knob[HV_K_PERFMAP] != 0;
        uint32_t jit_gen0 = __atomic_load_n(&m->jit_gen, __ATOMIC_ACQUIRE);
        uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
        batch_blocks[0] = (HvBlock){
            .va = kva, .pa = pa, .flags = flags, .gen = gen,
            .ram = (uint8_t)(ram - m->ram + 1), .pg = (uint32_t)pg,
            .maker = cpu->index + 1, .jit_gen = jit_gen0,
            .shared = (uint8_t)shared, .keep = (uint8_t)keep,
        };
        if (hv_translate_emit(m, &batch_blocks[0], code, avail) != 0) {
            want = 1;
            goto flush_unlocked;
        }
        uint64_t code_bits = mask_code ? hv_code_bits(pa, 4ull * hv_translate_last_read(&batch_blocks[0])) : 0;
        uint64_t hot_w = hv_translate_last_hot_words();
        uint64_t cold_w = hv_translate_last_cold_words();
        uint64_t insns_total = batch_blocks[0].ninsns;
        size_t used0 = m->seg_used + m->keep_used;
        if (hv_translate_place_deferred(m, &batch_blocks[0], &ahead_batch, 1) != 0) {
            pthread_mutex_lock(&m->tr_mu);
            if (batch_blocks[0].keep && m->nkseg < 2) m->stats.flush_full++, want = 1;
            else want = batch_blocks[0].keep ? 4 : 2;
            goto flush;
        }
        if (do_pm) {
            pm_hot[0] = batch_blocks[0].code;
            pm_nhot[0] = hv_translate_last_hot_words();
            pm_ncold[0] = hv_translate_last_cold_words();
            pm_cold[0] = ahead_batch.cold_lo;
        }
        int nbatch = 1;
        uint64_t q[256];
        uint32_t qh = 0, qt = 0;
        /* HV_JOIN & 8: only what may not come counts, not what surely does (bit 0 of its place in the queue). */
        int counted = 0, free_sure = (hv_knob[HV_K_JOIN] & 8) != 0;
        for (uint32_t k = 0; k < ahead_batch.nsites && qt < 256; k++) {
            const HvAheadSite *s = &ahead_batch.sites[k];
            if (!s->same_page || !s->likely) continue;
            uint64_t tkva = s->target;
            uint64_t tva = (uint64_t)((int64_t)tkva + slide);
            if ((tva & 3) || tva < safe_va_lo || tva >= safe_va_hi || tkva == kva ||
                tva == m->stop_pc || tva == m->stop_pc2 || tkva == m->stop_pc || tkva == m->stop_pc2)
                continue;
            if (!ahead_queue_has(q, qt, tkva)) q[qt++] = tkva | (free_sure && s->sure);
        }
        while (qh < qt && (free_sure ? nbatch < 1 + HV_AHEAD_MAX : nbatch < 1 + ahead_max)) {
            if (!hv_translate_batch_has_room(m, &ahead_batch) ||
                __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED) ||
                __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE) != gen ||
                (mask_code && __atomic_load_n(&ram->code_wstart[pg], __ATOMIC_RELAXED) != ws0) ||
                (uint32_t)__atomic_load_n(&m->nblocks, __ATOMIC_RELAXED) + (uint32_t)nbatch + 1 >= m->max_blocks)
                break;
            uint64_t tkva = q[qh++];
            if (free_sure && !(tkva & 1) && ++counted > ahead_max) continue;
            tkva &= ~1ull;
            uint64_t tva = (uint64_t)((int64_t)tkva + slide);
            int64_t delta = (int64_t)(tva - va);
            uint64_t tpa = (uint64_t)((int64_t)pa + delta);
            if (tpa < ram->pa || tpa - ram->pa >= ram->size || ((tpa - ram->pa) >> HV_TLB_PAGE_BITS) != pg) continue;
            uint32_t tavail = (uint32_t)((safe_va_hi - tva) / 4);
            uint64_t ram_left = ram->size - (tpa - ram->pa);
            if ((uint64_t)tavail * 4 > ram_left) tavail = (uint32_t)(ram_left / 4);
            if (!tavail) continue;
            if (find(m, hash_of(tkva, tpa, flags), tkva, tpa, flags, gen)) continue;
            HvBlock *nbp = &batch_blocks[nbatch];
            *nbp = (HvBlock){
                .va = tkva, .pa = tpa, .flags = flags, .gen = gen,
                .ram = batch_blocks[0].ram, .pg = batch_blocks[0].pg,
                .maker = batch_blocks[0].maker, .jit_gen = jit_gen0,
                .shared = (uint8_t)shared, .keep = (uint8_t)keep,
            };
            const uint32_t *tcode = (const uint32_t *)((const uint8_t *)code + delta);
            if (hv_translate_emit(m, nbp, tcode, tavail) != 0) continue;
            uint32_t sites_before = ahead_batch.nsites;
            if (hv_translate_place_deferred(m, nbp, &ahead_batch, 0) != 0) break;
            if (mask_code) code_bits |= hv_code_bits(tpa, 4ull * hv_translate_last_read(nbp));
            uint32_t bw_hot = hv_translate_last_hot_words();
            uint32_t bw_cold = hv_translate_last_cold_words();
            hot_w += bw_hot;
            cold_w += bw_cold;
            insns_total += nbp->ninsns;
            if (do_pm) {
                pm_hot[nbatch] = nbp->code;
                pm_nhot[nbatch] = bw_hot;
                pm_ncold[nbatch] = bw_cold;
                pm_cold[nbatch] = ahead_batch.cold_lo;
            }
            nbatch++;
            for (uint32_t k = sites_before; k < ahead_batch.nsites && qt < 256; k++) {
                const HvAheadSite *s = &ahead_batch.sites[k];
                if (!s->same_page || !s->likely) continue;
                uint64_t nkva = s->target;
                uint64_t nva = (uint64_t)((int64_t)nkva + slide);
                if ((nva & 3) || nva < safe_va_lo || nva >= safe_va_hi ||
                    nva == m->stop_pc || nva == m->stop_pc2 || nkva == m->stop_pc || nkva == m->stop_pc2)
                    continue;
                int dup = 0;
                for (int j2 = 0; j2 < nbatch; j2++)
                    if (batch_blocks[j2].va == nkva) { dup = 1; break; }
                if (!dup && !ahead_queue_has(q, qt, nkva)) q[qt++] = nkva | (free_sure && s->sure);
            }
        }
        if (m->stats_interval) {
            m->stats.translate_ticks += mach_absolute_time() - t0;
            m->stats.translated_insns += insns_total;
        }
        if (mask_code) {
            __atomic_fetch_or(&ram->code_mask[pg], code_bits, __ATOMIC_SEQ_CST);
            __atomic_store_n(&ram->code_spared[pg], 0, __ATOMIC_RELAXED);
        }
        int raced = (mask_code && (ws0 != we0 || __atomic_load_n(&ram->code_wstart[pg], __ATOMIC_SEQ_CST) != ws0)) ||
                    __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE) != gen;
        if (raced) {
            hv_translate_batch_rollback(m, &ahead_batch);
            if (m->stats_interval) m->stats.code_reads_raced++;
            ahead_max = 0;
            goto retry_lookup;
        }
        if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST)) {
            hv_translate_batch_rollback(m, &ahead_batch);
            want = 0;
            goto flush_unlocked;
        }
        hv_translate_batch_chain_and_finish(m, &ahead_batch, batch_blocks, nbatch, batch_blocks[0].maker);
        if (pthread_mutex_trylock(&m->tr_mu) != 0) {
            uint64_t w0 = m->stats_interval ? mach_absolute_time() : 0;
            pthread_mutex_lock(&m->tr_mu);
            if (m->stats_interval) {
                m->stats.tr_waits++;
                m->stats.tr_wait_ticks += mach_absolute_time() - w0;
            }
        }
        if (m->flush_pending) {
            pthread_mutex_unlock(&m->tr_mu);
            hv_translate_batch_rollback(m, &ahead_batch);
            want = 0;
            goto flush_unlocked;
        }
        if (__atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE) != gen) {
            pthread_mutex_unlock(&m->tr_mu);
            hv_translate_batch_rollback(m, &ahead_batch);
            ahead_max = 0;
            goto retry_lookup;
        }
        b = find(m, h, kva, pa, flags, gen);
        if (b) {
            pthread_mutex_unlock(&m->tr_mu);
            hv_translate_batch_rollback(m, &ahead_batch);
            hv_note_ahead_used(m, b);
            jc[j].va = va, jc[j].b = b;
            return b;
        }
        if ((uint32_t)m->nblocks + (uint32_t)nbatch > m->max_blocks) {
            m->stats.flush_full++;
            want = 1;
            hv_translate_batch_rollback(m, &ahead_batch);
            goto flush;
        }
        uint32_t seq = __atomic_add_fetch(&m->code_seq, 1, __ATOMIC_RELEASE);
        HvBlock *b0_pub = NULL;
        int pub_mask[1 + HV_AHEAD_MAX];
        for (int bi = nbatch - 1; bi >= 0; bi--) {
            HvBlock *nbp = &batch_blocks[bi];
            uint32_t bh = hash_of(nbp->va, nbp->pa, nbp->flags);
            if (bi > 0 && find(m, bh, nbp->va, nbp->pa, nbp->flags, gen)) {
                pub_mask[bi] = 0;
                continue;
            }
            HvBlock *dst_b = &m->blocks[m->nblocks];
            *dst_b = *nbp;
            dst_b->seq = seq;
            dst_b->ahead = (uint8_t)(bi > 0);
            m->nblocks++;
            m->stats.translations++;
            if (dst_b->keep) m->stats.kept++;
            if (bi > 0 && m->stats_interval) m->stats.ahead_made++;
            dst_b->next = m->hash[bh];
            __atomic_store_n(&m->hash[bh], dst_b, __ATOMIC_RELEASE);
            pub_mask[bi] = 1;
            if (bi == 0) b0_pub = dst_b;
        }
        if (m->stats_interval) {
            m->stats.translated_words += m->seg_used + m->keep_used - used0;
            m->stats.words_hot += hot_w;
            m->stats.words_cold += cold_w;
            uint32_t hv = (uint32_t)(((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull >> 38);
            uint32_t hp = (uint32_t)((((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull ^ pa * 0xc2b2ae3d27d4eb4full) >> 38);
            if (seen_va[hv >> 6] >> (hv & 63) & 1) m->stats.retrans_va++;
            int seen_before = seen_vapa[hp >> 6] >> (hp & 63) & 1;
            if (seen_before) m->stats.retrans_vapa++;
            seen_va[hv >> 6] |= 1ull << (hv & 63);
            seen_vapa[hp >> 6] |= 1ull << (hp & 63);
            uint32_t hq = (uint32_t)(((pa >> 2) ^ (uint64_t)flags << 50) * 0xc2b2ae3d27d4eb4full >> 38);
            if (seen_pa[hq >> 6] >> (hq & 63) & 1) {
                m->stats.retrans_pa++;
                m->stats.retrans_pa_at[(va >> 55) & 1 ? 0 : va >= 0x180000000ull && va < 0x400000000ull ? 1 : 2]++;
            }
            seen_pa[hq >> 6] |= 1ull << (hq & 63);
            uint32_t d = dropped_hash(kva, pa, flags);
            int where = (va >> 55) & 1 ? 0 : va >= 0x180000000ull && va < 0x400000000ull ? 1 : 2;
            int was_dropped = (dropped[0][d >> 6] | dropped[1][d >> 6]) >> (d & 63) & 1;
            if (stale || was_dropped || seen_before) m->stats.retrans_cause[where][stale ? 0 : was_dropped ? 1 : 2]++;
        }
        pthread_mutex_unlock(&m->tr_mu);
        jc[j].va = va, jc[j].b = b0_pub;
        if (do_pm) {
            for (int bi = 0; bi < nbatch; bi++) {
                if (!pub_mask[bi]) continue;
                hv_translate_perfmap_note(m, &batch_blocks[bi], pm_hot[bi], pm_nhot[bi],
                                          hv_knob[HV_K_TEST2] ? NULL : pm_cold[bi],
                                          hv_knob[HV_K_TEST2] ? 0 : pm_ncold[bi]);
                if (hv_knob[HV_K_PERFMAP] >= 2) {
                    const uint32_t *tcode = (const uint32_t *)((const uint8_t *)code + (int64_t)((uint64_t)((int64_t)batch_blocks[bi].va + slide) - va));
                    hv_perfmap_insns(batch_blocks[bi].va, tcode, batch_blocks[bi].ninsns);
                }
            }
        }
        block_dump(b0_pub, code);
        return b0_pub;
    }

    /* Translate without the lock, into this thread's buffer... */
    HvBlock nb = {.va = kva, .pa = pa, .flags = flags, .gen = gen, .ram = (uint8_t)(ram - m->ram + 1), .pg = (uint32_t)pg, .maker = cpu->index + 1, .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_ACQUIRE),
                  .shared = (uint8_t)shared, .keep = (uint8_t)keep};
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
    if (hv_translate_emit(m, &nb, code, avail) != 0) {
        want = 1;
        goto flush_unlocked;
    }
    if (m->stats_interval) {
        m->stats.translate_ticks += mach_absolute_time() - t0;
        m->stats.translated_insns += nb.ninsns;
    }
    if (mask_code) {
        /* Mark the bytes read, then look for writes: a write that counted itself after this read of the count sees
           the mark (both sequentially consistent) and drops the page; one before, or under way when the counts were
           read, means this block may be out of date already: it runs this once and is made again next time. */
        __atomic_fetch_or(&ram->code_mask[pg], hv_code_bits(pa, 4ull * hv_translate_last_read(&nb)), __ATOMIC_SEQ_CST);
        __atomic_store_n(&ram->code_spared[pg], 0, __ATOMIC_RELAXED); /* code here is in use: spare writes again */
        if (ws0 != we0 || __atomic_load_n(&ram->code_wstart[pg], __ATOMIC_SEQ_CST) != ws0) {
            nb.gen = gen - 1;
            if (m->stats_interval) m->stats.code_reads_raced++;
        }
    }
    /* ...and place it in the region (space is reserved atomically, so no lock either)... */
    size_t used0 = m->seg_used + m->keep_used;
    if (hv_translate_place(m, &nb) != 0) { /* JIT region full: the next segment, or everything if it was the keep area */
        pthread_mutex_lock(&m->tr_mu);
        if (nb.keep && m->nkseg < 2) m->stats.flush_full++, want = 1;
        else want = nb.keep ? 4 : 2; /* the segment (of the keep area): on to the next */
        goto flush;
    }
    if (hv_knob[HV_K_PERFMAP] >= 2) hv_perfmap_insns(nb.va, code, nb.ninsns);
    if (m->gen_checks && nb.jit_gen != __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST))
        fprintf(stderr, "hengevm: cpu %u translated across a flush: gen %u to %u, placed at rx+%llx, used %llx, active %d\n", cpu->index, nb.jit_gen, m->jit_gen, (unsigned long long)(nb.code - m->jit.base) * 4, (unsigned long long)m->jit.used * 4, cpu->pc_state->active);
    block_dump(&nb, code);
    /* ...then take the lock only to publish it. */
    if (pthread_mutex_trylock(&m->tr_mu) != 0) {
        uint64_t w0 = m->stats_interval ? mach_absolute_time() : 0;
        pthread_mutex_lock(&m->tr_mu);
        if (m->stats_interval) {
            m->stats.tr_waits++;
            m->stats.tr_wait_ticks += mach_absolute_time() - w0;
        }
    }
    b = find(m, h, kva, pa, flags, gen); /* another CPU may have just made it: ours is dropped (its space stays used until a flush) */
    if (b) {
        pthread_mutex_unlock(&m->tr_mu);
        hv_note_ahead_used(m, b);
        jc[j].va = va, jc[j].b = b;
        return b;
    }
    if ((uint32_t)m->nblocks >= m->max_blocks || m->flush_pending) {
        if ((uint32_t)m->nblocks >= m->max_blocks) m->stats.flush_full++, want = 1;
        goto flush;
    }
    b = &m->blocks[m->nblocks];
    *b = nb;
    m->stats.translations++;
    if (nb.keep) m->stats.kept++;
    if (m->stats_interval) {
        m->stats.translated_words += m->seg_used + m->keep_used - used0;
        m->stats.words_hot += hv_translate_last_hot_words();
        m->stats.words_cold += hv_translate_last_cold_words();
        /* Was this code translated before, since the last full flush? Hashed, so approximate: 2^26 bits each (a
           fill of 4M blocks reads ~6% too high; 2^24 bits, never emptied, read 50-60% too high after a few flushes). */
        uint32_t hv = (uint32_t)(((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull >> 38);
        uint32_t hp = (uint32_t)((((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull ^ pa * 0xc2b2ae3d27d4eb4full) >> 38);
        if (seen_va[hv >> 6] >> (hv & 63) & 1) m->stats.retrans_va++;
        int seen_before = seen_vapa[hp >> 6] >> (hp & 63) & 1;
        if (seen_before) m->stats.retrans_vapa++;
        seen_va[hv >> 6] |= 1ull << (hv & 63);
        seen_vapa[hp >> 6] |= 1ull << (hp & 63);
        /* The same code (PA and flags) at another VA: a process's own binary or dyld, slid elsewhere in each process. */
        uint32_t hq = (uint32_t)(((pa >> 2) ^ (uint64_t)flags << 50) * 0xc2b2ae3d27d4eb4full >> 38);
        if (seen_pa[hq >> 6] >> (hq & 63) & 1) {
            m->stats.retrans_pa++;
            /* where: the kernel, the shared region (0x180000000-0x400000000), other user code */
            m->stats.retrans_pa_at[(va >> 55) & 1 ? 0 : va >= 0x180000000ull && va < 0x400000000ull ? 1 : 2]++;
        }
        seen_pa[hq >> 6] |= 1ull << (hq & 63);
        uint32_t d = dropped_hash(kva, pa, flags);
        int where = (va >> 55) & 1 ? 0 : va >= 0x180000000ull && va < 0x400000000ull ? 1 : 2;
        int was_dropped = (dropped[0][d >> 6] | dropped[1][d >> 6]) >> (d & 63) & 1;
        if (stale || was_dropped || seen_before) m->stats.retrans_cause[where][stale ? 0 : was_dropped ? 1 : 2]++;
    }
    m->nblocks++;
    b->seq = __atomic_add_fetch(&m->code_seq, 1, __ATOMIC_RELEASE);
    b->next = m->hash[h];
    __atomic_store_n(&m->hash[h], b, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&m->tr_mu);
    if (b->gen == gen) jc[j].va = va, jc[j].b = b;
    return b;
flush_unlocked:
    pthread_mutex_lock(&m->tr_mu);
flush:
    if (want) __atomic_fetch_or(&m->flush_pending, want, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&m->tr_mu);
    hv_machine_kick_all(m);
    return NULL;
}

/* HV_WARM: as lookup's batch, from a list of starts instead of what follows a miss. A page of theirs may be in no CPU's
   TLB, so everything comes from its physical address; what a block is made from is the page as it is now. */
int hv_warm_batch(HvCpu *cpu, HvWarm *w, const uint32_t *start, int n, int *made) {
    HvMachine *m = cpu->m;
    static __thread HvBlock bb[HV_WARM_BATCH];
    static __thread HvAheadBatch batch;
    struct { uint32_t page, pg, gen, ws, flags; int skip, shared; HvRam *ram; uint64_t kpage, pa, bits; const uint32_t *host; } P[HV_WARM_BATCH], *p = P;
    int np = 0, nb = 0, i = 0, keep0 = 0, mask_code = hv_knob[HV_K_CODEMASK];
    *made = 0;
    if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) return 0;
    if (n > HV_WARM_BATCH) n = HV_WARM_BATCH;
    uint32_t jit_gen0 = __atomic_load_n(&m->jit_gen, __ATOMIC_ACQUIRE);
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0, insns = 0, hot_w = 0, cold_w = 0;
    size_t used0 = m->seg_used + m->keep_used;
    for (; i < n; i++) {
        uint32_t page = start[i] >> HV_WARM_WORD_BITS, at = start[i] & ((1u << HV_WARM_WORD_BITS) - 1);
        if (!np || p->page != page) {
            for (p = P; p < P + np && p->page != page; p++) ;
            if (p == P + np) { /* new to the batch: at most one a start, so there is room */
                int r;
                *p = (__typeof__(*p)){.page = page, .flags = w->page[page].flags};
                np++;
                if (hv_warm_where(cpu, w, page, &p->kpage, &r, &p->pg) != 0) p->skip = 1;
                else {
                    HvRam *ram = p->ram = &m->ram[r];
                    p->pa = ram->pa + ((uint64_t)p->pg << HV_TLB_PAGE_BITS);
                    p->gen = __atomic_load_n(&ram->page_gen[p->pg], __ATOMIC_ACQUIRE); /* first, as in lookup */
                    if (__atomic_load_n(&ram->code_pages[p->pg], __ATOMIC_ACQUIRE) != HV_CODE_PAGE) hv_code_protect(m, cpu, ram, p->pg);
                    uint32_t we = mask_code ? __atomic_load_n(&ram->code_wend[p->pg], __ATOMIC_ACQUIRE) : 0;
                    p->ws = mask_code ? __atomic_load_n(&ram->code_wstart[p->pg], __ATOMIC_ACQUIRE) : 0;
                    p->skip = p->ws != we; /* being written: whoever runs it makes it */
                    p->host = (const uint32_t *)(const void *)(ram->host + ((uint64_t)p->pg << HV_TLB_PAGE_BITS));
                    p->shared = hv_share_ok(ram, p->kpage, p->pa, p->flags);
                }
            }
        }
        if (p->skip) continue;
        int keep = (p->flags & HV_BLOCK_EL1) && m->keep_end > m->keep_base;
        if (nb && keep != keep0) break; /* another area: a batch is one piece of one */
        uint64_t va = p->kpage + 4ull * at, pa = p->pa + 4ull * at;
        if (va == m->stop_pc || va == m->stop_pc2 || find(m, hash_of(va, pa, p->flags), va, pa, p->flags, p->gen)) continue;
        if (nb && (!hv_translate_batch_has_room(m, &batch) || __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED))) break;
        bb[nb] = (HvBlock){
            .va = va, .pa = pa, .flags = p->flags, .gen = p->gen, .ram = (uint8_t)(p->ram - m->ram + 1), .pg = p->pg,
            .maker = cpu->index + 1, .jit_gen = jit_gen0, .shared = (uint8_t)p->shared, .keep = (uint8_t)keep,
        };
        if (hv_translate_emit(m, &bb[nb], p->host + at, (1u << (HV_TLB_PAGE_BITS - 2)) - at) != 0) continue;
        if (hv_translate_place_deferred(m, &bb[nb], &batch, nb == 0) != 0) {
            if (nb) break; /* the rest of the chunk is too small: the next batch gets a new one */
            int want = keep ? 4 : 2;
            if (keep && m->nkseg < 2) continue; /* never empty the kernel's only segment for this */
            pthread_mutex_lock(&m->tr_mu);
            if (__atomic_load_n(&m->jit_gen, __ATOMIC_ACQUIRE) == jit_gen0) __atomic_fetch_or(&m->flush_pending, want, __ATOMIC_SEQ_CST);
            pthread_mutex_unlock(&m->tr_mu);
            hv_machine_kick_all(m);
            return 0;
        }
        if (mask_code) p->bits |= hv_code_bits(pa, 4ull * hv_translate_last_read(&bb[nb]));
        hot_w += hv_translate_last_hot_words(), cold_w += hv_translate_last_cold_words();
        insns += bb[nb].ninsns;
        keep0 = keep;
        nb++;
    }
    if (!nb) return i;
    /* Marked, then looked for writes, as in lookup. A page written while it was read (hardly ever): whoever runs the
       batch's blocks makes them. */
    int written = 0;
    for (p = P; p < P + np; p++) {
        if (p->skip) continue;
        if (mask_code && p->bits) {
            __atomic_fetch_or(&p->ram->code_mask[p->pg], p->bits, __ATOMIC_SEQ_CST);
            __atomic_store_n(&p->ram->code_spared[p->pg], 0, __ATOMIC_RELAXED);
        }
        if (mask_code) written |= __atomic_load_n(&p->ram->code_wstart[p->pg], __ATOMIC_SEQ_CST) != p->ws;
        written |= __atomic_load_n(&p->ram->page_gen[p->pg], __ATOMIC_ACQUIRE) != p->gen;
    }
    if (written || __atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST)) {
        hv_translate_batch_rollback(m, &batch);
        return written ? i : 0;
    }
    hv_translate_batch_chain_and_finish(m, &batch, bb, nb, cpu->index + 1);
    pthread_mutex_lock(&m->tr_mu);
    for (p = P; p < P + np; p++) written |= !p->skip && __atomic_load_n(&p->ram->page_gen[p->pg], __ATOMIC_ACQUIRE) != p->gen;
    if (m->flush_pending || (uint32_t)m->nblocks + (uint32_t)nb > m->max_blocks || written) {
        int again = m->flush_pending != 0;
        pthread_mutex_unlock(&m->tr_mu);
        hv_translate_batch_rollback(m, &batch);
        return again ? 0 : i;
    }
    uint32_t seq = __atomic_add_fetch(&m->code_seq, 1, __ATOMIC_RELEASE);
    for (int k = nb - 1; k >= 0; k--) {
        uint32_t h = hash_of(bb[k].va, bb[k].pa, bb[k].flags);
        if (find(m, h, bb[k].va, bb[k].pa, bb[k].flags, bb[k].gen)) continue; /* a CPU ran into it meanwhile */
        HvBlock *b = &m->blocks[m->nblocks++];
        *b = bb[k];
        b->seq = seq;
        b->ahead = 2; /* until it runs: it did in another life */
        b->next = m->hash[h];
        __atomic_store_n(&m->hash[h], b, __ATOMIC_RELEASE);
        m->stats.translations++;
        if (b->keep) m->stats.kept++;
        ++*made;
    }
    if (m->stats_interval) {
        m->stats.translate_ticks += mach_absolute_time() - t0;
        m->stats.translated_insns += insns;
        m->stats.translated_words += m->seg_used + m->keep_used - used0;
        m->stats.words_hot += hot_w, m->stats.words_cold += cold_w;
    }
    pthread_mutex_unlock(&m->tr_mu);
    return i;
}

/* WFE. xnu's spin loops arm the exclusive monitor on the lock word (LDAXR)
   and wait for it to change; leaving for the dispatcher every time made a
   waiting CPU spin through it (a hundred thousand times a second). Wait here
   instead: the host core sleeps in its own WFE on the host copy of the word,
   which wakes when another core writes it (or at the event stream, about every
   microsecond). A request for this CPU (an interrupt, a TLBI) ends the wait, and
   so does a short timeout, so its timer and devices are seen to. Without a
   monitor to watch it leaves at once, as before. HV_WFE_SPIN: always that. */
static uint32_t wfe(HvCpu *cpu) {
    static int spin = -1;
    if (spin < 0) spin = getenv("HV_WFE_SPIN") != NULL;
    uint64_t va = cpu->excl_addr;
    uint32_t size = cpu->excl_size;
    const HvTlbEntry *e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, cpu->el));
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    if (spin || va == ~0ull || (size != 1 && size != 2 && size != 4 && size != 8) || (va & (size - 1)) ||
        e->read_tag == HV_TLB_INVALID || e->read_tag + HV_TLB_ADJ != page) {
        __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED); /* let another CPU run: the dispatcher's way */
        return 0;
    }
    const void *host = (const void *)(uintptr_t)(va + (uint64_t)e->addend);
    uint64_t want = cpu->excl_val[0] & (size == 8 ? ~0ull : (1ull << (8 * size)) - 1);
    /* The host's WFE wakes at its event stream (about every microsecond on the
       Mac); if it does not come back that soon (no event stream), spin instead. */
    static int sleep_ok = -1;
    if (sleep_ok < 0) {
        __asm__ volatile("sevl; wfe" ::: "memory"); /* clear the event register */
        uint64_t t0 = mach_absolute_time();
        __asm__ volatile("wfe" ::: "memory");
        sleep_ok = mach_absolute_time() - t0 < 24 * 20;
    }
    uint64_t deadline = mach_absolute_time() + 24 * 50; /* 50 us at 24 MHz */
    if (cpu->m->stats_interval) cpu->m->stats.wfe_waits++;
    for (;;) {
        uint64_t v;
        switch (size) { /* LDAXR arms the host monitor too, so the WFE below wakes on a write */
        case 1: { uint32_t w; __asm__ volatile("ldaxrb %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        case 2: { uint32_t w; __asm__ volatile("ldaxrh %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        case 4: { uint32_t w; __asm__ volatile("ldaxr %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        default: __asm__ volatile("ldaxr %0, [%1]" : "=r"(v) : "r"(host) : "memory"); break;
        }
        if (v != want || __atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED)) break;
        if (mach_absolute_time() >= deadline) {
            __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED);
            break;
        }
        if (sleep_ok) __asm__ volatile("wfe" ::: "memory");
        else __asm__ volatile("yield" ::: "memory");
    }
    __asm__ volatile("clrex" ::: "memory");
    return 0;
}

/* After an SVC or ERET, the block the CPU goes to next, if the dispatcher has
   nothing to do first: no request, interrupt or timer due, no flush, and the
   block in this CPU's indirect-branch cache for the new state. hv_helper then
   resumes there instead of leaving (a hundred thousand round trips a second). */
static void *fast_resume(HvCpu *cpu) {
    static int off = -1; /* HV_NO_FAST_RESUME: every exception and return goes through the dispatcher */
    if (off < 0) off = getenv("HV_NO_FAST_RESUME") != NULL;
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (off || !m->chain || m->trace || m->log >= 2 || !p || cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2 || cpu->halted || cpu->off) { if (m->stats_interval) m->stats.fr_fail[0]++; return NULL; }
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED) || __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED)) {
        if (m->stats_interval) m->stats.fr_fail[1]++;
        return NULL;
    }
    if ((p->irq_line && !(cpu->daif & HV_PSTATE_I)) || (p->fiq_line && !(cpu->daif & HV_PSTATE_F))) { if (m->stats_interval) m->stats.fr_fail[2]++; return NULL; }
    if (cpu->timer_due && mach_absolute_time() >= cpu->timer_due) { if (m->stats_interval) m->stats.fr_fail[3]++; return NULL; }
    uint32_t flags = block_flags(cpu);
    int kernel = flags & HV_BLOCK_EL1;
    uint64_t va = cpu->pc;
    if ((int)((va >> 55) & 1) != kernel || (va & 3)) return NULL;
    uint64_t tag = va ^ cpu->ijc_salt[kernel];
    uint64_t *ent = p->ijc + (size_t)(flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8) + (size_t)hv_ijc_index(tag) * 2;
    void *code = NULL;
    /* A shared block's cached entry wants the tag in host x15, which the way back from a helper does not have:
       resolve sets cpu->vdelta and gives the plain entry instead. */
    if (!hv_share_candidate(va, flags)) code = ent[0] == tag ? (void *)(uintptr_t)ent[1] : ent[2] == tag ? (void *)(uintptr_t)ent[3] : NULL;
    if (!code) code = hv_ijc_resolve(cpu, va, flags); /* made already but not cached: cache it */
    if (code) {
        hv_code_soon(code);
        cpu->exit_reason = HV_EXIT_BRANCH;
        if (m->stats_interval) m->stats.fast_resumes++;
    } else if (m->stats_interval) m->stats.fr_fail[4]++;
    return code;
}

/* Blocks call this through hv_helper_entry. Returns 1 to leave the block. */
static uint64_t reg_hist[65536]; /* --stats: MRS/MSR/SYS by op0:op1:CRn:CRm:op2; reads low, writes high 32 bits */

/* Could this TLBI (just done) change the mapping of pc's page? A page or range
   containing it, anything wider than one address space, or one address space's
   all when pc is a user address. */
static int tlbi_may_hit(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t op1 = (insn >> 16) & 7, crm = (insn >> 8) & 0xf, op2 = (insn >> 5) & 7;
    int rt = insn & 0x1f;
    uint64_t xt = rt == 31 ? 0 : cpu->x[rt];
    uint64_t page = pc & 0x00ffffffffffc000ull;
    if (op1 != 0) return 1;
    if ((crm == 1 || crm == 3 || crm == 7) && (op2 & 1)) { /* one page */
        uint64_t va = (uint64_t)((int64_t)((xt & 0xfffffffffffull) << 20) >> 8);
        return (va & 0x00ffffffffffc000ull) == page;
    }
    if ((crm == 2 || crm == 5 || crm == 6) && (op2 & 1)) { /* a range */
        uint32_t tg = (xt >> 46) & 3;
        int shift = tg == 1 ? 12 : tg == 2 ? 14 : tg == 3 ? 16 : 0;
        if (!shift) return 1;
        uint64_t pages = (((xt >> 39) & 31) + 1) << (5 * ((xt >> 44) & 3) + 1);
        uint64_t va = (uint64_t)((int64_t)((xt & 0x1fffffffffull) << (64 - 37)) >> (64 - 37 - shift)) & 0x00ffffffffffffffull;
        uint64_t len = pages << shift;
        return page + (1ull << HV_TLB_PAGE_BITS) > va && page < va + len;
    }
    if ((crm == 1 || crm == 3 || crm == 7) && op2 == 2) return !((pc >> 55) & 1); /* ASIDE1: user pages */
    return 1; /* VMALLE1 and the rest */
}

static int same_jit_segment(const HvMachine *m, const uint32_t *a, const uint32_t *b) {
    if (!a || !b || a < m->jit.base || b < m->jit.base) return 0;
    size_t oa = (size_t)(a - m->jit.base), ob = (size_t)(b - m->jit.base);
    if (oa >= m->jit.capacity || ob >= m->jit.capacity) return 0;
    int ka = m->keep_end > m->keep_base && oa >= m->keep_base && oa < m->keep_end;
    int kb = m->keep_end > m->keep_base && ob >= m->keep_base && ob < m->keep_end;
    if (ka != kb) return 0;
    if (ka) return m->kseg_words ? (oa - m->keep_base) / m->kseg_words == (ob - m->keep_base) / m->kseg_words : 0;
    return m->seg_words ? oa / m->seg_words == ob / m->seg_words : 0;
}

static uint32_t *find_group_tramp_branch(HvMachine *m, uint32_t retry_off) {
    const uint32_t *rp = hv_jit_at(m, retry_off);
    if (!rp) return NULL;
    const uint32_t *jend = m->jit.base + m->jit.capacity;
    for (int i = 0; i < 16 && rp + i < jend; i++) {
        uint32_t w = rp[i];
        if ((w & 0xff000000u) != 0xb5000000u) continue; /* CBNZ X */
        int32_t off = (int32_t)(((w >> 5) & 0x7ffffu) << 13) >> 13;
        const uint32_t *stub = rp + i + off;
        if (stub < m->jit.base || stub >= jend) return NULL;
        for (int j = 0; j < 8 && stub + j < jend; j++) {
            if ((stub[j] & 0xfc000000u) == 0x14000000u) return (uint32_t *)(stub + j);
        }
        return NULL;
    }
    return NULL;
}

static void classify_group_miss(HvCpu *cpu, const HvColdSite *site, uint64_t actual_pc) {
    HvMachine *m = cpu->m;
    (void)actual_pc;
    HvMemOp op;
    if (hv_mem_decode(site->info.insn, &op) != 0) {
        m->stats.group_why[7]++;
        return;
    }
    uint32_t meta = site->meta;
    uint32_t delta = (meta >> 16) & 0x1fffu;
    uint32_t rflags = (site->info.op >> 8) & 0x7ffu;
    int g_store = (int)(rflags & 1u);
    int g_table = (int)((rflags >> 1) & 3u);
    int g_el = g_table ? 1 : 0;
    uint32_t span_eff = site->info.op >> 19;
    uint64_t base = op.rn == 31 ? cpu->sp : cpu->x[op.rn];
    uint64_t first_va = base + (op.mode == HV_ADDR_POST ? 0 : op.imm);
    uint64_t ch = first_va - delta;
    uint64_t fbytes = op.bytes ? op.bytes : 1;
    if ((first_va & 0x3fffu) + fbytes > 16384u) {
        m->stats.group_why[0]++; /* first_cross */
        return;
    }
    uint32_t ch_off = (uint32_t)(ch & 0x3fffu);
    if (site->recheck_off) {
        uint32_t exact_len = (HV_TLB_ADJ + 1) - ((meta >> 3) & 31u);
        if (ch_off + exact_len > 16384u) {
            m->stats.group_why[1]++; /* two_pages */
            return;
        }
    } else {
        if (span_eff > 16u && ch_off + span_eff > 16384u) {
            m->stats.group_why[1]++; /* two_pages */
            return;
        }
        if (span_eff == 16u && ch_off + 16u > 16384u) {
            m->stats.group_why[2]++; /* last15 */
            return;
        }
    }
    HvWalk w;
    hv_mmu_walk(cpu, ch, g_store ? HV_ACC_WRITE : HV_ACC_READ, g_el, &w);
    if (w.fsc) {
        if (g_store && !op.store && (w.fsc & 0x3cu) == 0x0cu) {
            HvWalk wr;
            hv_mmu_walk(cpu, first_va, HV_ACC_READ, g_el, &wr);
            if (!wr.fsc) {
                m->stats.group_why[3]++; /* ro_mixed */
                return;
            }
        }
        m->stats.group_why[4]++; /* fault */
        return;
    }
    HvRam *ram = hv_ram_lookup(m, w.pa);
    if (!ram) {
        m->stats.group_why[6]++; /* mmio_watch */
        return;
    }
    uint64_t pg = (w.pa - ram->pa) >> HV_TLB_PAGE_BITS;
    if (g_store && ram->readonly) {
        m->stats.group_why[!op.store ? 3 : 4]++;
        return;
    }
    if (g_store && ram->code_pages && __atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED)) {
        m->stats.group_why[5]++; /* code_page */
        return;
    }
    if (w.block_size < (1ull << HV_TLB_PAGE_BITS)) {
        m->stats.group_why[7]++; /* small_other (4 KB page) */
        return;
    }
    HvTlbEntry *te = hv_tlb_ent(cpu, (ch >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), g_table);
    uint64_t tag = g_store ? te->write_tag : te->read_tag;
    if (tag == HV_TLB_INVALID) {
        m->stats.group_why[6]++; /* mmio_watch */
        return;
    }
    m->stats.group_why[7]++; /* small_other */
}

static void degroup_group_site(HvCpu *cpu, HvColdSite *site, uint64_t actual_pc) {
    HvMachine *m = cpu->m;
    if (!hv_cold_small || m->trace || !site->retry_off || !m->cold_sites) return;
    uint32_t cs_idx = (uint32_t)(site - m->cold_sites);
    if (cs_idx >= m->max_cold_sites) return;
    uint32_t jit_gen0 = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST);
    if (m->flush_pending) goto abort_claim;

    /* Side-effect-free walk: never call hv_mmu_fetch() here, as it raises guest aborts on fault/misalign. */
    if (actual_pc & 3) goto abort_claim;
    HvWalk w;
    hv_mmu_walk(cpu, actual_pc, HV_ACC_EXEC, cpu->el, &w);
    if (w.fsc) goto abort_claim;
    const uint32_t *code = hv_phys_ptr(m, w.pa, 4);
    if (!code) goto abort_claim;
    HvRam *ram = hv_ram_lookup(m, w.pa);
    if (!ram) goto abort_claim;
    uint64_t chunk = w.block_size < (1ull << HV_TLB_PAGE_BITS) ? w.block_size : 1ull << HV_TLB_PAGE_BITS;
    uint64_t left = chunk - (actual_pc & (chunk - 1));
    uint64_t ram_left = ram->size - (w.pa - ram->pa);
    if (left > ram_left) left = ram_left;
    uint64_t pa = w.pa;
    uint32_t avail = (uint32_t)(left / 4);
    if (!avail) goto abort_claim;
    uint64_t pg = (pa - ram->pa) >> HV_TLB_PAGE_BITS;
    uint32_t flags = block_flags(cpu);
    int old_shared = (site->info.pc & 1) != 0;
    int new_shared = old_shared ? hv_share_ok(ram, actual_pc, pa, flags) : 0;
    if (old_shared && !new_shared) goto abort_claim;
    uint64_t kva = new_shared ? hv_share_va(ram, pg, actual_pc, pa, flags) : actual_pc;
    uint32_t h = hash_of(kva, pa, flags);
    uint32_t gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
    /* Ensure the page is still write-protected as code; otherwise a concurrent hv_invalidate_code() already cleared it. */
    if (__atomic_load_n(&ram->code_pages[pg], __ATOMIC_SEQ_CST) != HV_CODE_PAGE) goto abort_claim;

    int mask_code = hv_knob[HV_K_CODEMASK];
    uint32_t we0 = mask_code ? __atomic_load_n(&ram->code_wend[pg], __ATOMIC_SEQ_CST) : 0;
    uint32_t ws0 = mask_code ? __atomic_load_n(&ram->code_wstart[pg], __ATOMIC_SEQ_CST) : 0;

    const uint32_t *rp = hv_jit_at(m, site->retry_off);
    int keep = (m->keep_end > m->keep_base && rp >= m->jit.base + m->keep_base && rp < m->jit.base + m->keep_end);
    HvBlock nb = {
        .va = kva, .pa = pa, .flags = flags, .gen = gen,
        .ram = (uint8_t)(ram - m->ram + 1), .pg = (uint32_t)pg,
        .maker = cpu->index + 1, .jit_gen = jit_gen0,
        .shared = (uint32_t)new_shared, .keep = (uint32_t)keep,
    };
    if (hv_translate_emit_nogroup(m, &nb, code, avail) != 0) goto abort_claim;
    if (mask_code) {
        __atomic_fetch_or(&ram->code_mask[pg], hv_code_bits(pa, 4ull * hv_translate_last_read(&nb)), __ATOMIC_SEQ_CST);
        __atomic_store_n(&ram->code_spared[pg], 0, __ATOMIC_RELAXED);
        if (ws0 != we0 || __atomic_load_n(&ram->code_wstart[pg], __ATOMIC_SEQ_CST) != ws0) goto abort_claim;
    }
    if (hv_translate_place(m, &nb) != 0) goto abort_claim;

    pthread_mutex_lock(&m->tr_mu);
    if (!hv_cold_small || (uint32_t)m->nblocks >= m->max_blocks || m->flush_pending ||
        __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE) != gen ||
        __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST) != jit_gen0) {
        pthread_mutex_unlock(&m->tr_mu);
        goto abort_claim;
    }
    HvBlock *bp = &m->blocks[m->nblocks];
    *bp = nb;
    m->nblocks++;
    bp->seq = __atomic_add_fetch(&m->code_seq, 1, __ATOMIC_RELEASE);
    bp->next = m->hash[h];
    __atomic_store_n(&m->hash[h], bp, __ATOMIC_RELEASE);

    uint32_t *b_site = find_group_tramp_branch(m, site->retry_off);
    int patched = 0;
    if (b_site) {
        uint32_t orig = *b_site;
        uint32_t br = orig;
        if (hv_branch_retarget(&br, (int64_t)(bp->code - b_site))) {
            int same = same_jit_segment(m, b_site, bp->code);
            if (same || (m->grp_patches && m->ngrp_patches < HV_MAX_GRP_PATCHES)) {
                if (!same) {
                    m->grp_patches[m->ngrp_patches++] = (struct HvGrpPatch){
                        .b_off = hv_jit_off(m, b_site),
                        .orig_insn = orig,
                        .cs_idx = cs_idx,
                        .target_off = hv_jit_off(m, bp->code),
                    };
                }
                hv_jit_write(&m->jit, b_site, &br, 4); /* single-word B; cross-CPU isb parity with chain_site() */
                hv_jit_finish_m(m, b_site, 1);
                patched = 1;
            }
        }
    }
    if (!patched) {
        int same = same_jit_segment(m, rp, bp->code);
        if (same || (m->grp_patches && m->ngrp_patches < HV_MAX_GRP_PATCHES)) {
            if (!same) {
                m->grp_patches[m->ngrp_patches++] = (struct HvGrpPatch){
                    .b_off = 0,
                    .orig_insn = 0,
                    .cs_idx = cs_idx,
                    .target_off = hv_jit_off(m, bp->code),
                };
            }
            __atomic_store_n(&site->join_off, hv_jit_off(m, bp->code), __ATOMIC_RELEASE);
            patched = 1;
        }
    }
    m->stats.translations++;
    if (m->stats_interval) {
        m->stats.words_hot += hv_translate_last_hot_words();
        m->stats.words_cold += hv_translate_last_cold_words();
    }
    if (patched) m->stats.group_degrouped++;
    pthread_mutex_unlock(&m->tr_mu);

    uint32_t j = (uint32_t)((actual_pc >> 2) ^ (actual_pc >> 18) ^ ((uint64_t)flags << 13)) & ((1u << HV_JC_BITS) - 1);
    cpu->pc_state->jc[j].va = actual_pc;
    cpu->pc_state->jc[j].b = bp;
    int kernel = (bp->flags & HV_BLOCK_EL1) != 0;
    if (m->chain && actual_pc != m->stop_pc && actual_pc != m->stop_pc2 &&
        (int)((actual_pc >> 55) & 1) == kernel &&
        hv_ijc_fill_checked(cpu, bp, actual_pc) && m->stats_interval) {
        m->stats.ijc_fills++;
    }
    return;

abort_claim:
    /* Clear both claim (bit 29) and count (bits 9..15) so persistent failures wait 8 misses before retrying. */
    __atomic_fetch_and(&site->meta, ~((0x7fu << 9) | (1u << 29)), __ATOMIC_RELEASE);
}

static uint32_t helper(HvCpu *cpu, const HvHelperInfo *info_in);

uint32_t hv_helper(HvCpu *cpu, const HvHelperInfo *info_in) {
    uint32_t r = helper(cpu, info_in);
    /* An exception just taken (an abort, an undefined instruction, a trap): its
       vector's block, as after an SVC. */
    if (r && cpu->exit_reason == HV_EXIT_EXCEPTION) {
        void *code = fast_resume(cpu);
        if (code) {
            hv_cpu_sync_tlb_base(cpu);
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
    }
    if (!r) hv_cpu_sync_tlb_base(cpu);
    return r;
}

static uint32_t helper(HvCpu *cpu, const HvHelperInfo *info_in) {
    HvHelperInfo info_copy = *info_in;
    info_copy.op &= 0xff; /* the rest: hv_helper_thunk's refill flags */
    /* HV_SHARE: a shared block's PC is its canonical one + 1 (an instruction's is a multiple of 4): where it runs is
       that plus this process's slide. */
    if (info_copy.pc & 1) info_copy.pc = info_copy.pc - 1 + (uint64_t)cpu->vdelta;
    const HvHelperInfo *info = &info_copy;
    if (info->op < 16 && cpu->m->stats_interval) cpu->m->stats.helper[info->op]++;
    if (cpu->m->stats_interval && (info->op == HV_OP_MRS || info->op == HV_OP_MSR || info->op == HV_OP_SYS))
        reg_hist[(info->insn >> 5) & 0xffff] += info->op == HV_OP_MRS ? 1 : 1ull << 32;
    switch (info->op) {
    case HV_OP_MEM: {
        cpu->m->stat_slow_mem++;
        if (cpu->m->stats_interval) { /* --stats: which kinds of access take the slow path */
            HvMemOp op;
            if (hv_mem_decode(info->insn, &op) == 0 && op.kind < 12) cpu->m->stats.slow_kind[op.kind]++;
        }
        uint64_t smc0 = cpu->pc_state ? cpu->pc_state->smc_seq : 0;
        uint32_t r = hv_mem_emulate(cpu, info->insn, info->pc);
        if (!r && cpu->pc_state && cpu->pc_state->smc_seq != smc0) {
            cpu->pc = info->pc + 4;
            cpu->exit_reason = HV_EXIT_BRANCH;
            return 1;
        }
        return r;
    }
    case HV_OP_GROUP_MEM: {
        HvMachine *m = cpu->m;
        HvColdSite *site = NULL;
        if (hv_cold_small && m->cold_sites) {
            uintptr_t p = (uintptr_t)info_in, base = (uintptr_t)m->cold_sites;
            uintptr_t end = base + (size_t)m->max_cold_sites * sizeof(HvColdSite);
            if (p >= base && p < end && ((p - base) % sizeof(HvColdSite)) == 0)
                site = (HvColdSite *)p;
        }
        m->stat_slow_mem++;
        if (m->stats_interval) {
            HvMemOp op;
            if (hv_mem_decode(info->insn, &op) == 0 && op.kind < 12) m->stats.slow_kind[op.kind]++;
            if (site) classify_group_miss(cpu, site, info->pc);
        }
        uint32_t r = hv_mem_emulate(cpu, info->insn, info->pc);
        if (r) return r;
        if (site && hv_cold_small && !m->trace && site->retry_off) {
            uint32_t old = __atomic_load_n(&site->meta, __ATOMIC_RELAXED);
            for (;;) {
                if (old & (1u << 29)) break;
                uint32_t cnt = (old >> 9) & 0x7fu;
                uint32_t ncnt = cnt < 8 ? cnt + 1 : 8;
                uint32_t claim = ncnt >= 8 ? (1u << 29) : 0;
                uint32_t desired = (old & ~(0x7fu << 9)) | (ncnt << 9) | claim;
                if (__atomic_compare_exchange_n(&site->meta, &old, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    if (claim) degroup_group_site(cpu, site, info->pc);
                    break;
                }
            }
        }
        cpu->pc = info->pc + 4;
        void *code = fast_resume(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
        cpu->exit_reason = HV_EXIT_BRANCH;
        return 1;
    }
    case HV_OP_MRS:
        return hv_sysreg_mrs(cpu, info->insn, info->pc);
    case HV_OP_MSR:
        return hv_sysreg_msr(cpu, info->insn, info->pc);
    case HV_OP_SYS: {
        uint64_t smc0 = cpu->pc_state ? cpu->pc_state->smc_seq : 0;
        uint32_t r = hv_sysreg_sys(cpu, info->insn, info->pc);
        if (!r && ((cpu->pc_state && cpu->pc_state->smc_seq != smc0) || (((info->insn >> 12) & 0xf) == 8 && tlbi_may_hit(cpu, info->insn, info->pc)))) {
            cpu->pc = info->pc + 4; /* the block carries on otherwise: leave, to fetch the rest anew */
            cpu->exit_reason = HV_EXIT_BRANCH;
            return 1;
        }
        return r;
    }
    case HV_OP_EXCEPTION: {
        return hv_exception_insn(cpu, info->insn, info->pc); /* SVC: see hv_helper */
    }
    case HV_OP_ERET: {
        hv_eret(cpu);
        void *code = fast_resume(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
        return 1;
    }
    case HV_OP_FPTRAP:
        hv_raise_sync(cpu, HV_EC_FP_ACCESS, 1u << 24 | 0xeu << 20, 0, info->pc);
        return 1;
    case HV_OP_CLREX:
        cpu->excl_addr = ~0ull;
        return 0;
    case HV_OP_WFI:
        cpu->pc = info->pc + 4;
        cpu->exit_reason = HV_EXIT_WFI;
        return 1;
    case HV_OP_WFE:
        return wfe(cpu);
    case HV_OP_EMUL:
        hv_emul_at = info->pc;
        if (hv_emulate(cpu, info->insn) == 0) return 0;
        hv_raise_undef(cpu, info->pc);
        return 1;
    case HV_OP_UNDEF:
    default:
        hv_raise_undef(cpu, info->pc);
        return 1;
    }
}

/* Debugging: EL0 is running a block translated from kernel code. Which block, and how did we get here? */
void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what) {
    {
        {
            HvMachine *m = cpu->m;
            uint32_t *host = (uint32_t *)(uintptr_t)cpu->helper_ret; /* the block's blr into hv_helper_entry */
            int lo = 0, hi = m->nblocks - 1;
            while (lo < hi) {
                int mid = (lo + hi + 1) / 2;
                if (m->blocks[mid].code <= host) lo = mid;
                else hi = mid - 1;
            }
            HvBlock *b = m->nblocks ? &m->blocks[lo] : NULL;
            fprintf(stderr, "hengevm: el0 runs kernel code: block %llx flags %u (index %d of %d), flushes %llu, last stub %llx, "
                            "miss site %llx\n  recent:", b ? (unsigned long long)b->va : 0ull, b ? b->flags : 0, lo, m->nblocks,
                    (unsigned long long)m->stats.block_flushes, (unsigned long long)cpu->last_stub,
                    (unsigned long long)cpu->miss_site);
            for (int k = 15; k >= 0; k--) fprintf(stderr, " %llx", (unsigned long long)m->stats.recent[(m->stats.nrecent - 1 - k) & 15]);
            fprintf(stderr, "\n  (%s) el changes, oldest first:\n", what);
            for (int k = 15; k >= 0; k--) {
                uint32_t i = (m->stats.nelchg - 1 - k) & 15;
                if (m->stats.elchg[i].kind == 9)
                    fprintf(stderr, "    eret at %llx from el%u to %llx spsr %llx\n", (unsigned long long)m->stats.elchg[i].from,
                            m->stats.elchg[i].el, (unsigned long long)m->stats.elchg[i].to, (unsigned long long)m->stats.elchg[i].spsr);
                else
                    fprintf(stderr, "    exception type %u esr %llx from el%u pc %llx (spsr %llx)\n", m->stats.elchg[i].kind,
                            (unsigned long long)m->stats.elchg[i].to, m->stats.elchg[i].el,
                            (unsigned long long)m->stats.elchg[i].from, (unsigned long long)m->stats.elchg[i].spsr);
            }
        }
    }
}

/* WFI: sleep until an interrupt is pending (masked or not) or the next timer
   event, at most 10 ms. WFI may complete early, so the guest just runs again
   if nothing happened. */
static int wait_for_interrupt(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    uint64_t deadline = m->tick ? m->tick(m, cpu) : 0;
    HvPerCpu *p = cpu->pc_state;
    if (p->irq_line || p->fiq_line) return 0;
    if (!m->tick) return -1; /* nothing could ever wake us */
    uint64_t now = mach_absolute_time();
    uint64_t wait_ticks = deadline && deadline > now ? deadline - now : 240000; /* the counter runs at 24 MHz */
    if (wait_ticks > 240000) wait_ticks = 240000;
    uint64_t t0 = mach_absolute_time();
    /* Sleep until the next timer event or until a device thread has work for us. */
    hv_big_unlock(m); /* let the other CPUs run while this one sleeps */
    park(cpu);
    hv_code_checks(cpu); /* asked until now; whoever asks from here on sees it parked, or wakes it */
    /* A thread on another CPU often has something for this one microseconds later
       (a pipe, a Mach message: macOS is made of these), and waking a sleeping host
       thread takes far longer than that: watch for it a little first. HV_WFI_SPIN: microseconds. */
    int spin_us = hv_knob[HV_K_WFI_SPIN];
    if (spin_us) {
        static int sleep_ok = -1; /* does the host's WFE come back soon by itself? (see wfe()) */
        if (sleep_ok < 0) {
            __asm__ volatile("sevl; wfe" ::: "memory");
            uint64_t t = mach_absolute_time();
            __asm__ volatile("wfe" ::: "memory");
            sleep_ok = mach_absolute_time() - t < 24 * 20;
        }
        uint64_t until = mach_absolute_time() + (uint64_t)spin_us * 24;
        for (;;) {
            uint32_t v;
            __asm__ volatile("ldaxr %w0, [%1]" : "=r"(v) : "r"(&p->wake_pending) : "memory"); /* a store to it wakes the WFE */
            if (v || mach_absolute_time() >= until) break;
            if (sleep_ok) __asm__ volatile("wfe" ::: "memory");
            else __asm__ volatile("yield" ::: "memory");
        }
        __asm__ volatile("clrex" ::: "memory");
    }
    pthread_mutex_lock(&p->wake_mu);
    if (!p->wake_pending) {
        struct timespec ts = {(time_t)(wait_ticks / 24000000), (long)(wait_ticks % 24000000) * 1000 / 24};
        pthread_cond_timedwait_relative_np(&p->wake_cv, &p->wake_mu, &ts);
    }
    p->wake_pending = 0;
    pthread_mutex_unlock(&p->wake_mu);
    unpark(cpu);
    hv_big_lock(m);
    m->stats.wfi++;
    uint64_t wfi_dt = mach_absolute_time() - t0;
    m->stats.wfi_ticks += wfi_dt;
    if (hv_knob[HV_K_VCLOCK]) {
        __atomic_fetch_add(&m->vclock_wfi_ticks, wfi_dt, __ATOMIC_RELAXED);
        if (cpu->index == 0) hv_vclock_tick(m);
    }
    m->tick(m, cpu);
    return 0;
}

/* --profile: which guest blocks the sampled host PCs were in. Blocks are laid
   out in the JIT region in the order they were made, so a binary search over
   m->blocks finds the one holding a PC. */
static void print_profile(HvMachine *m) {
    enum { SLOTS = 4096 };
    static struct { uint64_t va; uint32_t flags, n, ninsns; } top[SLOTS];
    memset(top, 0, sizeof top);
    uint32_t total = 0, outside = 0;
    static struct { const char *name; uint32_t n; } fn[64];
    static struct { uint32_t off, n; } run_off[256];
    int nfn = 0, nrun = 0;
    uint32_t head = __atomic_load_n(&m->prof_head, __ATOMIC_ACQUIRE);
    if (head - m->prof_tail > HV_PROF_RING) m->prof_tail = head - HV_PROF_RING;
    for (; m->prof_tail != head; m->prof_tail++) {
        uint32_t *pc = (uint32_t *)(uintptr_t)m->prof[m->prof_tail & (HV_PROF_RING - 1)];
        total++;
        if (pc < m->jit.base || pc >= m->jit.base + m->jit.used || !m->nblocks) {
            outside++;
            Dl_info di;
            const char *name = dladdr(pc, &di) && di.dli_sname ? di.dli_sname : "?";
            static const char *detail;
            if (!detail) detail = getenv("HV_PROF_FN") ? getenv("HV_PROF_FN") : "run";
            if (!strcmp(name, detail)) { /* per-offset detail for one function (HV_PROF_FN, default the dispatcher loop) */
                uint32_t off = (uint32_t)((uint8_t *)pc - (uint8_t *)di.dli_saddr);
                int r = 0;
                while (r < nrun && run_off[r].off != off) r++;
                if (r == nrun && nrun < 256) { run_off[nrun].off = off; run_off[nrun++].n = 0; }
                if (r < nrun) run_off[r].n++;
            }
            int k = 0;
            while (k < nfn && strcmp(fn[k].name, name)) k++;
            if (k == nfn && nfn < 64) { fn[nfn].name = name; fn[nfn++].n = 0; }
            if (k < nfn) fn[k].n++;
            continue;
        }
        int lo = 0, hi = m->nblocks - 1;
        while (lo < hi) {
            int mid = (lo + hi + 1) / 2;
            if (m->blocks[mid].code <= pc) lo = mid;
            else hi = mid - 1;
        }
        HvBlock *b = &m->blocks[lo];
        uint32_t h = (uint32_t)((b->va >> 2) ^ b->flags) & (SLOTS - 1);
        int probes = 0;
        while (top[h].n && (top[h].va != b->va || top[h].flags != b->flags) && ++probes < 64) h = (h + 1) & (SLOTS - 1);
        if (probes == 64) continue; /* table full: the block is too cold to make the list anyway */
        top[h].va = b->va;
        top[h].flags = b->flags;
        top[h].ninsns = b->ninsns;
        top[h].n++;
    }
    if (!total) return;
    fprintf(stderr, "  profile: %u samples, %.0f%% outside translated code:", total, 100.0 * outside / total);
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int i = 0; i < nfn; i++)
            if (fn[i].n && (best < 0 || fn[i].n > fn[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %s %.1f%%", fn[best].name, 100.0 * fn[best].n / total);
        fn[best].n = 0;
    }
    fprintf(stderr, "\n  %s+:", getenv("HV_PROF_FN") ? getenv("HV_PROF_FN") : "run");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < nrun; i++)
            if (run_off[i].n && (best < 0 || run_off[i].n > run_off[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %#x:%.1f%%", run_off[best].off, 100.0 * run_off[best].n / total);
        run_off[best].n = 0;
    }
    fprintf(stderr, "\n");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < SLOTS; i++)
            if (top[i].n && (best < 0 || top[i].n > top[best].n)) best = i;
        if (best < 0 || top[best].n * 200 < total) break;
        fprintf(stderr, "    %5.1f%%  %llx el%u (%u insns)\n", 100.0 * top[best].n / total,
                (unsigned long long)top[best].va, top[best].flags & HV_BLOCK_EL1, top[best].ninsns);
        top[best].n = 0;
    }
}

static void print_stats(HvCpu *cpu, int force) {
    static uint64_t last_t, start_t;
    /* This uses floating point, and the host FP registers hold the guest's state. */
    hv_fp_leave(cpu);
    uint64_t zero = 0;
    __asm__ volatile("msr fpcr, %0" ::"r"(zero));
    static HvStats last;
    HvMachine *m = cpu->m;
    uint64_t now = mach_absolute_time();
    if (!start_t) start_t = last_t = now;
    if (!force && now - last_t < (uint64_t)m->stats_interval * 24000000ull) {
        hv_fp_enter(cpu);
        return;
    }
    double dt = (double)(now - last_t) / 24e6;
    HvStats *s = &m->stats;
#define RATE(f) ((double)(s->f - last.f) / dt)
    fprintf(stderr,
            "stats %5.0fs: blocks %.2fM/s, translated %.0f/s (again: va %.0f%% va+pa %.0f%% pa %.0f%% [k %.0f sr %.0f u %.0f]/s; %.0f%% of time, %.1f insns, %.1fx), slow mem %.0fK/s, mrs %.0fK/s msr %.0fK/s sys %.0fK/s emulated %.0f/s, "
            "exc %.0f/s irq %.0f/s, tlb flush %.0f/s, fetch walks %.0fK/s, wfi %.0f/s (%.0f%% idle), flushes %.0f/s (smc %.0f ic %.0f full %.0f), blocks held %d (segment %u of %u %.0f MB, keep %u of %u %.0f MB, %llu full flushes, %llu segments, %llu keep segments, kept %.0f/s), chained %.0f/s ijc fills %.0fK/s resets %.0f/s, el%u pc %llx\n",
            (double)(now - start_t) / 24e6, RATE(blocks) / 1e6, RATE(translations), 100.0 * RATE(retrans_va) / (RATE(translations) + 1e-9), 100.0 * RATE(retrans_vapa) / (RATE(translations) + 1e-9), 100.0 * RATE(retrans_pa) / (RATE(translations) + 1e-9), RATE(retrans_pa_at[0]), RATE(retrans_pa_at[1]), RATE(retrans_pa_at[2]), 100.0 * (double)(s->translate_ticks - last.translate_ticks) / (double)(now - last_t), RATE(translated_insns) / (RATE(translations) + 1e-9), RATE(translated_words) / (RATE(translated_insns) + 1e-9), RATE(helper[HV_OP_MEM]) / 1e3,
            RATE(helper[HV_OP_MRS]) / 1e3, RATE(helper[HV_OP_MSR]) / 1e3, RATE(helper[HV_OP_SYS]) / 1e3, RATE(helper[HV_OP_EMUL]),
            RATE(exceptions), RATE(interrupts), RATE(tlb_flushes), RATE(fetch_walks) / 1e3, RATE(wfi),
            100.0 * (double)(s->wfi_ticks - last.wfi_ticks) / (double)(now - last_t), RATE(block_flushes), RATE(flush_smc),
            RATE(flush_ic), RATE(flush_full), m->nblocks, m->seg_cur, m->nseg, (double)m->seg_used * 4 / (1 << 20), m->kseg_cur + 1, m->nkseg, (double)m->keep_used * 4 / (1 << 20), (unsigned long long)s->flush_all, (unsigned long long)s->flush_segment, (unsigned long long)s->flush_keep, RATE(kept), RATE(chained), RATE(ijc_fills) / 1e3, RATE(ijc_resets), cpu->el,
            (unsigned long long)cpu->pc);
    {
        double tot = 0;
        for (int k = 0; k < 6; k++) tot += RATE(why[k]);
        /* How much of the interval the CPU thread actually ran: below 100% means the host took it away. */
        static double last_busy;
#ifdef __APPLE__
        thread_basic_info_data_t ti;
        mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
        mach_port_t self = mach_thread_self();
        if (thread_info(self, THREAD_BASIC_INFO, (thread_info_t)&ti, &cnt) == KERN_SUCCESS) {
            double busy = ti.user_time.seconds + ti.user_time.microseconds / 1e6 + ti.system_time.seconds +
                          ti.system_time.microseconds / 1e6;
#else
        struct timespec cpu_ts;
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_ts) == 0) {
            double busy = (double)cpu_ts.tv_sec + (double)cpu_ts.tv_nsec / 1e9;
#endif
            fprintf(stderr, "  cpu thread ran %.0f%% of the interval\n", 100 * (busy - last_busy) / dt);
            if (m->ncpus > 1) {
                fprintf(stderr, "  cpus:");
                for (int i = 0; i < m->ncpus; i++)
                    if (m->cpus[i])
                        fprintf(stderr, " [%d] %s el%u pc %llx", i, m->cpus[i]->off ? "off" : "on", m->cpus[i]->el,
                                (unsigned long long)m->cpus[i]->pc);
                fprintf(stderr, "\n");
            }
            last_busy = busy;
        }
#ifdef __APPLE__
        mach_port_deallocate(mach_task_self(), self);
#endif
        fprintf(stderr, "  whole-TLB flushes/s: TLBI all here %.0f, TLBI all shared %.0f, SCTLR %.0f, TTBR1 %.0f, TCR %.0f, MAIR %.0f, range of all %.0f, requests overflowed %.0f\n",
                RATE(flush_why[0]), RATE(flush_why[1]), RATE(flush_why[2]), RATE(flush_why[3]), RATE(flush_why[4]), RATE(flush_why[5]),
                RATE(flush_why[6]), RATE(flush_why[7]));
        fprintf(stderr, "  TLBI all here/s by time since a TTBR0 change: <2us %.0f, <20us %.0f, <200us %.0f, later %.0f; left out %.0f (%.0f of them late); at",
                RATE(flush_after_switch[0]), RATE(flush_after_switch[1]), RATE(flush_after_switch[2]), RATE(flush_after_switch[3]), RATE(flush_skipped),
                RATE(flush_skipped_late));
        for (int i = 0; i < 8 && s->flush_pc[i].pc; i++) fprintf(stderr, " %llx x%llu", (unsigned long long)s->flush_pc[i].pc, (unsigned long long)s->flush_pc[i].n);
        fprintf(stderr, "\n");
        fprintf(stderr, "  TLBI all here done, by PC (total, then a TTBR0 change within 20 us, at a switch PC):");
        for (int i = 0; i < 8 && s->done_pc[i].pc; i++)
            fprintf(stderr, " %llx %llu/%llu/%llu", (unsigned long long)s->done_pc[i].pc, (unsigned long long)s->done_pc[i].n,
                    (unsigned long long)s->done_pc[i].then_switch, (unsigned long long)s->done_pc[i].known);
        fprintf(stderr, "\n");
        if (s->flush_checked)
            fprintf(stderr, "  switch-flush checks/s: %.0f, entries walked %.0f, found out of date %.0f (flushed), access flag only %.0f\n",
                    RATE(flush_checked), RATE(flush_check_entries), RATE(flush_check_bad), RATE(flush_check_af));
        fprintf(stderr, "  cache drops/s: full %.0f, ASID %.0f, user VA %.0f, kernel VA %.0f, code %.0f (whole user half %.0f, filter full %.0f, big user range %.0f)\n", RATE(reset_why[0]),
                RATE(reset_why[1]), RATE(reset_why[2]), RATE(reset_why[3]), RATE(reset_why[4]), RATE(reset_why[5]), RATE(reset_why[6]), RATE(reset_why[7]));
        if (m->nblocks < 1 << 19) { /* block hash health: chain lengths and how much of it is stale (seconds of walking with millions of blocks) */
            uint64_t used = 0, stale = 0, maxlen = 0, sumsq = 0;
            uint32_t worst = 0;
            for (uint32_t h = 0; h < HV_BLOCK_HASH; h++) {
                uint64_t len = 0;
                for (HvBlock *b = m->hash[h]; b; b = b->next) {
                    len++;
                    if (hv_block_ram(m, b)->page_gen[b->pg] != b->gen) stale++;
                }
                if (len) used++;
                sumsq += len * len;
                if (len > maxlen) maxlen = len, worst = h;
            }
            fprintf(stderr, "  block hash: %llu buckets used, %llu stale blocks, max chain %llu, mean walk %.1f\n",
                    (unsigned long long)used, (unsigned long long)stale, (unsigned long long)maxlen,
                    m->nblocks ? (double)sumsq / m->nblocks : 0.0);
            int k = 0;
            for (HvBlock *b = m->hash[worst]; b && k < 6; b = b->next, k++)
                fprintf(stderr, "    worst: va %llx pa %llx flags %x gen %u/%u\n", (unsigned long long)b->va,
                        (unsigned long long)b->pa, b->flags, b->gen, hv_block_ram(m, b)->page_gen[b->pg]);
        }
        {
            double tw = RATE(words_inline) + RATE(words_ool) + RATE(words_pool) + 1e-9;
            uint64_t dt_tr = s->translations - last.translations;
            uint64_t dt_hot = s->words_hot - last.words_hot, dt_cold = s->words_cold - last.words_cold;
            fprintf(stderr, "  code words: inline %.0f%% out of line %.0f%% literals %.0f%%; hot %.2fM (%.1f/blk, %.1f MB) cold %.2fM (%.1f/blk, %.1f MB)",
                    100 * RATE(words_inline) / tw, 100 * RATE(words_ool) / tw, 100 * RATE(words_pool) / tw,
                    (double)dt_hot / 1e6, dt_tr ? (double)dt_hot / (double)dt_tr : 0.0, (double)s->words_hot * 4.0 / (1024.0 * 1024.0),
                    (double)dt_cold / 1e6, dt_tr ? (double)dt_cold / (double)dt_tr : 0.0, (double)s->words_cold * 4.0 / (1024.0 * 1024.0));
            if (hv_cold_small || s->helper[HV_OP_GROUP_MEM] != last.helper[HV_OP_GROUP_MEM])
                fprintf(stderr, "; group mem %.0f/s (first-cross %.0f two-pages %.0f last15 %.0f ro-mixed %.0f fault %.0f code-page %.0f mmio/watch %.0f small/other %.0f; degrouped %.0f/s total %llu)",
                        RATE(helper[HV_OP_GROUP_MEM]),
                        RATE(group_why[0]), RATE(group_why[1]), RATE(group_why[2]), RATE(group_why[3]),
                        RATE(group_why[4]), RATE(group_why[5]), RATE(group_why[6]), RATE(group_why[7]),
                        RATE(group_degrouped), (unsigned long long)s->group_degrouped);
            fputc('\n', stderr);
        }
        fprintf(stderr, "  new code pages %.0f/s; waits: tlbi acks %.0f/s %.1f%%, device lock %.0f/s %.1f%%, translation lock %.0f/s %.1f%% (of one CPU)\n",
                RATE(code_protects), RATE(syncs), RATE(sync_ticks) / 240000.0, RATE(dev_waits), RATE(dev_wait_ticks) / 240000.0,
                RATE(tr_waits), RATE(tr_wait_ticks) / 240000.0);
        fprintf(stderr, "  light lookups failed/s: odd %.0f, filters full %.0f, no mapping %.0f, no block yet %.0f; walked %.0fK/s\n",
                RATE(light_fail[0]), RATE(light_fail[1]), RATE(light_fail[2]), RATE(light_fail[3]), RATE(light_walks) / 1e3);
        fprintf(stderr, "  big user-range TLBIs/s: %.0f TLB only in the range, %.0f with no cached targets to drop; big kernel ranges %.0f\n",
                RATE(tlb_range_flushes), RATE(range_spared), RATE(kernel_ranges));
        fprintf(stderr, "  whole branch-cache drops/s: user half %.0f, kernel half %.0f, a process's by TLBI ASID %.0f, by a range of 64 MB+ %.0f\n",
                RATE(ijc_reset_kind[0]), RATE(ijc_reset_kind[1]), RATE(ijc_reset_kind[2]), RATE(ijc_reset_kind[3]));
        fprintf(stderr, "  translated again/s (page written, dropped by a segment flush, other): kernel %.0f %.0f %.0f, shared region %.0f %.0f %.0f, "
                        "other user %.0f %.0f %.0f; code pages dropped for writes/s by EL0 %.0f, EL1 %.0f, devices %.0f\n",
                RATE(retrans_cause[0][0]), RATE(retrans_cause[0][1]), RATE(retrans_cause[0][2]), RATE(retrans_cause[1][0]), RATE(retrans_cause[1][1]),
                RATE(retrans_cause[1][2]), RATE(retrans_cause[2][0]), RATE(retrans_cause[2][1]), RATE(retrans_cause[2][2]), RATE(smc_by[0]), RATE(smc_by[1]),
                RATE(smc_by[2]));
        fprintf(stderr, "  chains out of a branch's reach (through the far jump) %.0f/s; to the next word %llu of %llu\n", RATE(chained_far),
                (unsigned long long)hv_exits_fell, (unsigned long long)(hv_exits_fell + hv_exits_jumped));
        fprintf(stderr, "  writes to code pages that missed the code %.0f/s; translations made again for a write meanwhile %.0f/s\n", RATE(code_writes_spared),
                RATE(code_reads_raced));
        fprintf(stderr, "  code changes/s: no cached target into the page %.0f, that VA page's targets dropped %.0f, all dropped %.0f\n",
                RATE(code_ijc[0]), RATE(code_ijc[1]), RATE(code_ijc[2]));
        fprintf(stderr, "  TLBIs left to other CPUs/s: raced %.0f, every address space's cached targets %.0f, big range %.0f, ASID or all %.0f\n",
                RATE(posted_kind[0]), RATE(posted_kind[3]), RATE(posted_kind[1]), RATE(posted_kind[2]));
        fprintf(stderr, "  remote drop races/s: walking %.0f, filling %.0f, during %.0f; walks of other pages let through %.0f\n", RATE(race_kind[0]), RATE(race_kind[1]), RATE(race_kind[2]),
                RATE(race_other_page));
        {
            static const char *kn[16] = {"copy", "pcrel", "branch", "branch-reg", "eret", "literal", "memory", "prefetch",
                                         "exception", "sysreg", "sys", "barrier", "wait", "pac", "undef", "?"};
            uint64_t ti = 0, tw = 0;
            for (int k = 0; k < 16; k++) ti += s->kind_insns[k] - last.kind_insns[k], tw += s->kind_words[k] - last.kind_words[k];
            if (ti) {
                fprintf(stderr, "  inline words per insn %.2f:", (double)tw / ti);
                for (int k = 0; k < 16; k++) {
                    uint64_t i = s->kind_insns[k] - last.kind_insns[k], w = s->kind_words[k] - last.kind_words[k];
                    if (i * 200 >= ti) fprintf(stderr, " %s %.0f%%x%.1f", kn[k], 100.0 * i / ti, (double)w / i);
                }
                fprintf(stderr, "\n");
            }
        }
        fprintf(stderr, "  user light fills: shared region %.0fK/s, elsewhere %.0fK/s\n", RATE(light_region[0]) / 1e3, RATE(light_region[1]) / 1e3);
        fprintf(stderr, "  code-page protects/s: none %.0f, one entry %.0f, whole-TLB scans %.0f; late stores %.1f; remote drops of pages in use %.0f\n", RATE(protect_kind[0]),
                RATE(protect_kind[1]), RATE(protect_kind[2]), RATE(code_late), RATE(drop_live));
        fprintf(stderr, "  fast resume refused/s: state %.0f, exit request %.0f, interrupt %.0f, timer %.0f, not cached %.0f\n", RATE(fr_fail[0]),
                RATE(fr_fail[1]), RATE(fr_fail[2]), RATE(fr_fail[3]), RATE(fr_fail[4]));
        fprintf(stderr, "  WFE waits in place %.0f/s; exits chained as placed %.0f/s; SVC/ERET resumed in place %.0f/s\n", RATE(wfe_waits),
                RATE(chained_early), RATE(fast_resumes));
        fprintf(stderr, "  miss path: misses %.0f/s, cache cleans %.0f/s, ahead made %.0f/s (used %llu/%llu = %.1f%%)\n",
                RATE(lookup_misses), RATE(cache_cleans), RATE(ahead_made),
                (unsigned long long)s->ahead_used, (unsigned long long)s->ahead_made,
                s->ahead_made ? 100.0 * (double)s->ahead_used / (double)s->ahead_made : 0.0);
        if (s->streams) fprintf(stderr, "  misses in the list %llu, blocks made with them %llu\n", (unsigned long long)s->streams, (unsigned long long)s->streamed);
        fprintf(stderr, "  exit requests/s: TLBI posts %.0f, wakes %.0f (of them device work %.0f), kick all %.0f, own %.0f\n",
                RATE(kick_src[0]), RATE(kick_src[1]), RATE(kick_src[3]), RATE(kick_src[2]), RATE(kick_src[4]));
        fprintf(stderr, "  light refills %.0fK/s, light branch-cache fills %.0fK/s, page entries back %.0fK/s, chained to other pages %.0f/s\n", RATE(refills) / 1e3,
                RATE(ijc_light) / 1e3, RATE(light_tags) / 1e3, RATE(xchained));
        fprintf(stderr, "  process switches: %.0f/s saved, %.0f/s restored, %.0f/s dropped by a TLBI (%.0f entries each)\n", RATE(stash_saves), RATE(stash_hits), RATE(stash_stale),
                s->stash_hits - last.stash_hits ? (double)(s->stash_entries - last.stash_entries) / (s->stash_hits - last.stash_hits) : 0.0);
        fprintf(stderr, "  tlb misses K/s: el0 empty %.0f el0 conflict %.0f el1 empty %.0f el1 conflict %.0f\n",
                RATE(tlb_miss_kind[0]) / 1e3, RATE(tlb_miss_kind[1]) / 1e3, RATE(tlb_miss_kind[2]) / 1e3, RATE(tlb_miss_kind[3]) / 1e3);
        fprintf(stderr, "  slow mem causes K/s: mmio %.0f code-page write %.0f page end %.0f tlb miss %.0f other %.0f entry-but-tag %.0f\n",
                RATE(slow_why[0]) / 1e3, RATE(slow_why[1]) / 1e3, RATE(slow_why[2]) / 1e3, RATE(slow_why[3]) / 1e3,
                RATE(slow_why[4]) / 1e3, RATE(slow_why[5]) / 1e3);
        fprintf(stderr, "  slow mem on pages mapped under 16 KB: %.0fK/s; at (MB, el)", RATE(small_pages) / 1e3);
        for (int i = 0; i < 8 && s->small_at[i].mb; i++)
            fprintf(stderr, " %llx/%d x%llu", (unsigned long long)(s->small_at[i].mb >> 1), (int)(s->small_at[i].mb & 1), (unsigned long long)s->small_at[i].n);
        fprintf(stderr, "\n");
        fprintf(stderr, "  slow mem K/s: single %.0f pair %.0f literal %.0f ldra %.0f ordered %.0f excl %.0f cas %.0f casp %.0f atomic %.0f vec %.0f/%.0f\n",
                RATE(slow_kind[0]) / 1e3, RATE(slow_kind[1]) / 1e3, RATE(slow_kind[2]) / 1e3, RATE(slow_kind[3]) / 1e3,
                RATE(slow_kind[4]) / 1e3, RATE(slow_kind[5]) / 1e3, RATE(slow_kind[6]) / 1e3, RATE(slow_kind[7]) / 1e3,
                RATE(slow_kind[8]) / 1e3, RATE(slow_kind[9]) / 1e3, RATE(slow_kind[10]) / 1e3);
        fprintf(stderr, "  ijc fills into: empty %.0fK/s, live other salt %.0fK/s, dead salt %.0fK/s, same salt %.0fK/s\n",
                RATE(fill_kind[0]) / 1e3, RATE(fill_kind[1]) / 1e3, RATE(fill_kind[3]) / 1e3, RATE(fill_kind[2]) / 1e3);
        fprintf(stderr, "  light fills into: empty %.0fK/s, live other salt %.0fK/s, dead salt %.0fK/s, same salt %.0fK/s\n",
                RATE(light_kind[0]) / 1e3, RATE(light_kind[1]) / 1e3, RATE(light_kind[3]) / 1e3, RATE(light_kind[2]) / 1e3);
        fprintf(stderr, "  misses at: RET %.0fK/s, BR/BLR %.0fK/s, B/BL %.0fK/s, conditional %.0fK/s, MSR %.0fK/s, other %.0fK/s, unknown %.0fK/s\n",
                RATE(miss_kind[0]) / 1e3, RATE(miss_kind[1]) / 1e3, RATE(miss_kind[2]) / 1e3, RATE(miss_kind[3]) / 1e3,
                RATE(miss_kind[4]) / 1e3, RATE(miss_kind[5]) / 1e3, RATE(miss_kind[6]) / 1e3);
        fprintf(stderr, "  entries %.2fM/s: chain fill %.0f%%, kick %.0f%%, exception/sysreg %.0f%%, interrupt %.0f%%, cached target %.0f%%, cache miss %.0f%%\n",
                tot / 1e6, 100 * RATE(why[0]) / tot, 100 * RATE(why[1]) / tot, 100 * RATE(why[2]) / tot,
                100 * RATE(why[3]) / tot, 100 * RATE(why[4]) / tot, 100 * RATE(why[5]) / tot);
    }
#undef RATE
    if (m->prof) print_profile(m);
    /* The five busiest system registers or SYS operations (reads + writes) this interval. */
    for (int k = 0; k < 14; k++) {
        uint64_t best = 0;
        uint32_t bi = 0;
        for (uint32_t r = 0; r < 65536; r++) {
            uint64_t n = (reg_hist[r] & 0xffffffff) + (reg_hist[r] >> 32);
            if (n > best) best = n, bi = r;
        }
        if (!best) break;
        fprintf(stderr, "   S%u_%u_C%u_C%u_%u: %.0f reads %.0f writes/sys per s\n", bi >> 14, (bi >> 11) & 7, (bi >> 7) & 15,
                (bi >> 3) & 15, bi & 7, (double)(reg_hist[bi] & 0xffffffff) / dt, (double)(reg_hist[bi] >> 32) / dt);
        reg_hist[bi] = 0;
    }
    memset(reg_hist, 0, sizeof reg_hist);
    last = *s;
    last_t = now;
    hv_fp_enter(cpu);
}

/* Fill the slot of the chainable exit a block just left through, so it jumps
   straight to b next time. Chains never need undoing: both blocks are in the
   same 16 KB page, so when that page's code is invalidated the stale blocks are
   only reachable from each other, and the exit_req check before every chained
   jump gets a block that just wrote its own page back to the dispatcher. */
/* Point a chained slot's B at its block: straight there when in reach (128 MB), else at the far jump before the
   stub, which goes through the slot (set already). Returns the site. */
static uint32_t *chain_site(HvMachine *m, uint32_t idx, HvBlock *b, int *used_far, int do_finish) {
    if (used_far) *used_far = 0;
    uint32_t *site = hv_jit_at(m, m->slot_site[idx]), *stub = hv_jit_at(m, m->slot_stub[idx]);
    if (!site) return NULL;
    int64_t off = b->code - site;
    if (!(off >= -(1 << 25) && off < (1 << 25))) {
        if (!stub) return site;
        if (hv_far_adrp) {
            uint32_t *far = stub - HV_CHAIN_FAR_ADRP_WORDS;
            int64_t foff = far - site;
            uint32_t fw[3];
            if (!(foff >= -(1 << 25) && foff < (1 << 25)) || !hv_encode_far_adrp(fw, far, b->code))
                return site; /* leave site pointing at stub; hv_chain_thunk follows *slot */
            hv_jit_write(&m->jit, far, &fw[0], 4);
            hv_jit_write(&m->jit, far + 1, &fw[1], 4);
            hv_jit_write(&m->jit, far + 2, &fw[2], 4);
            hv_jit_finish_m(m, far, HV_CHAIN_FAR_ADRP_WORDS);
            off = foff;
            if (used_far) *used_far = 1;
        } else {
            off = (stub - HV_CHAIN_FAR_WORDS) - site;
        }
        if (m->stats_interval) m->stats.chained_far++;
    }
    uint32_t insn = hv_exit_word(off, site + 1);
    hv_jit_write(&m->jit, site, &insn, 4);
    if (do_finish && !hv_jit_patch_free()) hv_jit_finish_m(m, site, 1);
    return site;
}

static void chain(HvMachine *m, uint64_t *slot, HvBlock *b) {
    uint32_t idx = (uint32_t)(slot - m->slots);
    if (m->gen_checks && (b->jit_gen != m->jit_gen || (m->slot_site[idx] && (uint64_t)(m->slot_site[idx] - 1) >= m->jit.used)))
        fprintf(stderr, "hengevm: chain slot %u site %p to rx+%llx va %llx: block gen %u now %u\n", idx, (void *)hv_jit_at(m, m->slot_site[idx]), (unsigned long long)(b->code - m->jit.base) * 4, (unsigned long long)b->va, b->jit_gen, m->jit_gen);
    uint64_t xa = __atomic_load_n(&m->slot_xa[idx], __ATOMIC_ACQUIRE);
    if (xa == 1) return; /* unchained sentinel (HV_FAR_ADRP) */
    if (xa && b->shared) return; /* entered only where its slide is set: a branch from another page looks it up */
    if (xa) {
        /* From another page: only to the block in the physical page the exit's
           check names, and not a stale one (see hv_invalidate_code). */
        uint64_t page_pa = b->pa & ~((1ull << HV_TLB_PAGE_BITS) - 1);
        HvRam *bram = hv_block_ram(m, b);
        uint64_t host = (uint64_t)(uintptr_t)(bram->host + (page_pa - bram->pa));
        if (host - (b->va & ~((1ull << HV_TLB_PAGE_BITS) - 1)) != xa) return;
        pthread_mutex_lock(&m->tr_mu);
        if ((hv_far_adrp && __atomic_load_n(&m->slot_xa[idx], __ATOMIC_ACQUIRE) != xa) ||
            __atomic_load_n(&bram->page_gen[b->pg], __ATOMIC_ACQUIRE) != b->gen || m->slot_xpa[idx]) {
            pthread_mutex_unlock(&m->tr_mu);
            return;
        }
        m->slot_xpa[idx] = hv_xpa_pack(b->ram, b->pg);
        m->xnext[idx] = bram->xhead[b->pg];
        bram->xhead[b->pg] = idx + 1;
        m->nxchained++;
        __atomic_store_n(slot, (uint64_t)(uintptr_t)b->code, __ATOMIC_RELEASE);
        chain_site(m, idx, b, NULL, 1);
        hv_note_ahead_used(m, b);
        m->stats.chained++;
        if (m->stats_interval) m->stats.xchained++;
        pthread_mutex_unlock(&m->tr_mu);
        return;
    }
    /* A block that raced a write of its page runs once (see lookup): no exit may lead to it for good. */
    const HvRam *bram = hv_block_ram(m, b);
    if (bram && __atomic_load_n(&bram->page_gen[b->pg], __ATOMIC_ACQUIRE) != b->gen) return;
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n(slot, &expected, (uint64_t)(uintptr_t)b->code, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    /* And the stub's B: a direct branch, no load. */
    int used_far = 0;
    uint32_t *site = chain_site(m, idx, b, &used_far, 0);
    uint32_t *cond = hv_jit_at(m, m->slot_cond[idx]);
    int wrote_cond = 0;
    if (cond && site) { /* the conditional branch to that stub, too: to where the B goes */
        uint32_t insn = *cond, *stub = hv_jit_at(m, m->slot_stub[idx]);
        int ok = hv_branch_retarget(&insn, b->code - cond);
        if (!ok && stub) {
            if (hv_far_adrp) {
                if (used_far) insn = *cond, ok = hv_branch_retarget(&insn, (stub - HV_CHAIN_FAR_ADRP_WORDS) - cond);
            } else {
                insn = *cond, ok = hv_branch_retarget(&insn, (stub - HV_CHAIN_FAR_WORDS) - cond);
            }
        }
        if (ok) {
            hv_jit_write(&m->jit, cond, &insn, 4);
            wrote_cond = 1;
        }
    }
    if (hv_jit_patch_free()) {
        /* seen soon enough: till then the exit comes back here */
    } else if (site && wrote_cond) {
        uint32_t *starts[2] = {site, cond};
        size_t lens[2] = {1, 1};
        hv_jit_finish_ranges_m(m, starts, lens, 2);
    } else if (site) {
        hv_jit_finish_m(m, site, 1);
    }
    hv_note_ahead_used(m, b);
    m->stats.chained++;
}

static int run_loop(HvCpu *cpu, int one);

static int run(HvCpu *cpu, int one) {
    int r = run_loop(cpu, one);
    park(cpu);
    hv_self = NULL;
    return r;
}

/* A powered-off CPU waits here, without the big lock, for PSCI CPU_ON. */
static void wait_while_off(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    hv_big_unlock(m);
    park(cpu);
    pthread_mutex_lock(&p->wake_mu);
    __atomic_store_n(&cpu->parked_off, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&cpu->off, __ATOMIC_ACQUIRE) && !cpu->halted) {
        if (__atomic_load_n(&p->ncode_check, __ATOMIC_SEQ_CST)) { /* its last stores: nobody else looks after them */
            __atomic_store_n(&cpu->parked_off, 0, __ATOMIC_SEQ_CST); /* CPU_ON must not reset it meanwhile */
            pthread_mutex_unlock(&p->wake_mu);
            hv_code_checks(cpu);
            pthread_mutex_lock(&p->wake_mu);
            __atomic_store_n(&cpu->parked_off, 1, __ATOMIC_SEQ_CST);
            continue;
        }
        p->wake_pending = 0;
        pthread_cond_wait(&p->wake_cv, &p->wake_mu);
    }
    __atomic_store_n(&cpu->parked_off, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&p->wake_mu);
    unpark(cpu);
    hv_big_lock(m);
}

/* Dropping every translation: the CPU that finds a flush pending waits until
   all the others have parked (at this barrier, asleep or off), flushes, and
   lets them go. Nobody holds a lock while waiting here. */
static void stop_the_world(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    pthread_mutex_lock(&m->stw_mu);
    if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) && !m->stw_active) {
        __atomic_store_n(&m->stw_active, 1, __ATOMIC_SEQ_CST);
        int what = __atomic_exchange_n(&m->flush_pending, 0, __ATOMIC_SEQ_CST); /* 2 alone: the next segment */
        pthread_mutex_unlock(&m->stw_mu);
        hv_machine_kick_all(m);
        for (uint32_t spins = 0;; spins++) {
            int busy = 0;
            for (int i = 0; i < m->ncpus; i++)
                if (m->cpus[i] && m->cpus[i] != cpu && __atomic_load_n(&m->cpus[i]->pc_state->active, __ATOMIC_SEQ_CST)) busy = 1;
            busy |= __atomic_load_n(&m->list_reader, __ATOMIC_SEQ_CST);
            if (!busy) break;
            hv_cpu_process_requests(cpu); /* one of them may be waiting on a TLBI of ours */
            if (spins > 100) sched_yield();
        }
        if (m->gen_checks) for (int i = 0; i < m->ncpus; i++) if (m->cpus[i] && m->cpus[i] != cpu && m->cpus[i]->pc_state->active) fprintf(stderr, "hengevm: flush while cpu %d is active\n", i);
        pthread_mutex_lock(&m->tr_mu);
        what |= __atomic_exchange_n(&m->flush_pending, 0, __ATOMIC_SEQ_CST); /* asked for meanwhile */
        if (what & 1) hv_flush_blocks(m);
        else {
            if (what & 2) hv_flush_segment(m);
            if (what & 4) hv_flush_keep_segment(m);
            if (what & 8) shed_segment(m, HV_SHED_KEEP);
        }
        pthread_mutex_unlock(&m->tr_mu);
        pthread_mutex_lock(&m->stw_mu);
        __atomic_store_n(&m->stw_active, 0, __ATOMIC_SEQ_CST);
        pthread_cond_broadcast(&m->stw_cv);
        pthread_mutex_unlock(&m->stw_mu);
    } else if (m->stw_active) {
        park(cpu);
        if (m->big_lock_on) {
            pthread_mutex_unlock(&m->stw_mu);
            hv_big_unlock(m);
            pthread_mutex_lock(&m->stw_mu);
            while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
            pthread_mutex_unlock(&m->stw_mu);
            unpark(cpu);
            hv_big_lock(m);
        } else {
            while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
            pthread_mutex_unlock(&m->stw_mu);
            unpark(cpu);
        }
    } else {
        pthread_mutex_unlock(&m->stw_mu);
    }
}

int hv_machine_pause(HvMachine *m) {
    if (!m || hv_self != NULL) return -1;
    pthread_mutex_lock(&m->stw_mu);
    while (m->stw_active != 0) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
    __atomic_store_n(&m->stw_active, 2, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&m->stw_mu);
    for (uint32_t spins = 0;; spins++) {
        hv_machine_kick_all(m);
        int busy = 0;
        for (int i = 0; i < m->ncpus; i++)
            if (m->cpus[i] && __atomic_load_n(&m->percpu[i].active, __ATOMIC_SEQ_CST) != 0) busy = 1;
        if (!busy) return 0;
        if (spins < 100) sched_yield();
        else usleep(100);
    }
}

void hv_machine_resume(HvMachine *m) {
    if (!m) return;
    pthread_mutex_lock(&m->stw_mu);
    __atomic_store_n(&m->stw_active, 0, __ATOMIC_SEQ_CST);
    pthread_cond_broadcast(&m->stw_cv);
    pthread_mutex_unlock(&m->stw_mu);
}

void hv_machine_drop_code(HvMachine *m) {
    while (__atomic_load_n(&m->list_reader, __ATOMIC_SEQ_CST)) usleep(200); /* hv_warm_save is reading the blocks */
    pthread_mutex_lock(&m->tr_mu);
    hv_flush_blocks(m);
    pthread_mutex_unlock(&m->tr_mu);
}

void hv_machine_reset_after_load(HvMachine *m) {
    hv_warm_drop(m);
    pthread_mutex_lock(&m->tr_mu);
    hv_flush_blocks(m);
    pthread_mutex_unlock(&m->tr_mu);
    __atomic_store_n(&m->flush_pending, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&m->vclock_wfi_ticks, 0, __ATOMIC_RELAXED);
    memset(m->switch_flush_pc, 0, sizeof m->switch_flush_pc);
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if (r->code_pages) memset(r->code_pages, 0, (size_t)1 << r->pages_log2);
        if (r->page_gen) memset(r->page_gen, 0, r->npages * sizeof *r->page_gen);
        if (r->code_mask) memset(r->code_mask, 0, r->npages * sizeof *r->code_mask);
        if (r->code_wstart) memset(r->code_wstart, 0, r->npages * sizeof *r->code_wstart);
        if (r->code_wend) memset(r->code_wend, 0, r->npages * sizeof *r->code_wend);
        if (r->code_spared) memset(r->code_spared, 0, r->npages * sizeof *r->code_spared);
        if (r->whint) memset(r->whint, 0, r->npages * (size_t)m->ncpus * sizeof *r->whint); /* CPU by CPU: the rest was never written */
        if (r->ijc_va) memset(r->ijc_va, 0, r->npages * sizeof *r->ijc_va);
        if (r->xhead) memset(r->xhead, 0, r->npages * sizeof *r->xhead);
        if (r->cva) memset(r->cva, 0, r->npages * sizeof *r->cva);
    }
    for (int i = 0; i < m->ncpus; i++) {
        HvCpu *c = m->cpus[i];
        if (!c) continue;
        HvPerCpu *p = &m->percpu[i];
        memset(p->jc, 0, sizeof p->jc);
        /* Only the tables ever filled: in the new process of a resume none is, and writing zeros to all of them took 64 MB
           a CPU for nothing. macOS fills 9 to 12 MB of them; the phone put the other 210 MB into zram a minute later, during a film. */
        for (int t = 0; p->ijc && t < HV_IJC_TABLES; t++)
            if (p->ijc_tables_used >> t & 1) memset(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8), 0, HV_IJC_TABLE_BYTES);
        memset(p->ijc_pages, 0, sizeof p->ijc_pages);
        memset(p->ijc_keyed, 0, sizeof p->ijc_keyed);
        p->ijc_keyed_count = 0;
        p->ijc_tables_used = 0;
        if (p->ucode) memset(p->ucode, 0, (size_t)(1u << HV_UCODE_BITS) * 8);
        p->ucode_count = 0;
        if (p->cid_chunks) memset(p->cid_chunks, 0, 65536 * sizeof *p->cid_chunks);
        memset(p->last_fill, 0, sizeof p->last_fill);
        memset(p->ijc_hint, 0, sizeof p->ijc_hint);
        for (int k = 0; k < HV_STASHES; k++) {
            p->stash[k].ttbr0 = 0;
            p->stash[k].gen = 0;
            p->stash[k].saved_gen = 0;
            p->stash[k].n = 0;
            p->stash[k].used = 0;
        }
        p->stash_clock = 0;
        pthread_mutex_lock(&p->req_mu);
        p->req_flags = 0;
        p->nreq = 0;
        p->nijc_page = 0;
        __atomic_store_n(&p->ack_seq, __atomic_load_n(&p->req_seq, __ATOMIC_RELAXED), __ATOMIC_RELEASE);
        pthread_mutex_unlock(&p->req_mu);
        pthread_mutex_lock(&p->wake_mu);
        p->wake_pending = 0;
        pthread_mutex_unlock(&p->wake_mu);
        c->excl_addr = ~0ull;
        c->excl_size = 0;
        c->excl_val[0] = 0;
        c->excl_val[1] = 0;
        c->sctlr_seen = 0;
        c->timer_due = 0;
        c->ttbr0_changed_at = 0;
        c->last_stub = 0;
        __atomic_store_n(&c->exit_req, 0, __ATOMIC_SEQ_CST);
        c->exit_reason = 0;
        c->vdelta = 0;
        c->isb_seq = 0;
        c->miss_site = 0;
        c->nuser_fills = 0;
        c->nkernel_fills = HV_KERNEL_FILLS + 1;
        hv_tlb_flush(c);
        hv_ret_clear(c);
        c->next_cid = 1;
        c->kernel_gen = 1;
        c->nasid_log = 0;
        memset(c->asid_cid, 0, sizeof c->asid_cid);
        memset(c->cid_asid, 0, sizeof c->cid_asid);
        memset(c->asid_base, 0, sizeof c->asid_base);
        c->ijc_salt[0] = 0;
        c->ijc_salt[1] = 1ull << 48;
        hv_ijc_switch(c);
    }
}

int hv_run(HvCpu *cpu) {
    hv_big_lock(cpu->m);
    hv_fp_enter(cpu);
    int r = run(cpu, 0);
    hv_fp_leave(cpu);
    hv_big_unlock(cpu->m);
    return r;
}

int hv_run_one(HvCpu *cpu) {
    hv_big_lock(cpu->m);
    hv_fp_enter(cpu);
    int r = run(cpu, 1);
    hv_fp_leave(cpu);
    hv_big_unlock(cpu->m);
    return r;
}

/* Bring-up aid (log >= 4): report the first block entered with a host address
   in a guest register, which means the translator leaked one. */
static int host_pointer_check(HvCpu *cpu, uint64_t prev_pc) {
    HvMachine *m = cpu->m;
    for (int r = 0; r < 31; r++) {
        uint64_t v = cpu->x[r];
        const char *what = NULL;
        for (int i = 0; i < m->nram && !what; i++)
            if (v - (uint64_t)(uintptr_t)m->ram[i].host < m->ram[i].size && m->ram[i].pa != (uint64_t)(uintptr_t)m->ram[i].host)
                what = "host copy of guest RAM";
        if (v - (uint64_t)(uintptr_t)m->jit.base < m->jit.capacity * 4) what = "JIT region";
        if (v - (uint64_t)(uintptr_t)cpu < sizeof *cpu) what = "HvCpu";
        if (what) {
            fprintf(stderr, "host pointer: x%d = %llx (%s) entering %llx, previous block %llx\n", r,
                    (unsigned long long)v, what, (unsigned long long)cpu->pc, (unsigned long long)prev_pc);
            return 1;
        }
    }
    return 0;
}

static int run_loop(HvCpu *cpu, int one) {
    HvMachine *m = cpu->m;
    uint32_t since_tick = 0;
    uint64_t next_due = cpu->timer_due; /* host time of this CPU's next timer event, from its last tick (0: none armed) */
    uint64_t last_fault = ~0ull, prev_pc = 0;
    HvBlock *prev_b = NULL;
    uint64_t *pending_chain = NULL;
    uint64_t chain_pc = 0;    /* where that exit was going, and in which state */
    uint32_t chain_flags = 0;
    uint32_t last_reason = HV_EXIT_BRANCH;
    int kicked = 0;           /* asked to leave since the devices were last serviced */
    hv_self = cpu;
    unpark_with_big_lock(cpu);
    for (;;) {
        if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) {
            stop_the_world(cpu);
            pending_chain = NULL;
            prev_b = NULL;
            continue;
        }
        /* Someone asked the CPU to leave (the 1 ms kicker, a device, an invalidation): service devices now. Cleared
           before the requests are read: one posted in between keeps its exit_req. */
        kicked |= __atomic_exchange_n(&cpu->exit_req, 0, __ATOMIC_SEQ_CST) != 0;
        hv_cpu_process_requests(cpu);
        hv_code_checks(cpu);
        if (cpu->halted) return HV_EXIT_HALT;
        if (cpu->off) {
            wait_while_off(cpu); /* comes back after CPU_ON, reset to its entry point */
            pending_chain = NULL;
            prev_b = NULL; /* blocks may have moved (hv_flush_segment) */
            last_reason = HV_EXIT_EXCEPTION;
            continue;
        }
        if (kicked && m->big_lock_on) {
            /* Give another CPU its turn. Whatever it does in between may touch
               what this CPU's exclusive monitor watches, so the monitor clears. */
            cpu->excl_addr = ~0ull;
            hv_big_yield(m);
        }
        /* Ticks take the device lock, so not every few blocks: on a kick (the 1 ms
           kicker, a device with work for CPU 0, an interrupt raised for this
           CPU) or once this CPU's own timer is due. */
        if (m->tick && (kicked || (++since_tick >= 64 && (since_tick = 0, next_due && mach_absolute_time() >= next_due)))) {
            since_tick = 0;
            if (hv_knob[HV_K_VCLOCK] && cpu->index == 0) hv_vclock_tick(m);
            next_due = m->tick(m, cpu);
            cpu->timer_due = next_due;
        }
        int why = pending_chain ? 0 : kicked ? 1 : last_reason != HV_EXIT_BRANCH ? 2 : 5;
        kicked = 0;
        if (hv_check_interrupts(cpu)) {
            pending_chain = NULL;
            why = 3;
        }
        if (cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2) {
            if (!m->stop_hook) return HV_EXIT_HALT;
            m->stop_hook(cpu);
            pending_chain = NULL; /* every call must come back through here */
        }

        if ((m->log || m->gen_checks) && cpu->el && (cpu->sctlr_el1 & 1) && !((cpu->pc >> 55) & 1) && cpu->pc >= 0x100000000ull) { /* EL1 at a user address: how did we get here? */
            static int reported;
            if (reported++ < 4) {
                fprintf(stderr, "hengevm: el1 at user pc %llx: previous block %llx flags %x (%u insns), exit reason %u, why %d, "
                                "miss site %llx, elr %llx spsr %llx x30 %llx, fast resumes %llu\n  recent:",
                        (unsigned long long)cpu->pc, (unsigned long long)prev_pc, prev_b ? prev_b->flags : 0, prev_b ? prev_b->ninsns : 0,
                        last_reason, why, (unsigned long long)cpu->miss_site, (unsigned long long)cpu->elr_el1,
                        (unsigned long long)cpu->spsr_el1, (unsigned long long)cpu->x[30], (unsigned long long)m->stats.fast_resumes);
                for (int k = 0; k < 16; k++)
                    fprintf(stderr, " %llx", (unsigned long long)m->stats.recent[(m->stats.nrecent + k) & 15]);
                fprintf(stderr, "\n");
            }
        }
        if (m->log && !cpu->el && ((cpu->pc >> 55) & 1)) { /* EL0 can never run kernel code: say how we got here */
            static int reported;
            if (reported++ < 4)
                fprintf(stderr, "hengevm: el0 at kernel pc %llx: previous block %llx, exit reason %u, why %d, miss site %llx, "
                                "elr %llx spsr %llx x30 %llx\n",
                        (unsigned long long)cpu->pc, (unsigned long long)prev_pc, last_reason, why,
                        (unsigned long long)cpu->miss_site, (unsigned long long)cpu->elr_el1,
                        (unsigned long long)cpu->spsr_el1, (unsigned long long)cpu->x[30]);
        }
        uint64_t pa;
        uint32_t avail;
        const uint32_t *code = hv_mmu_fetch(cpu, cpu->pc, &pa, &avail);
        if (!code) { /* the instruction abort was taken */
            /* The pc is the vector now, not the branch target: the exit that got
               here must not be chained to whatever runs next (that put EL0 code
               on a path straight into the kernel's vector code). */
            pending_chain = NULL;
            if (cpu->pc == last_fault) return HV_EXIT_FAULT_LOOP;
            last_fault = cpu->pc;
            continue;
        }
        last_fault = ~0ull;
        uint64_t flushes = m->stats.block_flushes;
        HvBlock *b = lookup(cpu, cpu->pc, pa, block_flags(cpu), code, avail);
        /* A full flush while translating freed the slot the last exit came through,
           and new blocks may have it now: chaining it would rewrite one of theirs. */
        if (m->stats.block_flushes != flushes) pending_chain = NULL;
        if (!b) {
            /* Everything is about to be dropped, or just was (another CPU may have
               done the flush this lookup asked for): try again after. */
            if (m->flush_pending || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST) || m->stats.block_flushes != flushes) continue;
            fprintf(stderr, "hengevm: cannot translate block at %llx\n", (unsigned long long)cpu->pc);
            park(cpu);
            return HV_EXIT_UNSUPPORTED;
        }
        hv_code_soon(b->code);
#ifdef HV_STUDY
        { extern void hv_study_block(HvCpu *, const HvBlock *); hv_study_block(cpu, b); }
#endif
        /* Remember it for indirect branches (not the tests' stop PC: that must reach us). */
        /* EL0 tables only hold user VAs and EL1 tables kernel VAs, so each half has its own salt. */
        int kernel = b->flags & HV_BLOCK_EL1;
        if (m->chain && cpu->pc != m->stop_pc && cpu->pc != m->stop_pc2 && (int)((cpu->pc >> 55) & 1) == kernel) {
            HvPerCpu *pcs = cpu->pc_state;
            uint64_t *t = pcs->ijc + (size_t)(b->flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
            uint64_t tag = cpu->pc ^ cpu->ijc_salt[kernel];
            uint64_t *ent = t + (size_t)hv_ijc_index(tag) * 2;
            if (why == 5 && (ent[0] == tag || ent[2] == tag)) {
                why = 4; /* it was cached: not a miss */
                static int dbg = -1, shown;
                if (dbg < 0) dbg = getenv("HV_IJC_DEBUG") != NULL;
                if (dbg) { /* what instruction came just before the target (put_exit leaves with pc + 4) */
                    static uint64_t hist[4], total;
                    uint32_t before = 0;
                    uint64_t off = b->pa - hv_block_ram(m, b)->pa;
                    if (off & 0x3fff) memcpy(&before, hv_block_ram(m, b)->host + off - 4, 4);
                    int k = cpu->miss_site ? 0 : before == 0xd5033fdf ? 1 : (before & 0xfff00000u) == 0xd5100000u ? 2 : 3;
                    hist[k]++;
                    if (++total % 200000 == 0)
                        fprintf(stderr, "ijc cached-miss kinds: ijc site %llu, after ISB %llu, after MSR %llu, other %llu\n",
                                (unsigned long long)hist[0], (unsigned long long)hist[1], (unsigned long long)hist[2],
                                (unsigned long long)hist[3]);
                    static uint64_t msrs;
                    if (k == 2 && ++msrs % 20000 == 0)
                        fprintf(stderr, "ijc cached-miss msr: S%u_%u_C%u_C%u_%u\n", 2 + ((before >> 19) & 1), (before >> 16) & 7,
                                (before >> 12) & 15, (before >> 8) & 15, (before >> 5) & 7);
                    static uint64_t others;
                    if (k == 3 && ++others % 50000 == 0 && shown < 60) {
                        shown++;
                        fprintf(stderr, "ijc cached-miss other: target %llx el%u reason %u, insn before %08x\n", (unsigned long long)b->va, cpu->el, last_reason, before);
                    }
                }
                if (0) {
                    shown++;
                    uint32_t last = 0;
                    if (prev_b && prev_b->ninsns)
                        memcpy(&last, hv_block_ram(m, prev_b)->host + (prev_b->pa - hv_block_ram(m, prev_b)->pa) + 4 * (prev_b->ninsns - 1), 4);
                    fprintf(stderr, "ijc cached-miss: target %llx flags %x from site %llx (prev block %llx flags %x, %u insns, last %08x, reason %u)\n",
                            (unsigned long long)b->va, b->flags, (unsigned long long)cpu->miss_site,
                            (unsigned long long)prev_pc, prev_b ? prev_b->flags : 0, prev_b ? prev_b->ninsns : 0, last, last_reason);
                }
            }
            if (m->stats_interval) { /* what the fill replaces: nothing (cold), another salt's entry, or another target */
                uint64_t old = ent[0];
                int kind = !old ? 0 : (old >> 48) != (tag >> 48) ? 1 : 2;
                if (kind == 1) { /* another salt: is it still in use, or dead (dropped address space, reset)? */
                    uint32_t c = (uint32_t)(old >> 48);
                    int alive = kernel ? (c ^ 0xffff) == cpu->kernel_gen : cpu->asid_cid[cpu->cid_asid[c]] == c;
                    if (!alive) kind = 3;
                }
                m->stats.fill_kind[kind]++;
            }
            if (hv_ijc_fill_checked(cpu, b, cpu->pc) && m->stats_interval) m->stats.ijc_fills++;
        }
        /* The block before left through a chainable direct branch to this one: link them. */
        /* Only if nothing in between (an abort, an interrupt) sent the CPU elsewhere. */
        /* (cpu->pc, not b->va: a shared block's is its canonical VA) */
        if (pending_chain && !m->trace && cpu->pc == chain_pc && b->flags == chain_flags) chain(m, pending_chain, b);
        pending_chain = NULL;
        if (m->trace) fprintf(stderr, "block %llx el%u\n", (unsigned long long)cpu->pc, cpu->el);
        if (m->log >= 4 && host_pointer_check(cpu, prev_pc)) return HV_EXIT_UNSUPPORTED;
        prev_pc = cpu->pc;
        prev_b = b;
        if (m->stats_interval) m->stats.why[why]++;
        m->stats.recent[m->stats.nrecent++ & 15] = cpu->pc | cpu->el;
        if (why == 5 && m->stats_interval) {
            int kind = 6;
            /* A plain walk: fetching could raise an abort in the guest. */
            HvWalk w;
            uint32_t i = 0;
            if (cpu->miss_site) hv_mmu_walk(cpu, cpu->miss_site, HV_ACC_EXEC, cpu->el, &w);
            if (cpu->miss_site && !w.fsc && hv_phys_read(m, w.pa, &i, 4) == 0) {
                if ((i & 0xfffffc1fu) == 0xd65f0000u || (i & 0xfffffbffu) == 0xd65f0bffu) kind = 0;         /* RET, RETAA/AB */
                else if ((i & 0xfe9f0000u) == 0xd61f0000u) kind = 1; /* BR, BLR and their PAC forms (bit 24) */
                else if ((i & 0x7c000000u) == 0x14000000u) kind = 2;                                         /* B, BL */
                else if ((i & 0xff000010u) == 0x54000000u || (i & 0x7e000000u) == 0x34000000u ||
                         (i & 0x7e000000u) == 0x36000000u) kind = 3;                                        /* B.cond, CB(N)Z, TB(N)Z */
                else if ((i & 0xfff8f01fu) == 0xd500401fu) kind = 4;                                         /* MSR (immediate) */
                else kind = 5;
            }
            m->stats.miss_kind[kind]++;
        }
        cpu->miss_site = 0; /* only the next lookup miss sets it again */
        cpu->exit_reason = HV_EXIT_BRANCH;
        cpu->last_stub = 0;
        cpu->icount++;
        m->stats.blocks++;
        if (m->stats_interval && cpu->index == 0 && (m->stats.blocks & 0xffff) == 0) print_stats(cpu, 0);
        if (m->gen_checks && ((uint64_t)(b->code - m->jit.base) >= m->jit.used || b->jit_gen != __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)))
            fprintf(stderr, "hengevm: cpu %u entering %p (rx+%llx, used %llx) for va %llx: block gen %u, now %u, maker %u\n", cpu->index, (void *)b->code, (unsigned long long)(b->code - m->jit.base) * 4, (unsigned long long)m->jit.used * 4, (unsigned long long)b->va, b->jit_gen, m->jit_gen, b->maker);
        if (b->shared) cpu->vdelta = (int64_t)(cpu->pc - b->va);
        cpu->isb_seq = __atomic_load_n(&m->code_seq, __ATOMIC_ACQUIRE); /* hv_enter's isb comes after */
        hv_cpu_sync_tlb_base(cpu);
        hv_enter(cpu, b->code);

        if (cpu->exit_reason == HV_EXIT_BRANCH && cpu->last_stub && m->chain) {
            pending_chain = (uint64_t *)cpu->last_stub;
            chain_pc = cpu->pc;
            chain_flags = block_flags(cpu); /* the exiting block's state (a block ends where its state changes) */
        }
        last_reason = cpu->exit_reason;
        switch (cpu->exit_reason) {
        case HV_EXIT_BRANCH:
        case HV_EXIT_EXCEPTION:
        case HV_EXIT_SYSREG:
        case HV_EXIT_FLUSH:
            break;
        case HV_EXIT_WFI:
            if (wait_for_interrupt(cpu) != 0) return HV_EXIT_WFI;
            prev_b = NULL;
            break;
        default:
            return (int)cpu->exit_reason;
        }
        if (one) return HV_EXIT_BRANCH;
    }
}
