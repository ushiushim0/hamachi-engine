#include "sysreg.h"

#include <mach/mach_time.h>
#include <stdio.h>
#include <string.h>

#include "exception.h"
#include "machine.h"
#include "memop.h"
#include "mmu.h"
#ifdef __ANDROID__
#include "android_host.h"
#endif
#include <stdlib.h>

/* HV_STATS: this CPU thread's last TLBI all here that was done, for done_pc[].then_switch. */
static _Thread_local int hv_flush_done_slot = -1;
static _Thread_local uint64_t hv_flush_done_at;

/* switch_flush_pc: kernel PCs (top 16 bits all ones, so the low 48 say it) with a count in the top 16 bits. */
#define SWITCH_PC_MASK ((1ull << 48) - 1)
static uint32_t hv_switch_pc_count(HvMachine *m, uint64_t pc) {
    for (int i = 0; i < 8; i++) {
        uint64_t v = __atomic_load_n(&m->switch_flush_pc[i], __ATOMIC_RELAXED);
        if (v && (v & SWITCH_PC_MASK) == (pc & SWITCH_PC_MASK)) return (uint32_t)(v >> 48);
    }
    return 0;
}

/* Count a kernel TLBI VMALLE1 at pc within 20 us after a TTBR0 change. iBoot's and the kernel's own early ones (not kernel VAs,
   or rare) must not take the places: a place seen fewer than 4 times goes to a new PC when all 8 are taken. A count
   lost to a race only delays the PC. */
