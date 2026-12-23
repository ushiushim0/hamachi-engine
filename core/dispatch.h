#ifndef HENGEVM_DISPATCH_H
#define HENGEVM_DISPATCH_H

#include "cpu.h"
#include "machine.h"

/* Runs translated code until the CPU halts, the test stop PC is reached, or
   something the dispatcher cannot handle happens. Returns the HV_EXIT_* reason. */
int hv_run(HvCpu *cpu);
/* Runs a single block (after interrupt checks). */
int hv_run_one(HvCpu *cpu);

/* Drops every translated block (the JIT region is reused from the start). */
void hv_flush_blocks(HvMachine *m);
void hv_flush_segment(HvMachine *m); /* empty the next segment and fill it (HV_SEGS) */
void hv_flush_keep_segment(HvMachine *m); /* the same in the keep area (HV_KEEP_SEGS) */
void hv_keep_layout(HvMachine *m);

void hv_enter(HvCpu *cpu, void *block);
/* While hv_run runs, the host FPCR/FPSR hold the guest's; these move them in and out. */
void hv_fp_enter(HvCpu *cpu);
void hv_fp_leave(HvCpu *cpu);

void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what);

/* Snapshot/restore quiesce and reset helpers. */
int hv_machine_pause(HvMachine *m);
void hv_machine_resume(HvMachine *m);
/* Every CPU stopped: all translations out of memory (hv_machine_pause's machine runs on without them). */
void hv_machine_drop_code(HvMachine *m);
/* The host is short of memory: have the CPUs drop the segment filled longest ago and give its memory back. How many could
   go (0: none was asked for, as no more than HV_SHED_KEEP full ones are left). Any thread. */
#define HV_SHED_KEEP 2
int hv_machine_shed(HvMachine *m);
/* Every CPU stopped: the segments filled longest ago go until `stay` full ones are left (less than 0: all stay). */
void hv_code_drop_old(HvMachine *m, int stay);
void hv_machine_reset_after_load(HvMachine *m);

#endif
