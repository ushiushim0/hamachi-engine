#include "harness.h"

#include <stdlib.h>

DECLARE_PROGRAM(arith);
DECLARE_PROGRAM(loop);
DECLARE_PROGRAM(condbr);
DECLARE_PROGRAM(csel_ops);
DECLARE_PROGRAM(bl_sub);
DECLARE_PROGRAM(simd_fp);
DECLARE_PROGRAM(stolen);
DECLARE_PROGRAM(pcrel);
DECLARE_PROGRAM(long_block);
DECLARE_PROGRAM(pstate_bits);
DECLARE_PROGRAM(pac);
DECLARE_PROGRAM(ras_miss);
extern const char jit_programs_begin[], jit_programs_finish[];

static const TestProgram programs[] = {
    TEST_PROGRAM(arith),   TEST_PROGRAM(loop),   TEST_PROGRAM(condbr),
    TEST_PROGRAM(csel_ops), TEST_PROGRAM(bl_sub), TEST_PROGRAM(simd_fp),
    TEST_PROGRAM(stolen),  TEST_PROGRAM(pcrel),  TEST_PROGRAM(long_block), TEST_PROGRAM(pstate_bits),
    TEST_PROGRAM(ras_miss),
};

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static HvMachine m;
    if (hv_machine_init(&m, 4 << 20) != 0) {
        printf("machine init failed\n");
        return 1;
    }
    /* The programs' own text is guest RAM at PA = host address, so ADR and
       pointer values agree with the native run. */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    uint8_t *stack = aligned_alloc(16384, 65536);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;

    m.trace = getenv("HV_TRACE") != NULL;
    int failed = 0;
    size_t count = sizeof programs / sizeof programs[0];
    for (size_t i = 0; i < count; i++) {
        const TestProgram *p = &programs[i];
        /* Two seeds per program: one with flags clear, one with NZCV set going in. */
        for (int variant = 0; variant < 2; variant++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + variant + 1, sp);
            if (variant) init.nzcv = 0xa0000000;
            run_native(p, &init, &native, NULL);
            int bad = run_jit(&m, p, &init, &jit, NULL);
            if (!bad) bad = compare_cpus(p->name, &native, &jit);
            printf("%-12s seed %d: %s\n", p->name, variant, bad ? "FAIL" : "ok");
            failed += bad != 0;
        }
    }
    /* PAC: compare against the inputs, with canonical pointers in the registers. */
    {
        static HvCpu init, jit;
        static const TestProgram pac_prog = TEST_PROGRAM(pac);
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 99, sp);
        for (int r = 0; r < 31; r++) init.x[r] = r & 1 ? 0xfffffe0007123450ull + r * 8 : 0x100004000ull + r * 8;
        int bad = run_jit(&m, &pac_prog, &init, &jit, NULL);
        static HvCpu want;
        want = init;
        want.x[4] = 0;
        want.x[9] = init.x[30];  /* RETAB came back here, so x30 was restored */
        want.x[10] = init.x[30];
        if (!bad) bad = compare_cpus("pac", &want, &jit);
        printf("%-12s       : %s\n", "pac", bad ? "FAIL" : "ok");
        failed += bad != 0;
    }
    /* Again with a JIT region so small that it fills (and everything is flushed)
       in the middle of a program, chains pending and all. */
    {
        static HvMachine small;
        if (hv_machine_init(&small, 1024) != 0) return 1;
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1);
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
        for (size_t i = 0; i < count; i++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + 1, sp);
            run_native(&programs[i], &init, &native, NULL);
            int bad = run_jit(&small, &programs[i], &init, &jit, NULL);
            if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
            if (bad) printf("%-12s with a full JIT region: FAIL\n", programs[i].name);
            failed += bad != 0;
        }
        printf("with a 1 KB JIT region: %llu flushes\n", (unsigned long long)small.stats.block_flushes);
    }
    /* HV_COLD_SMALL: split, flat (HV_K2=1), and IJC_HOT2=1 vs native, plus cold-word reduction check. */
    {
        uint64_t cold_base = 0, cold_small = 0;
        static const struct { const char *name; int cs, flat, hot2; } cfgs[] = {
            {"baseline", 0, 0, 0},
            {"cold_small", 1, 0, 0},
            {"cold_small+flat", 1, 1, 0},
            {"cold_small+hot2", 1, 0, 1},
        };
        for (size_t c = 0; c < sizeof cfgs / sizeof cfgs[0]; c++) {
            hv_knob[HV_K_COLD_SMALL] = cfgs[c].cs;
            hv_knob[HV_K_TEST2] = cfgs[c].flat;
            hv_knob[HV_K_IJC_HOT2] = cfgs[c].hot2;
            static HvMachine cm;
            if (hv_machine_init(&cm, 4 << 20) != 0) return 1;
            hv_knob[HV_K_COLD_SMALL] = cfgs[c].cs;
            hv_knob[HV_K_TEST2] = cfgs[c].flat;
            hv_knob[HV_K_IJC_HOT2] = cfgs[c].hot2;
            hv_flush_blocks(&cm);
            cm.stats_interval = 3600;
            hv_machine_add_ram(&cm, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                               (void *)jit_programs_begin, 1);
            hv_machine_add_ram(&cm, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
            int cfail = 0;
            for (size_t i = 0; i < count; i++) {
                static HvCpu init, native, jit;
                memset(&init, 0, sizeof init);
                seed_cpu(&init, i * 2 + 1, sp);
                run_native(&programs[i], &init, &native, NULL);
                int bad = run_jit(&cm, &programs[i], &init, &jit, NULL);
                if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
                if (bad) printf("%-16s %-12s: FAIL\n", cfgs[c].name, programs[i].name);
                cfail += bad != 0;
            }
            printf("%-16s: hot %llu w, cold %llu w, %d failures\n", cfgs[c].name,
                   (unsigned long long)cm.stats.words_hot, (unsigned long long)cm.stats.words_cold, cfail);
            if (c == 0) cold_base = cm.stats.words_cold;
            if (c == 1) cold_small = cm.stats.words_cold;
            failed += cfail;
            hv_machine_free(&cm);
        }
        hv_knob[HV_K_COLD_SMALL] = 0;
        hv_knob[HV_K_TEST2] = 0;
        hv_knob[HV_K_IJC_HOT2] = 0;
        hv_flush_blocks(&m);
        if (!(cold_small < cold_base)) {
            printf("HV_COLD_SMALL did not reduce cold words (%llu >= %llu)\n",
                   (unsigned long long)cold_small, (unsigned long long)cold_base);
            failed++;
        }
    }
    printf("%zu programs x 2 seeds, %d failures, %d blocks translated\n", count, failed, m.nblocks);
    return failed != 0;
}
