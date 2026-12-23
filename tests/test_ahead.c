// HV_AHEAD lookahead translation tests: same results across HV_AHEAD = 0, 1, 8, 64;
// conditionals, calls/returns, loops, page boundaries (16K and 4K granule, unmapped and PXN),
// same-CPU and cross-CPU SMC (with and without IC IVAU), concurrent write race,
// segment and keep-segment flushes, and HV_SHARE dual-VA execution.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "dispatch.h"
#include "machine.h"
#include "codekeep.h"
#include <sys/mman.h>
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"
#include "warm.h"

#define RAM_PA   0x80000000ull
#define RAM_SIZE (16u << 20)
#define PG16     16384ull
#define PG4      4096ull

#define AF    (1ull << 10)
#define PAGE  3ull
#define AP(x) ((uint64_t)(x) << 6)
#define PXN   (1ull << 53)
#define UXN   (1ull << 54)

static const int ahead_vals[] = {0, 1, 8, 64};
static uint8_t *ram;
static uint64_t pt_next;
static int checks, failures;

static HvMachine *g_m;
static HvCpu *g_cpu0, *g_cpu1;

/* ---- tiny AArch64 encoders ---- */
static inline uint32_t movz_x(int d, uint16_t imm, int shift16) {
    return 0xd2800000u | ((uint32_t)shift16 << 21) | ((uint32_t)imm << 5) | (uint32_t)d;
}
static inline uint32_t movk_x(int d, uint16_t imm, int shift16) {
    return 0xf2800000u | ((uint32_t)shift16 << 21) | ((uint32_t)imm << 5) | (uint32_t)d;
}
static inline uint32_t mov_x(int d, int m) { return 0xaa0003e0u | ((uint32_t)m << 16) | (uint32_t)d; }
static inline uint32_t add_imm(int d, int n, uint32_t imm) { return 0x91000000u | ((imm & 0xfffu) << 10) | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t sub_imm(int d, int n, uint32_t imm) { return 0xd1000000u | ((imm & 0xfffu) << 10) | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t subs_imm(int d, int n, uint32_t imm) { return 0xf1000000u | ((imm & 0xfffu) << 10) | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t add_x(int d, int n, int m) { return 0x8b000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t eor_x(int d, int n, int m) { return 0xca000000u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d; }
static inline uint32_t str_w(int t, int n, uint32_t off) { return 0xb9000000u | (((off / 4u) & 0xfffu) << 10) | ((uint32_t)n << 5) | (uint32_t)t; }
static inline uint32_t stlr_w(int t, int n) { return 0x889ffc00u | ((uint32_t)n << 5) | (uint32_t)t; }
static inline uint32_t ldar_w(int t, int n) { return 0x88dffc00u | ((uint32_t)n << 5) | (uint32_t)t; }
static inline uint32_t br_b(int32_t off_w) { return 0x14000000u | ((uint32_t)off_w & 0x3ffffffu); }
static inline uint32_t br_bl(int32_t off_w) { return 0x94000000u | ((uint32_t)off_w & 0x3ffffffu); }
static inline uint32_t b_cond(int cond, int32_t off_w) { return 0x54000000u | (((uint32_t)off_w & 0x7ffffu) << 5) | (uint32_t)(cond & 15); }
static inline uint32_t cbz_x(int t, int32_t off_w) { return 0xb4000000u | (((uint32_t)off_w & 0x7ffffu) << 5) | (uint32_t)t; }
static inline uint32_t cbnz_x(int t, int32_t off_w) { return 0xb5000000u | (((uint32_t)off_w & 0x7ffffu) << 5) | (uint32_t)t; }
static inline uint32_t tbz_x(int t, int bit, int32_t off_w) {
    return 0x36000000u | ((uint32_t)((bit >> 5) & 1) << 31) | ((uint32_t)(bit & 31) << 19) | (((uint32_t)off_w & 0x3fffu) << 5) | (uint32_t)t;
}
static inline uint32_t tbnz_x(int t, int bit, int32_t off_w) {
    return 0x37000000u | ((uint32_t)((bit >> 5) & 1) << 31) | ((uint32_t)(bit & 31) << 19) | (((uint32_t)off_w & 0x3fffu) << 5) | (uint32_t)t;
}
static inline uint32_t blr_x(int n) { return 0xd63f0000u | ((uint32_t)n << 5); }
static inline uint32_t adr_x(int d, int32_t off_b) {
    uint32_t u = (uint32_t)off_b;
    return 0x10000000u | ((u & 3u) << 29) | (((u >> 2) & 0x7ffffu) << 5) | (uint32_t)d;
}
static inline uint32_t ret_insn(void) { return 0xd65f03c0u; }
static inline uint32_t nop_insn(void) { return 0xd503201fu; }
static inline uint32_t udf_insn(void) { return 0x00000000u; }
static inline uint32_t svc_insn(void) { return 0xd4000001u; }
static inline uint32_t eret_insn(void) { return 0xd69f03e0u; }
static inline uint32_t ic_ivau(int t) { return 0xd50b7520u | (uint32_t)t; }
static inline uint32_t dsb_ish(void) { return 0xd5033b9fu; }
static inline uint32_t isb_insn(void) { return 0xd5033fdfu; }
static inline uint32_t stp_fp_lr_pre(void) { return 0xa9bf7bfdu; }
static inline uint32_t ldp_fp_lr_post(void) { return 0xa8c17bfdu; }

static uint32_t emit_mov64(uint32_t *c, uint32_t i, int rd, uint64_t val) {
    c[i++] = movz_x(rd, (uint16_t)(val & 0xffffu), 0);
    c[i++] = movk_x(rd, (uint16_t)((val >> 16) & 0xffffu), 1);
    c[i++] = movk_x(rd, (uint16_t)((val >> 32) & 0xffffu), 2);
    c[i++] = movk_x(rd, (uint16_t)((val >> 48) & 0xffffu), 3);
    return i;
}

static uint32_t *ram_w(uint64_t pa) { return (uint32_t *)(ram + (pa - RAM_PA)); }
static uint64_t *ram_u64(uint64_t pa) { return (uint64_t *)(ram + (pa - RAM_PA)); }

static uint64_t alloc_pt(void) {
    uint64_t pa = RAM_PA + pt_next;
    pt_next += 65536;
    memset(ram + (pa - RAM_PA), 0, 65536);
    return pa;
}

static void map_page(uint64_t root, int g, int inputsize, uint64_t va, int leaf_level, uint64_t desc) {
    int stride = g - 3;
    int levels = (inputsize - g + stride - 1) / stride;
    uint64_t table = root;
    for (int level = 4 - levels;; level++) {
        int shift = g + stride * (3 - level);
        int idx_bits = level == 4 - levels ? inputsize - shift : stride;
        uint64_t *e = &ram_u64(table)[(va >> shift) & ((1ull << idx_bits) - 1)];
        if (level == leaf_level) {
            *e = desc;
            return;
        }
        if (!(*e & 1)) *e = alloc_pt() | 3;
        table = *e & 0x0000fffffffff000ull & ~((1ull << g) - 1);
    }
}

static void check_eq(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        fprintf(stderr, "FAIL %s: got %#llx, want %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static void reset_machine_1cpu(int ahead, int cold_small, int superblocks, int segs, int keep, int ksegs, int k1, int share) {
    hv_knob[HV_K_AHEAD] = ahead;
    hv_knob[HV_K_COLD_SMALL] = cold_small;
    hv_knob[HV_K_SUPERBLOCKS] = superblocks;
    hv_knob[HV_K_SEGS] = segs;
    hv_knob[HV_K_KEEP] = keep;
    hv_knob[HV_K_KSEGS] = ksegs;
    hv_knob[HV_K_TEST1] = k1;
    hv_knob[HV_K_SHARE] = share;
    hv_knob[HV_K_CODEMASK] = 1;
    hv_knob[HV_K_GROUPS] = 1;
    g_m->big_lock_on = 0;
    g_m->ncpus = 1;
    g_m->cpus[0] = g_cpu0;
    g_m->cpus[1] = NULL;
    g_m->trace = 0;
    g_m->log = 0;
    g_m->chain = 1;
    g_m->stats_interval = 1;
    memset(&g_m->stats, 0, sizeof g_m->stats);
    hv_cpu_reset_index(g_cpu0, g_m, 0);
    hv_machine_reset_after_load(g_m);
}

/* ---- Test 1: control-flow shapes (conditionals, BL/RET, BLR/RET, loops, untaken UDF) ---- */
static void test_control_flow(void) {
    const uint64_t code_pa = RAM_PA + 0x100000;
    const uint64_t sp_pa   = RAM_PA + 0x140000;
    const uint64_t stop_pc = code_pa + 0x1000;
    uint32_t *c = ram_w(code_pa);
    memset(c, 0, PG16);

    /* Layout inside one 16 KB page:
       +0x000: main: runs loop of 6 iterations calling helper & helper2, branches with B.cond/CBZ/CBNZ/TBZ/TBNZ
       +0x200: helper (leaf + nested call to helper2)
       +0x300: helper2 (returns x0 + 7)
       +0x400: indirect target (returns x0 ^ 0x55)
       +0x500: untaken UDF trap block (must never run) */
    uint32_t i = 0;
    /* main */
    c[i++] = movz_x(10, 0, 0);        /* acc = 0 */
    c[i++] = movz_x(11, 6, 0);        /* n = 6 */
    uint32_t loop_hdr = i;
    c[i++] = cbz_x(11, 0);            /* if n == 0 -> done (patched) */
    uint32_t cbz_at = i - 1;
    c[i++] = mov_x(0, 11);
    c[i] = br_bl((int32_t)(0x200 / 4 - i)); i++; /* bl helper */
    c[i++] = add_x(10, 10, 0);
    /* B.cond test: if n == 3 add 100 else skip */
    c[i++] = subs_imm(31, 11, 3);
    uint32_t bne_at = i;
    c[i++] = b_cond(1, 0);            /* b.ne skip */
    c[i++] = add_imm(10, 10, 100);
    uint32_t skip1 = i;
    c[bne_at] = b_cond(1, (int32_t)(skip1 - bne_at));
    /* TBZ/TBNZ test */
    uint32_t tbz_at = i;
    c[i++] = tbz_x(11, 0, 0);         /* even -> add 5 */
    c[i++] = add_imm(10, 10, 11);
    uint32_t tb_join = i;
    c[tbz_at] = tbz_x(11, 0, (int32_t)(tb_join - tbz_at));
    uint32_t tbnz_at = i;
    c[i++] = tbnz_x(11, 2, 0);        /* bit 2 set -> skip */
    c[i++] = add_imm(10, 10, 13);
    uint32_t tb2_join = i;
    c[tbnz_at] = tbnz_x(11, 2, (int32_t)(tb2_join - tbnz_at));
    /* Untaken branch to UDF */
    c[i++] = movz_x(12, 0, 0);
    c[i] = cbnz_x(12, (int32_t)(0x500 / 4 - i)); i++;
    /* Indirect call (BLR) */
    c[i++] = mov_x(0, 10);
    c[i] = adr_x(13, (int32_t)(0x400 - (int32_t)(i * 4))); i++;
    c[i++] = blr_x(13);
    c[i++] = mov_x(10, 0);
    /* loop decrement */
    c[i++] = sub_imm(11, 11, 1);
    c[i] = cbnz_x(11, (int32_t)(loop_hdr - i)); i++;
    uint32_t done = i;
    c[cbz_at] = cbz_x(11, (int32_t)(done - cbz_at));
    c[i++] = mov_x(0, 10);
    c[i] = br_b((int32_t)(0x1000 / 4 - i)); i++;

    /* helper (+0x200) */
    uint32_t h = 0x200 / 4;
    c[h++] = stp_fp_lr_pre();
    c[h++] = add_imm(0, 0, 3);
    c[h] = br_bl((int32_t)(0x300 / 4 - h)); h++;
    c[h++] = add_imm(0, 0, 2);
    c[h++] = ldp_fp_lr_post();
    c[h++] = ret_insn();

    /* helper2 (+0x300) */
    uint32_t h2 = 0x300 / 4;
    c[h2++] = add_imm(0, 0, 7);
    c[h2++] = ret_insn();

    /* indirect (+0x400) */
    uint32_t ind = 0x400 / 4;
    c[ind++] = movz_x(14, 0x55, 0);
    c[ind++] = eor_x(0, 0, 14);
    c[ind++] = ret_insn();

    /* untaken UDF (+0x500) */
    c[0x500 / 4] = udf_insn();

    uint64_t ref = 0;
    for (int cs = 0; cs <= 1; cs++) {
        for (int sb = 0; sb <= 1; sb++) {
            for (int ai = 0; ai < 4; ai++) {
                int a = ahead_vals[ai];
                reset_machine_1cpu(a, cs, sb, 4, 25, 2, 0, 0);
                g_m->stop_pc = stop_pc;
                g_cpu0->pc = code_pa;
                g_cpu0->sp = sp_pa + 0x3f00;
                int rc = hv_run(g_cpu0);
                char label[96];
                snprintf(label, sizeof label, "cf_cs%d_sb%d_ahead%d_rc", cs, sb, a);
                check_eq(label, (uint64_t)rc, HV_EXIT_HALT);
                if (cs == 0 && sb == 0 && ai == 0) ref = g_cpu0->x[0];
                snprintf(label, sizeof label, "cf_cs%d_sb%d_ahead%d_x0", cs, sb, a);
                check_eq(label, g_cpu0->x[0], ref);
                if (cs == 0 && sb == 0 && a == 8) {
                    checks++;
                    if (g_m->stats.ahead_made == 0 || g_m->stats.ahead_used == 0) {
                        fprintf(stderr, "FAIL cf counters: ahead_made=%llu ahead_used=%llu\n",
                                (unsigned long long)g_m->stats.ahead_made,
                                (unsigned long long)g_m->stats.ahead_used);
                        failures++;
                    }
                }
            }
        }
    }
}

/* ---- Test 2: page boundaries (16K unmapped, 16K PXN, BL at end of page, 4K granule) ---- */
static void test_page_boundaries(void) {
    /* 2a: 16 KB granule */
    pt_next = 0x200000;
    uint64_t r0 = alloc_pt();
    const uint64_t va_exec  = 0x10000000ull;
    const uint64_t va_pxn   = 0x10004000ull;
    const uint64_t va_unmap = 0x10008000ull;
    const uint64_t va_vec   = 0x10100000ull;
    const uint64_t pa_exec  = RAM_PA + 0x300000;
    const uint64_t pa_pxn   = RAM_PA + 0x304000;
    const uint64_t pa_vec   = RAM_PA + 0x310000;

    map_page(r0, 14, 48, va_exec, 3, pa_exec | PAGE | AF | AP(0));
    map_page(r0, 14, 48, va_pxn,  3, pa_pxn  | PAGE | AF | AP(0) | PXN);
    map_page(r0, 14, 48, va_vec,  3, pa_vec  | PAGE | AF | AP(0));
    memset(ram + (pa_exec - RAM_PA), 0, PG16);
    memset(ram + (pa_pxn  - RAM_PA), 0, PG16);
    memset(ram + (pa_vec  - RAM_PA), 0, PG16);

    /* Vector at +0x200 (synchronous current EL with SPx): record ESR, FAR, halt at stop_pc */
    uint32_t *vec = ram_w(pa_vec + 0x200);
    vec[0] = 0xd5385201u; /* mrs x1, esr_el1 */
    vec[1] = 0xd5386002u; /* mrs x2, far_el1 */
    vec[2] = movz_x(0, 0xbad, 0);
    vec[3] = br_b((int32_t)((0x800 - 0x20c) / 4));

    /* Case A: branch near end of va_exec into va_pxn (must fault with permission fault, never execute PXN) */
    uint32_t *pe = ram_w(pa_exec);
    pe[(PG16 - 12) / 4] = movz_x(0, 0x42, 0);
    pe[(PG16 - 8) / 4]  = nop_insn();
    pe[(PG16 - 4) / 4]  = nop_insn(); /* falls through into va_pxn */
    ram_w(pa_pxn)[0] = movz_x(0, 0x9999, 0);

    uint64_t ref_x0 = 0, ref_esr = 0, ref_far = 0;
    for (int ai = 0; ai < 4; ai++) {
        reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 0);
        g_cpu0->ttbr0_el1 = r0;
        g_cpu0->tcr_el1 = 16 | (2u << 14) | (1u << 23) | (5ull << 32);
        g_cpu0->mair_el1 = 0xff;
        g_cpu0->vbar_el1 = va_vec;
        g_cpu0->sctlr_el1 |= 1;
        g_m->stop_pc = va_vec + 0x800;
        g_cpu0->pc = va_exec + PG16 - 12;
        int rc = hv_run(g_cpu0);
        check_eq("pb_pxn_rc", (uint64_t)rc, HV_EXIT_HALT);
        if (ai == 0) { ref_x0 = g_cpu0->x[0]; ref_esr = g_cpu0->x[1]; ref_far = g_cpu0->x[2]; }
        check_eq("pb_pxn_x0", g_cpu0->x[0], ref_x0);
        check_eq("pb_pxn_esr", g_cpu0->x[1], ref_esr);
        check_eq("pb_pxn_far", g_cpu0->x[2], ref_far);
        check_eq("pb_pxn_fault", ref_x0, 0xbad);
    }

    /* Case B: BL at page_end - 4 (return address lies in unmapped va_pxn if unmapped) */
    uint64_t r0_b = alloc_pt();
    map_page(r0_b, 14, 48, va_exec, 3, pa_exec | PAGE | AF | AP(0));
    map_page(r0_b, 14, 48, va_vec,  3, pa_vec  | PAGE | AF | AP(0));
    /* Place target at va_exec + 0x100, BL at page_end - 4 */
    pe[0x100 / 4] = movz_x(0, 0x77, 0);
    pe[0x104 / 4] = ret_insn();
    pe[(PG16 - 4) / 4] = br_bl((int32_t)((0x100 - (PG16 - 4)) / 4));
    (void)va_unmap;
    for (int ai = 0; ai < 4; ai++) {
        reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 0);
        g_cpu0->ttbr0_el1 = r0_b;
        g_cpu0->tcr_el1 = 16 | (2u << 14) | (1u << 23) | (5ull << 32);
        g_cpu0->mair_el1 = 0xff;
        g_cpu0->vbar_el1 = va_vec;
        g_cpu0->sctlr_el1 |= 1;
        g_m->stop_pc = va_vec + 0x800;
        g_cpu0->pc = va_exec + PG16 - 4;
        int rc = hv_run(g_cpu0);
        check_eq("pb_bl_end_rc", (uint64_t)rc, HV_EXIT_HALT);
        if (ai == 0) { ref_x0 = g_cpu0->x[0]; ref_esr = g_cpu0->x[1]; ref_far = g_cpu0->x[2]; }
        check_eq("pb_bl_end_x0", g_cpu0->x[0], ref_x0);
        check_eq("pb_bl_end_esr", g_cpu0->x[1], ref_esr);
        check_eq("pb_bl_end_far", g_cpu0->x[2], ref_far);
        check_eq("pb_bl_end_far_val", ref_far, va_pxn);
    }

    /* Case C: 4 KB granule — two 4 KB pages inside the SAME 16 KB RAM page!
       va4_0 executable, va4_1 PXN (must NOT be read ahead even though same 16 KB RAM page). */
    uint64_t r4 = alloc_pt();
    const uint64_t va4_0 = 0x20000000ull;
    const uint64_t va4_1 = 0x20001000ull;
    const uint64_t pa4   = RAM_PA + 0x320000;
    memset(ram + (pa4 - RAM_PA), 0, PG16);
    map_page(r4, 12, 39, va4_0,  3, pa4          | PAGE | AF | AP(0));
    map_page(r4, 12, 39, va4_1,  3, (pa4 + PG4)  | PAGE | AF | AP(0) | PXN);
    map_page(r4, 12, 39, va_vec, 3, pa_vec       | PAGE | AF | AP(0));
    uint32_t *p4 = ram_w(pa4);
    p4[0] = br_b((int32_t)(PG4 / 4)); /* jump straight into va4_1 (PXN) */
    p4[PG4 / 4] = movz_x(0, 0x8888, 0);
    for (int ai = 0; ai < 4; ai++) {
        reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 0);
        g_cpu0->ttbr0_el1 = r4;
        g_cpu0->tcr_el1 = 25 | (0u << 14) | (1u << 23) | (5ull << 32);
        g_cpu0->mair_el1 = 0xff;
        g_cpu0->vbar_el1 = va_vec;
        g_cpu0->sctlr_el1 |= 1;
        g_m->stop_pc = va_vec + 0x800;
        g_cpu0->pc = va4_0;
        int rc = hv_run(g_cpu0);
        check_eq("pb_4k_rc", (uint64_t)rc, HV_EXIT_HALT);
        if (ai == 0) { ref_x0 = g_cpu0->x[0]; ref_esr = g_cpu0->x[1]; ref_far = g_cpu0->x[2]; }
        check_eq("pb_4k_x0", g_cpu0->x[0], ref_x0);
        check_eq("pb_4k_esr", g_cpu0->x[1], ref_esr);
        check_eq("pb_4k_far", g_cpu0->x[2], ref_far);
        check_eq("pb_4k_far_val", ref_far, va4_1);
    }
}

/* ---- Test 3: self-modifying code (same CPU & cross CPU, with and without IC IVAU) ---- */
static void test_smc_same_cpu(int with_ic) {
    const uint64_t code_pa = RAM_PA + 0x400000;
    const uint64_t data_pa = RAM_PA + 0x402000; /* same 16 KB page, different 256-byte piece */
    const uint64_t stop_pc = code_pa + 0x1000;
    const uint32_t new_mov = movz_x(0, 0x2222, 0);

    for (int ai = 0; ai < 4; ai++) {
        uint32_t *c = ram_w(code_pa);
        memset(c, 0, PG16);
        uint32_t i = 0;
        /* Spare write to data in same page (must NOT break anything) */
        i = emit_mov64(c, i, 2, data_pa);
        c[i++] = movz_x(3, 0x55, 0);
        c[i++] = str_w(3, 2, 0);
        /* Overwrite successor at +0x400 (already translated ahead by HV_AHEAD!) */
        i = emit_mov64(c, i, 4, code_pa + 0x400);
        i = emit_mov64(c, i, 5, (uint64_t)new_mov);
        c[i++] = str_w(5, 4, 0);
        if (with_ic) {
            c[i++] = ic_ivau(4);
            c[i++] = dsb_ish();
            c[i++] = isb_insn();
        }
        /* Forward jump to rewritten successor (+0x400) */
        c[i] = br_b((int32_t)(0x400 / 4 - i)); i++;
        /* +0x400: old code returns 0x1111, rewritten returns 0x2222 */
        c[0x400 / 4] = movz_x(0, 0x1111, 0);
        c[0x404 / 4] = br_b((int32_t)((0x1000 - 0x404) / 4));

        reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 0);
        g_m->stop_pc = stop_pc;
        g_cpu0->pc = code_pa;
        int rc = hv_run(g_cpu0);
        char lbl[64];
        snprintf(lbl, sizeof lbl, "smc_same_ic%d_ahead%d", with_ic, ahead_vals[ai]);
        check_eq(lbl, (uint64_t)rc, HV_EXIT_HALT);
        check_eq(lbl, g_cpu0->x[0], 0x2222);
    }
}

typedef struct {
    HvCpu *cpu;
    int rc;
} ThreadArg;

static void *run_cpu_thread(void *p) {
    ThreadArg *a = (ThreadArg *)p;
    a->rc = hv_run(a->cpu);
    return NULL;
}

static void test_smc_cross_cpu(int with_ic) {
    const uint64_t code_pa = RAM_PA + 0x410000;
    const uint64_t flag_pa = RAM_PA + 0x418000;
    const uint64_t stop0   = code_pa + 0x1000;
    const uint64_t stop1   = code_pa + 0x1004;
    const uint32_t new_mov = movz_x(0, 0x4444, 0);

    for (int ai = 0; ai < 4; ai++) {
        uint32_t *c = ram_w(code_pa);
        memset(c, 0, PG16);
        *ram_w(flag_pa) = 0;

        /* CPU0 entry (+0x000): wait for flag==1, isb, branch to +0x400 */
        uint32_t i = 0;
        i = emit_mov64(c, i, 2, flag_pa);
        uint32_t spin = i;
        c[i++] = ldar_w(3, 2);
        c[i] = cbz_x(3, (int32_t)(spin - i)); i++;
        c[i++] = isb_insn();
        c[i] = br_b((int32_t)(0x400 / 4 - i)); i++;

        /* +0x400: old code returns 0x3333, patched returns 0x4444 */
        c[0x400 / 4] = movz_x(0, 0x3333, 0);
        c[0x404 / 4] = br_b((int32_t)((0x1000 - 0x404) / 4));

        /* CPU1 entry (+0x800): overwrite +0x400, optional IC IVAU+DSB, stlr flag=1, stop */
        uint32_t j = 0x800 / 4;
        j = emit_mov64(c, j, 4, code_pa + 0x400);
        j = emit_mov64(c, j, 5, (uint64_t)new_mov);
        c[j++] = str_w(5, 4, 0);
        if (with_ic) {
            c[j++] = ic_ivau(4);
            c[j++] = dsb_ish();
        }
        j = emit_mov64(c, j, 2, flag_pa);
        c[j++] = movz_x(3, 1, 0);
        c[j++] = stlr_w(3, 2);
        c[j] = br_b((int32_t)(0x1004 / 4 - j)); j++;

        hv_knob[HV_K_AHEAD] = ahead_vals[ai];
        hv_knob[HV_K_COLD_SMALL] = 1;
        hv_knob[HV_K_SUPERBLOCKS] = 0;
        hv_knob[HV_K_SEGS] = 4;
        hv_knob[HV_K_KEEP] = 25;
        hv_knob[HV_K_KSEGS] = 2;
        hv_knob[HV_K_TEST1] = 0;
        hv_knob[HV_K_SHARE] = 0;
        hv_knob[HV_K_CODEMASK] = 1;
        g_m->big_lock_on = 0;
        g_m->ncpus = 2;
        g_m->cpus[0] = g_cpu0;
        g_m->cpus[1] = g_cpu1;
        g_m->chain = 1;
        g_m->trace = 0;
        g_m->stats_interval = 1;
        memset(&g_m->stats, 0, sizeof g_m->stats);
        hv_cpu_reset_index(g_cpu0, g_m, 0);
        hv_cpu_reset_index(g_cpu1, g_m, 1);
        hv_machine_reset_after_load(g_m);
        g_m->stop_pc = stop0;
        g_m->stop_pc2 = stop1;
        g_cpu0->pc = code_pa;
        g_cpu1->pc = code_pa + 0x800;

        ThreadArg a0 = {g_cpu0, -1}, a1 = {g_cpu1, -1};
        pthread_t t0, t1;
        pthread_create(&t0, NULL, run_cpu_thread, &a0);
        pthread_create(&t1, NULL, run_cpu_thread, &a1);
        pthread_join(t0, NULL);
        pthread_join(t1, NULL);

        char lbl[64];
        snprintf(lbl, sizeof lbl, "smc_xcpu_ic%d_ahead%d", with_ic, ahead_vals[ai]);
        check_eq(lbl, (uint64_t)a0.rc, HV_EXIT_HALT);
        check_eq(lbl, (uint64_t)a1.rc, HV_EXIT_HALT);
        check_eq(lbl, g_cpu0->x[0], 0x4444);
    }
}

/* Concurrent write race during translation (exercises ws0/we0 rollback path). */
static volatile int g_race_stop;
static uint64_t g_race_pa;
static void *race_writer_thread(void *unused) {
    (void)unused;
    uint32_t toggle = 0;
    while (!__atomic_load_n(&g_race_stop, __ATOMIC_RELAXED)) {
        uint32_t insn = movz_x(7, (uint16_t)(toggle++ & 1u), 0);
        hv_phys_write(g_m, g_race_pa + 0x404, &insn, 4);
    }
    return NULL;
}

static void test_smc_race_rollback(void) {
    const uint64_t code_pa = RAM_PA + 0x420000;
    const uint64_t stop_pc = code_pa + 0x1000;
    g_race_pa = code_pa;
    uint32_t *c = ram_w(code_pa);
    memset(c, 0, PG16);
    c[0] = movz_x(0, 0, 0);
    c[1] = movz_x(1, 200, 0);
    uint32_t lp = 2;
    c[2] = br_bl((int32_t)(0x400 / 4 - 2));
    c[3] = sub_imm(1, 1, 1);
    c[4] = cbnz_x(1, (int32_t)(lp - 4));
    c[5] = br_b((int32_t)(0x1000 / 4 - 5));
    c[0x400 / 4] = add_imm(0, 0, 1);
    c[0x404 / 4] = movz_x(7, 0, 0);
    c[0x408 / 4] = ret_insn();

    reset_machine_1cpu(64, 1, 0, 4, 25, 2, 0, 0);
    g_m->stop_pc = stop_pc;
    g_cpu0->pc = code_pa;
    __atomic_store_n(&g_race_stop, 0, __ATOMIC_RELAXED);
    pthread_t wt;
    pthread_create(&wt, NULL, race_writer_thread, NULL);
    int rc = hv_run(g_cpu0);
    __atomic_store_n(&g_race_stop, 1, __ATOMIC_RELAXED);
    pthread_join(wt, NULL);
    check_eq("smc_race_rc", (uint64_t)rc, HV_EXIT_HALT);
    check_eq("smc_race_x0", g_cpu0->x[0], 200);
}

/* ---- Test 4: segment and keep-segment flushes in the middle ---- */
static void test_segment_flushes(void) {
    /* 64 pages of chained blocks (2,048 blocks), padded with HV_K1=8192 (~32 KB/block = ~66 MB total):
       both the normal (12 MB x 4) and the keep (8 MB x 2) segments come round again, through empty_segment().
       There is no keep area under 64 MB (hv_keep_layout). */
    const uint64_t base_pa = RAM_PA + 0x500000;
    const int npages = 64;
    const int blk_per_page = 32;
    const uint32_t blk_stride = 64; /* 256 bytes */
    for (int p = 0; p < npages; p++) {
        uint32_t *c = ram_w(base_pa + (uint64_t)p * PG16);
        memset(c, 0, PG16);
        for (int b = 0; b < blk_per_page; b++) {
            uint32_t off = (uint32_t)b * blk_stride;
            uint64_t cur_va = base_pa + (uint64_t)p * PG16 + off * 4;
            uint64_t next_va;
            if (b + 1 < blk_per_page) next_va = base_pa + (uint64_t)p * PG16 + (uint32_t)(b + 1) * blk_stride * 4;
            else if (p + 1 < npages) next_va = base_pa + (uint64_t)(p + 1) * PG16;
            else next_va = base_pa + (uint64_t)npages * PG16; /* stop */
            c[off + 0] = add_imm(0, 0, 1);
            c[off + 1] = br_b((int32_t)(((int64_t)next_va - (int64_t)(cur_va + 4)) / 4));
        }
    }
    uint64_t stop_pc = base_pa + (uint64_t)npages * PG16;
    uint64_t want = (uint64_t)(npages * blk_per_page);

    /* Run at EL1 (keep segments) and EL0 (normal segments) */
    for (int el = 0; el <= 1; el++) {
        for (int ai = 0; ai < 4; ai++) {
            reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 8192, 0);
            g_m->stop_pc = stop_pc;
            g_cpu0->el = (uint32_t)el;
            g_cpu0->pc = base_pa;
            g_cpu0->x[0] = 0;
            int rc = hv_run(g_cpu0);
            char lbl[64];
            snprintf(lbl, sizeof lbl, "segflush_el%d_ahead%d", el, ahead_vals[ai]);
            check_eq(lbl, (uint64_t)rc, HV_EXIT_HALT);
            check_eq(lbl, g_cpu0->x[0], want);
            if (ai == 3) {
                checks++;
                uint64_t fl = el ? g_m->stats.flush_keep : g_m->stats.flush_segment;
                uint64_t min_fl = el ? 3 : 5;
                if (fl < min_fl) {
                    fprintf(stderr, "FAIL %s: expected >= %llu segment flushes (seg=%llu keep=%llu)\n",
                            lbl, (unsigned long long)min_fl,
                            (unsigned long long)g_m->stats.flush_segment, (unsigned long long)g_m->stats.flush_keep);
                    failures++;
                }
            }
        }
    }
}