static void hv_switch_pc_note(HvMachine *m, uint64_t pc) {
    if ((pc >> 48) != 0xffff) return;
    uint64_t key = pc & SWITCH_PC_MASK;
    int low = -1;
    uint64_t lowv = ~0ull;
    for (int i = 0; i < 8; i++) {
        uint64_t v = __atomic_load_n(&m->switch_flush_pc[i], __ATOMIC_RELAXED);
        if (v && (v & SWITCH_PC_MASK) == key) {
            if ((v >> 48) < 0xffff)
                __atomic_compare_exchange_n(&m->switch_flush_pc[i], &v, v + (1ull << 48), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            return;
        }
        if (!v) {
            __atomic_compare_exchange_n(&m->switch_flush_pc[i], &v, key | 1ull << 48, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            return;
        }
        if ((v >> 48) < (lowv >> 48)) low = i, lowv = v;
    }
    if (low >= 0 && (lowv >> 48) < 4)
        __atomic_compare_exchange_n(&m->switch_flush_pc[low], &lowv, key | 1ull << 48, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/* System registers are named by op0:op1:CRn:CRm:op2, which is bits 20..5 of MRS/MSR. */
#define R(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

/* ID registers: only features the translator handles. Host features are a
   superset (Apple M1 and later), so copied instructions always exist. */
#define ID_AA64PFR0  0x1100000001110011ull /* EL0/EL1 AArch64, FP+AdvSIMD with FP16, GICv3 sysregs, CSV2, CSV3 */
#define ID_AA64ISAR0 0x0011100110212120ull /* AES+PMULL, SHA1, SHA2/512, CRC32, LSE, RDM, SHA3, DotProd, FHM, FlagM */
#define ID_AA64ISAR1 0x0000001110211011ull /* DPB, PAuth (no-op), JSCVT, FCMA, LRCPC2, PACGA, FRINTTS, SB */
#define ID_AA64MMFR0 0x0000000000100025ull /* 48-bit PA, 16-bit ASID, 4K/16K/64K granules */
#define ID_AA64MMFR1 0x0000000000111000ull /* HPDS, LOR, PAN */
#define ID_AA64DFR0  0x0000000000000006ull /* Armv8 debug, no PMU */
#define MIDR         0x611f0220ull         /* Apple; a configuration constant for now */
#define CTR_EL0      0x9444c004ull         /* 64-byte lines, PIPT I-cache, IDC */
#define CLIDR        0x0a200023ull         /* L1 split, L2 unified */
#define CNTFRQ       24000000ull

/* HV_VCLOCK: piecewise-linear monotonic virtual clock (24.8 fixed-point rate, 256 = 1.0x). */
static uint64_t counter_offset0;
uint64_t *hv_counter_offset_at = &counter_offset0;
int hv_counter_has_offset;
static HvVclock vclock0 __attribute__((aligned(64)));
HvVclock *hv_vclock_at = &vclock0;
static pthread_mutex_t vclock_mu = PTHREAD_MUTEX_INITIALIZER;
static int vclock_inited;
static uint64_t vclock_epoch_h, vclock_epoch_g;
static uint64_t vclock_last_tick_h;
static uint64_t vclock_last_wfi_ticks;
static int vclock_busy_streak;

static int vclock_clamp_pct(int pct) {
    if (pct < 25) return 25;
    if (pct > 99) return 99;
    return pct;
}

static void vclock_write_locked(uint64_t h, uint64_t g, uint64_t rate) {
    uint64_t s = __atomic_load_n(&hv_vclock.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.seq, s + 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    __atomic_store_n(&hv_vclock.h0, h, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.g0, g, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.rate, rate, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.seq, s + 2, __ATOMIC_RELEASE);
}

static void vclock_init_locked(uint64_t h) {
    int v = hv_knob[HV_K_VCLOCK];
    uint64_t rate = 256;
    if (v < 0) rate = (uint64_t)(vclock_clamp_pct(-v) * 256 / 100);
    uint64_t g0 = __atomic_load_n(&hv_counter_has_offset, __ATOMIC_ACQUIRE)
        ? h + __atomic_load_n(&hv_counter_offset, __ATOMIC_RELAXED)
        : h;
    vclock_write_locked(h, g0, rate);
    vclock_epoch_h = h;
    vclock_epoch_g = g0;
    __atomic_store_n(&vclock_inited, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&vclock_last_tick_h, h, __ATOMIC_RELAXED);
    vclock_last_wfi_ticks = 0;
    vclock_busy_streak = 0;
}

void hv_vclock_init(void) {
    pthread_mutex_lock(&vclock_mu);
    vclock_init_locked(mach_absolute_time());
    pthread_mutex_unlock(&vclock_mu);
}

void hv_clock_set(uint64_t guest_counter, uint64_t rate) {
    pthread_mutex_lock(&vclock_mu);
    uint64_t h = mach_absolute_time();
    __atomic_store_n(&hv_counter_offset, guest_counter - h, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_counter_has_offset, 1, __ATOMIC_RELEASE);
    vclock_write_locked(h, guest_counter, (hv_knob[HV_K_VCLOCK] && rate) ? rate : 256);
    vclock_epoch_h = h;
    vclock_epoch_g = guest_counter;
    __atomic_store_n(&vclock_inited, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&vclock_last_tick_h, h, __ATOMIC_RELAXED);
    vclock_last_wfi_ticks = 0;
    vclock_busy_streak = 0;
    pthread_mutex_unlock(&vclock_mu);
}

void hv_clock_home(void) {
    if (hv_counter_offset_at == &counter_offset0) return;
    counter_offset0 = hv_counter_offset, vclock0 = hv_vclock;
    hv_counter_offset_at = &counter_offset0, hv_vclock_at = &vclock0;
}

void hv_clock_clear_offset(void) {
    pthread_mutex_lock(&vclock_mu);
    __atomic_store_n(&hv_counter_has_offset, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&hv_counter_offset, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vclock_inited, 0, __ATOMIC_RELEASE);
    vclock_epoch_h = 0;
    vclock_epoch_g = 0;
    __atomic_store_n(&vclock_last_tick_h, 0, __ATOMIC_RELAXED);
    vclock_last_wfi_ticks = 0;
    vclock_busy_streak = 0;
    if (hv_knob[HV_K_VCLOCK]) vclock_init_locked(mach_absolute_time());
    pthread_mutex_unlock(&vclock_mu);
}

static void vclock_ensure_init(void) {
    pthread_mutex_lock(&vclock_mu);
    if (!__atomic_load_n(&vclock_inited, __ATOMIC_RELAXED)) vclock_init_locked(mach_absolute_time());
    pthread_mutex_unlock(&vclock_mu);
}

static uint64_t vclock_read_raw(void) {
    for (;;) {
        uint64_t s1 = __atomic_load_n(&hv_vclock.seq, __ATOMIC_ACQUIRE);
        if (s1 & 1) continue;
        uint64_t h0 = __atomic_load_n(&hv_vclock.h0, __ATOMIC_RELAXED);
        uint64_t g0 = __atomic_load_n(&hv_vclock.g0, __ATOMIC_RELAXED);
        uint64_t rate = __atomic_load_n(&hv_vclock.rate, __ATOMIC_RELAXED);
        uint64_t h = mach_absolute_time();
        uint64_t dh = h > h0 ? h - h0 : 0;
        uint64_t g = g0 + (uint64_t)(((unsigned __int128)dh * rate) >> 8);
        /* Address/data dependency orders the cntvct_el0 read before reading seq2. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint64_t *seqp = (const uint64_t *)((uintptr_t)&hv_vclock.seq + (h ^ h));
        uint64_t s2 = __atomic_load_n(seqp, __ATOMIC_RELAXED);
        if (s1 != s2) continue;
        return g;
    }
}

void hv_vclock_tick(HvMachine *m) {
    int v = hv_knob[HV_K_VCLOCK];
    if (!v) return;
    uint64_t h = mach_absolute_time();
    uint64_t prev = __atomic_load_n(&vclock_last_tick_h, __ATOMIC_RELAXED);
    if (prev && h >= prev && h - prev < 6000000ull) return; /* 250 ms at 24 MHz */
    pthread_mutex_lock(&vclock_mu);
    if (!__atomic_load_n(&vclock_inited, __ATOMIC_RELAXED)) {
        vclock_init_locked(mach_absolute_time());
        pthread_mutex_unlock(&vclock_mu);
        return;
    }
    if (h < vclock_last_tick_h || h - vclock_last_tick_h < 6000000ull) {
        pthread_mutex_unlock(&vclock_mu);
        return;
    }
    uint64_t delta_h = h - vclock_last_tick_h;
    uint64_t wfi_now = __atomic_load_n(&m->vclock_wfi_ticks, __ATOMIC_RELAXED);
    uint64_t delta_wfi = wfi_now >= vclock_last_wfi_ticks ? wfi_now - vclock_last_wfi_ticks : 0;
    int online = 0;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && !__atomic_load_n(&m->cpus[i]->off, __ATOMIC_RELAXED) &&
            !__atomic_load_n(&m->cpus[i]->halted, __ATOMIC_RELAXED))
            online++;
    if (!online) online = 1;
    uint64_t idle_pct = (uint64_t)(((unsigned __int128)delta_wfi * 100) / ((unsigned __int128)delta_h * (uint64_t)online));
    /* Open odd seqlock BEFORE sampling h_now so no reader observes a faster rate past h_now. */
    uint64_t s = __atomic_load_n(&hv_vclock.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.seq, s + 1, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t h_now = mach_absolute_time();
    uint64_t old_h0 = __atomic_load_n(&hv_vclock.h0, __ATOMIC_RELAXED);
    uint64_t old_g0 = __atomic_load_n(&hv_vclock.g0, __ATOMIC_RELAXED);
    uint64_t old_rate = __atomic_load_n(&hv_vclock.rate, __ATOMIC_RELAXED);
    uint64_t cur_dh = h_now > old_h0 ? h_now - old_h0 : 0;
    uint64_t cur_g = old_g0 + (uint64_t)(((unsigned __int128)cur_dh * old_rate) >> 8);
    uint64_t elapsed_h = h_now >= vclock_epoch_h ? h_now - vclock_epoch_h : 0;
    uint64_t elapsed_g = cur_g >= vclock_epoch_g ? cur_g - vclock_epoch_g : 0;
    uint64_t lag = elapsed_h > elapsed_g ? elapsed_h - elapsed_g : 0;
    uint64_t new_rate = 256;
    if (v < 0) {
        new_rate = (uint64_t)(vclock_clamp_pct(-v) * 256 / 100);
    } else {
        int floor_pct = v == 1 ? 50 : vclock_clamp_pct(v);
        uint64_t floor_rate = (uint64_t)(floor_pct * 256 / 100);
        if (idle_pct < 10) {
            if (vclock_busy_streak < 2) vclock_busy_streak++;
        } else {
            vclock_busy_streak = 0;
        }
        if (vclock_busy_streak >= 2 && lag < 60ull * 24000000ull)
            new_rate = floor_rate;
        else if (idle_pct >= 25 && lag > 600000ull) /* catch up at ~1.10x until within 25 ms */
            new_rate = 282;
        else
            new_rate = 256;
    }
    __atomic_store_n(&hv_vclock.h0, h_now, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.g0, cur_g, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.rate, new_rate, __ATOMIC_RELAXED);
    __atomic_store_n(&hv_vclock.seq, s + 2, __ATOMIC_RELEASE);
    __atomic_store_n(&vclock_last_tick_h, h_now, __ATOMIC_RELAXED);
    vclock_last_wfi_ticks = wfi_now;
    pthread_mutex_unlock(&vclock_mu);
}

uint64_t hv_vclock_to_host(uint64_t guest_target, uint64_t guest_now) {
    if (!hv_knob[HV_K_VCLOCK] && !__atomic_load_n(&hv_counter_has_offset, __ATOMIC_ACQUIRE))
        return guest_target;
    if (guest_target <= guest_now) return mach_absolute_time();
    uint64_t r = hv_knob[HV_K_VCLOCK] ? __atomic_load_n(&hv_vclock.rate, __ATOMIC_RELAXED) : 256;
    if (!r) r = 256;
    uint64_t dg = guest_target - guest_now;
    unsigned __int128 dh = (((unsigned __int128)dg << 8) + r - 1) / r;
    if (hv_knob[HV_K_VCLOCK] && r != 256 && dh > 240000ull) dh = 240000ull; /* wake within 10 ms while scaled */
    if (dh > (unsigned __int128)UINT64_MAX) dh = UINT64_MAX;
    uint64_t now_h = mach_absolute_time();
    uint64_t d = (uint64_t)dh;
    return d > UINT64_MAX - now_h ? UINT64_MAX : now_h + d;
}

/* tests (scene.c): the guest's counter goes on by this much at every read, whatever the time is. */
uint64_t hv_counter_step, hv_counter_value;

static uint64_t counter(void) {
    if (hv_counter_step) return hv_counter_value += hv_counter_step;
    if (!hv_knob[HV_K_VCLOCK]) {
        uint64_t h = mach_absolute_time(); /* 24 MHz on Apple silicon */
        return __atomic_load_n(&hv_counter_has_offset, __ATOMIC_ACQUIRE)
            ? h + __atomic_load_n(&hv_counter_offset, __ATOMIC_RELAXED)
            : h;
    }
    if (!__atomic_load_n(&vclock_inited, __ATOMIC_ACQUIRE)) vclock_ensure_init();
    return vclock_read_raw();
}

uint64_t hv_counter(void) {
    return counter();
}

uint64_t hv_clock_away_ns;

static uint64_t wall_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

int hv_clock_save(HvStateBuf *b) {
    uint64_t guest_now = hv_counter();
    uint64_t rate = hv_knob[HV_K_VCLOCK] ? __atomic_load_n(&hv_vclock.rate, __ATOMIC_RELAXED) : 256;
    hv_sbuf_u64(b, guest_now);
    hv_sbuf_u64(b, rate);
    hv_sbuf_u64(b, wall_ns());
    return b->err ? -1 : 0;
}

int hv_clock_load(HvStateReader *r, int dry_run) {
    uint64_t guest_now = hv_sread_u64(r);
    uint64_t rate = hv_sread_u64(r);
    uint64_t saved = hv_sread_u64(r);
    if (r->err || rate < 64 || rate > 4096) return -1;
    if (!dry_run) {
        uint64_t now = wall_ns();
        hv_clock_away_ns = now > saved ? now - saved : 0;
        hv_clock_set(guest_now, rate);
    }
    return 0;
}

static int undefined(HvCpu *cpu, uint64_t pc) {
    hv_raise_undef(cpu, pc);
    return 1;
}

/* Timer control: ISTATUS (bit 2) reflects the compare right now. */
static uint64_t timer_ctl(uint64_t ctl, uint64_t cval, uint64_t now) {
    ctl &= 3;
    if ((ctl & 1) && now >= cval) ctl |= 4;
    return ctl;
}

/* EL0 is allowed only a few registers, some gated by SCTLR_EL1 / CNTKCTL_EL1. */
static int el0_allowed(HvCpu *cpu, uint32_t reg, int write) {
    uint64_t k = cpu->cntkctl_el1;
    switch (reg) {
    case R(3, 3, 4, 2, 0): case R(3, 3, 4, 4, 0): case R(3, 3, 4, 4, 1): /* NZCV, FPCR, FPSR */
    case R(3, 3, 13, 0, 2):                                               /* TPIDR_EL0 */
    case R(3, 3, 4, 2, 5): case R(3, 3, 4, 2, 6):                         /* DIT, SSBS */
        return 1;
    case R(3, 3, 4, 2, 1): return (cpu->sctlr_el1 >> 9) & 1;            /* DAIF: UMA */
    case R(3, 3, 13, 0, 3): return !write;                               /* TPIDRRO_EL0 */
    case R(3, 3, 0, 0, 1): return !write && ((cpu->sctlr_el1 >> 15) & 1); /* CTR_EL0: UCT */
    case R(3, 3, 0, 0, 7): return !write;                                /* DCZID_EL0 */
    case R(3, 3, 14, 0, 0): return !write && (k & 3);                    /* CNTFRQ */
    case R(3, 3, 14, 0, 1): case R(3, 3, 14, 0, 5): return !write && (k & 1);       /* CNTPCT */
    case R(3, 3, 14, 0, 2): case R(3, 3, 14, 0, 6): return !write && ((k >> 1) & 1); /* CNTVCT */
    case R(3, 3, 14, 3, 0): case R(3, 3, 14, 3, 1): case R(3, 3, 14, 3, 2): return (k >> 8) & 1; /* CNTV_* */
    case R(3, 3, 14, 2, 0): case R(3, 3, 14, 2, 1): case R(3, 3, 14, 2, 2): return (k >> 9) & 1; /* CNTP_* */
    default: return 0;
    }
}

/* Returns 0 and sets *v, or -1 if the register does not exist. */
static int read_reg(HvCpu *cpu, uint32_t reg, uint64_t *v) {
    HvMachine *m = cpu->m;
    switch (reg) {
    case R(3, 3, 4, 2, 0): *v = cpu->nzcv & 0xf0000000; return 0;
    case R(3, 3, 4, 2, 1): *v = cpu->daif; return 0;
    case R(3, 0, 4, 2, 2): *v = (uint64_t)cpu->el << 2; return 0;      /* CurrentEL */
    case R(3, 0, 4, 2, 0): *v = cpu->spsel; return 0;
    case R(3, 0, 4, 2, 3): *v = cpu->pstate_extra & (1u << 22); return 0; /* PAN */
    case R(3, 0, 4, 2, 4): *v = cpu->pstate_extra & (1u << 23); return 0; /* UAO */
    case R(3, 3, 4, 2, 5): *v = cpu->pstate_extra & (1u << 24); return 0; /* DIT */
    case R(3, 3, 4, 2, 6): *v = cpu->pstate_extra & (1u << 12); return 0; /* SSBS */
    /* FPCR/FPSR live in the host registers while the guest runs (hv_fp_enter). */
    case R(3, 3, 4, 4, 0): __asm__ volatile("mrs %0, fpcr" : "=r"(*v)); return 0;
    case R(3, 3, 4, 4, 1): __asm__ volatile("mrs %0, fpsr" : "=r"(*v)); return 0;
    case R(3, 0, 4, 1, 0): *v = cpu->spsel ? cpu->sp_el0 : cpu->sp; return 0; /* SP_EL0 */
    case R(3, 0, 4, 0, 0): *v = cpu->spsr_el1; return 0;
    case R(3, 0, 4, 0, 1): *v = cpu->elr_el1; return 0;
    case R(3, 0, 1, 0, 0): *v = cpu->sctlr_el1; return 0;
    case R(3, 0, 1, 0, 1): *v = cpu->actlr_el1; return 0;
    case R(3, 0, 1, 0, 2): *v = cpu->cpacr_el1; return 0;
    case R(3, 0, 2, 0, 0): *v = cpu->ttbr0_el1; return 0;
    case R(3, 0, 2, 0, 1): *v = cpu->ttbr1_el1; return 0;
    case R(3, 0, 2, 0, 2): *v = cpu->tcr_el1; return 0;
    case R(3, 0, 5, 1, 0): *v = cpu->afsr0_el1; return 0;
    case R(3, 0, 5, 1, 1): *v = cpu->afsr1_el1; return 0;
    case R(3, 0, 5, 2, 0): *v = cpu->esr_el1; return 0;
    case R(3, 0, 6, 0, 0): *v = cpu->far_el1; return 0;
    case R(3, 0, 7, 4, 0): *v = cpu->par_el1; return 0;
    case R(3, 0, 10, 2, 0): *v = cpu->mair_el1; return 0;
    case R(3, 0, 10, 3, 0): *v = cpu->amair_el1; return 0;
    case R(3, 0, 12, 0, 0): *v = cpu->vbar_el1; return 0;
    case R(3, 0, 12, 1, 0): /* ISR_EL1: interrupts pending at the CPU, masked or not */
        *v = (cpu->pc_state && cpu->pc_state->irq_line ? 1u << 7 : 0) | (cpu->pc_state && cpu->pc_state->fiq_line ? 1u << 6 : 0);
        return 0;
    case R(3, 0, 13, 0, 1): *v = cpu->contextidr_el1; return 0;
    case R(3, 0, 13, 0, 4): *v = cpu->tpidr_el1; return 0;
    case R(3, 3, 13, 0, 2): *v = cpu->tpidr_el0; return 0;
    case R(3, 3, 13, 0, 3): *v = cpu->tpidrro_el0; return 0;
    case R(3, 0, 14, 1, 0): *v = cpu->cntkctl_el1; return 0;
    case R(2, 0, 0, 2, 2): *v = cpu->mdscr_el1; return 0;
    case R(2, 0, 1, 1, 4): *v = 0x8; return 0;                           /* OSLSR_EL1: OS lock implemented, unlocked */
    case R(3, 2, 0, 0, 0): *v = cpu->csselr_el1; return 0;

    /* Identification */
    case R(3, 0, 0, 0, 0): *v = MIDR; return 0;
    case R(3, 0, 0, 0, 5): *v = cpu->mpidr; return 0;
    case R(3, 0, 0, 0, 6): *v = 0; return 0;                             /* REVIDR */
    case R(3, 0, 0, 4, 0): {
#ifdef __ANDROID__
        uint64_t pfr0, isar0, isar1, dczid;
        hv_android_id_regs(&pfr0, &isar0, &isar1, &dczid);
        *v = pfr0;
#else
        *v = ID_AA64PFR0;
#endif
        return 0;
    }
    case R(3, 0, 0, 5, 0): *v = ID_AA64DFR0; return 0;
    case R(3, 0, 0, 6, 0): {
#ifdef __ANDROID__
        uint64_t pfr0, isar0, isar1, dczid;
        hv_android_id_regs(&pfr0, &isar0, &isar1, &dczid);
        *v = isar0;
#else
        *v = ID_AA64ISAR0;
#endif
        return 0;
    }
    case R(3, 0, 0, 6, 1): {
#ifdef __ANDROID__
        uint64_t pfr0, isar0, isar1, dczid;
        hv_android_id_regs(&pfr0, &isar0, &isar1, &dczid);
        *v = isar1;
#else
        *v = ID_AA64ISAR1;
#endif
        return 0;
    }
    case R(3, 0, 0, 7, 0): *v = ID_AA64MMFR0; return 0;
    case R(3, 0, 0, 7, 1): *v = ID_AA64MMFR1; return 0;
    case R(3, 3, 0, 0, 1): *v = CTR_EL0; return 0;
    case R(3, 3, 0, 0, 7): {
        /* DCZID: 64-byte DC ZVA, whatever the host's block. Translated code runs DC ZVA natively only when the
           host's block is 64 bytes too (translate.c host_zva_is_64); otherwise the SYS helper zeroes 64 bytes. */
        *v = 4;
        return 0;
    }
    case R(3, 1, 0, 0, 1): *v = CLIDR; return 0;
    case R(3, 1, 0, 0, 7): *v = 0; return 0;                             /* AIDR */
    case R(3, 1, 0, 0, 0):                                               /* CCSIDR for CSSELR's level */
        *v = (cpu->csselr_el1 >> 1) == 0 ? (127u << 13 | 7u << 3 | 2) : (2047u << 13 | 15u << 3 | 2);
        return 0;

    /* Generic timer */
    case R(3, 3, 14, 0, 0): *v = CNTFRQ; return 0;
    case R(3, 3, 14, 0, 1): case R(3, 3, 14, 0, 5): *v = counter(); return 0;
    case R(3, 3, 14, 0, 2): case R(3, 3, 14, 0, 6): *v = counter() - cpu->cntvoff; return 0;
    case R(3, 3, 14, 2, 0): *v = (uint32_t)(cpu->cntp_cval - counter()); return 0;
    case R(3, 3, 14, 2, 1): *v = timer_ctl(cpu->cntp_ctl, cpu->cntp_cval, counter()); return 0;
    case R(3, 3, 14, 2, 2): *v = cpu->cntp_cval; return 0;
    case R(3, 3, 14, 3, 0): *v = (uint32_t)(cpu->cntv_cval - (counter() - cpu->cntvoff)); return 0;
    case R(3, 3, 14, 3, 1): *v = timer_ctl(cpu->cntv_ctl, cpu->cntv_cval, counter() - cpu->cntvoff); return 0;
    case R(3, 3, 14, 3, 2): *v = cpu->cntv_cval; return 0;
    }
    /* GIC CPU interface (ICC_*_EL1): CRn 12, CRm 8..12, and ICC_PMR_EL1. */
    if (reg == R(3, 0, 4, 6, 0) || ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 12 && ((reg >> 3) & 15) >= 8)) {
        *v = m->icc_read ? m->icc_read(m, cpu, reg) : 0; /* the GIC locks itself */
        return 0;
    }
    /* The rest of the ID space reads as zero; so do debug and PMU registers. */
    if ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 0 && ((reg >> 3) & 15) >= 1) {
        *v = 0;
        return 0;
    }
    if ((reg >> 14) == 2 || (((reg >> 7) & 15) == 9 && (reg >> 14) == 3)) {
        *v = 0;
        return 0;
    }
    /* Apple implementation-defined registers (op0 3, CRn 15). The vmapple
       kernel reads error-status registers there (S3_6_C15_C0_0, S3_3_C15_C8_0..)
       when it reports a machine error; zero means no error recorded. */
    if ((reg >> 14) == 3 && ((reg >> 7) & 15) == 15) {
        if (m->log) fprintf(stderr, "hengevm: read of implementation-defined S3_%u_C15_C%u_%u = 0\n", (reg >> 11) & 7,
                            (reg >> 3) & 15, reg & 7);
        *v = 0;
        return 0;
    }
    return -1;
}

static int write_reg(HvCpu *cpu, uint32_t reg, uint64_t v) {
    HvMachine *m = cpu->m;
    switch (reg) {
    case R(3, 3, 4, 2, 0): cpu->nzcv = v & 0xf0000000; return 0;
    case R(3, 3, 4, 2, 1): cpu->daif = v & HV_PSTATE_DAIF; return 0;
    case R(3, 0, 4, 2, 0): hv_sp_switch(cpu, cpu->el, v & 1); return 0;
    case R(3, 0, 4, 2, 3): hv_pstate_set(cpu, (hv_pstate_get(cpu) & ~(1ull << 22)) | (v & (1u << 22))); return 0;
    case R(3, 0, 4, 2, 4): cpu->pstate_extra = (cpu->pstate_extra & ~(1ull << 23)) | (v & (1u << 23)); return 0;
    case R(3, 3, 4, 2, 5): cpu->pstate_extra = (cpu->pstate_extra & ~(1ull << 24)) | (v & (1u << 24)); return 0;
    case R(3, 3, 4, 2, 6): cpu->pstate_extra = (cpu->pstate_extra & ~(1ull << 12)) | (v & (1u << 12)); return 0;
    case R(3, 3, 4, 4, 0): v &= 0x07ff9f00; __asm__ volatile("msr fpcr, %0" ::"r"(v)); return 0;
    case R(3, 3, 4, 4, 1): v &= 0xf800009f; __asm__ volatile("msr fpsr, %0" ::"r"(v)); return 0;
    case R(3, 0, 4, 1, 0):
        if (!cpu->spsel) return -1; /* SP_EL0 is not accessible as a sysreg while it is the SP */
        cpu->sp_el0 = v;
        return 0;
    case R(3, 0, 4, 0, 0): cpu->spsr_el1 = v; return 0;
    case R(3, 0, 4, 0, 1): cpu->elr_el1 = v; return 0;
    case R(3, 0, 1, 0, 0): { /* SCTLR: xnu flips the PAC enables (EnIA/IB/DA/DB) on every process switch */
        v = hv_sctlr_fixed(v);
        uint64_t changed = cpu->sctlr_el1 ^ v;
        cpu->sctlr_el1 = v;
        if (changed & (1u | 1u << 19 | 1u << 24 | 1u << 25)) { /* M, WXN, E0E, EE: what translations depend on */
            cpu->m->stats.flush_why[2]++;
            hv_tlb_flush(cpu);
            __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED); /* the block's chained exit must not follow the old mapping */
        }
        return 0;
    }
    case R(3, 0, 1, 0, 1): cpu->actlr_el1 = v; return 0;
    case R(3, 0, 1, 0, 2): cpu->cpacr_el1 = v; return 0;
    case R(3, 0, 2, 0, 0): { /* a process switch */
        uint64_t old = cpu->ttbr0_el1;
        cpu->ttbr0_el1 = v;
        if (old != v) cpu->ttbr0_changed_at = mach_absolute_time();
        if (cpu->m->stats_interval && hv_flush_done_slot >= 0 && cpu->ttbr0_changed_at - hv_flush_done_at < 480)
            __atomic_add_fetch(&cpu->m->stats.done_pc[hv_flush_done_slot].then_switch, 1, __ATOMIC_RELAXED);
        hv_flush_done_slot = -1;
        hv_tlb_switch_user(cpu, old, v);
        hv_ijc_switch(cpu);
        return 0;
    }
    case R(3, 0, 2, 0, 1): { /* TTBR1: rewritten unchanged on context switches; its ASID field only counts with TCR.A1 */
        uint64_t changed = (cpu->ttbr1_el1 ^ v) & ((cpu->tcr_el1 >> 22) & 1 ? ~0ull : 0x0000ffffffffffffull);
        cpu->ttbr1_el1 = v;
        if (changed) cpu->m->stats.flush_why[3]++, hv_tlb_flush(cpu);
        return 0;
    }
    case R(3, 0, 2, 0, 2):
        if (cpu->tcr_el1 != v) {
            cpu->tcr_el1 = v;
            cpu->m->stats.flush_why[4]++;
            hv_tlb_flush(cpu);
        }
        return 0;
    case R(3, 0, 5, 1, 0): cpu->afsr0_el1 = v; return 0;
    case R(3, 0, 5, 1, 1): cpu->afsr1_el1 = v; return 0;
    case R(3, 0, 5, 2, 0): cpu->esr_el1 = v; return 0;
    case R(3, 0, 6, 0, 0): cpu->far_el1 = v; return 0;
    case R(3, 0, 7, 4, 0): cpu->par_el1 = v; return 0;
    case R(3, 0, 10, 2, 0):
        if (cpu->mair_el1 != v) {
            cpu->mair_el1 = v;
            cpu->m->stats.flush_why[5]++;
            hv_tlb_flush(cpu);
        }
        return 0;
    case R(3, 0, 10, 3, 0): cpu->amair_el1 = v; return 0;
    case R(3, 0, 12, 0, 0): cpu->vbar_el1 = v & ~0x7ffull; return 0;
    case R(3, 0, 13, 0, 1): cpu->contextidr_el1 = v; return 0;
    case R(3, 0, 13, 0, 4): cpu->tpidr_el1 = v; return 0;
    case R(3, 3, 13, 0, 2): cpu->tpidr_el0 = v; return 0;
    case R(3, 3, 13, 0, 3): cpu->tpidrro_el0 = v; return 0;
    case R(3, 0, 14, 1, 0): cpu->cntkctl_el1 = v; cpu->el0_cnt = (uint32_t)(v & 3); return 0;
    case R(2, 0, 0, 2, 2): cpu->mdscr_el1 = v; return 0;
    case R(3, 2, 0, 0, 0): cpu->csselr_el1 = v & 0xf; return 0;
    case R(3, 3, 14, 2, 0): cpu->cntp_cval = counter() + (uint64_t)(int64_t)(int32_t)v; break;
    case R(3, 3, 14, 2, 1): cpu->cntp_ctl = v & 3; break;
    case R(3, 3, 14, 2, 2): cpu->cntp_cval = v; break;
    case R(3, 3, 14, 3, 0): cpu->cntv_cval = counter() - cpu->cntvoff + (uint64_t)(int64_t)(int32_t)v; break;
    case R(3, 3, 14, 3, 1): cpu->cntv_ctl = v & 3; break;
    case R(3, 3, 14, 3, 2): cpu->cntv_cval = v; break;
    default: goto other;
    }
    /* Timer outputs follow their registers at once, as in hardware: a masked
       timer must drop its line before the handler's EOI. Updating only the
       GIC timer line avoids acquiring dev_mu and polling all devices on CPU 0. */
    if (m->timer_tick) m->timer_tick(m, cpu);
    else if (m->tick) m->tick(m, cpu);
    return 0;
other:
    /* PAuth key registers (CRn 2, CRm 1..3): kept, never used, since signing is a no-op. */
    if ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 2 && ((reg >> 3) & 15) >= 1 &&
        ((reg >> 3) & 15) <= 3)
        return 0;
    if (reg == R(3, 0, 4, 6, 0) ||
        ((reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 12 && ((reg >> 3) & 15) >= 8)) {
        if (m->icc_write) m->icc_write(m, cpu, reg, v);
        return 0;
    }
    /* Debug and PMU registers: ignored. */
    if ((reg >> 14) == 2 || (((reg >> 7) & 15) == 9 && (reg >> 14) == 3)) return 0;
    /* Apple implementation-defined registers (op0 3, CRn 15): ignored, see read_reg. */
    if ((reg >> 14) == 3 && ((reg >> 7) & 15) == 15) {
        if (m->log) fprintf(stderr, "hengevm: write to implementation-defined S3_%u_C15_C%u_%u ignored\n", (reg >> 11) & 7,
                            (reg >> 3) & 15, reg & 7);
        return 0;
    }
    return -1;
}

/* PAuth keys read back as zero. */
static int is_pauth_key(uint32_t reg) {
    return (reg >> 14) == 3 && ((reg >> 11) & 7) == 0 && ((reg >> 7) & 15) == 2 && ((reg >> 3) & 15) >= 1 &&
           ((reg >> 3) & 15) <= 3;
}

int hv_sysreg_mrs(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t reg = (insn >> 5) & 0xffff;
    int rt = insn & 0x1f;
    if (cpu->el == 0 && !el0_allowed(cpu, reg, 0)) return undefined(cpu, pc);
    uint64_t v;
    if (is_pauth_key(reg)) v = 0;
    else if (read_reg(cpu, reg, &v) != 0) return undefined(cpu, pc);
    if (cpu->m->log >= 3)
        fprintf(stderr, "mrs S%u_%u_C%u_C%u_%u = %llx pc %llx el%u\n", reg >> 14, (reg >> 11) & 7, (reg >> 7) & 15,
                (reg >> 3) & 15, reg & 7, (unsigned long long)v, (unsigned long long)pc, cpu->el);
    if (rt != 31) cpu->x[rt] = v;
    return 0;
}

/* Blocks carry on after most MSRs (see the translator), so an interrupt this
   write let through (unmasking, or a GIC register raising a line) must make
   the block leave at its next exit for the dispatcher to take it. */
static void irq_check(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    (void)m;
    if (p && ((p->irq_line && !(cpu->daif & HV_PSTATE_I)) || (p->fiq_line && !(cpu->daif & HV_PSTATE_F)))) {
        __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED);
        if (m->stats_interval) m->stats.kick_src[4]++;
    }
}

int hv_sysreg_msr(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    if (((insn >> 19) & 3) == 0) { /* MSR (immediate) to a PSTATE field */
        uint32_t op1 = (insn >> 16) & 7, op2 = (insn >> 5) & 7, imm = (insn >> 8) & 0xf;
        uint32_t field = op1 << 3 | op2;
        if (cpu->el == 0 && field > 002 && field != 036 && field != 037 && field != 031 && field != 032) return undefined(cpu, pc);
        if (cpu->el == 0 && (field == 036 || field == 037) && !((cpu->sctlr_el1 >> 9) & 1)) return undefined(cpu, pc);
        switch (field) {
        case 000: cpu->nzcv ^= 1u << 29; return 0;                                  /* CFINV */
        case 001: {                                                                 /* XAFLAG */
            uint64_t f = cpu->nzcv, z = f >> 30 & 1, cf = f >> 29 & 1;
            cpu->nzcv = (f & ~0xf0000000ull) | ((cf | z) ^ 1) << 31 | (z & cf) << 30 | (cf | z) << 29 | ((cf ^ 1) & z) << 28;
            return 0;
        }
        case 002: {                                                                 /* AXFLAG */
            uint64_t f = cpu->nzcv, z = f >> 30 & 1, cf = f >> 29 & 1, v = f >> 28 & 1;
            cpu->nzcv = (f & ~0xf0000000ull) | (z | v) << 30 | (cf & (v ^ 1)) << 29;
            return 0;
        }
        case 005: hv_sp_switch(cpu, cpu->el, imm & 1); break;                       /* SPSel */
        case 036: cpu->daif |= (uint64_t)imm << 6; break;                           /* DAIFSet */
        case 037: cpu->daif &= ~((uint64_t)imm << 6); break;                        /* DAIFClr */
        case 004: write_reg(cpu, R(3, 0, 4, 2, 3), (uint64_t)(imm & 1) << 22); break; /* PAN */
        case 003: write_reg(cpu, R(3, 0, 4, 2, 4), (uint64_t)(imm & 1) << 23); break; /* UAO */
        case 032: write_reg(cpu, R(3, 3, 4, 2, 5), (uint64_t)(imm & 1) << 24); break; /* DIT */
        case 031: write_reg(cpu, R(3, 3, 4, 2, 6), (uint64_t)(imm & 1) << 12); break; /* SSBS */
        default: return undefined(cpu, pc);
        }
        irq_check(cpu);
        return 0;
    }
    uint32_t reg = (insn >> 5) & 0xffff;
    int rt = insn & 0x1f;
    if (cpu->m->log >= 3)
        fprintf(stderr, "msr S%u_%u_C%u_C%u_%u = %llx pc %llx el%u\n", reg >> 14, (reg >> 11) & 7, (reg >> 7) & 15,
                (reg >> 3) & 15, reg & 7, (unsigned long long)(rt == 31 ? 0 : cpu->x[rt]), (unsigned long long)pc,
                cpu->el);
    if (cpu->el == 0 && !el0_allowed(cpu, reg, 1)) return undefined(cpu, pc);
    if (write_reg(cpu, reg, rt == 31 ? 0 : cpu->x[rt]) != 0) return undefined(cpu, pc);
    irq_check(cpu);
    return 0;
}

/* One TLBI, applied to one CPU's TLB and indirect-branch cache. */
/* pc: where the guest did it (0: another CPU's request). Not cpu->pc, which is where this CPU last left translated code: with that,
   HV_SWITCH_FLUSH hardly ever knew xnu's switch path again (until 2026-12-23). */
void hv_tlbi_apply(HvCpu *cpu, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt, uint64_t pc) {
    /* VAE1, VAAE1, VALE1, VAALE1 (and their IS/OS forms) name one page:
       Xt[43:0] is VA[55:12]. Everything else (all, by ASID, ranges) drops it all. */
    int by_va = crn == 8 && op1 == 0 && (crm == 1 || crm == 3 || crm == 7) && (op2 & 1);
    int by_asid = crn == 8 && op1 == 0 && (crm == 1 || crm == 3 || crm == 7) && op2 == 2; /* ASIDE1: non-global (user) entries */
    /* RVAE1, RVAAE1, RVALE1, RVAALE1 (IS/OS/local): xnu uses these for every
       multi-page unmap. Xt: ASID[63:48], TG[47:46], SCALE[45:44], NUM[43:39],
       BaseADDR[36:0] in granule units; (NUM+1) << (5*SCALE+1) granules. */
    int by_range = crn == 8 && op1 == 0 && (crm == 2 || crm == 5 || crm == 6) && (op2 & 1);
    if (by_range) {
        uint32_t tg = (xt >> 46) & 3;
        int shift = tg == 1 ? 12 : tg == 2 ? 14 : tg == 3 ? 16 : 0;
        uint64_t pages = (((xt >> 39) & 31) + 1) << (5 * ((xt >> 44) & 3) + 1);
        int all_asids = op2 == 3 || op2 == 7;
        /* BaseADDR is VA[36+shift:shift], sign-extended so TTBR1 ranges come out as kernel VAs. */
        uint64_t va = shift ? (uint64_t)((int64_t)((xt & 0x1fffffffffull) << (64 - 37)) >> (64 - 37 - shift)) : 0;
        uint64_t len = shift ? pages << shift : 0;
        if (!shift || len > (256ull << HV_TLB_PAGE_BITS)) {
            /* Reserved granule: everything. A big range: what of that half lies in it. */
            if (!shift) cpu->m->stats.flush_why[6]++, hv_tlb_flush(cpu);
            else if ((va >> 55) & 1) hv_tlb_flush_kernel_range(cpu, va, len);
            else {
                hv_tlb_flush_user_range(cpu, va, len);
                hv_tlb_stash_drop(cpu, all_asids ? -1 : (int)(xt >> 48));
                cpu->m->stats.reset_why[7]++;
                hv_ijc_drop_range(cpu, va, len, all_asids ? -1 : (int)(xt >> 48));
            }
        } else {
            uint64_t first = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
            for (uint64_t p = first; p < va + len; p += 1ull << HV_TLB_PAGE_BITS)
                hv_tlb_flush_va_asid(cpu, p, all_asids ? -1 : (int)(xt >> 48));
        }
        return;
    }
    if (by_va) {
        uint64_t va = (uint64_t)((int64_t)((xt & 0xfffffffffffull) << 20) >> 8);
        int all_asids = op2 == 3 || op2 == 7; /* VAAE1, VAALE1 */
        hv_tlb_flush_va_page(cpu, va, all_asids ? -1 : (int)(xt >> 48));
    } else if (by_asid) {
        hv_tlb_flush_user(cpu);
        hv_tlb_stash_drop(cpu, (int)(xt >> 48));
        cpu->m->stats.reset_why[1]++;
        if (cpu->m->stats_interval) cpu->m->stats.ijc_reset_kind[2]++;
        hv_ijc_drop_asid(cpu, (uint16_t)(xt >> 48));
    } else {
        if (cpu->m->log >= 2)
            fprintf(stderr, "tlbi-all S1_%u_C%u_C%u_%u pc %llx\n", op1, crn, crm, op2, (unsigned long long)pc);
        cpu->m->stats.flush_why[crm == 7 ? 0 : 1]++;
        uint64_t since_switch = crm == 7 ? mach_absolute_time() - cpu->ttbr0_changed_at : ~0ull; /* 24 MHz ticks */
        /* HV_SWITCH_FLUSH=1 (testing): macOS 27's xnu follows a process switch between two shared regions with a
           local TLBI VMALLE1, to drop the old region's global entries. Here every process's user entries are put
           aside under its own TTBR0 and its cached branch targets under its own ASID, so nothing of the old one
           can be seen; such a flush, within 20 us of a TTBR0 change, is left out. */
        /* HV_SWITCH_FLUSH=2: one in 32 is checked first (hv_tlb_check_all, too slow for all of macOS 27's ~800/s) and done
           if any entry kept no longer matches the page tables. */
        /* HV_SWITCH_FLUSH=3: under emulation the same flush often comes later than 20 us (the phone: 30-100/s at
           20-1000 us, each emptying every TLB and branch cache of the CPU): up to 1 ms it is left out too, if it is at
           a PC already seen within 20 us of a TTBR0 change, i.e. the same instruction in xnu's switch path. */
        /* HV_SWITCH_FLUSH=4 (trying out; 3 is the default): the same instruction also runs right before a TTBR0 change, or more than
           1 ms after one (macOS 26 on the phone: 100-200/s done at its PC, about half followed by the switch within
           20 us, beside 350-800/s left out in the order above). So once a PC has been seen 16 times within 20 us after
           a TTBR0 change, a flush there is left out whenever it comes, as above (one in 32 checked first). Only
           kernel PCs are counted (iBoot's took all the places before, and 3 never left out a late one). */
        static _Thread_local uint32_t nth;
        int knob = hv_knob[HV_K_SWITCHFLUSH];
        uint32_t seen = 0;
        if (crm == 7 && knob >= 3) {
            if (since_switch < 480) hv_switch_pc_note(cpu->m, pc);
            seen = hv_switch_pc_count(cpu->m, pc);
        }
        int late = knob >= 3 && seen && since_switch >= 480 && since_switch < 24000;
        int switch_pc = knob >= 4 && seen >= 16;
        if (crm == 7 && knob && (since_switch < 480 || late || switch_pc) &&
            (knob < 2 || (nth++ & 31) || !hv_tlb_check_all(cpu))) {
            if (cpu->m->stats_interval) cpu->m->stats.flush_skipped++, cpu->m->stats.flush_skipped_late += (uint64_t)(late || switch_pc);
            return;
        }
        if (crm == 7 && cpu->m->stats_interval && (pc >> 63)) { /* where the kernel's done come from, and whether a process switch follows */
            int known = seen != 0;
            hv_flush_done_slot = -1;
            for (int i = 0; i < 8; i++) {
                uint64_t *slot_pc = &cpu->m->stats.done_pc[i].pc, zero = 0;
                if (*slot_pc == pc || (!*slot_pc && __atomic_compare_exchange_n(slot_pc, &zero, pc, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))) {
                    __atomic_add_fetch(&cpu->m->stats.done_pc[i].n, 1, __ATOMIC_RELAXED);
                    if (known) __atomic_add_fetch(&cpu->m->stats.done_pc[i].known, 1, __ATOMIC_RELAXED);
                    hv_flush_done_slot = i;
                    break;
                }
            }
            hv_flush_done_at = mach_absolute_time();
        }
        if (crm == 7 && cpu->m->stats_interval) {
            uint64_t dt = since_switch;
            cpu->m->stats.flush_after_switch[dt < 48 ? 0 : dt < 480 ? 1 : dt < 4800 ? 2 : 3]++;
            for (int i = 0; i < 8 && dt < 480; i++) { /* where the ones right after a switch come from */
                uint64_t *slot_pc = &cpu->m->stats.flush_pc[i].pc;
                if (*slot_pc == pc) { __atomic_add_fetch(&cpu->m->stats.flush_pc[i].n, 1, __ATOMIC_RELAXED); break; }
                uint64_t zero = 0;
                if (!*slot_pc && __atomic_compare_exchange_n(slot_pc, &zero, pc, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                    __atomic_add_fetch(&cpu->m->stats.flush_pc[i].n, 1, __ATOMIC_RELAXED);
                    break;
                }
            }
        }
        hv_tlb_flush(cpu);
    }
}

/* Translations are never out of date: CPU writes to code pages and device DMA drop them as
   they happen. So IC IVAU has nothing to do, though xnu issues it for pages nobody wrote, and
   dropping them there meant translating them all again and every CPU's branch cache starting
   over. HV_IC_IVAU: as before. */
int hv_ic_ivau_drops(void) {
    static int v = -1;
    if (v < 0) v = getenv("HV_IC_IVAU") != NULL;
    return v;
}

int hv_sysreg_sys(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t op1 = (insn >> 16) & 7, crn = (insn >> 12) & 0xf, crm = (insn >> 8) & 0xf, op2 = (insn >> 5) & 7;
    int rt = insn & 0x1f;
    uint64_t xt = rt == 31 ? 0 : cpu->x[rt];
    if (crn == 7 && op1 == 3 && crm == 4 && op2 == 1) { /* DC ZVA */
        if (cpu->el == 0 && !((cpu->sctlr_el1 >> 14) & 1)) return undefined(cpu, pc);
        static const uint8_t zero[64];
        return hv_vmem_xfer(cpu, xt & ~63ull, (void *)zero, 64, 1, cpu->el, pc);
    }
    if (crn == 7 && op1 == 3 && crm == 5 && op2 == 1) { /* IC IVAU: just the page holding the address */
        if (!hv_ic_ivau_drops()) return 0;
        HvWalk w;
        hv_mmu_walk(cpu, xt, HV_ACC_READ, cpu->el, &w);
        if (!w.fsc) hv_invalidate_code(cpu->m, w.pa);
        return 0;
    }
    if (crn == 7 && (crm == 1 || crm == 5)) { /* IC IALLUIS, IALLU */
        /* Translations are never out of date: CPU writes to code pages and device
           DMA drop them as they happen. Dropping them all here cost a full round of
           translating everything again, many times a boot. HV_IC_FLUSH: as before. */
        static int flush = -1;
        if (flush < 0) flush = getenv("HV_IC_FLUSH") != NULL;
        cpu->m->stats.flush_ic++;
        if (flush) cpu->m->flush_pending = 1;
        return 0;
    }
    if (crn == 7 && crm == 8 && op1 == 0 && op2 <= 3) { /* AT S1E1R, S1E1W, S1E0R, S1E0W */
        if (cpu->el == 0) return undefined(cpu, pc);
        HvWalk w;
        hv_mmu_walk(cpu, xt, (op2 & 1) ? HV_ACC_WRITE : HV_ACC_READ, op2 >= 2 ? 0 : 1, &w);
        if (w.fsc) cpu->par_el1 = 1 | (uint64_t)w.fsc << 1 | (uint64_t)w.s1ptw << 9 | 1ull << 11;
        else cpu->par_el1 = (w.pa & 0x0000fffffffff000ull) | (uint64_t)w.attr << 56 | 3u << 7;
        return 0;
    }
    if (crn == 8 || crn == 9) { /* TLBI */
        if (cpu->el == 0) return undefined(cpu, pc);
        /* The shareable forms (IS, OS: CRm 1, 2, 3, 5) reach every CPU: each does
           it to its own TLB, and this one waits until they have (a TLBI has
           finished for everyone once the DSB after it completes). */
        HvMachine *m = cpu->m;
        hv_tlbi_apply(cpu, op1, crn, crm, op2, xt, pc);
        int broadcast = (crm == 1 || crm == 2 || crm == 3 || crm == 5) && m && m->ncpus > 1;
        if (broadcast) {
            /* One page or a small range (the common cases): the others' TLB
               entries, stashed entries and cached branch targets for it go from
               here (hv_tlbi_drop_remote_va), with nobody waited for unless a page
               walk or cache fill of theirs raced; one that may be running code
               from the page is made to leave its block. */
            int by_va = crn == 8 && op1 == 0 && (crm == 1 || crm == 3) && (op2 & 1);
            uint64_t va = (uint64_t)((int64_t)((xt & 0xfffffffffffull) << 20) >> 8);
            int asid = op2 == 3 || op2 == 7 ? -1 : (int)(xt >> 48);
            /* A small range (RVAE1IS and kin): page by page, the same way. */
            uint64_t npages = 0;
            int by_range = crn == 8 && op1 == 0 && (crm == 2 || crm == 5) && (op2 & 1);
            if (by_range && ((xt >> 46) & 3) == 2) { /* 16 KB granule, as xnu uses */
                npages = (((xt >> 39) & 31) + 1) << (5 * ((xt >> 44) & 3) + 1);
                va = (uint64_t)((int64_t)((xt & 0x1fffffffffull) << (64 - 37)) >> (64 - 37 - 14));
                /* HV_RANGE_DROP=N: ranges up to N pages are done from here too, in one pass (hv_tlbi_drop_remote_range) */
                if (npages > (hv_knob[HV_K_RANGEDROP] > 32 ? (uint64_t)hv_knob[HV_K_RANGEDROP] : 32)) npages = 0;
            } else if (by_va) {
                npages = 1;
            }
            uint64_t seq[HV_MAX_CPUS] = {0};
            for (int i = 0; i < m->ncpus; i++) {
                HvCpu *c = m->cpus[i];
                if (!c || c == cpu) continue;
                /* Done from here entirely if it can be; else c does it, and we wait.
                   A drop that raced a page walk or cache fill of c's (they are
                   short) is tried again a few times first. */
                int done = npages > 0, why = !npages ? (by_range ? 1 : 2) : 0;
                int live = 0;
                if (done && npages > 1 && hv_knob[HV_K_RANGEDROP] > 0) {
                    int r = 0;
                    for (int t = 0; t < 4 && (r = hv_tlbi_drop_remote_range(c, va, npages, asid, &live)) == 0; t++)
                        for (int s = 0; s < 64; s++) __asm__ volatile("yield");
                    done = r == 1;
                    if (r < 0) why = 3;
                }
                else for (uint64_t p = 0; done && p < npages; p++) {
                    uint64_t pva = va + (p << HV_TLB_PAGE_BITS);
                    int r = 0;
                    for (int t = 0; t < 4 && (r = hv_tlbi_drop_remote_va(c, pva, asid, &live)) == 0; t++)
                        for (int s = 0; s < 64; s++) __asm__ volatile("yield");
                    done = r == 1;
                    if (r < 0) why = 3;
                }
                if (done) {
                    /* It had the page mapped for data: an access that passed its check before the drop may still be under
                       way (its thread asleep, at worst), and the guest is about to give the page to someone else. As the
                       DSB after a TLBI does, wait until it is past that: out of the block it was in. */
                    if (live && __atomic_load_n(&c->pc_state->tlb_live, __ATOMIC_SEQ_CST)) {
                        if (m->stats_interval) m->stats.drop_live++;
                        if (hv_knob[HV_K_TLBIWAIT]) seq[i] = hv_cpu_post(c, 0);
                    }
                    continue;
                }
                if (m->stats_interval) m->stats.posted_kind[why]++;
                seq[i] = hv_cpu_post_tlbi(c, op1, crn, crm, op2, xt);
            }
            for (int i = 0; i < m->ncpus; i++)
                if (seq[i]) hv_cpu_sync(cpu, m->cpus[i], seq[i]);
        }
        return 0;
    }
    if (crn == 7) return 0; /* other cache maintenance: caches are coherent here */
    return undefined(cpu, pc);
}
