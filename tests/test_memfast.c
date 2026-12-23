/* Tests for HV_MEMFAST (reordered HvTlbEntry, x27 TLB base, anchor/addend reuse).
   Compares HV_MEMFAST=0 and HV_MEMFAST=1 across HV_COLD_SMALL=0/1 and HV_TLBT=1/0
   for all load/store kinds, unaligned/page-crossing, last-15-byte recheck,
   PAN + LDTR/STTR + inline MSR PAN, mid-block TLBI, cross-CPU mapping change,
   code-page write (SMC), MMIO, save/load cross-mode, and hot-word reduction. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "dispatch.h"
#include "machine.h"
#include "mmu.h"
#include "state_io.h"
#include "sysreg.h"
#include "translate.h"

#define RAM_PA   0x40000000ull
#define RAM_SIZE (16u << 20)
#define MMIO_PA  0x20000000ull
#define PG16     16384ull

#define AF    (1ull << 10)
#define PAGE  3ull
#define SH_IS (3ull << 8)
#define AP(x) ((uint64_t)(x) << 6)
#define PXN   (1ull << 53)
#define UXN   (1ull << 54)

static HvMachine *g_m;
static HvCpu *g_cpu0, *g_cpu1;
static uint8_t *g_ram;
static uint64_t g_pt_next;
static int g_checks, g_failures;

/* ---- AArch64 encoders ---- */
static inline uint32_t movz_x(int d, uint16_t imm, int sh) { return 0xd2800000u | ((uint32_t)sh << 21) | ((uint32_t)imm << 5) | (uint32_t)d; }
static inline uint32_t movk_x(int d, uint16_t imm, int sh) { return 0xf2800000u | ((uint32_t)sh << 21) | ((uint32_t)imm << 5) | (uint32_t)d; }
static inline uint32_t mov_x(int d, int m) { return 0xaa0003e0u | ((uint32_t)m << 16) | (uint32_t)d; }
static inline uint32_t add_imm(int d, int n, uint32_t imm) { return 0x91000000u | ((imm & 0xfffu) << 10) | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t nop_i(void) { return 0xd503201fu; }
static inline uint32_t dsb_ish(void) { return 0xd5033b9fu; }
static inline uint32_t isb_i(void) { return 0xd5033fdfu; }
static inline uint32_t tlbi_vae1(int t) { return 0xd5088720u | (uint32_t)t; }
static inline uint32_t tlbi_vae1is(int t) { return 0xd5088320u | (uint32_t)t; }
static inline uint32_t ic_ivau(int t) { return 0xd50b7520u | (uint32_t)t; }
static inline uint32_t msr_pan_imm(int on) { return 0xd500409fu | ((uint32_t)(on & 1) << 8); }
static inline uint32_t mrs_tpidrro(int rt) { return 0xd53bd060u | (uint32_t)rt; }

static inline uint32_t str_imm(int sz, int rt, int rn, uint32_t off) {
    return ((uint32_t)sz << 30) | 0x39000000u | (((off >> sz) & 0xfffu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldr_imm(int sz, int rt, int rn, uint32_t off) {
    return ((uint32_t)sz << 30) | 0x39400000u | (((off >> sz) & 0xfffu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldrs64_imm(int sz, int rt, int rn, uint32_t off) {
    return ((uint32_t)sz << 30) | 0x39800000u | (((off >> sz) & 0xfffu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldrs32_imm(int sz, int rt, int rn, uint32_t off) {
    return ((uint32_t)sz << 30) | 0x39c00000u | (((off >> sz) & 0xfffu) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t str_pre(int sz, int rt, int rn, int imm9) {
    return ((uint32_t)sz << 30) | 0x38000c00u | (((uint32_t)imm9 & 0x1ffu) << 12) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldr_post(int sz, int rt, int rn, int imm9) {
    return ((uint32_t)sz << 30) | 0x38400400u | (((uint32_t)imm9 & 0x1ffu) << 12) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldr_reg(int sz, int rt, int rn, int rm) {
    return ((uint32_t)sz << 30) | 0x38606800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t str_reg(int sz, int rt, int rn, int rm) {
    return ((uint32_t)sz << 30) | 0x38206800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldtr_x(int rt, int rn, int imm9) {
    return 0xf8400800u | (((uint32_t)imm9 & 0x1ffu) << 12) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t sttr_x(int rt, int rn, int imm9) {
    return 0xf8000800u | (((uint32_t)imm9 & 0x1ffu) << 12) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t stp_x(int rt, int rt2, int rn, int off) {
    return 0xa9000000u | ((((uint32_t)(off / 8)) & 0x7fu) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldp_x(int rt, int rt2, int rn, int off) {
    return 0xa9400000u | ((((uint32_t)(off / 8)) & 0x7fu) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t stp_pre_x(int rt, int rt2, int rn, int off) {
    return 0xa9800000u | ((((uint32_t)(off / 8)) & 0x7fu) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldp_post_x(int rt, int rt2, int rn, int off) {
    return 0xa8c00000u | ((((uint32_t)(off / 8)) & 0x7fu) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t stp_w(int rt, int rt2, int rn, int off) {
    return 0x29000000u | ((((uint32_t)(off / 4)) & 0x7fu) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t ldpsw(int rt, int rt2, int rn, int off) {
    return 0x69400000u | ((((uint32_t)(off / 4)) & 0x7fu) << 15) | ((uint32_t)rt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)rt;
}
static inline uint32_t str_q(int qt, int rn, uint32_t off) {
    return 0x3d800000u | (((off >> 4) & 0xfffu) << 10) | ((uint32_t)rn << 5) | (uint32_t)qt;
}
static inline uint32_t ldr_q(int qt, int rn, uint32_t off) {
    return 0x3dc00000u | (((off >> 4) & 0xfffu) << 10) | ((uint32_t)rn << 5) | (uint32_t)qt;
}
static inline uint32_t stp_q(int qt, int qt2, int rn, int off) {
    return 0xad000000u | ((((uint32_t)(off / 16)) & 0x7fu) << 15) | ((uint32_t)qt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)qt;
}
static inline uint32_t ldp_q(int qt, int qt2, int rn, int off) {
    return 0xad400000u | ((((uint32_t)(off / 16)) & 0x7fu) << 15) | ((uint32_t)qt2 << 10) | ((uint32_t)rn << 5) | (uint32_t)qt;
}
static inline uint32_t st1_4q(int vt, int rn) { return 0x4c002000u | ((uint32_t)rn << 5) | (uint32_t)vt; }
static inline uint32_t ld1_4q(int vt, int rn) { return 0x4c402000u | ((uint32_t)rn << 5) | (uint32_t)vt; }
static inline uint32_t ldxr_x(int rt, int rn) { return 0xc85f7c00u | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t stxr_x(int rs, int rt, int rn) { return 0xc8007c00u | ((uint32_t)rs << 16) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t ldaxr_x(int rt, int rn) { return 0xc85ffc00u | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t stlxr_x(int rs, int rt, int rn) { return 0xc800fc00u | ((uint32_t)rs << 16) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t casal_x(int rs, int rt, int rn) { return 0xc8e0fc00u | ((uint32_t)rs << 16) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t caspal_x(int rs, int rt, int rn) { return 0x48e0fc00u | ((uint32_t)rs << 16) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t ldaddal_x(int rs, int rt, int rn) { return 0xf8e00000u | ((uint32_t)rs << 16) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t stlr_x(int rt, int rn) { return 0xc89ffc00u | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t ldar_x(int rt, int rn) { return 0xc8dffc00u | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t stlur_x(int rt, int rn, int imm9) { return 0xd9000000u | (((uint32_t)imm9 & 0x1ffu) << 12) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t ldapur_x(int rt, int rn, int imm9) { return 0xd9400000u | (((uint32_t)imm9 & 0x1ffu) << 12) | ((uint32_t)rn << 5) | (uint32_t)rt; }
static inline uint32_t cbz_x(int rt, int32_t off_w) { return 0xb4000000u | (((uint32_t)off_w & 0x7ffffu) << 5) | (uint32_t)rt; }
static inline uint32_t fmov_d_x(int dd, int xn) { return 0x9e670000u | ((uint32_t)xn << 5) | (uint32_t)dd; }
static inline uint32_t fmov_x_d(int xd, int dn) { return 0x9e660000u | ((uint32_t)dn << 5) | (uint32_t)xd; }

static uint32_t emit_mov64(uint32_t *c, uint32_t i, int rd, uint64_t val) {
    c[i++] = movz_x(rd, (uint16_t)(val & 0xffffu), 0);
    c[i++] = movk_x(rd, (uint16_t)((val >> 16) & 0xffffu), 1);
    c[i++] = movk_x(rd, (uint16_t)((val >> 32) & 0xffffu), 2);
    c[i++] = movk_x(rd, (uint16_t)((val >> 48) & 0xffffu), 3);
    return i;
}

static uint8_t *ram_ptr(uint64_t pa) { return g_ram + (pa - RAM_PA); }
static uint32_t *ram_w(uint64_t pa) { return (uint32_t *)ram_ptr(pa); }
static uint64_t *ram_u64(uint64_t pa) { return (uint64_t *)ram_ptr(pa); }

static uint64_t alloc_pt(void) {
    uint64_t pa = RAM_PA + g_pt_next;
    g_pt_next += PG16;
    memset(ram_ptr(pa), 0, PG16);
    return pa;
}

static uint64_t *map_16k(uint64_t root, uint64_t va, uint64_t pa, uint64_t attrs) {
    uint64_t t = root;
    for (int lvl = 0; lvl < 3; lvl++) {
        int sh = 14 + 11 * (3 - lvl);
        uint64_t *e = &ram_u64(t)[(va >> sh) & (lvl ? 0x7ffu : 1u)]; /* 16 KB granule, 48-bit VA: level 0 has 2 entries */
        if (!(*e & 1)) *e = alloc_pt() | 3;
        t = *e & 0x0000ffffffffc000ull;
    }
    uint64_t *leaf = &ram_u64(t)[(va >> 14) & 0x7ffu];
    *leaf = pa | PAGE | AF | SH_IS | attrs;
    return leaf;
}

/* ---- MMIO logger ---- */
typedef struct { uint64_t off, val; unsigned size, write; } MmioRec;
static MmioRec g_mmio_log[64];
static int g_mmio_n;

static uint64_t mmio_read(void *op, uint64_t off, unsigned size) {
    (void)op;
    uint64_t v = (off * 0x0101010101010101ull) ^ (0xa0u + size);
    if (size < 8) v &= (1ull << (size * 8)) - 1;
    if (g_mmio_n < 64) g_mmio_log[g_mmio_n++] = (MmioRec){off, v, size, 0};
    return v;
}

static void mmio_write(void *op, uint64_t off, uint64_t val, unsigned size) {
    (void)op;
    if (g_mmio_n < 64) g_mmio_log[g_mmio_n++] = (MmioRec){off, val, size, 1};
}

/* ---- Memory layout inside RAM ---- */
#define CODE_PA    (RAM_PA + 0x100000ull)
#define CODE2_PA   (RAM_PA + 0x104000ull)
#define DATA_PA    (RAM_PA + 0x200000ull)
#define DATA2_PA   (RAM_PA + 0x204000ull)
#define DATA3_PA   (RAM_PA + 0x208000ull)
#define SP_PA      (RAM_PA + 0x300000ull)
#define PT_START   0x400000ull

#define DATA_VA    0x0000000100000000ull
#define DATA2_VA   0x0000000100004000ull
#define DATA3_VA   0x0000000100008000ull
#define USER_VA    0x0000000100010000ull
#define CODE_VA    0xfffffe0000100000ull
#define CODE2_VA   0xfffffe0000104000ull
#define SP_VA      0xfffffe0000300000ull
#define MMIO_VA    0xfffffe0000400000ull

static uint64_t g_r0, g_r1;
static uint64_t *g_leaf_data;

static void build_tables(void) {
    g_pt_next = PT_START;
    g_r0 = alloc_pt();
    g_r1 = alloc_pt();
    g_leaf_data = map_16k(g_r0, DATA_VA, DATA_PA, AP(0));
    map_16k(g_r0, DATA2_VA, DATA2_PA, AP(0));
    map_16k(g_r0, DATA3_VA, DATA3_PA, AP(0));
    map_16k(g_r0, USER_VA, DATA3_PA, AP(1)); /* EL0+EL1 RW */
    map_16k(g_r1, CODE_VA, CODE_PA, AP(0));
    map_16k(g_r1, CODE2_VA, CODE2_PA, AP(0));
    map_16k(g_r1, SP_VA, SP_PA, AP(0));
    map_16k(g_r1, MMIO_VA, MMIO_PA, AP(0));
}

static void setup_cpu_mmu(HvCpu *cpu, int el) {
    cpu->mair_el1 = 0x00ff;
    cpu->tcr_el1 = 16 | (2u << 14) | (16u << 16) | (1u << 30) | (5ull << 32);
    cpu->ttbr0_el1 = g_r0;
    cpu->ttbr1_el1 = g_r1;
    cpu->sctlr_el1 |= 1 | (1u << 2) | (1u << 12);
    cpu->cpacr_el1 |= 3u << 20; /* FP/SIMD on: the pair and SIMD programs need it */
    cpu->el = (uint32_t)el;
    hv_tlb_flush(cpu);
    hv_cpu_sync_tlb_base(cpu);
}

static void set_mode(int memfast, int cold_small, int tlbt) {
    hv_knob[HV_K_MEMFAST] = memfast;
    hv_knob[HV_K_COLD_SMALL] = cold_small;
    hv_knob[HV_K_TLBT] = tlbt;
    hv_knob[HV_K_GROUPS] = 1;
    hv_knob[HV_K_RECHECK] = 1;
    hv_knob[HV_K_AHEAD] = 0;
    hv_knob[HV_K_CODEMASK] = 1;
    hv_flush_blocks(g_m);
}

static void seed_data(uint64_t seed) {
    uint8_t *p = ram_ptr(DATA_PA);
    uint64_t s = seed * 0x9e3779b97f4a7c15ull + 1;
    for (size_t i = 0; i < PG16 * 3; i += 8) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        memcpy(p + i, &s, 8);
    }
}

static void check_eq(const char *what, uint64_t got, uint64_t want) {
    g_checks++;
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %#llx, want %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
        g_failures++;
    }
}

static void check_buf(const char *what, const void *got, const void *want, size_t n) {
    g_checks++;
    if (memcmp(got, want, n) != 0) {
        fprintf(stderr, "FAIL %s: buffer mismatch (%zu bytes)\n", what, n);
        g_failures++;
    }
}

static void seed_regs(HvCpu *cpu, uint64_t seed) {
    for (int i = 0; i < 31; i++) cpu->x[i] = seed + (uint64_t)i * 0x0101010101010101ull;
    cpu->x[27] = 0x2727272727272727ull ^ seed;
    cpu->x[18] = 0x1818181818181818ull ^ seed;
    cpu->x[28] = 0x2828282828282828ull ^ seed;
    cpu->x[6]  = 0x0606060606060606ull ^ seed;
    cpu->x[7]  = 0x0707070707070707ull ^ seed;
    cpu->x[15] = 0x1515151515151515ull ^ seed;
    cpu->tpidrro_el0 = 0xfeedfacecafebabeull;
}

typedef struct {
    HvCpu cpu;
    uint8_t data[PG16 * 3];
    uint32_t rc;
    uint64_t mmio_n;
    MmioRec mmio[64];
} Snapshot;

static void compare_snap(const char *name, int cs, int tlbt, const Snapshot *ref, const Snapshot *got) {
    char label[128];
    snprintf(label, sizeof label, "%s cs=%d tlbt=%d rc", name, cs, tlbt);
    check_eq(label, got->rc, ref->rc);
    for (int i = 0; i < 31; i++) {
        snprintf(label, sizeof label, "%s cs=%d tlbt=%d x%d", name, cs, tlbt, i);
        check_eq(label, got->cpu.x[i], ref->cpu.x[i]);
    }
    snprintf(label, sizeof label, "%s cs=%d tlbt=%d sp", name, cs, tlbt);
    check_eq(label, got->cpu.sp, ref->cpu.sp);
    snprintf(label, sizeof label, "%s cs=%d tlbt=%d nzcv", name, cs, tlbt);
    check_eq(label, got->cpu.nzcv, ref->cpu.nzcv);
    snprintf(label, sizeof label, "%s cs=%d tlbt=%d v0_lo", name, cs, tlbt);
    check_eq(label, (uint64_t)got->cpu.v[0], (uint64_t)ref->cpu.v[0]);
    snprintf(label, sizeof label, "%s cs=%d tlbt=%d v0_hi", name, cs, tlbt);
    check_eq(label, (uint64_t)(got->cpu.v[0] >> 64), (uint64_t)(ref->cpu.v[0] >> 64));
    snprintf(label, sizeof label, "%s cs=%d tlbt=%d data", name, cs, tlbt);
    check_buf(label, got->data, ref->data, sizeof ref->data);
}

static void run_case(const char *name, uint32_t nwords, uint64_t stop_va, int pan, uint64_t seed) {
    (void)nwords;
    static Snapshot ref, got;
    for (int cs = 0; cs <= 1; cs++) {
        for (int tlbt = 1; tlbt >= 0; tlbt--) {
            for (int mf = 0; mf <= 1; mf++) {
                set_mode(mf, cs, tlbt);
                g_m->ncpus = 1;
                g_m->big_lock_on = 0;
                g_m->stop_pc = stop_va;
                g_m->trace = 0;
                g_m->log = 0;
                g_mmio_n = 0;
                build_tables();
                hv_cpu_reset_index(g_cpu0, g_m, 0);
                seed_regs(g_cpu0, seed);
                seed_data(seed);
                g_cpu0->pc = CODE_VA;
                g_cpu0->sp = SP_VA + 0x2000;
                if (pan) g_cpu0->pstate_extra |= HV_PSTATE_PAN;
                setup_cpu_mmu(g_cpu0, 1);
                if (getenv("TMF_VEC")) { g_cpu0->vbar_el1 = CODE2_VA; g_m->stop_pc = CODE2_VA + 0x200; } /* debug: a first fault stops the run with its syndrome */
                uint32_t rc = (uint32_t)hv_run(g_cpu0);
                if (getenv("TMF_DBG")) fprintf(stderr,"DBG rc %s mf%d cs%d tlbt%d pc %llx esr %llx far %llx elr %llx\n",name,mf,cs,tlbt,(unsigned long long)g_cpu0->pc,(unsigned long long)g_cpu0->esr_el1,(unsigned long long)g_cpu0->far_el1,(unsigned long long)g_cpu0->elr_el1);
                Snapshot *dst = mf == 0 ? &ref : &got;
                dst->rc = rc;
                dst->cpu = *g_cpu0;
                memcpy(dst->data, ram_ptr(DATA_PA), sizeof dst->data);
                dst->mmio_n = (uint64_t)g_mmio_n;
                memcpy(dst->mmio, g_mmio_log, sizeof g_mmio_log);
            }
            compare_snap(name, cs, tlbt, &ref, &got);
        }
    }
}

/* 1. Singles of every size, signed/unsigned, offset/pre/post/reg-offset, guest x27. */
static void test_singles(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, DATA_VA);
    i = emit_mov64(c, i, 27, 0x1122334455667788ull);
    c[i++] = str_imm(0, 27, 0, 1);
    c[i++] = str_imm(1, 27, 0, 4);
    c[i++] = str_imm(2, 27, 0, 8);
    c[i++] = str_imm(3, 27, 0, 16);
    c[i++] = ldr_imm(0, 1, 0, 1);
    c[i++] = ldrs64_imm(0, 2, 0, 1);
    c[i++] = ldrs32_imm(1, 3, 0, 4);
    c[i++] = ldrs64_imm(2, 4, 0, 8);
    c[i++] = ldr_imm(3, 5, 0, 16);
    c[i++] = str_pre(3, 27, 0, 32);
    c[i++] = ldr_post(3, 9, 0, 16);
    c[i++] = movz_x(10, 0x40, 0);
    c[i++] = str_reg(3, 5, 0, 10);
    c[i++] = ldr_reg(3, 27, 0, 10);
    /* Guest x27 as base and index. */
    i = emit_mov64(c, i, 27, DATA_VA + 0x100);
    c[i++] = str_imm(3, 1, 27, 8);
    c[i++] = ldr_imm(3, 11, 27, 8);
    c[i++] = movz_x(12, 0, 0);
    c[i++] = ldr_reg(3, 13, 27, 12);
    c[i++] = nop_i();
    run_case("singles", i, CODE_VA + 4ull * i, 0, 11);
}

/* 2. Pairs, SP-relative groups, add x29,sp,#imm alias, mrs tpidrro_el0, stolen regs, 2-base interleave. */
static void test_pairs_groups(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, DATA_VA + 0x200);
    i = emit_mov64(c, i, 1, DATA2_VA + 0x100);
    c[i++] = stp_pre_x(29, 30, 31, -64);
    c[i++] = add_imm(29, 31, 16);
    c[i++] = stp_x(2, 3, 31, 16);
    c[i++] = stp_x(6, 15, 31, 32);
    c[i++] = mrs_tpidrro(4);
    c[i++] = str_imm(3, 4, 29, 8);
    c[i++] = ldp_x(8, 9, 29, 0);
    c[i++] = stp_w(2, 3, 0, 0);
    c[i++] = ldpsw(10, 11, 0, 0);
    c[i++] = stp_x(26, 27, 0, 16);
    c[i++] = ldp_x(12, 13, 0, 16);
    /* Identical stolen pair regs (rt == rt2) followed by x6 clobber: exercises need_stash/u_live parity. */
    c[i++] = stp_x(18, 18, 0, 48);
    c[i++] = add_imm(6, 2, 1);
    c[i++] = str_imm(3, 6, 0, 56);
    c[i++] = stp_x(4, 5, 1, 0);
    c[i++] = ldp_x(14, 16, 1, 0);
    c[i++] = fmov_d_x(0, 2);
    c[i++] = fmov_d_x(1, 3);
    c[i++] = stp_q(0, 1, 0, 64);
    c[i++] = ldp_q(2, 3, 0, 64);
    c[i++] = fmov_x_d(17, 2);
    c[i++] = ldp_post_x(29, 30, 31, 64);
    c[i++] = nop_i();
    run_case("pairs_groups", i, CODE_VA + 4ull * i, 0, 22);
}

/* 3. SIMD single & multi-structure loads/stores. */
static void test_simd(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, DATA_VA + 0x400);
    i = emit_mov64(c, i, 1, DATA2_VA + 0x400);
    c[i++] = ldr_q(0, 0, 0);
    c[i++] = str_q(0, 1, 0);
    c[i++] = ld1_4q(4, 0);
    c[i++] = st1_4q(4, 1);
    c[i++] = fmov_x_d(2, 4);
    c[i++] = fmov_x_d(3, 7);
    c[i++] = nop_i();
    run_case("simd", i, CODE_VA + 4ull * i, 0, 33);
}

/* 4. Exclusives, CAS, CASP (incl. x26,x27), atomics, LDAR/STLR, LDAPUR/STLUR. */
static void test_excl_atomics(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, DATA_VA + 0x600);
    i = emit_mov64(c, i, 1, 0x1111111122222222ull);
    i = emit_mov64(c, i, 2, 0x3333333344444444ull);
    c[i++] = str_imm(3, 1, 0, 0);
    c[i++] = str_imm(3, 2, 0, 8);
    /* LDXR/STXR */
    c[i++] = ldxr_x(3, 0);
    c[i++] = add_imm(4, 3, 5);
    c[i++] = stxr_x(5, 4, 0);
    /* LDAXR/STLXR */
    c[i++] = ldaxr_x(8, 0);
    c[i++] = add_imm(9, 8, 7);
    c[i++] = stlxr_x(10, 9, 0);
    /* CASAL */
    c[i++] = mov_x(11, 9);
    c[i++] = movz_x(12, 0x77, 0);
    c[i++] = casal_x(11, 12, 0);
    /* CASPAL with x26, x27 */
    c[i++] = movz_x(26, 0x77, 0);
    c[i++] = mov_x(27, 2);
    c[i++] = movz_x(14, 0x88, 0);
    c[i++] = movz_x(15, 0x99, 0);
    c[i++] = caspal_x(26, 14, 0);
    /* LDADDAL */
    c[i++] = movz_x(16, 11, 0);
    c[i++] = ldaddal_x(16, 17, 0);
    /* STLR/LDAR and STLUR/LDAPUR */
    c[i++] = stlr_x(17, 0);
    c[i++] = ldar_x(19, 0);
    c[i++] = stlur_x(19, 0, 16);
    c[i++] = ldapur_x(20, 0, 16);
    c[i++] = nop_i();
    run_case("excl_atomics", i, CODE_VA + 4ull * i, 0, 44);
}

/* 5. Unaligned, last-15-byte recheck, and page-crossing (grouped & ungrouped). */
static void test_pageend_cross(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    /* Last-15-bytes recheck (single byte and 8-byte at +0x3ff8, +0x3fff) */
    i = emit_mov64(c, i, 0, DATA_VA + 0x3ff0);
    c[i++] = str_imm(3, 2, 0, 0);
    c[i++] = str_imm(3, 3, 0, 8);
    c[i++] = ldr_imm(3, 8, 0, 8);
    c[i++] = ldr_imm(0, 9, 0, 15);
    /* Cross-page access from DATA_VA+0x3ffc into DATA2_VA+0x0 */
    c[i++] = ldr_imm(3, 10, 0, 12);
    c[i++] = str_imm(3, 10, 0, 12);
    /* Grouped access staying strictly inside last-15-bytes ([0x3ff2, 0x3ffe), len=12<=16): exercises Lcold_rc_memfast. */
    i = emit_mov64(c, i, 4, DATA_VA + 0x3ff2);
    c[i++] = ldr_imm(2, 14, 4, 0);
    c[i++] = ldr_imm(2, 15, 4, 8);
    /* Grouped access touching last-15-bytes AND crossing page */
    i = emit_mov64(c, i, 1, DATA_VA + 0x3ff4);
    c[i++] = ldr_imm(2, 11, 1, 0);
    c[i++] = ldr_imm(2, 12, 1, 8);
    c[i++] = ldr_imm(3, 13, 1, 8);
    c[i++] = nop_i();
    run_case("pageend_cross", i, CODE_VA + 4ull * i, 0, 55);
}

/* 6. PAN + LDTR/STTR + inline MSR PAN #0 / #1 transitions. */
static void test_pan_ldtr(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, USER_VA + 0x40);
    i = emit_mov64(c, i, 1, DATA_VA + 0x40);
    i = emit_mov64(c, i, 2, 0xabcdef0123456789ull);
    /* Under PAN=1: LDTR/STTR access EL0 page; normal access uses EL1 table (DATA_VA). */
    c[i++] = sttr_x(2, 0, 0);
    c[i++] = ldtr_x(3, 0, 0);
    c[i++] = str_imm(3, 3, 1, 0);
    c[i++] = ldr_imm(3, 4, 1, 0);
    /* Drop PAN inline -> normal load from USER_VA works. */
    c[i++] = msr_pan_imm(0);
    c[i++] = ldr_imm(3, 5, 0, 0);
    /* Re-enable PAN inline -> STTR/LDTR still work, DATA_VA still works. */
    c[i++] = msr_pan_imm(1);
    c[i++] = add_imm(5, 5, 1);
    c[i++] = sttr_x(5, 0, 8);
    c[i++] = ldtr_x(8, 0, 8);
    c[i++] = str_imm(3, 8, 1, 8);
    c[i++] = nop_i();
    run_case("pan_ldtr", i, CODE_VA + 4ull * i, 1, 66);
}

/* 7. Mid-block TLBI on a page that is reused immediately after. */
static void test_midblock_tlbi(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, DATA_VA);
    i = emit_mov64(c, i, 1, DATA3_VA); /* remapped to the L3 PT page below */
    i = emit_mov64(c, i, 2, DATA2_PA | PAGE | AF | SH_IS | AP(0));
    i = emit_mov64(c, i, 3, DATA_VA >> 12);
    c[i++] = ldr_imm(3, 4, 0, 0);      /* reads old DATA_PA */
    c[i++] = str_imm(3, 2, 1, 0);      /* rewrite L3 PTE for DATA_VA -> DATA2_PA */
    c[i++] = dsb_ish();
    c[i++] = tlbi_vae1(3);
    c[i++] = dsb_ish();
    c[i++] = isb_i();
    c[i++] = ldr_imm(3, 5, 0, 0);      /* must read new DATA2_PA */
    c[i++] = nop_i();
    uint32_t stop_i = i;
    for (int cs = 0; cs <= 1; cs++) {
        uint64_t r4[2] = {0}, r5[2] = {0};
        for (int mf = 0; mf <= 1; mf++) {
            set_mode(mf, cs, 1);
            build_tables();
            /* Map DATA3_VA to the 16 KB page containing g_leaf_data. */
            uint64_t l3_pa = ((uint64_t)(uintptr_t)g_leaf_data - (uint64_t)(uintptr_t)g_ram + RAM_PA) & ~(PG16 - 1);
            uint64_t l3_off = (uint64_t)(uintptr_t)g_leaf_data & (PG16 - 1);
            map_16k(g_r0, DATA3_VA, l3_pa, AP(0));
            emit_mov64(c, 4, 1, DATA3_VA + l3_off);
            *ram_u64(DATA_PA)  = 0xaaaa1111aaaa1111ull;
            *ram_u64(DATA2_PA) = 0xbbbb2222bbbb2222ull;
            g_m->ncpus = 1; g_m->big_lock_on = 0;
            g_m->stop_pc = CODE_VA + 4ull * stop_i;
            hv_cpu_reset_index(g_cpu0, g_m, 0);
            g_cpu0->pc = CODE_VA; g_cpu0->sp = SP_VA + 0x2000;
            setup_cpu_mmu(g_cpu0, 1);
            hv_run(g_cpu0);
            r4[mf] = g_cpu0->x[4];
            r5[mf] = g_cpu0->x[5];
        }
        check_eq("midblock_tlbi old", r4[1], 0xaaaa1111aaaa1111ull);
        check_eq("midblock_tlbi new", r5[1], 0xbbbb2222bbbb2222ull);
        check_eq("midblock_tlbi match old", r4[1], r4[0]);
        check_eq("midblock_tlbi match new", r5[1], r5[0]);
    }
}

/* 8. Cross-CPU mapping change via TLBI VAE1IS. */
static void *xcpu_reader(void *arg) {
    (void)arg;
    hv_run(g_cpu1);
    return NULL;
}

static void test_cross_cpu_tlbi(void) {
    const uint64_t flag_pa  = DATA2_PA + 0x100;
    const uint64_t flag_va  = DATA2_VA + 0x100;
    const uint64_t ready_pa = DATA2_PA + 0x108;
    const uint64_t ready_va = DATA2_VA + 0x108;
    for (int mf = 0; mf <= 1; mf++) {
        set_mode(mf, 1, 1);
        build_tables();
        *ram_u64(DATA_PA) = 0x1111111111111111ull;
        *ram_u64(DATA3_PA) = 0x9999999999999999ull;
        *ram_u64(flag_pa) = 0;
        *ram_u64(ready_pa) = 0;

        /* CPU1 (CODE2_VA): warm TLB on DATA_VA, signal ready=1, spin on flag_va == 1, then re-read DATA_VA twice. */
        uint32_t *c1 = ram_w(CODE2_PA), i = 0;
        i = emit_mov64(c1, i, 0, DATA_VA);
        i = emit_mov64(c1, i, 1, flag_va);
        i = emit_mov64(c1, i, 8, ready_va);
        i = emit_mov64(c1, i, 9, 1);
        c1[i++] = ldr_imm(3, 2, 0, 0); /* old */
        c1[i++] = stlr_x(9, 8);        /* ready = 1 (CPU1 now holds stale TLB entry) */
        uint32_t spin = i;
        c1[i++] = ldar_x(3, 1);
        c1[i] = cbz_x(3, (int32_t)(spin - i));
        i++;
        c1[i++] = ldr_imm(3, 4, 0, 0); /* must see new */
        c1[i++] = ldr_imm(3, 5, 0, 0);
        c1[i++] = nop_i();
        uint32_t stop1 = i;

        /* CPU0 (CODE_VA): wait for ready==1, rewrite PTE for DATA_VA -> DATA3_PA, TLBI VAE1IS, DSB ISH, STLR flag=1. */
        uint32_t *c0 = ram_w(CODE_PA), j = 0;
        uint64_t l3_pa = ((uint64_t)(uintptr_t)g_leaf_data - (uint64_t)(uintptr_t)g_ram + RAM_PA) & ~(PG16 - 1);
        uint64_t l3_off = (uint64_t)(uintptr_t)g_leaf_data & (PG16 - 1);
        map_16k(g_r0, DATA3_VA, l3_pa, AP(0));
        j = emit_mov64(c0, j, 0, DATA3_VA + l3_off);
        j = emit_mov64(c0, j, 1, DATA3_PA | PAGE | AF | SH_IS | AP(0));
        j = emit_mov64(c0, j, 2, DATA_VA >> 12);
        j = emit_mov64(c0, j, 3, flag_va);
        j = emit_mov64(c0, j, 4, 1);
        j = emit_mov64(c0, j, 8, ready_va);
        uint32_t wait_r = j;
        c0[j++] = ldar_x(9, 8);
        c0[j] = cbz_x(9, (int32_t)(wait_r - j));
        j++;
        c0[j++] = str_imm(3, 1, 0, 0);
        c0[j++] = dsb_ish();
        c0[j++] = tlbi_vae1is(2);
        c0[j++] = dsb_ish();
        c0[j++] = stlr_x(4, 3);
        c0[j++] = nop_i();
        uint32_t stop0 = j;

        g_m->ncpus = 2;
        g_m->big_lock_on = 0;
        hv_cpu_reset_index(g_cpu0, g_m, 0);
        hv_cpu_reset_index(g_cpu1, g_m, 1);
        setup_cpu_mmu(g_cpu0, 1);
        setup_cpu_mmu(g_cpu1, 1);
        g_cpu0->pc = CODE_VA; g_cpu0->sp = SP_VA + 0x1000;
        g_cpu1->pc = CODE2_VA; g_cpu1->sp = SP_VA + 0x2000;
        g_m->stop_pc = CODE_VA + 4ull * stop0;
        g_m->stop_pc2 = CODE2_VA + 4ull * stop1;

        pthread_t th;
        pthread_create(&th, NULL, xcpu_reader, NULL);
        hv_run(g_cpu0);
        pthread_join(th, NULL);

        check_eq("xcpu_tlbi old", g_cpu1->x[2], 0x1111111111111111ull);
        check_eq("xcpu_tlbi new1", g_cpu1->x[4], 0x9999999999999999ull);
        check_eq("xcpu_tlbi new2", g_cpu1->x[5], 0x9999999999999999ull);
    }
    g_m->ncpus = 1;
    g_m->stop_pc2 = ~0ull;
}

/* 9. Write to a code page (SMC): patch next instruction in same block and execute it. */
static void test_code_page_write(void) {
    uint64_t out[2] = {0};
    for (int mf = 0; mf <= 1; mf++) {
        set_mode(mf, 1, 1);
        build_tables();
        uint32_t *c = ram_w(CODE_PA), i = 0;
        i = emit_mov64(c, i, 0, CODE_VA + 4ull * 16);
        c[i++] = movz_x(1, 0x42, 0); /* instruction to write: movz x1, #0x42 */
        c[i++] = str_imm(2, 1, 0, 0); /* write into code page at slot 16 */
        c[i++] = dsb_ish();
        c[i++] = ic_ivau(0);
        c[i++] = isb_i();
        while (i < 16) c[i++] = nop_i();
        c[16] = movz_x(1, 0x11, 0); /* overwritten to movz x1, #0x42 */
        c[17] = nop_i();
        g_m->ncpus = 1; g_m->big_lock_on = 0;
        g_m->stop_pc = CODE_VA + 4ull * 18;
        hv_cpu_reset_index(g_cpu0, g_m, 0);
        g_cpu0->pc = CODE_VA; g_cpu0->sp = SP_VA + 0x2000;
        setup_cpu_mmu(g_cpu0, 1);
        hv_run(g_cpu0);
        out[mf] = g_cpu0->x[1];
    }
    check_eq("smc mf0", out[0], 0x42);
    check_eq("smc mf1", out[1], 0x42);
}

/* 10. MMIO reads/writes identically across HV_MEMFAST=0 and 1. */
static void test_mmio(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    i = emit_mov64(c, i, 0, MMIO_VA);
    i = emit_mov64(c, i, 1, 0x123456789abcdef0ull);
    c[i++] = str_imm(0, 1, 0, 0);
    c[i++] = str_imm(1, 1, 0, 4);
    c[i++] = str_imm(2, 1, 0, 8);
    c[i++] = str_imm(3, 1, 0, 16);
    c[i++] = ldr_imm(0, 2, 0, 0);
    c[i++] = ldr_imm(1, 3, 0, 4);
    c[i++] = ldr_imm(2, 4, 0, 8);
    c[i++] = ldr_imm(3, 5, 0, 16);
    c[i++] = stp_x(2, 3, 0, 32);
    c[i++] = ldp_x(8, 9, 0, 32);
    c[i++] = nop_i();
    static MmioRec log0[64];
    int n0 = 0;
    for (int mf = 0; mf <= 1; mf++) {
        set_mode(mf, 1, 1);
        build_tables();
        g_mmio_n = 0;
        g_m->stop_pc = CODE_VA + 4ull * i;
        hv_cpu_reset_index(g_cpu0, g_m, 0);
        g_cpu0->pc = CODE_VA; g_cpu0->sp = SP_VA + 0x2000;
        setup_cpu_mmu(g_cpu0, 1);
        hv_run(g_cpu0);
        if (mf == 0) {
            n0 = g_mmio_n;
            memcpy(log0, g_mmio_log, sizeof log0);
        } else {
            check_eq("mmio count", (uint64_t)g_mmio_n, (uint64_t)n0);
            for (int k = 0; k < n0 && k < g_mmio_n; k++) {
                check_eq("mmio off", g_mmio_log[k].off, log0[k].off);
                check_eq("mmio val", g_mmio_log[k].val, log0[k].val);
                check_eq("mmio size", g_mmio_log[k].size, log0[k].size);
                check_eq("mmio write", g_mmio_log[k].write, log0[k].write);
            }
        }
    }
}

/* 11. Save/load cross-mode compatibility (0->1 and 1->0). */
static void test_save_load(void) {
    HvStateBuf sb;
    HvStateReader rd;

    /* 0 -> 1 */
    hv_sbuf_init(&sb);
    set_mode(0, 1, 1);
    hv_cpu_reset_index(g_cpu0, g_m, 0);
    seed_regs(g_cpu0, 77);
    g_cpu0->el = 1;
    check_eq("cpu_save 0", (uint64_t)(hv_cpu_save(g_cpu0, &sb) == 0), 1);

    set_mode(1, 1, 1);
    hv_cpu_reset_index(g_cpu1, g_m, 0);
    hv_sread_init(&rd, sb.data, sb.len);
    check_eq("cpu_load 0->1", (uint64_t)(hv_cpu_load(g_cpu1, &rd, 0) == 0), 1);
    check_eq("cpu_load 0->1 tlb_base non-zero", (uint64_t)(g_cpu1->tlb_base != 0), 1);
    check_eq("cpu_load 0->1 x27", g_cpu1->x[27], g_cpu0->x[27]);
    hv_sbuf_free(&sb);

    /* 1 -> 0 */
    hv_sbuf_init(&sb);
    set_mode(1, 1, 1);
    hv_cpu_reset_index(g_cpu0, g_m, 0);
    seed_regs(g_cpu0, 99);
    g_cpu0->el = 1;
    check_eq("cpu_save 1", (uint64_t)(hv_cpu_save(g_cpu0, &sb) == 0), 1);

    set_mode(0, 1, 1);
    hv_cpu_reset_index(g_cpu1, g_m, 0);
    hv_sread_init(&rd, sb.data, sb.len);
    check_eq("cpu_load 1->0", (uint64_t)(hv_cpu_load(g_cpu1, &rd, 0) == 0), 1);
    check_eq("cpu_load 1->0 tlb_base zero", g_cpu1->tlb_base, 0);
    check_eq("cpu_load 1->0 x27", g_cpu1->x[27], g_cpu0->x[27]);
    hv_sbuf_free(&sb);

    g_m->cpus[0] = g_cpu0;
    g_m->cpu = g_cpu0;
    g_cpu1->index = 1;
    g_cpu1->pc_state = &g_m->percpu[1];
    g_m->cpus[1] = g_cpu1;
    g_m->ncpus = 1;
}

/* 12. EL0 execution + flat (HV_K2=1) + HV_RECHECK=0 smoke check. */
static void test_el0_and_variants(void) {
    const uint64_t ucode_va = 0x0000000100020000ull;
    const uint64_t usp_va   = 0x0000000100030000ull;
    uint32_t *c = ram_w(CODE2_PA), i = 0;
    i = emit_mov64(c, i, 0, USER_VA);
    i = emit_mov64(c, i, 27, 0xfeedbeef01020304ull);
    c[i++] = str_imm(3, 27, 0, 0);
    c[i++] = stp_x(27, 27, 0, 16);
    c[i++] = add_imm(6, 27, 5);
    c[i++] = str_imm(3, 6, 0, 32);
    c[i++] = ldr_imm(3, 8, 0, 0);
    c[i++] = ldp_x(9, 10, 0, 16);
    c[i++] = nop_i();
    uint64_t ref_x8 = 0, ref_x9 = 0, ref_x10 = 0, ref_x6 = 0;
    for (int flat = 0; flat <= 1; flat++) {
        for (int rc = 1; rc >= 0; rc--) {
            for (int mf = 0; mf <= 1; mf++) {
                set_mode(mf, 1, 1);
                hv_knob[HV_K_TEST2] = flat;
                hv_knob[HV_K_RECHECK] = rc;
                hv_flush_blocks(g_m);
                build_tables();
                map_16k(g_r0, ucode_va, CODE2_PA, AP(3) | PXN); /* EL0 RX */
                map_16k(g_r0, usp_va, SP_PA, AP(1) | PXN | UXN);
                g_m->ncpus = 1;
                g_m->big_lock_on = 0;
                g_m->stop_pc = ucode_va + 4ull * i;
                hv_cpu_reset_index(g_cpu0, g_m, 0);
                seed_regs(g_cpu0, 123);
                g_cpu0->pc = ucode_va;
                g_cpu0->sp = usp_va + 0x2000;
                setup_cpu_mmu(g_cpu0, 0);
                hv_run(g_cpu0);
                if (flat == 0 && rc == 1 && mf == 0) {
                    ref_x8 = g_cpu0->x[8];
                    ref_x9 = g_cpu0->x[9];
                    ref_x10 = g_cpu0->x[10];
                    ref_x6 = g_cpu0->x[6];
                } else {
                    check_eq("el0 x8", g_cpu0->x[8], ref_x8);
                    check_eq("el0 x9", g_cpu0->x[9], ref_x9);
                    check_eq("el0 x10", g_cpu0->x[10], ref_x10);
                    check_eq("el0 x6", g_cpu0->x[6], ref_x6);
                }
            }
        }
    }
    hv_knob[HV_K_TEST2] = 0;
    hv_knob[HV_K_RECHECK] = 1;
}

/* 12. Hot-word reduction check: HV_MEMFAST=1 must emit strictly fewer hot words than 0. */
static void test_hot_words(void) {
    uint32_t *c = ram_w(CODE_PA), i = 0;
    c[i++] = ldr_imm(3, 1, 0, 0);
    c[i++] = ldr_imm(3, 2, 0, 8);
    c[i++] = str_imm(3, 1, 0, 16);
    c[i++] = ldr_imm(3, 3, 2, 0);
    c[i++] = add_imm(4, 3, 1);
    c[i++] = str_imm(3, 4, 2, 8);
    c[i++] = ldp_x(5, 8, 31, 0);
    c[i++] = stp_x(5, 8, 31, 16);
    HvBlock b = {.va = CODE_VA, .pa = CODE_PA, .flags = HV_BLOCK_EL1};
    set_mode(0, 1, 1);
    hv_translate_emit(g_m, &b, c, i);
    uint32_t w0 = hv_translate_last_hot_words();
    set_mode(1, 1, 1);
    hv_translate_emit(g_m, &b, c, i);
    uint32_t w1 = hv_translate_last_hot_words();
    printf("hot words: HV_MEMFAST=0 %u, HV_MEMFAST=1 %u\n", w0, w1);
    g_checks++;
    if (w1 >= w0) {
        fprintf(stderr, "FAIL hot words did not shrink: %u >= %u\n", w1, w0);
        g_failures++;
    }
}

/* 14. Random programs: branches, memory and faults mixed, a block for every few instructions (as plain as the translator
   can) against joined ones, their checks shared across the branches (HV_SUPERBLOCKS, HV_JOIN). Pages end near the
   bases, one may be read-only and one missing; a fault's syndrome, address and place go into x20 and the instruction
   is skipped. TMF_N programs, from TMF_SEED on. */
static uint64_t g_rnd;
static uint32_t rnd(uint32_t n) {
    g_rnd ^= g_rnd << 13, g_rnd ^= g_rnd >> 7, g_rnd ^= g_rnd << 17;
    return (uint32_t)((g_rnd * 0x2545f4914f6cdd1dull) >> 33) % n;
}
static uint32_t random_program(uint32_t *c, int *pages) {
    static const uint8_t data[] = {0, 2, 3, 4, 5, 7, 8, 10, 11, 12, 13, 14, 15, 27, 30, 18}, bases[] = {1, 9, 6, 28, 31}; /* 1, 9 and 31 (SP) share checks, the others are kept in memory */
    static const uint64_t ends[] = {DATA_VA + 0x3fc0, DATA2_VA, DATA2_VA + 0x3fd0, DATA3_VA + 0x40, DATA_VA + 0x800, DATA2_VA + 0x1008, SP_VA + 0x100};
#define D data[rnd(sizeof data)]
    uint32_t i = 0, len = 20 + rnd(130);
    c[i++] = movz_x(19, (uint16_t)(3 + rnd(12)), 0);
    c[i++] = movz_x(20, 0, 0);
    uint32_t top = i;
    for (int b = 0; b < 4; b++) i = emit_mov64(c, i, bases[b], ends[rnd(7)] + rnd(8) * (rnd(3) ? 8 : 1));
    uint32_t end = i + len;
    while (i < end) {
        int n = bases[rnd(3) ? rnd(2) : rnd(5)], a = D, b = D;
        uint32_t k = rnd(100), sz = rnd(4), off = rnd(12) << sz, w;
        while (b == a) b = D;
        if (k < 26) w = ldr_imm((int)sz, a, n, off);
        else if (k < 40) w = str_imm((int)sz, a, n, off);
        else if (k < 46) w = ldp_x(a, b, n, (int)rnd(9) * 8 - 16);
        else if (k < 50) w = stp_x(a, b, n, (int)rnd(9) * 8 - 16);
        else if (k < 52) w = ldr_post((int)sz, a, n, (int)rnd(32) - 16);
        else if (k < 54) w = str_pre((int)sz, a, n, (int)rnd(32) - 16);
        else if (k < 57) w = add_imm(bases[rnd(4)], n, rnd(40)); /* a copy of a base, or a base moved on */
        else if (k < 58) w = 0xd1000000u | rnd(40) << 10 | (uint32_t)n << 5 | (uint32_t)n; /* sub */
        else if (k < 78) { /* a jump ahead */
            uint32_t by = 1 + rnd(rnd(3) ? 6 : 24), op = rnd(10);
            if (i + by > end) by = end - i;
            if (op < 4) w = 0x54000000u | by << 5 | rnd(14);
            else if (op < 7) w = (rnd(2) ? 0x34000000u : 0xb4000000u) | rnd(2) << 24 | by << 5 | (uint32_t)a;
            else if (op < 9) w = 0x36000000u | rnd(2) << 24 | rnd(32) << 19 | by << 5 | (uint32_t)a;
            else w = 0x14000000u | by;
        } else if (k < 86) w = 0xeb00001fu | (uint32_t)a << 16 | (uint32_t)b << 5;                         /* cmp */
        else if (k < 90) w = 0xab000000u | (uint32_t)D << 16 | (uint32_t)b << 5 | (uint32_t)a;              /* adds */
        else if (k < 93) w = 0xca000000u | (uint32_t)D << 16 | rnd(64) << 10 | (uint32_t)b << 5 | (uint32_t)a; /* eor */
        else if (k < 96) w = 0x9a800000u | (uint32_t)D << 16 | rnd(14) << 12 | (uint32_t)b << 5 | (uint32_t)a; /* csel */
        else if (k < 98) w = mrs_tpidrro(a);
        else w = 0x10000000u | rnd(64) << 5 | (uint32_t)a; /* adr */
        c[i++] = w;
    }
    c[i++] = 0xd1000400u | 19u << 5 | 19; /* sub x19, x19, #1 */
    c[i] = 0xb5000000u | ((top - i) & 0x7ffffu) << 5 | 19, i++; /* cbnz x19, top */
    c[i++] = nop_i();
    *pages = (int)rnd(4);
    return i - 1;
#undef D
}
static void test_join_random(void) {
    static const struct { int blocks, join, ahead, memfast, cs, tlbt; } mode[] = {
        {0, 0, 0, 0, 0, 1}, {8, 7, 4, 1, 1, 1}, {8, 7, 0, 1, 1, 1}, {8, 0, 4, 1, 1, 0}, {3, 5, 2, 1, 0, 1}, {8, 15, 1, 0, 1, 1}};
    static const uint32_t fault[] = {0xd5384030 /* mrs x16, elr_el1 */, 0xd5386011 /* mrs x17, far_el1 */, 0x8b141694 /* add x20, x20, x20, lsl #5 */,
                                     0x8b100294 /* add x20, x20, x16 */, 0xca118e94 /* eor x20, x20, x17, lsl #35 */, 0x8b110294 /* add x20, x20, x17 */,
                                     0xd5385211 /* mrs x17, esr_el1 */, 0xca115294 /* eor x20, x20, x17, lsl #20 */, 0x91001210 /* add x16, x16, #4 */,
                                     0xd5184030 /* msr elr_el1, x16 */, 0xd69f03e0 /* eret */};
    static Snapshot ref, got;
    uint32_t n = getenv("TMF_N") ? (uint32_t)atoi(getenv("TMF_N")) : 400, first = getenv("TMF_SEED") ? (uint32_t)atoi(getenv("TMF_SEED")) : 1;
    int blocks0 = hv_knob[HV_K_SUPERBLOCKS], join0 = hv_knob[HV_K_JOIN], groups0;
    uint64_t faults = 0;
    for (uint32_t seed = first; seed < first + n; seed++) {
        static uint32_t prog[512];
        int pages;
        g_rnd = seed * 0x9e3779b97f4a7c15ull | 1;
        uint32_t len = random_program(prog, &pages);
        for (uint32_t q = 0; q < sizeof mode / sizeof *mode; q++) {
            set_mode(mode[q].memfast, mode[q].cs, mode[q].tlbt);
            groups0 = hv_knob[HV_K_GROUPS];
            hv_knob[HV_K_GROUPS] = q != 0;
            hv_knob[HV_K_SUPERBLOCKS] = mode[q].blocks, hv_knob[HV_K_JOIN] = mode[q].join, hv_knob[HV_K_AHEAD] = mode[q].ahead;
            g_m->ncpus = 1, g_m->big_lock_on = 0, g_m->trace = 0, g_m->log = 0, g_mmio_n = 0;
            g_m->stop_pc = CODE_VA + 4ull * len;
            build_tables();
            /* Not in a line in RAM, so that an access with another page's addend goes wrong. */
            map_16k(g_r0, DATA2_VA, DATA3_PA, AP(pages & 1 ? 2 : 0)); /* read-only */
            map_16k(g_r0, DATA3_VA, DATA2_PA, AP(0));
            if (pages & 2) *map_16k(g_r0, DATA3_VA, DATA2_PA, AP(0)) = 0;
            memcpy(ram_w(CODE_PA), prog, (len + 1) * 4);
            memcpy(ram_w(CODE2_PA + 0x200), fault, sizeof fault);
            if (seed % 4) g_m->ram[0].page_gen[(CODE_PA - RAM_PA) / PG16]++; /* else: with what was seen of the last program's branches */
            hv_cpu_reset_index(g_cpu0, g_m, 0);
            seed_regs(g_cpu0, seed), seed_data(seed);
            memset(ram_ptr(SP_PA), (int)seed, PG16);
            g_cpu0->pc = CODE_VA, g_cpu0->sp = SP_VA + 0x2000;
            setup_cpu_mmu(g_cpu0, 1);
            g_cpu0->vbar_el1 = CODE2_VA;
            Snapshot *to = q ? &got : &ref;
            to->rc = (uint32_t)hv_run(g_cpu0);
            to->cpu = *g_cpu0;
            memcpy(to->data, ram_ptr(DATA_PA), sizeof to->data);
            hv_knob[HV_K_GROUPS] = groups0;
            if (!q) {
                faults += ref.cpu.x[20] != 0;
                check_eq("random program stops at its end", ref.cpu.pc, g_m->stop_pc);
                continue;
            }
            char name[64];
            int before = g_failures;
            snprintf(name, sizeof name, "random %u mode %u", seed, q);
            compare_snap(name, mode[q].cs, mode[q].tlbt, &ref, &got);
            check_eq(name, got.cpu.pc, ref.cpu.pc);
            if (g_failures > before && getenv("TMF_DUMP")) {
                for (uint32_t w = 0; w <= len; w++) printf("%08x\n", prog[w]);
                exit(1);
            }
        }
        if (g_failures > 60) break;
    }
    printf("random programs: %u, %llu with faults\n", n, (unsigned long long)faults);
    hv_knob[HV_K_SUPERBLOCKS] = blocks0, hv_knob[HV_K_JOIN] = join0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_m = calloc(1, sizeof *g_m);
    g_cpu0 = calloc(1, sizeof *g_cpu0);
    g_cpu1 = calloc(1, sizeof *g_cpu1);
    g_ram = aligned_alloc(PG16, RAM_SIZE);
    if (!g_m || !g_cpu0 || !g_cpu1 || !g_ram) {
        fprintf(stderr, "alloc failed\n");
        return 1;
    }
    if (hv_machine_init(g_m, 8 << 20) != 0) return 1;
    if (hv_machine_add_ram(g_m, RAM_PA, RAM_SIZE, g_ram, 0) != 0) return 1;
    if (hv_machine_add_mmio(g_m, MMIO_PA, 0x1000, NULL, mmio_read, mmio_write, "test-mmio") != 0) return 1;

    test_singles();
    test_pairs_groups();
    test_simd();
    test_excl_atomics();
    test_pageend_cross();
    test_pan_ldtr();
    test_midblock_tlbi();
    test_cross_cpu_tlbi();
    test_code_page_write();
    test_mmio();
    test_save_load();
    test_el0_and_variants();
    test_hot_words();
    test_join_random();

    printf("test_memfast: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