/* ---- Test 4b: segments given up from outside (hv_machine_shed) while two CPUs run the same blocks ---- */
static int shed_stop;
static void *shed_thread(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&shed_stop, __ATOMIC_RELAXED)) hv_machine_shed(g_m), usleep(300);
    return NULL;
}

static void test_shed(void) { /* the program of test_segment_flushes, which is still there */
    const uint64_t base_pa = RAM_PA + 0x500000;
    for (int el = 0; el <= 1; el++) {
        reset_machine_1cpu(4, 1, 0, 4, 25, 2, 8192, 0);
        g_m->ncpus = 2;
        g_m->cpus[1] = g_cpu1;
        hv_cpu_reset_index(g_cpu1, g_m, 1);
        hv_machine_reset_after_load(g_m);
        g_m->stop_pc = base_pa + 64ull * PG16;
        __atomic_store_n(&shed_stop, 0, __ATOMIC_RELAXED);
        pthread_t st;
        pthread_create(&st, NULL, shed_thread, NULL);
        for (int round = 0; round < 6; round++) {
            g_cpu0->pc = g_cpu1->pc = base_pa;
            g_cpu0->x[0] = g_cpu1->x[0] = 0;
            g_cpu0->el = g_cpu1->el = (uint32_t)el;
            ThreadArg a0 = {g_cpu0, -1}, a1 = {g_cpu1, -1};
            pthread_t t0, t1;
            pthread_create(&t0, NULL, run_cpu_thread, &a0);
            pthread_create(&t1, NULL, run_cpu_thread, &a1);
            pthread_join(t0, NULL);
            pthread_join(t1, NULL);
            check_eq("shed_rc", (uint64_t)(a0.rc == HV_EXIT_HALT && a1.rc == HV_EXIT_HALT), 1);
            check_eq("shed_x0", g_cpu0->x[0], 64 * 32);
            check_eq("shed_x1", g_cpu1->x[0], 64 * 32);
        }
        __atomic_store_n(&shed_stop, 1, __ATOMIC_RELAXED);
        pthread_join(st, NULL);
        if (el == 0) {
            printf("shed: %llu segments given up, %llu turns\n", (unsigned long long)g_m->stats.flush_shed, (unsigned long long)g_m->stats.flush_segment);
            check_eq("shed_some", g_m->stats.flush_shed > 0, 1);
        }
        /* as a suspend does it: every CPU stopped, all but the newest go, and what is left still runs */
        for (int stay = 2; stay >= 0; stay--) {
            hv_code_drop_old(g_m, stay);
            int full = 0;
            for (uint32_t t = 0; t < g_m->nseg; t++) full += t != g_m->seg_cur && (g_m->seg_filled >> t & 1);
            check_eq("drop_old_left", (uint64_t)(full <= stay), 1);
            g_cpu0->pc = base_pa, g_cpu0->x[0] = 0, g_cpu0->el = (uint32_t)el;
            check_eq("drop_old_rc", (uint64_t)hv_run(g_cpu0), HV_EXIT_HALT);
            check_eq("drop_old_x0", g_cpu0->x[0], 64 * 32);
        }
    }
}

