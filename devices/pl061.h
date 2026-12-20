#ifndef HENGEVM_PL061_H
#define HENGEVM_PL061_H

#include <pthread.h>
#include <stdint.h>

#include "gicv3.h"
#include "state_io.h"

/* PL061 GPIO, as vmapple has it: inputs pulled low unless the host drives
   them. macOS arms pin 6 for the power button (rising edge: IEV and IM 0x40);
   QEMU's vmapple wires its button to pin 3, which macOS leaves masked. */
#define HV_PL061_POWER_PIN 6
typedef struct HvPl061 {
    HvGic *gic;
    int intid;
    uint8_t data, dir, isense, ibe, iev, im, istate, afsel;
    uint8_t input;      /* levels the host drives on input pins */
    uint8_t old_in;
    pthread_mutex_t mu; /* the host drives pins from its own threads */
    int log;            /* HV_GPIO_LOG: register accesses and pin changes on stderr */
} HvPl061;

HvPl061 *hv_pl061_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid);
void hv_pl061_set_input(HvPl061 *g, int pin, int level);
int hv_pl061_save(HvPl061 *g, HvStateBuf *b);
int hv_pl061_load(HvPl061 *g, HvStateReader *r, int dry_run);

#endif
