/* Tests for Resume Part 1 (host/state.c/.h):
   1. Two-vCPU live guest with virtual timers + SGI: baseline vs same-process
      save/load, balloon hole preservation, PL031 wall clock, one-use-only.
   2. Child-process load via fork() continuing the same two-vCPU run.
   3. Host counter reboot simulation (offset continuity on inline CNTVCT/CNTPCT
      and timers).
   4. Corrupted, truncated, wrong-version, wrong-build, wrong-config and
      changed-disk files refused with the target machine untouched.
   5. Field-by-field round-trip across all devices and PVG-Lite. */

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/falloc.h>
#endif

#include "../core/codekeep.h"
#include "dispatch.h"
#include "machine.h"
#include "pvg_lite.h"
#include "state.h"
#include "sysreg.h"
#include "timer.h"
#include "vmapple.h"

#define RAM_SIZE   (64ull << 20)
#define CODE_OFF   0x010000ull
#define VEC0_OFF   0x020000ull
#define VEC1_OFF   0x022000ull
#define DATA_OFF   0x040000ull
#define BALLOON_OFF 0x080000ull
#define STACK0_OFF 0x0a0000ull
#define STACK1_OFF 0x0b0000ull
#define STOP_PC    (VMAPPLE_MEM + 0x0f0000ull)
#define CNT_TEST_CODE_OFF 0x0c0000ull
#define CNT_TEST_DATA_OFF 0x0d0000ull

#define GIC_IAR1   0xc600u /* S3_0_C12_C12_0 */
#define GIC_EOIR1  0xc601u /* S3_0_C12_C12_1 */
#define GIC_PMR    0xc230u /* S3_0_C4_C6_0 */
#define GIC_IGRP1  0xc607u /* S3_0_C12_C12_7 */
#define GIC_SGI1R  0xc5d5u /* S3_0_C12_C11_5 */

/* Shared guest data layout at VMAPPLE_MEM + DATA_OFF. */
typedef struct GuestData {
    uint64_t irq_count[2];
    uint64_t sgi_count[2];
    uint64_t sum[2];
    uint64_t done[2];
    uint64_t mono_fail[2];
    uint64_t vct_last[2];
    uint64_t pct_last[2];
    uint64_t vct_min_seen[2];
    uint64_t pct_min_seen[2];
    uint64_t step[2];
} GuestData;

#define CPU0_STEPS 80000ull
#define CPU1_STEPS 60000ull
#define CPU0_TARGET_IRQS 4ull
#define CPU1_TARGET_IRQS 2ull

static int checks, failures;

static void check_u64(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("  FAIL %s: got 0x%llx (%llu), want 0x%llx (%llu)\n",
               what, (unsigned long long)got, (unsigned long long)got,
               (unsigned long long)want, (unsigned long long)want);
        failures++;
    }
}

static void check_true(const char *what, int cond) {
    checks++;
    if (!cond) {
        printf("  FAIL %s\n", what);
        failures++;
    }
}

static const char *work_dir(void) {
    const char *w = getenv("HV_TEST_WORK");
    if (w && *w) return w;
    w = getenv("TMPDIR");
    return w && *w ? w : "/tmp";
}

/* ---- Minimal AArch64 emitter for self-contained guest test code ---- */

typedef struct {
    uint32_t *w;
    uint32_t n;
    uint32_t cap;
} Asm;

static void emit(Asm *a, uint32_t insn) {
    if (a->n < a->cap) a->w[a->n] = insn;
    a->n++;
}

static void emit_movz(Asm *a, int rd, uint16_t imm, int shift) {
    emit(a, 0xd2800000u | ((uint32_t)(shift / 16) << 21) | ((uint32_t)imm << 5) | (uint32_t)rd);
}

static void emit_movk(Asm *a, int rd, uint16_t imm, int shift) {
    emit(a, 0xf2800000u | ((uint32_t)(shift / 16) << 21) | ((uint32_t)imm << 5) | (uint32_t)rd);
}

static void emit_mov64(Asm *a, int rd, uint64_t val) {
    emit_movz(a, rd, (uint16_t)(val & 0xffffu), 0);
    if ((val >> 16) & 0xffffu) emit_movk(a, rd, (uint16_t)((val >> 16) & 0xffffu), 16);
    if ((val >> 32) & 0xffffu) emit_movk(a, rd, (uint16_t)((val >> 32) & 0xffffu), 32);
    if ((val >> 48) & 0xffffu) emit_movk(a, rd, (uint16_t)((val >> 48) & 0xffffu), 48);
}