/* ---- Test 5: HV_SHARE dual-VA execution ---- */
static void test_share_dual_va(void) {
    pt_next = 0x700000;
    uint64_t r0 = alloc_pt();
    const uint64_t va1 = 0x10000000ull;
    const uint64_t va2 = 0x20000000ull;
    const uint64_t pa  = RAM_PA + 0x800000;
    memset(ram + (pa - RAM_PA), 0, PG16);
    map_page(r0, 14, 48, va1, 3, pa | PAGE | AF | AP(1));
    map_page(r0, 14, 48, va2, 3, pa | PAGE | AF | AP(1));

    /* Second adjacent page: tests cross-page exits from shared blocks (va1 -> va1+PG16, va2 -> unmapped -> fault). */
    const uint64_t pa2 = RAM_PA + 0x804000;
    memset(ram + (pa2 - RAM_PA), 0, PG16);
    map_page(r0, 14, 48, va1 + PG16, 3, pa2 | PAGE | AF | AP(1));
    /* pa2+0: add x0, x0, #11; svc */
    ram_w(pa2)[0] = add_imm(0, 0, 11);
    ram_w(pa2)[1] = svc_insn();

    /* Function at +0: returns (adr(+0x200)) + helper(x0) + cross_page(+PG16) so vdelta and cross-page share bugs show up. */
    uint32_t *c = ram_w(pa);
    uint32_t i = 0;
    c[i++] = adr_x(2, (int32_t)(0x200 - 0));
    c[i] = br_bl((int32_t)(0x100 / 4 - i)); i++;
    c[i++] = add_x(0, 0, 2);
    c[i] = br_b((int32_t)(PG16 / 4 - i)); i++;
    uint32_t h = 0x100 / 4;
    c[h++] = add_imm(0, 0, 9);
    c[h++] = ret_insn();

    /* Vector for EL0 SVC (+0x400) and lower-EL synchronous abort (+0x400): switch PC to halt stop_pc */
    const uint64_t va_vec = 0xffffff8000000000ull; /* T1SZ 25 */
    const uint64_t pa_vec = RAM_PA + 0x810000;
    uint64_t r1 = alloc_pt();
    map_page(r1, 14, 39, va_vec, 3, pa_vec | PAGE | AF | AP(0));
    memset(ram + (pa_vec - RAM_PA), 0, PG16);
    ram_w(pa_vec + 0x400)[0] = br_b((int32_t)((0x800 - 0x400) / 4));
    (void)eret_insn;

    for (int ai = 0; ai < 4; ai++) {
        reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 1);
        g_cpu0->ttbr0_el1 = r0;
        g_cpu0->ttbr1_el1 = r1;
        g_cpu0->tcr_el1 = 16 | (2u << 14) | (25u << 16) | (1u << 30) | (5ull << 32);
        g_cpu0->mair_el1 = 0xff;
        g_cpu0->vbar_el1 = va_vec;
        g_cpu0->sctlr_el1 |= 1;
        g_m->stop_pc = va_vec + 0x800;

        /* Run at va1 (va1+PG16 mapped -> reaches pa2 -> adds 11) */
        g_cpu0->el = 0;
        g_cpu0->pc = va1;
        g_cpu0->x[0] = 5;
        g_cpu0->sp = va1 + 0x3f00;
        int rc1 = hv_run(g_cpu0);
        check_eq("share_va1_rc", (uint64_t)rc1, HV_EXIT_HALT);
        check_eq("share_va1_x0", g_cpu0->x[0], (va1 + 0x200) + 14 + 11);

        /* Run same physical page at va2 (va2+PG16 UNMAPPED -> must abort, NOT jump to va1's pa2!) */
        g_cpu0->el = 0;
        g_cpu0->pc = va2;
        g_cpu0->x[0] = 5;
        g_cpu0->sp = va2 + 0x3f00;
        g_cpu0->esr_el1 = 0;
        g_cpu0->far_el1 = 0;
        int rc2 = hv_run(g_cpu0);
        check_eq("share_va2_rc", (uint64_t)rc2, HV_EXIT_HALT);
        check_eq("share_va2_x0", g_cpu0->x[0], (va2 + 0x200) + 14);
        check_eq("share_va2_far", g_cpu0->far_el1, va2 + PG16);
    }
}

