#ifndef HENGEVM_SYSREG_H
#define HENGEVM_SYSREG_H

#include <stdint.h>

#include "cpu.h"
#include "state_io.h"

/* MRS, MSR (register and immediate), and SYS (DC, IC, TLBI, AT).
   Each returns 1 if the block must leave. */
int hv_sysreg_mrs(HvCpu *cpu, uint32_t insn, uint64_t pc);
int hv_sysreg_msr(HvCpu *cpu, uint32_t insn, uint64_t pc);
int hv_sysreg_sys(HvCpu *cpu, uint32_t insn, uint64_t pc);

struct HvMachine;

/* HV_VCLOCK: piecewise-linear monotonic virtual clock anchored at (h0, g0) with 24.8 fixed-point rate
   (256 = 1.0x real time). Guarded by an even/odd seqlock `seq` so JIT reads stay lock-free. */
typedef struct HvVclock {
    uint64_t seq;
    uint64_t h0;
    uint64_t g0;
    uint64_t rate;
} HvVclock;
extern HvVclock *hv_vclock_at; /* with translations that are kept: at a fixed address (codekeep.h) */
#define hv_vclock (*hv_vclock_at)
void hv_vclock_init(void);
void hv_vclock_tick(struct HvMachine *m);
uint64_t hv_vclock_to_host(uint64_t guest_target, uint64_t guest_now);

extern uint64_t hv_counter_step, hv_counter_value; /* tests: a counter that only reading it moves (0: off) */
/* The guest's counter (CNTPCT): host mach_absolute_time, which runs at 24 MHz. */
extern uint64_t *hv_counter_offset_at; /* likewise */
#define hv_counter_offset (*hv_counter_offset_at)
extern int hv_counter_has_offset;
uint64_t hv_counter(void);
int hv_clock_save(HvStateBuf *b);
int hv_clock_load(HvStateReader *r, int dry_run);
extern uint64_t hv_clock_away_ns; /* after hv_clock_load: how long the machine stood still, by the host's wall clock */
void hv_clock_set(uint64_t guest_counter, uint64_t rate);
void hv_clock_clear_offset(void);
void hv_clock_home(void); /* the machine whose page they are on goes: the offset and the clock move back */

/* One TLBI on one CPU's own TLB and branch cache. */
void hv_tlbi_apply(HvCpu *cpu, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt, uint64_t pc);

#endif