static void emit_add_imm(Asm *a, int rd, int rn, uint32_t imm) {
    emit(a, 0x91000000u | (imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_add_reg(Asm *a, int rd, int rn, int rm) {
    emit(a, 0x8b000000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_mul(Asm *a, int rd, int rn, int rm) {
    emit(a, 0x9b007c00u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_ldr_x(Asm *a, int rt, int rn, uint32_t off) {
    emit(a, 0xf9400000u | ((off / 8u) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_str_x(Asm *a, int rt, int rn, uint32_t off) {
    emit(a, 0xf9000000u | ((off / 8u) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_str_w(Asm *a, int rt, int rn, uint32_t off) {
    emit(a, 0xb9000000u | ((off / 4u) << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_cmp_imm(Asm *a, int rn, uint32_t imm) {
    emit(a, 0xf100001fu | (imm << 10) | ((uint32_t)rn << 5));
}

static void emit_cmp_reg(Asm *a, int rn, int rm) {
    emit(a, 0xeb00001fu | ((uint32_t)rm << 16) | ((uint32_t)rn << 5));
}

static void emit_b(Asm *a, int32_t off) {
    emit(a, 0x14000000u | ((uint32_t)off & 0x03ffffffu));
}

static void emit_bcond(Asm *a, int cond, int32_t off) {
    emit(a, 0x54000000u | (((uint32_t)off & 0x7ffffu) << 5) | (uint32_t)cond);
}

static void emit_mrs(Asm *a, int rt, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2) {
    emit(a, 0xd5380000u | (op1 << 16) | (crn << 12) | (crm << 8) | (op2 << 5) | (uint32_t)rt);
}

static void emit_msr(Asm *a, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, int rt) {
    emit(a, 0xd5180000u | (op1 << 16) | (crn << 12) | (crm << 8) | (op2 << 5) | (uint32_t)rt);
}

static void emit_eret(Asm *a) { emit(a, 0xd69f03e0u); }
static void emit_daifclr_irq(Asm *a) { emit(a, 0xd50342ffu); } /* DAIFClr #2 (unmask IRQ) */
static void emit_daifset_irq(Asm *a) { emit(a, 0xd50342dfu); } /* DAIFSet #2 (mask IRQ) */
static void emit_yield(Asm *a) { emit(a, 0xd503203fu); }

static uint64_t expected_sum(uint64_t steps) {
    uint64_t s = 0;
    for (uint64_t i = 1; i <= steps; i++) s += i * 31u + 7u;
    return s;
}

/* Vector table IRQ stub at VBAR + 0x280 branches to full handler at VBAR + 0x800. */
static void build_vector_table(uint8_t *ram, uint64_t vec_off, int cpu_id, uint64_t target_irqs) {
    memset(ram + vec_off, 0, 0x1000);
    /* Fill sync/fiq/serror stubs with simple ERET just in case. */
    uint32_t *v0 = (uint32_t *)(ram + vec_off + 0x200);
    v0[0] = 0xd69f03e0u;
    uint32_t *v1 = (uint32_t *)(ram + vec_off + 0x280);
    v1[0] = 0x14000000u | (((0x800u - 0x280u) / 4u) & 0x03ffffffu); /* b +0x580 -> VBAR+0x800 */
    uint32_t *v2 = (uint32_t *)(ram + vec_off + 0x300);
    v2[0] = 0xd69f03e0u;
    uint32_t *v3 = (uint32_t *)(ram + vec_off + 0x380);
    v3[0] = 0xd69f03e0u;

    /* Put handler body at VBAR + 0x800 (well clear of all vector slots). */
    Asm a = {.w = (uint32_t *)(ram + vec_off + 0x800), .n = 0, .cap = 128};
    uint64_t data_base = VMAPPLE_MEM + DATA_OFF;
    uint32_t irq_off = (uint32_t)offsetof(GuestData, irq_count) + (uint32_t)cpu_id * 8u;
    uint32_t sgi_off = (uint32_t)offsetof(GuestData, sgi_count) + (uint32_t)cpu_id * 8u;

    /* Save x10..x14 on stack (SP is 16-byte aligned). */
    emit(&a, 0xd100c3ffu); /* sub sp, sp, #48 */
    emit_str_x(&a, 10, 31, 0);
    emit_str_x(&a, 11, 31, 8);
    emit_str_x(&a, 12, 31, 16);
    emit_str_x(&a, 13, 31, 24);
    emit_str_x(&a, 14, 31, 32);

    emit_mrs(&a, 10, 0, 12, 12, 0); /* x10 = ICC_IAR1_EL1 */
    emit_mov64(&a, 11, data_base);
    emit_cmp_imm(&a, 10, 27);       /* virtual timer PPI 27? */
    uint32_t b_not_timer = a.n;
    emit_bcond(&a, 1, 0);           /* b.ne not_timer */

    /* Timer IRQ */
    emit_ldr_x(&a, 12, 11, irq_off);
    emit_add_imm(&a, 12, 12, 1);
    emit_str_x(&a, 12, 11, irq_off);
    emit_mov64(&a, 13, target_irqs);
    emit_cmp_reg(&a, 12, 13);
    uint32_t b_disable = a.n;
    emit_bcond(&a, 2, 0);           /* b.hs disable_timer */
    emit_movz(&a, 14, 12000, 0);    /* re-arm 0.5 ms */
    emit_msr(&a, 3, 14, 3, 0, 14);  /* CNTV_TVAL_EL0 */
    uint32_t b_after_timer = a.n;
    emit_b(&a, 0);
    /* disable_timer: */
    uint32_t lbl_disable = a.n;
    emit_movz(&a, 14, 0, 0);
    emit_msr(&a, 3, 14, 3, 1, 14);  /* CNTV_CTL_EL0 = 0 */
    uint32_t b_eoi_from_timer = a.n;
    emit_b(&a, 0);

    /* not_timer: check SGI 3 */
    uint32_t lbl_not_timer = a.n;
    emit_cmp_imm(&a, 10, 3);
    uint32_t b_eoi_other = a.n;
    emit_bcond(&a, 1, 0);           /* b.ne eoi */
    emit_ldr_x(&a, 12, 11, sgi_off);
    emit_add_imm(&a, 12, 12, 1);
    emit_str_x(&a, 12, 11, sgi_off);

    /* eoi: */
    uint32_t lbl_eoi = a.n;
    emit_msr(&a, 0, 12, 12, 1, 10); /* ICC_EOIR1_EL1 = x10 */
    emit_ldr_x(&a, 10, 31, 0);
    emit_ldr_x(&a, 11, 31, 8);
    emit_ldr_x(&a, 12, 31, 16);
    emit_ldr_x(&a, 13, 31, 24);
    emit_ldr_x(&a, 14, 31, 32);
    emit(&a, 0x9100c3ffu); /* add sp, sp, #48 */
    emit_eret(&a);

    a.w[b_not_timer]      = 0x54000000u | (((uint32_t)(lbl_not_timer - b_not_timer) & 0x7ffffu) << 5) | 1u;
    a.w[b_disable]        = 0x54000000u | (((uint32_t)(lbl_disable - b_disable) & 0x7ffffu) << 5) | 2u;
    a.w[b_after_timer]    = 0x14000000u | ((uint32_t)(lbl_eoi - b_after_timer) & 0x03ffffffu);
    a.w[b_eoi_from_timer] = 0x14000000u | ((uint32_t)(lbl_eoi - b_eoi_from_timer) & 0x03ffffffu);
    a.w[b_eoi_other]      = 0x54000000u | (((uint32_t)(lbl_eoi - b_eoi_other) & 0x7ffffu) << 5) | 1u;
    check_true("vector handler fits in body slot", a.n <= a.cap);
}

static void build_cpu_entry(uint8_t *ram, uint64_t code_off, int cpu_id, uint64_t steps, uint64_t target_irqs) {
    Asm a = {.w = (uint32_t *)(ram + code_off), .n = 0, .cap = 192};
    uint64_t data_base = VMAPPLE_MEM + DATA_OFF;
    uint64_t vec_base = VMAPPLE_MEM + (cpu_id == 0 ? VEC0_OFF : VEC1_OFF);
    uint64_t rd_base = VMAPPLE_GIC_REDIST + (uint64_t)cpu_id * 0x20000ull;

    /* Set VBAR_EL1 and enable GICv3. */
    emit_mov64(&a, 0, vec_base);
    emit_msr(&a, 0, 12, 0, 0, 0); /* VBAR_EL1 */
    if (cpu_id == 0) {
        emit_mov64(&a, 0, VMAPPLE_GIC_DIST);
        emit_movz(&a, 1, 3, 0);
        emit_str_w(&a, 1, 0, 0x00); /* GICD_CTLR = EnableGrp0|EnableGrp1 */
    }
    emit_mov64(&a, 0, rd_base);
    emit_movz(&a, 1, 0, 0);
    emit_str_w(&a, 1, 0, 0x14); /* GICR_WAKER = 0 */
    emit_mov64(&a, 0, rd_base + 0x10000ull);
    uint32_t ppi_mask = (1u << 27) | (1u << 3);
    emit_mov64(&a, 1, ppi_mask);
    emit_str_w(&a, 1, 0, 0x80);  /* IGROUPR0: PPI 27 & SGI 3 -> Group 1 */
    emit_str_w(&a, 1, 0, 0x100); /* ISENABLER0 */
    emit_movz(&a, 1, 0x80, 0);
    emit(&a, 0x39000000u | ((0x400u + 27u) << 10) | (0u << 5) | 1u); /* strb w1, [x0, #0x400+27] */
    emit(&a, 0x39000000u | ((0x400u + 3u) << 10) | (0u << 5) | 1u);  /* strb w1, [x0, #0x400+3] */

    emit_movz(&a, 1, 0xff, 0);
    emit_msr(&a, 0, 4, 6, 0, 1);   /* ICC_PMR_EL1 = 0xff */
    emit_movz(&a, 1, 1, 0);
    emit_msr(&a, 0, 12, 12, 7, 1); /* ICC_IGRPEN1_EL1 = 1 */

    /* Initialize counter baseline and arm virtual timer for 0.5 ms (12000 ticks @ 24 MHz). */
    emit_mov64(&a, 20, data_base);
    emit_mrs(&a, 21, 3, 14, 0, 2); /* x21 = CNTVCT_EL0 */
    emit_mrs(&a, 22, 3, 14, 0, 1); /* x22 = CNTPCT_EL0 */
    emit_str_x(&a, 21, 20, (uint32_t)offsetof(GuestData, vct_last) + (uint32_t)cpu_id * 8u);
    emit_str_x(&a, 22, 20, (uint32_t)offsetof(GuestData, pct_last) + (uint32_t)cpu_id * 8u);
    emit_str_x(&a, 21, 20, (uint32_t)offsetof(GuestData, vct_min_seen) + (uint32_t)cpu_id * 8u);
    emit_str_x(&a, 22, 20, (uint32_t)offsetof(GuestData, pct_min_seen) + (uint32_t)cpu_id * 8u);
    emit_movz(&a, 1, 12000, 0);
    emit_msr(&a, 3, 14, 3, 0, 1);  /* CNTV_TVAL_EL0 */
    emit_movz(&a, 1, 1, 0);
    emit_msr(&a, 3, 14, 3, 1, 1);  /* CNTV_CTL_EL0 = enable */
    emit_daifclr_irq(&a);

    /* Deterministic compute loop: registers x23=step, x24=sum, x25=steps, x26=31. */
    emit_movz(&a, 23, 0, 0);
    emit_movz(&a, 24, 0, 0);
    emit_mov64(&a, 25, steps);
    emit_movz(&a, 26, 31, 0);

    uint32_t loop_top = a.n;
    emit_add_imm(&a, 23, 23, 1);
    emit_mul(&a, 2, 23, 26);
    emit_add_imm(&a, 2, 2, 7);
    emit_add_reg(&a, 24, 24, 2);
    emit_str_x(&a, 23, 20, (uint32_t)offsetof(GuestData, step) + (uint32_t)cpu_id * 8u);
    emit_str_x(&a, 24, 20, (uint32_t)offsetof(GuestData, sum) + (uint32_t)cpu_id * 8u);

    /* Check monotonicity of CNTVCT_EL0 and CNTPCT_EL0. */
    emit_mrs(&a, 3, 3, 14, 0, 2);
    emit_cmp_reg(&a, 3, 21);
    uint32_t b_vok = a.n;
    emit_bcond(&a, 2, 0); /* b.hs */
    emit_movz(&a, 4, 1, 0);
    emit_str_x(&a, 4, 20, (uint32_t)offsetof(GuestData, mono_fail) + (uint32_t)cpu_id * 8u);
    uint32_t lbl_vok = a.n;
    emit_movz(&a, 0, 0, 0); /* noop replaced below with mov x21, x3 */
    a.w[a.n - 1] = 0xaa0303f5u; /* mov x21, x3 */
    emit_str_x(&a, 21, 20, (uint32_t)offsetof(GuestData, vct_last) + (uint32_t)cpu_id * 8u);

    emit_mrs(&a, 3, 3, 14, 0, 1);
    emit_cmp_reg(&a, 3, 22);
    uint32_t b_pok = a.n;
    emit_bcond(&a, 2, 0); /* b.hs */
    emit_movz(&a, 4, 1, 0);
    emit_str_x(&a, 4, 20, (uint32_t)offsetof(GuestData, mono_fail) + (uint32_t)cpu_id * 8u);
    uint32_t lbl_pok = a.n;
    emit(&a, 0xaa0303f6u); /* mov x22, x3 */
    emit_str_x(&a, 22, 20, (uint32_t)offsetof(GuestData, pct_last) + (uint32_t)cpu_id * 8u);

    emit_cmp_reg(&a, 23, 25);
    emit_bcond(&a, 3, (int32_t)(loop_top - a.n)); /* b.lo loop_top */

    a.w[b_vok] = 0x54000000u | (((uint32_t)(lbl_vok - b_vok) & 0x7ffffu) << 5) | 2u;
    a.w[b_pok] = 0x54000000u | (((uint32_t)(lbl_pok - b_pok) & 0x7ffffu) << 5) | 2u;

    /* Wait for timer IRQs to complete. */
    uint32_t irq_off = (uint32_t)offsetof(GuestData, irq_count) + (uint32_t)cpu_id * 8u;
    emit_mov64(&a, 27, target_irqs);
    uint32_t wait_irq = a.n;
    emit_ldr_x(&a, 2, 20, irq_off);
    emit_cmp_reg(&a, 2, 27);
    uint32_t b_irq_done = a.n;
    emit_bcond(&a, 2, 0); /* b.hs */
    emit_yield(&a);
    emit_b(&a, (int32_t)(wait_irq - a.n));
    uint32_t lbl_irq_done = a.n;
    a.w[b_irq_done] = 0x54000000u | (((uint32_t)(lbl_irq_done - b_irq_done) & 0x7ffffu) << 5) | 2u;

    if (cpu_id == 0) {
        /* Send SGI 3 to CPU 1 (TargetList = 2, INTID = 3 << 24). */
        emit_mov64(&a, 2, (3ull << 24) | 2ull);
        emit_msr(&a, 0, 12, 11, 5, 2); /* ICC_SGI1R_EL1 */
    } else {
        /* CPU 1 waits for SGI 3 from CPU 0. */
        uint32_t sgi_off = (uint32_t)offsetof(GuestData, sgi_count) + 8u;
        uint32_t wait_sgi = a.n;
        emit_ldr_x(&a, 2, 20, sgi_off);
        emit_cmp_imm(&a, 2, 1);
        uint32_t b_sgi_done = a.n;
        emit_bcond(&a, 2, 0);
        emit_yield(&a);
        emit_b(&a, (int32_t)(wait_sgi - a.n));
        uint32_t lbl_sgi_done = a.n;
        a.w[b_sgi_done] = 0x54000000u | (((uint32_t)(lbl_sgi_done - b_sgi_done) & 0x7ffffu) << 5) | 2u;
    }

    emit_daifset_irq(&a);
    emit_movz(&a, 1, 1, 0);
    emit_str_x(&a, 1, 20, (uint32_t)offsetof(GuestData, done) + (uint32_t)cpu_id * 8u);

    /* Branch to STOP_PC. */
    emit_mov64(&a, 0, STOP_PC);
    emit(&a, 0xd61f0000u); /* br x0 */
    check_true("entry code fits", a.n <= a.cap);
}

/* ---- Machine fixture helpers ---- */

typedef struct {
    HvMachine m;
    HvCpu cpus[2];
    HvVmapple board;
    HvDisk root;
    HvDisk aux;
    int has_disks;
} TestVm;

static int make_disk_file(const char *path, uint64_t size, uint8_t salt) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    uint8_t buf[4096];
    for (uint64_t off = 0; off < size; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(((off + i) / 512) * 13 + i + salt);
        if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

static int vm_create(TestVm *vm, const char *root_path, const char *aux_path,
                     const char *ram_path, int ncpus, uint64_t ram_size, uint32_t w, uint32_t h) {
    memset(vm, 0, sizeof *vm);
    hv_pvg_lite_set_mode(w, h);
    if (hv_machine_init(&vm->m, 4 << 20) != 0) return -1;
    vm->m.stop_pc = STOP_PC;
    if (root_path && aux_path) {
        if (hv_disk_open(&vm->root, root_path, 0, 0) != 0) return -1;
        if (hv_disk_open(&vm->aux, aux_path, 16384, 0) != 0) return -1;
        vm->has_disks = 1;
    }
    if (ram_path) {
        setenv("HV_RAM_FILE", ram_path, 1);
        setenv("HV_RAM_NO_LEDGER", "1", 1);
        setenv("HV_RAM_NO_PREFAULT", "1", 1);
    } else {
        unsetenv("HV_RAM_FILE");
    }
    setenv("HV_BALLOON", "0", 1);
    setenv("HV_NO_SOUND", "1", 1);
    HvCfgParams cfg = {
        .nr_cpus = (uint32_t)ncpus,
        .ecid = 0x1122334455667788ull,
        .seed = 0x123456789abcdef0ull,
        .mac_en0 = {2, 0, 0, 0xaa, 0xbb, 0xcc},
    };
    static const uint8_t mac[6] = {2, 0, 0, 0xaa, 0xbb, 0xcc};
    if (hv_vmapple_create(&vm->board, &vm->m, vm->cpus, ram_size,
                          vm->has_disks ? &vm->root : NULL,
                          vm->has_disks ? &vm->aux : NULL,
                          &cfg, mac) != 0) {
        return -1;
    }
    hv_vmapple_reset_cpu(&vm->board);
    return 0;
}

static void vm_load_guest(TestVm *vm) {
    memset(vm->board.ram + CODE_OFF, 0, 0x4000);
    build_vector_table(vm->board.ram, VEC0_OFF, 0, CPU0_TARGET_IRQS);
    build_vector_table(vm->board.ram, VEC1_OFF, 1, CPU1_TARGET_IRQS);
    build_cpu_entry(vm->board.ram, CODE_OFF, 0, CPU0_STEPS, CPU0_TARGET_IRQS);
    build_cpu_entry(vm->board.ram, CODE_OFF + 0x1000, 1, CPU1_STEPS, CPU1_TARGET_IRQS);
    memset(vm->board.ram + DATA_OFF, 0, sizeof(GuestData));
    for (int i = 0; i < 2; i++) {
        vm->cpus[i].pc = VMAPPLE_MEM + CODE_OFF + (uint64_t)i * 0x1000ull;
        vm->cpus[i].sp = VMAPPLE_MEM + (i == 0 ? STACK0_OFF : STACK1_OFF);
        vm->cpus[i].sp_el1 = vm->cpus[i].sp;
        vm->cpus[i].el = 1;
        vm->cpus[i].spsel = 1;
        vm->cpus[i].daif = HV_PSTATE_DAIF;
        vm->cpus[i].off = 0;
    }
    /* Non-zero sentinel page and a ballooned hole page. */
    memset(vm->board.ram + BALLOON_OFF, 0x3c, 16384);
    memset(vm->board.ram + BALLOON_OFF + 16384, 0, 16384);
    if (vm->board.ram_fd >= 0) {
#ifdef __linux__
        (void)fallocate(vm->board.ram_fd, 0x02 | 0x01, (off_t)(BALLOON_OFF + 16384), 16384);
#endif
    }
}

static void kick(TestVm *vm);

static void vm_destroy(TestVm *vm) {
    kick(NULL);
    if (vm->has_disks) {
        hv_disk_close(&vm->root);
        hv_disk_close(&vm->aux);
        vm->has_disks = 0;
    }
    if (vm->board.ram && vm->board.ram != (uint8_t *)-1) {
        munmap(vm->board.ram, vm->board.ram_size);
        vm->board.ram = NULL;
    }
    if (vm->board.rom && vm->board.rom != (uint8_t *)-1) {
        munmap(vm->board.rom, 0x100000);
        vm->board.rom = NULL;
    }
    if (vm->board.ram_fd >= 0) {
        close(vm->board.ram_fd);
        vm->board.ram_fd = -1;
    }
    hv_machine_free(&vm->m);
}

/* The host's kicker (host/vm.c): without it a guest spinning in chained blocks never comes back to look at its timers. */
static TestVm *volatile kick_vm;
static pthread_mutex_t kick_mu = PTHREAD_MUTEX_INITIALIZER;

static void *kicker(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&kick_mu);
        if (kick_vm) hv_machine_kick_all(&kick_vm->m);
        pthread_mutex_unlock(&kick_mu);
        usleep(1000);
    }
    return NULL;
}

static void kick(TestVm *vm) {
    static pid_t started; /* a forked child has no threads but its own */
    pthread_mutex_lock(&kick_mu);
    kick_vm = vm;
    pthread_mutex_unlock(&kick_mu);
    if (started != getpid()) {
        pthread_t t;
        started = getpid();
        if (pthread_create(&t, NULL, kicker, NULL) == 0) pthread_detach(t);
    }
}

static void *run_vcpu_thread(void *arg) {
    HvCpu *c = arg;
    (void)hv_run(c);
    return NULL;
}

static void run_to_completion(TestVm *vm) {
    pthread_t t[2];
    kick(vm);
    pthread_create(&t[0], NULL, run_vcpu_thread, &vm->cpus[0]);
    pthread_create(&t[1], NULL, run_vcpu_thread, &vm->cpus[1]);
    pthread_join(t[0], NULL);
    pthread_join(t[1], NULL);
}

static void verify_guest_result(const char *tag, const TestVm *vm) {
    const GuestData *d = (const GuestData *)(vm->board.ram + DATA_OFF);
    char label[96];
    snprintf(label, sizeof label, "%s cpu0 done", tag); check_u64(label, d->done[0], 1);
    snprintf(label, sizeof label, "%s cpu1 done", tag); check_u64(label, d->done[1], 1);
    snprintf(label, sizeof label, "%s cpu0 irqs", tag); check_u64(label, d->irq_count[0], CPU0_TARGET_IRQS);
    snprintf(label, sizeof label, "%s cpu1 irqs", tag); check_u64(label, d->irq_count[1], CPU1_TARGET_IRQS);
    snprintf(label, sizeof label, "%s cpu1 sgi", tag);  check_u64(label, d->sgi_count[1], 1);
    snprintf(label, sizeof label, "%s cpu0 sum", tag);  check_u64(label, d->sum[0], expected_sum(CPU0_STEPS));
    snprintf(label, sizeof label, "%s cpu1 sum", tag);  check_u64(label, d->sum[1], expected_sum(CPU1_STEPS));
    snprintf(label, sizeof label, "%s cpu0 mono", tag); check_u64(label, d->mono_fail[0], 0);
    snprintf(label, sizeof label, "%s cpu1 mono", tag); check_u64(label, d->mono_fail[1], 0);
}

static int file_has_hole(int fd, off_t off) {
#ifdef SEEK_DATA
    if (fd < 0) return -1;
    off_t d = lseek(fd, off, SEEK_DATA);
    if (d < 0 && errno == ENXIO) return 1;
    if (d >= off + 16384) return 1;
    return 0;
#else
    (void)fd; (void)off;
    return -1;
#endif
}

/* ---- Test 1 & 2: Baseline, live save/load (same process + fork) ---- */

/* As the app's process has it: whatever translated code can hold the address of lies where the next process has it too,
   or the translations kept with a state are of no use (codekeep.h). */
static void test_fixed_places(const char *root_path, const char *aux_path, const char *dir) {
#ifdef __linux__
    printf("[0/5] Everything at its fixed address\n");
    char ram_path[512];
    snprintf(ram_path, sizeof ram_path, "%s/hv-state-ram-fix", dir);
    for (int file = 0; file < 2; file++) {
        pid_t pid = fork(); /* a process of its own, as the places are taken after this */
        if (pid == 0) {
            TestVm *v = calloc(1, sizeof *v);
            hv_fix_wanted = 1;
            if (!v || vm_create(v, root_path, aux_path, file ? ram_path : NULL, 2, RAM_SIZE, 1280, 720) != 0) _exit(2);
            if (!v->m.fix || v->m.nram < 3) _exit(3);
            for (int i = 0; i < v->m.nram; i++) {
                uint64_t at = (uint64_t)(uintptr_t)v->m.ram[i].host;
                if (at < HV_FIX_JIT || at >= HV_FIX_RAM + RAM_SIZE) _exit(4 + i);
            }
            for (int i = 0; i < v->m.ntab; i++) if (!v->m.tab[i].mapped) _exit(20 + i);
            _exit(0);
        }
        int status = -1;
        check_true("fixed waitpid", pid > 0 && waitpid(pid, &status, 0) == pid);
        check_u64("fixed places", (uint64_t)(WIFEXITED(status) ? WEXITSTATUS(status) : 255), 0);
    }
#else
    (void)root_path, (void)aux_path, (void)dir;
#endif
}

static void test_live_save_load(const char *root_path, const char *aux_path, const char *dir) {
    printf("[1/5] Baseline + live 2-vCPU save/load (same process)\n");
    char ram_a[512], ram_b[512], state_path[512], state_fork[512];
    snprintf(ram_a, sizeof ram_a, "%s/hv-state-ram-a", dir);
    snprintf(ram_b, sizeof ram_b, "%s/hv-state-ram-b", dir);
    snprintf(state_path, sizeof state_path, "%s/hv-state-test.bin", dir);
    snprintf(state_fork, sizeof state_fork, "%s/hv-state-fork.bin", dir);

    hv_clock_clear_offset();
    TestVm *base = calloc(1, sizeof *base);
    check_true("base vm_create", vm_create(base, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    vm_load_guest(base);
    run_to_completion(base);
    verify_guest_result("baseline", base);
    vm_destroy(base);
    free(base);

    /* Machine A: run live, save mid-flight after CPU0 gets >= 1 timer IRQ. */
    TestVm *va = calloc(1, sizeof *va);
    check_true("va vm_create", vm_create(va, root_path, aux_path, ram_a, 2, RAM_SIZE, 1280, 720) == 0);
    vm_load_guest(va);
    pthread_t ta[2];
    kick(va);
    pthread_create(&ta[0], NULL, run_vcpu_thread, &va->cpus[0]);
    pthread_create(&ta[1], NULL, run_vcpu_thread, &va->cpus[1]);
    GuestData *da = (GuestData *)(va->board.ram + DATA_OFF);
    for (int tries = 0; tries < 2000; tries++) {
        if (__atomic_load_n(&da->irq_count[0], __ATOMIC_ACQUIRE) >= 1 &&
            __atomic_load_n(&da->step[0], __ATOMIC_ACQUIRE) > 0) break;
        usleep(500);
    }
    check_true("va save ok", hv_state_save(&va->board, state_path) == 0);
    check_true("va save fork copy ok", hv_state_save(&va->board, state_fork) == 0);
    uint64_t saved_vct0 = da->vct_last[0];
    uint64_t saved_rtc_now = (uint64_t)time(NULL);
    /* Wait for va threads to finish naturally. */
    pthread_join(ta[0], NULL);
    pthread_join(ta[1], NULL);
    verify_guest_result("va_after_save", va);
    vm_destroy(va);
    free(va);

    /* Machine B: load into fresh VM in same process. */
    TestVm *vb = calloc(1, sizeof *vb);
    check_true("vb vm_create", vm_create(vb, root_path, aux_path, ram_b, 2, RAM_SIZE, 1280, 720) == 0);
    check_true("vb load ok", hv_state_load(&vb->board, state_path) == 0);
    check_true("one-use-only: file removed", access(state_path, F_OK) != 0);
    check_true("one-use-only: second load refused", hv_state_load(&vb->board, state_path) != 0);
    check_true("balloon sentinel intact", vb->board.ram[BALLOON_OFF] == 0x3c);
    check_true("balloon hole stays zero", vb->board.ram[BALLOON_OFF + 16384] == 0);
    int hole = file_has_hole(vb->board.ram_fd, (off_t)(BALLOON_OFF + 16384));
    if (hole >= 0) check_u64("balloon hole preserved in ram_fd", (uint64_t)hole, 1);
    uint64_t rtc_now = (uint64_t)time(NULL) + (uint64_t)vb->board.rtc->offset;
    check_true("PL031 matches wall time", (int64_t)rtc_now - (int64_t)saved_rtc_now >= -2 &&
               (int64_t)rtc_now - (int64_t)saved_rtc_now <= 5);
    run_to_completion(vb);
    verify_guest_result("vb_loaded", vb);
    const GuestData *db = (const GuestData *)(vb->board.ram + DATA_OFF);
    check_true("counter did not go backwards after load", db->vct_last[0] >= saved_vct0);
    vm_destroy(vb);
    free(vb);

    printf("[2/5] Child process load via fork()\n");
    pid_t pid = fork();
    if (pid == 0) {
        hv_clock_clear_offset();
        char ram_c[512];
        snprintf(ram_c, sizeof ram_c, "%s/hv-state-ram-c", dir);
        TestVm *vc = calloc(1, sizeof *vc);
        if (!vc) _exit(2);
        if (vm_create(vc, root_path, aux_path, ram_c, 2, RAM_SIZE, 1280, 720) != 0) _exit(3);
        vc->board.ram_blank = 1; /* as the app does it: read once */
        if (hv_state_load(&vc->board, state_fork) != 0 || vc->board.ram_blank) _exit(4);
        run_to_completion(vc);
        const GuestData *dc = (const GuestData *)(vc->board.ram + DATA_OFF);
        int bad = (dc->done[0] != 1 || dc->done[1] != 1 ||
                   dc->irq_count[0] != CPU0_TARGET_IRQS || dc->irq_count[1] != CPU1_TARGET_IRQS ||
                   dc->sgi_count[1] != 1 ||
                   dc->sum[0] != expected_sum(CPU0_STEPS) || dc->sum[1] != expected_sum(CPU1_STEPS) ||
                   dc->mono_fail[0] != 0 || dc->mono_fail[1] != 0);
        vm_destroy(vc);
        free(vc);
        _exit(bad ? 5 : 0);
    }
    int status = 0;
    check_true("fork succeeded", pid > 0);
    if (pid > 0) {
        check_true("waitpid ok", waitpid(pid, &status, 0) == pid);
        check_true("child exited 0", WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    check_true("fork state file consumed", access(state_fork, F_OK) != 0);
}

/* ---- Test 3: Reboot / host counter reset simulation ---- */

static void test_clock_offset(const char *root_path, const char *aux_path, const char *dir) {
    printf("[3/5] Reboot counter continuity (inline CNTVCT/CNTPCT + timer)\n");
    char state_path[512];
    snprintf(state_path, sizeof state_path, "%s/hv-state-clock.bin", dir);

    const uint64_t shifted = 100000000000ull; /* ~4166 s ahead of host 0 */
    hv_clock_set(shifted, 256);

    TestVm *va = calloc(1, sizeof *va);
    check_true("clock va create", vm_create(va, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    check_true("clock save ok", hv_state_save(&va->board, state_path) == 0);
    vm_destroy(va);
    free(va);

    /* Simulate process restart / phone reboot where host counter starts over. */
    hv_clock_clear_offset();
    TestVm *vb = calloc(1, sizeof *vb);
    check_true("clock vb create", vm_create(vb, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    check_true("clock load ok", hv_state_load(&vb->board, state_path) == 0);

    /* Small inline guest program: read CNTVCT_EL0 and CNTPCT_EL0 into CNT_TEST_DATA_OFF. */
    Asm a = {.w = (uint32_t *)(vb->board.ram + CNT_TEST_CODE_OFF), .n = 0, .cap = 16};
    emit_mov64(&a, 10, VMAPPLE_MEM + CNT_TEST_DATA_OFF);
    emit_mrs(&a, 0, 3, 14, 0, 2); /* CNTVCT_EL0 */
    emit_mrs(&a, 1, 3, 14, 0, 1); /* CNTPCT_EL0 */
    emit_str_x(&a, 0, 10, 0);
    emit_str_x(&a, 1, 10, 8);
    emit_mov64(&a, 2, STOP_PC);
    emit(&a, 0xd61f0000u);

    vb->cpus[0].pc = VMAPPLE_MEM + CNT_TEST_CODE_OFF;
    vb->cpus[0].el = 1;
    vb->cpus[0].off = 0;
    (void)hv_run(&vb->cpus[0]);

    uint64_t vct = 0, pct = 0;
    memcpy(&vct, vb->board.ram + CNT_TEST_DATA_OFF, 8);
    memcpy(&pct, vb->board.ram + CNT_TEST_DATA_OFF + 8, 8);
    check_true("inline CNTVCT >= shifted", vct >= shifted);
    check_true("inline CNTPCT >= shifted", pct >= shifted);

    /* Timer due calculation in host ticks must not sit at ~shifted. */
    vb->cpus[0].cntv_ctl = 1;
    vb->cpus[0].cntv_cval = vct + 24000ull; /* 1 ms ahead of guest counter */
    uint64_t due = hv_timer_update(vb->board.gic, &vb->cpus[0]);
    uint64_t hnow = mach_absolute_time();
    check_true("timer due near host now", due >= hnow && due - hnow < 2400000ull);

    vm_destroy(vb);
    free(vb);
    hv_clock_clear_offset();
}

/* ---- Test 4: Rejection & untouched machine checks ---- */

static int copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0) { close(in); return -1; }
    uint8_t buf[16384];
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0) {
        if (write(out, buf, (size_t)n) != n) { close(in); close(out); return -1; }
    }
    close(in);
    close(out);
    return n == 0 ? 0 : -1;
}

static int flip_byte(const char *path, off_t off) {
    int fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    uint8_t b = 0;
    if (pread(fd, &b, 1, off) != 1) { close(fd); return -1; }
    b ^= 0x01;
    int rc = pwrite(fd, &b, 1, off) == 1 ? 0 : -1;
    close(fd);
    return rc;
}

static void stamp_sentinels(TestVm *vm) {
    vm->cpus[0].x[0] = 0xdeadbeefcafebabeull;
    vm->cpus[0].pc = 0x12345678ull;
    vm->board.ram[0x1234] = 0x99;
    vm->board.rom[0x100] = 0x77;
    vm->board.uart->cr = 0x12345;
    vm->board.rtc->mr = 0x54321;
    vm->board.aes->flag_info = 0xabcd;
}

static void check_sentinels_intact(const char *tag, const TestVm *vm) {
    char label[96];
    snprintf(label, sizeof label, "%s cpu0.x0 intact", tag); check_u64(label, vm->cpus[0].x[0], 0xdeadbeefcafebabeull);
    snprintf(label, sizeof label, "%s cpu0.pc intact", tag); check_u64(label, vm->cpus[0].pc, 0x12345678ull);
    snprintf(label, sizeof label, "%s ram intact", tag);     check_u64(label, vm->board.ram[0x1234], 0x99);
    snprintf(label, sizeof label, "%s rom intact", tag);     check_u64(label, vm->board.rom[0x100], 0x77);
    snprintf(label, sizeof label, "%s uart intact", tag);    check_u64(label, vm->board.uart->cr, 0x12345);
    snprintf(label, sizeof label, "%s rtc intact", tag);     check_u64(label, vm->board.rtc->mr, 0x54321);
    snprintf(label, sizeof label, "%s aes intact", tag);     check_u64(label, vm->board.aes->flag_info, 0xabcd);
}

static void test_rejections(const char *root_path, const char *aux_path, const char *dir) {
    printf("[4/5] Rejections (truncated, corrupted, wrong version, wrong cfg, changed disk)\n");
    char good[512], bad[512];
    snprintf(good, sizeof good, "%s/hv-state-good.bin", dir);
    snprintf(bad, sizeof bad, "%s/hv-state-bad.bin", dir);

    TestVm *src = calloc(1, sizeof *src);
    check_true("rej src create", vm_create(src, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    memset(src->board.ram + 0x20000, 0x55, 16384);
    check_true("rej src save", hv_state_save(&src->board, good) == 0);
    /* Saved for good: the machine stays paused; then the state and what broken-off runs left go away. */
    snprintf(bad, sizeof bad, "%s/hv-state-stop.bin", dir);
    char left[2][560];
    snprintf(left[0], sizeof left[0], "%s.tmp.1", bad);
    snprintf(left[1], sizeof left[1], "%s.consumed.1", bad);
    check_true("save and stop", hv_state_save_stop(&src->board, bad) == 0 && access(bad, F_OK) == 0);
    for (int i = 0; i < 2; i++) close(open(left[i], O_CREAT | O_WRONLY, 0600));
    hv_state_sweep(bad);
    check_true("sweep takes the leftovers", access(left[0], F_OK) != 0 && access(left[1], F_OK) != 0);
    check_true("sweep leaves the state", access(bad, F_OK) == 0);
    hv_state_discard(bad);
    check_true("discard takes the state", access(bad, F_OK) != 0);
    snprintf(bad, sizeof bad, "%s/hv-state-bad.bin", dir);
    vm_destroy(src);
    free(src);

    struct stat st;
    check_true("stat good", stat(good, &st) == 0);

    TestVm *dst = calloc(1, sizeof *dst);
    check_true("rej dst create", vm_create(dst, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    stamp_sentinels(dst);

    /* Truncated header */
    check_true("copy trunc hdr", copy_file(good, bad) == 0 && truncate(bad, 100) == 0);
    check_true("refuse trunc hdr", hv_state_load(&dst->board, bad) != 0);
    check_sentinels_intact("trunc_hdr", dst);

    /* Truncated sections */
    check_true("copy trunc sec", copy_file(good, bad) == 0 && truncate(bad, 4500) == 0);
    check_true("refuse trunc sec", hv_state_load(&dst->board, bad) != 0);
    check_sentinels_intact("trunc_sec", dst);

    /* Truncated RAM */
    check_true("copy trunc ram", copy_file(good, bad) == 0 && truncate(bad, st.st_size - 4096) == 0);
    check_true("refuse trunc ram", hv_state_load(&dst->board, bad) != 0);
    check_sentinels_intact("trunc_ram", dst);

    /* Corrupted header byte (format_version at offset 8) */
    check_true("copy bad ver", copy_file(good, bad) == 0 && flip_byte(bad, 8) == 0);
    check_true("refuse bad ver", hv_state_load(&dst->board, bad) != 0);
    check_sentinels_intact("bad_ver", dst);

    /* Corrupted section byte */
    check_true("copy bad sec", copy_file(good, bad) == 0 && flip_byte(bad, 4096 + 40) == 0);
    check_true("refuse bad sec", hv_state_load(&dst->board, bad) != 0);
    check_sentinels_intact("bad_sec", dst);

    /* Corrupted RAM data byte (last page of file) */
    check_true("copy bad ram", copy_file(good, bad) == 0 && flip_byte(bad, st.st_size - 16) == 0);
    check_true("refuse bad ram", hv_state_load(&dst->board, bad) != 0);
    check_sentinels_intact("bad_ram", dst);

    vm_destroy(dst);
    free(dst);

    /* The same into a machine that never ran, read once: refused, the state still there, nothing of it in memory. */
    TestVm *blank = calloc(1, sizeof *blank);
    check_true("blank create", vm_create(blank, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    blank->board.ram_blank = 1;
    check_true("refuse bad ram, blank", hv_state_load(&blank->board, bad) != 0);
    check_true("bad state not used up", access(bad, F_OK) == 0);
    size_t nonzero = 0;
    for (size_t i = 0; i < RAM_SIZE; i++) nonzero += blank->board.ram[i] != 0;
    check_u64("blank again", nonzero, 0);
    vm_destroy(blank);
    free(blank);

    /* Wrong ncpus / screen size */
    TestVm *wrong = calloc(1, sizeof *wrong);
    check_true("wrong ncpus create", vm_create(wrong, root_path, aux_path, NULL, 1, RAM_SIZE, 1280, 720) == 0);
    stamp_sentinels(wrong);
    check_true("refuse wrong ncpus", hv_state_load(&wrong->board, good) != 0);
    check_sentinels_intact("wrong_ncpus", wrong);
    vm_destroy(wrong);
    free(wrong);

    /* Changed root disk image */
    char root_alt[512];
    snprintf(root_alt, sizeof root_alt, "%s/hv-state-root-alt.img", dir);
    check_true("copy root alt", copy_file(root_path, root_alt) == 0 && flip_byte(root_alt, 4096) == 0);
    TestVm *dalt = calloc(1, sizeof *dalt);
    check_true("dalt create", vm_create(dalt, root_alt, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    stamp_sentinels(dalt);
    check_true("refuse changed root disk", hv_state_load(&dalt->board, good) != 0);
    check_sentinels_intact("changed_disk", dalt);
    vm_destroy(dalt);
    free(dalt);

    unlink(root_alt);
    unlink(bad);
    unlink(good);
}

/* ---- Test 5: Device state round-trip ---- */

static void test_device_roundtrip(const char *root_path, const char *aux_path, const char *dir) {
    printf("[5/5] Device state round-trip\n");
    char state_path[512];
    snprintf(state_path, sizeof state_path, "%s/hv-state-dev.bin", dir);

    TestVm *a = calloc(1, sizeof *a);
    check_true("dev va create", vm_create(a, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);

    a->board.uart->cr = 0x301;
    a->board.uart->imsc = 0x10;
    hv_pl011_receive(a->board.uart, 'H');
    hv_pl011_receive(a->board.uart, 'i');
    a->board.rtc->offset = 42;
    a->board.rtc->mr = 123456;
    a->board.rtc->imsc = 1;
    a->board.gpio->iev = 0x40;
    a->board.gpio->im = 0x40;
    a->board.aes->flag_info = 0x55aa;
    a->board.aes->key[0].len = 16;
    a->board.aes->key[0].key[0] = 0xab;
    a->board.aes->encrypt = 1;
    a->board.aes->cbc = 1;
    a->board.avp_rtc[3] = 0x123456789abcdef0ull;
    a->board.panic_events = 2;
    a->board.gic->ctlr = 3;
    a->board.gic->enabled[33] = 1;
    a->board.gic->priority[33] = 0x40;
    a->board.net->tx_frames = 17;
    a->board.net->rx_frames = 23;
    a->board.net->vio.status = 4;
    a->board.net->vio.driver_features = 1ull << 16; /* F_STATUS */
    a->board.usb->usbcmd = 1;
    a->board.usb->portsc[0] = 0x201;
    a->board.usb->reset_end[0] = mach_absolute_time() + 1200000ull; /* 50 ms remaining */
    hv_virtio_input_send(a->board.keyboard, HV_EV_KEY, 30, 1);

    check_true("dev save ok", hv_state_save(&a->board, state_path) == 0);
    vm_destroy(a);
    free(a);

    TestVm *b = calloc(1, sizeof *b);
    check_true("dev vb create", vm_create(b, root_path, aux_path, NULL, 2, RAM_SIZE, 1280, 720) == 0);
    check_true("dev load ok", hv_state_load(&b->board, state_path) == 0);

    check_u64("uart cr", b->board.uart->cr, 0x301);
    check_u64("uart rx_count", (uint64_t)b->board.uart->rx_count, 2);
    check_u64("rtc offset", (uint64_t)b->board.rtc->offset, 42);
    check_u64("rtc mr", b->board.rtc->mr, 123456);
    check_u64("gpio iev", b->board.gpio->iev, 0x40);
    check_u64("aes flag_info", b->board.aes->flag_info, 0x55aa);
    check_u64("aes key0[0]", b->board.aes->key[0].key[0], 0xab);
    check_u64("vmapple avp_rtc[3]", b->board.avp_rtc[3], 0x123456789abcdef0ull);
    check_u64("vmapple panic_events", b->board.panic_events, 2);
    check_u64("gic ctlr", b->board.gic->ctlr, 3);
    check_u64("gic spi33 enabled", b->board.gic->enabled[33], 1);
    check_u64("gic spi33 prio", b->board.gic->priority[33], 0x40);
    check_u64("net tx_frames", b->board.net->tx_frames, 17);
    check_u64("net rx_frames", b->board.net->rx_frames, 23);
    check_true("net link bounce armed", b->board.net->link_bounce == 1);
    check_u64("xhci usbcmd", b->board.usb->usbcmd, 1);
    check_u64("xhci portsc[0]", b->board.usb->portsc[0], 0x201);
    check_true("xhci reset_end active", b->board.usb->reset_end[0] != 0);
    check_u64("kbd queued events", b->board.keyboard->tail - b->board.keyboard->head, 1);

    vm_destroy(b);
    free(b);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *dir = work_dir();
    char root_path[512], aux_path[512];
    snprintf(root_path, sizeof root_path, "%s/hv-state-root.img", dir);
    snprintf(aux_path, sizeof aux_path, "%s/hv-state-aux.img", dir);
    if (make_disk_file(root_path, 512u << 10, 1) != 0 || make_disk_file(aux_path, 256u << 10, 2) != 0) {
        printf("cannot create test disks in %s\n", dir);
        return 1;
    }

    test_fixed_places(root_path, aux_path, dir);

    test_live_save_load(root_path, aux_path, dir);
    test_clock_offset(root_path, aux_path, dir);
    test_rejections(root_path, aux_path, dir);
    test_device_roundtrip(root_path, aux_path, dir);

    unlink(root_path);
    unlink(aux_path);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