/* ---- Test 6: HV_WARM: the list of a stopped machine's translations, made again after a resume ---- */
#define WARM_FILE "warm-test.code"
static uint64_t warm_pa = RAM_PA + 0x900000;
enum { WARM_PAGES = 64, WARM_BLOCKS = 32 };

static uint64_t warm_program(void) { /* 2,048 blocks, each adds 1 to x0, through 64 pages */
    for (int p = 0; p < WARM_PAGES; p++) {
        uint32_t *c = ram_w(warm_pa + (uint64_t)p * PG16);
        memset(c, 0, PG16);
        for (int b = 0; b < WARM_BLOCKS; b++) {
            c[b * 64] = add_imm(0, 0, 1);
            c[b * 64 + 1] = br_b(b + 1 < WARM_BLOCKS ? 63 : (int32_t)(PG16 / 4) - (WARM_BLOCKS - 1) * 64 - 1);
        }
        c[63] = (uint32_t)p; /* no two alike */
    }
    ram_w(warm_pa)[40] = 0xd53be041u; /* mrs x1, cntvct_el0: warm_counter */
    ram_w(warm_pa)[41] = br_b((int32_t)(WARM_PAGES * (PG16 / 4)) - 41);
    return warm_pa + (uint64_t)WARM_PAGES * PG16;
}

