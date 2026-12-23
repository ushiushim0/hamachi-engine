#ifndef HENGEVM_EMULATE_H
#define HENGEVM_EMULATE_H

#include <stdint.h>

#include "cpu.h"

/* Instructions a guest runs as they are (HV_INSN_COPY) that need more than
   ARMv8.2: macOS is built for Apple's CPUs and does not ask first for all of
   them. On a host CPU without one (a Snapdragon 870's Cortex-A77, say) the
   translator calls hv_emulate for it instead of copying it, which would stop
   the process with SIGILL. */
#define HV_FEAT_FLAGM   0x001u /* RMIF, SETF8, SETF16 */
#define HV_FEAT_JSCVT   0x002u /* FJCVTZS */
#define HV_FEAT_FCMA    0x004u /* FCMLA, FCADD */
#define HV_FEAT_FRINTTS 0x008u /* FRINT32Z/X, FRINT64Z/X */
#define HV_FEAT_SHA3    0x010u /* EOR3, BCAX, RAX1, XAR */
#define HV_FEAT_SHA512  0x020u /* SHA512H, SHA512H2, SHA512SU0, SHA512SU1 */
#define HV_FEAT_FHM     0x040u /* FMLAL, FMLSL (and their "2" forms) */
#define HV_FEAT_LRCPC   0x080u /* LDAPR: translate_mem writes LDAR instead */
#define HV_FEAT_LRCPC2  0x100u /* LDAPUR, STLUR: translate_mem writes LDAPR/LDAR, STLR instead */

/* What this CPU lacks of the above, from AT_HWCAP. HV_HOST_LACK=all (or a
   list: "sha512,fcma", or a number) pretends it lacks more, to test the
   emulation on a CPU that has them. */
extern uint32_t hv_host_lack; /* ~0: not found out yet */
uint32_t hv_host_lack_find(void);
static inline uint32_t hv_host_missing(void) {
    uint32_t m = __atomic_load_n(&hv_host_lack, __ATOMIC_RELAXED);
    return __builtin_expect(m != ~0u, 1) ? m : hv_host_lack_find();
}
/* Which of the above a copied instruction needs; 0 for the rest. */
uint32_t hv_emul_feature(uint32_t insn);
/* Runs one such instruction on the guest's registers (x, nzcv, v) and the
   host's FPCR and FPSR, which are the guest's while it runs. 0, or -1 when it
   is none of them (undefined). */
int hv_emulate(HvCpu *cpu, uint32_t insn);
/* How many were emulated, and the last few, for a log; nothing on a host that lacks none. */
#include <stdio.h>
void hv_emul_report(FILE *f);
/* LDAPUR/STLUR written as LDAPR/LDAR/STLR so far (translate.c). */
extern uint64_t hv_emul_rewrites;
/* The guest address of the instruction hv_emulate is about to do (dispatch.c sets it), for the log. */
extern __thread uint64_t hv_emul_at;

#endif