static void warm_run(const char *lbl, int el, uint64_t want) {
    g_cpu0->el = (uint32_t)el;
    g_cpu0->pc = warm_pa;
    g_cpu0->x[0] = 0;
    check_eq(lbl, (uint64_t)hv_run(g_cpu0), HV_EXIT_HALT);
    check_eq(lbl, g_cpu0->x[0], want);
}

static uint64_t warm_counter(void) { /* the guest's clock, as translated code reads it */
    g_cpu0->el = 1;
    g_cpu0->pc = warm_pa + 160;
    check_eq("counter", (uint64_t)hv_run(g_cpu0), HV_EXIT_HALT);
    return g_cpu0->x[1];
}

static void *warm_writer(void *unused) { /* rewrites an instruction with itself, so blocks are dropped but stay right */
    (void)unused;
    for (uint32_t k = 0; !__atomic_load_n(&g_race_stop, __ATOMIC_RELAXED); k++) {
        uint32_t insn = add_imm(0, 0, 1);
        hv_phys_write(g_m, warm_pa + (k % WARM_PAGES) * PG16 + (k % WARM_BLOCKS) * 256, &insn, 4);
    }
    return NULL;
}

static void *warm_saver(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&g_race_stop, __ATOMIC_RELAXED)) hv_warm_save(g_m, WARM_FILE ".2");
    return NULL;
}

static void warm_again(void) { /* another start with the list */
    hv_machine_reset_after_load(g_m);
    check_eq("list_load", (uint64_t)hv_warm_load(g_m, WARM_FILE), 0);
    g_m->stats.lookup_misses = g_m->stats.streams = g_m->stats.streamed = 0, g_m->stats_interval = 1000;
}

static void test_warm(void) {
    const uint64_t want = WARM_PAGES * WARM_BLOCKS, first_pa = warm_pa;
    char lbl[64];
    for (int el = 0; el <= 1; el++)
        for (int ai = 0; ai < 3; ai++) {
            uint64_t stop = warm_program();
            snprintf(lbl, sizeof lbl, "list_el%d_ahead%d", el, ahead_vals[ai]);
            reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 0);
            g_m->stop_pc = stop;
            hv_knob[HV_K_WARM] = 48;
            warm_run(lbl, el, want);
            check_eq("list_save", (uint64_t)hv_warm_save(g_m, WARM_FILE), 0);
            for (int big = 8; big <= 48; big += 40) {
                hv_knob[HV_K_WARM] = big;
                warm_again();
                check_eq("list_starts", g_m->warm ? g_m->warm->nstarts : 0, want);
                check_eq("list_certain", g_m->warm ? g_m->warm->ncertain : 0, want);
                uint32_t bad = 0; /* they run one after the other, so they are kept in that order */
                for (uint32_t k = 0; g_m->warm && k < g_m->warm->nstarts; k++) {
                    uint32_t st = g_m->warm->start[k];
                    bad += g_m->warm->page[st >> HV_WARM_WORD_BITS].pg != ((warm_pa - RAM_PA) >> 14) + k / WARM_BLOCKS || (st & ((1u << HV_WARM_WORD_BITS) - 1)) != k % WARM_BLOCKS * 64;
                }
                check_eq("list_order", bad, 0);
                warm_run(lbl, el, want);
                check_eq("list_misses", g_m->stats.lookup_misses <= want / (uint64_t)big + 8, 1);
                check_eq("list_made", g_m->stats.streamed, want);
                /* the list this start leaves: the same */
                check_eq("list_save_again", (uint64_t)hv_warm_save(g_m, WARM_FILE ".2"), 0);
                hv_machine_reset_after_load(g_m);
                check_eq("list_load_again", (uint64_t)hv_warm_load(g_m, WARM_FILE ".2"), 0);
                check_eq("list_again", g_m->warm ? (uint64_t)g_m->warm->nstarts << 32 | g_m->warm->npages : 0, want << 32 | WARM_PAGES);
                /* one that ran nothing leaves what it had */
                check_eq("list_save_idle", (uint64_t)hv_warm_save(g_m, WARM_FILE ".2"), 0);
                hv_machine_reset_after_load(g_m);
                check_eq("list_load_idle", (uint64_t)hv_warm_load(g_m, WARM_FILE ".2"), 0);
                check_eq("list_idle", g_m->warm ? (uint64_t)g_m->warm->nstarts << 32 | g_m->warm->ncertain : 0, want << 32 | want);
                /* other code than then in two pages: what runs is what is there now */
                for (int b = 0; b < WARM_BLOCKS; b++) ram_w(warm_pa + 7 * PG16)[b * 64] = add_imm(0, 0, 3);
                memset(ram_w(warm_pa + 5 * PG16) + 1, 0xff, 8); /* and what is no code does no harm unless it runs */
                ram_w(warm_pa + 5 * PG16)[0] = br_b(64);
                warm_again();
                warm_run("list_other", el, want + 2 * WARM_BLOCKS - 1);
                /* the same code, elsewhere */
                memset(ram_w(warm_pa), 0, WARM_PAGES * PG16);
                warm_pa = first_pa + 3 * PG16;
                g_m->stop_pc = warm_program();
                warm_again();
                warm_run("list_moved", el, want);
                check_eq("list_moved_misses", g_m->stats.lookup_misses <= want / (uint64_t)big + 8, 1);
                memset(ram_w(warm_pa), 0, WARM_PAGES * PG16);
                warm_pa = first_pa;
                g_m->stop_pc = warm_program();
                /* while the pages are written, and while lists are */
                for (int saver = 0; saver < 2; saver++) {
                    warm_again();
                    __atomic_store_n(&g_race_stop, 0, __ATOMIC_RELAXED);
                    pthread_t wt;
                    pthread_create(&wt, NULL, saver ? warm_saver : warm_writer, NULL);
                    for (int k = 0; k < 6; k++) warm_run(saver ? "list_saver" : "list_race", el, want);
                    __atomic_store_n(&g_race_stop, 1, __ATOMIC_RELAXED);
                    pthread_join(wt, NULL);
                }
                /* more than the segments hold (32 KB a block): flushed on the way, by a CPU that waits for the saver */
                reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 8192, 0);
                g_m->stop_pc = stop;
                hv_warm_load(g_m, WARM_FILE);
                warm_run("list_overflow", el, want);
                __atomic_store_n(&g_race_stop, 0, __ATOMIC_RELAXED);
                pthread_t wt;
                pthread_create(&wt, NULL, warm_saver, NULL);
                for (int k = 0; k < 3; k++) warm_run("list_overflow_saver", el, want);
                __atomic_store_n(&g_race_stop, 1, __ATOMIC_RELAXED);
                pthread_join(wt, NULL);
                reset_machine_1cpu(ahead_vals[ai], 1, 0, 4, 25, 2, 0, 0);
                g_m->stop_pc = stop;
            }
        }

    /* two CPUs run all of it at once */
    for (int k = 0; k < 8; k++) {
        uint64_t stop = warm_program();
        reset_machine_1cpu(4, 1, 0, 4, 25, 2, 0, 0);
        g_m->ncpus = 2;
        g_m->cpus[1] = g_cpu1;
        hv_cpu_reset_index(g_cpu1, g_m, 1);
        hv_machine_reset_after_load(g_m);
        g_m->stop_pc = stop;
        hv_warm_load(g_m, WARM_FILE);
        g_cpu0->pc = g_cpu1->pc = warm_pa;
        g_cpu0->x[0] = g_cpu1->x[0] = 0;
        g_cpu0->el = g_cpu1->el = 1;
        ThreadArg a0 = {g_cpu0, -1}, a1 = {g_cpu1, -1};
        pthread_t t0, t1;
        pthread_create(&t0, NULL, run_cpu_thread, &a0);
        pthread_create(&t1, NULL, run_cpu_thread, &a1);
        pthread_join(t0, NULL);
        pthread_join(t1, NULL);
        check_eq("list_2cpu_rc", (uint64_t)(a0.rc == HV_EXIT_HALT && a1.rc == HV_EXIT_HALT), 1);
        check_eq("list_2cpu_x0", g_cpu0->x[0], want);
        check_eq("list_2cpu_x1", g_cpu1->x[0], want);
    }

    /* a file that is damaged, cut short, or not there */
    FILE *f = fopen(WARM_FILE, "r+b");
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    for (long at = 0; at < len; at += at < 64 ? 1 : 997) {
        fseek(f, at, SEEK_SET);
        int ch = fgetc(f);
        fseek(f, at, SEEK_SET), fputc(ch ^ 0x10, f), fflush(f);
        if (at >= 20 && at < 24) ; /* the header's unused word */
        else if (hv_warm_load(g_m, WARM_FILE) != -1 || g_m->warm) check_eq("list_damaged", (uint64_t)at, ~0ull);
        fseek(f, at, SEEK_SET), fputc(ch, f), fflush(f);
    }
    check_eq("list_whole", (uint64_t)hv_warm_load(g_m, WARM_FILE), 0);
    check_eq("list_cut", (uint64_t)(ftruncate(fileno(f), len - 2) == 0 && hv_warm_load(g_m, WARM_FILE) == -1), 1);
    fclose(f);
    unlink(WARM_FILE), unlink(WARM_FILE ".2");
    check_eq("list_gone", (uint64_t)(int64_t)hv_warm_load(g_m, WARM_FILE), (uint64_t)-1);

    /* the shared region and the kernel, each slid by something else than at the start before, their pages elsewhere */
    for (int round = 0; round < 3; round++) {
        pt_next = 0x700000;
        uint64_t r0 = alloc_pt(), r1 = alloc_pt(), slide = (uint64_t)round * 5 * PG16;
        const uint64_t va = 0x180004000ull + slide, va_vec = 0xffffff8000000000ull + slide * 2, pa = RAM_PA + 0x800000 + slide * 4, pa_vec = RAM_PA + 0x810000 + slide * 4;
        memset(ram + 0x800000, 0, 0x200000);
        map_page(r0, 14, 48, va, 3, pa | PAGE | AF | AP(1));
        map_page(r0, 14, 48, va + PG16, 3, (pa + PG16) | PAGE | AF | AP(1));
        map_page(r1, 14, 39, va_vec, 3, pa_vec | PAGE | AF | AP(0));
        ram_w(pa)[0] = add_imm(0, 0, 5);
        ram_w(pa)[1] = br_b((int32_t)(PG16 / 4 - 1));
        ram_w(pa + PG16)[0] = add_imm(0, 0, 6);
        ram_w(pa + PG16)[1] = svc_insn();
        ram_w(pa_vec + 0x400)[0] = br_b(0x100);
        reset_machine_1cpu(0, 1, 0, 4, 25, 2, 0, 1);
        g_cpu0->ttbr0_el1 = r0;
        g_cpu0->ttbr1_el1 = r1;
        g_cpu0->tcr_el1 = 16 | (2u << 14) | (25u << 16) | (1u << 30) | (5ull << 32);
        g_cpu0->mair_el1 = 0xff;
        g_cpu0->vbar_el1 = va_vec;
        g_cpu0->sctlr_el1 |= 1;
        g_m->stop_pc = va_vec + 0x800;
        if (round) check_eq("list_sr_load", (uint64_t)hv_warm_load(g_m, WARM_FILE), 0);
        g_m->stats.streamed = 0, g_m->stats.lookup_misses = 0, g_m->stats_interval = 1000;
        for (int k = 0; k < 3; k++) {
            g_cpu0->el = 0;
            g_cpu0->pc = va;
            g_cpu0->x[0] = 1;
            check_eq("list_sr_rc", (uint64_t)hv_run(g_cpu0), HV_EXIT_HALT);
            check_eq("list_sr_x0", g_cpu0->x[0], 12);
        }
        if (!round) check_eq("list_sr_save", (uint64_t)hv_warm_save(g_m, WARM_FILE), 0);
        else check_eq("list_sr_made", g_m->stats.streamed, 3);
        check_eq("list_sr_misses", g_m->stats.lookup_misses, round ? 2 : 3); /* the handler's page: nothing says where the kernel is until it runs */
        g_m->stats_interval = 0;
    }
    unlink(WARM_FILE);
    hv_warm_drop(g_m);
}

#define CODE_FILE WARM_FILE ".code"

/* A machine like a new process's: made anew, its RAM and tables at the fixed addresses. */
static HvMachine *fixed_machine(uint8_t *ram0, uint8_t *copy) {
    if (g_m->ncpus) hv_machine_free(g_m);
    if (ram0) munmap(ram0, RAM_SIZE);
    memset(g_m, 0, sizeof *g_m);
    hv_fix_wanted = 1;
    ram = hv_fix_map(HV_FIX_RAM, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
    if (ram == MAP_FAILED || hv_machine_init(g_m, 64u << 20) != 0 || hv_machine_add_ram(g_m, RAM_PA, RAM_SIZE, ram, 0) != 0) return NULL;
    if (copy) memcpy(ram, copy, RAM_SIZE);
    return g_m;
}

static void test_code_keep(void) {
    const uint64_t want = WARM_PAGES * WARM_BLOCKS;
    uint8_t key[32] = {1, 2, 3}, other[32] = {1, 2, 4}, *copy = malloc(RAM_SIZE);
    if (!fixed_machine(NULL, NULL)) {
        check_eq("keep_fixed_machine", 0, 1);
        return;
    }
    check_eq("keep_fix", (uint64_t)g_m->fix, 1);
    check_eq("keep_code_at", (uint64_t)(uintptr_t)g_m->jit.base, HV_FIX_JIT);
    for (int el = 0; el <= 1; el++)
        for (int kpct = 0; kpct <= 25; kpct += 25) {
            uint64_t stop = warm_program();
            reset_machine_1cpu(4, 1, 0, 4, kpct, 2, 0, 0);
            hv_knob[HV_K_WARM] = 0;
            g_m->stop_pc = stop;
            hv_counter_offset = 0x1234;
            g_m->stats_interval = 1000;
            warm_run("keep_first", el, want);
            for (int k = 0; k < 3; k++) warm_run("keep_again", el, want);
            hv_clock_clear_offset(); /* a first start: the guest's counter is the host's */
            uint64_t before = hv_counter(), read = warm_counter();
            check_eq("keep_counter", read >= before && read - before < 24000000ull * 60, 1);
            const int blocks = g_m->nblocks;
            check_eq("keep_save", (uint64_t)(int64_t)hv_code_save(g_m, CODE_FILE, key), 0);
            memcpy(copy, ram, RAM_SIZE);
            /* a new process: nothing is translated again, not a single miss of the block table */
            if (!fixed_machine(ram, copy)) {
                check_eq("keep_second_machine", 0, 1);
                return;
            }
            reset_machine_1cpu(4, 1, 0, 4, kpct, 2, 0, 0);
            hv_knob[HV_K_WARM] = 0;
            g_m->stop_pc = stop;
            hv_machine_reset_after_load(g_m);
            check_eq("keep_other_key", (uint64_t)(int64_t)hv_code_load(g_m, CODE_FILE, other), (uint64_t)-1);
            hv_knob[HV_K_AHEAD] = 0;
            check_eq("keep_other_knob", (uint64_t)(int64_t)hv_code_load(g_m, CODE_FILE, key), (uint64_t)-1);
            hv_knob[HV_K_AHEAD] = 4;
            check_eq("keep_load", (uint64_t)(int64_t)hv_code_load(g_m, CODE_FILE, key), 0);
            check_eq("keep_blocks", (uint64_t)g_m->nblocks, (uint64_t)blocks);
            const uint64_t then = before + 24000000ull * 86400 * 365; /* resumed: the guest's counter is another than the host's */
            hv_clock_set(then, 256);
            g_m->stats_interval = 1000;
            g_m->stats.translations = 0;
            warm_run("keep_loaded", el, want);
            read = warm_counter();
            check_eq("keep_counter_moved", read >= then && read - then < 24000000ull * 60, 1);
            check_eq("keep_translated", g_m->stats.translations, 0);
            /* the pages are watched as before: new code is seen, by a store of the guest's too */
            for (int b = 0; b < WARM_BLOCKS; b++) {
                uint32_t w = add_imm(0, 0, 3);
                hv_phys_write(g_m, warm_pa + 7 * PG16 + (uint64_t)b * 256, &w, 4);
            }
            warm_run("keep_written", el, want + 2 * WARM_BLOCKS);
            check_eq("keep_translated_new", g_m->stats.translations >= WARM_BLOCKS && g_m->stats.translations <= 2 * WARM_BLOCKS + 8, 1);
            /* everything goes and comes again as ever */
            hv_flush_blocks(g_m);
            warm_run("keep_flushed", el, want + 2 * WARM_BLOCKS);
            /* saved from a machine that was itself put back, with what it made since */
            check_eq("keep_save2", (uint64_t)(int64_t)hv_code_save(g_m, CODE_FILE, key), 0);
            hv_machine_reset_after_load(g_m);
            check_eq("keep_load2", (uint64_t)(int64_t)hv_code_load(g_m, CODE_FILE, key), 0);
            g_m->stats.translations = 0;
            warm_run("keep_loaded2", el, want + 2 * WARM_BLOCKS);
            check_eq("keep_translated2", g_m->stats.translations, 0);
            /* damaged anywhere, or cut: refused, and the machine runs without */
            FILE *f = fopen(CODE_FILE, "r+b");
            fseek(f, 0, SEEK_END);
            long len = ftell(f), bad = 0;
            for (long at = 5; at < len; at += at < 8192 ? 611 : len / 23) {
                fseek(f, at, SEEK_SET);
                int ch = fgetc(f);
                fseek(f, at, SEEK_SET), fputc(ch ^ 0x10, f), fflush(f);
                hv_machine_reset_after_load(g_m);
                /* the gap between the records and the first bytes is nobody's */
                if (hv_code_load(g_m, CODE_FILE, key) != 0) bad++;
                if (at % 3 == 0) warm_run("keep_damaged", el, want + 2 * WARM_BLOCKS);
                fseek(f, at, SEEK_SET), fputc(ch, f), fflush(f);
            }
            check_eq("keep_damage_seen", bad > 20, 1);
            check_eq("keep_cut", (uint64_t)(ftruncate(fileno(f), len - 4096) == 0 && hv_code_load(g_m, CODE_FILE, key) == -1), 1);
            fclose(f);
            hv_machine_reset_after_load(g_m);
            warm_run("keep_after", el, want + 2 * WARM_BLOCKS);
            unlink(CODE_FILE);
            hv_clock_clear_offset();
        }
    free(copy);
}

int main(void) {
    g_m = calloc(1, sizeof *g_m);
    g_cpu0 = calloc(1, sizeof *g_cpu0);
    g_cpu1 = calloc(1, sizeof *g_cpu1);
    ram = aligned_alloc(65536, RAM_SIZE);
    if (!g_m || !g_cpu0 || !g_cpu1 || !ram) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }
    if (hv_machine_init(g_m, 64u << 20) != 0 || hv_machine_add_ram(g_m, RAM_PA, RAM_SIZE, ram, 0) != 0) {
        fprintf(stderr, "machine init failed\n");
        return 2;
    }
    test_control_flow();
    test_page_boundaries();
    test_smc_same_cpu(0);
    test_smc_same_cpu(1);
    test_smc_cross_cpu(0);
    test_smc_cross_cpu(1);
    test_smc_race_rollback();
    test_segment_flushes();
    test_shed();
    test_share_dual_va();
    test_warm();
    test_code_keep();
    printf("test_ahead: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
