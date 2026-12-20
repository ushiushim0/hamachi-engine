#ifndef HENGEVM_STATE_H
#define HENGEVM_STATE_H

#include "vmapple.h"

/* Save the running machine (quiescing vCPUs and in-flight device work) to path.
   Writes atomically via a temporary file, fsync, rename and directory fsync. */
int hv_state_save(HvVmapple *b, const char *path);

/* Validate and load a saved machine state from path into a stopped machine.
   Validates header, build id, disk identity, all device sections (dry run) and
   every RAM chunk checksum before renaming path away or mutating b. */
int hv_state_load(HvVmapple *b, const char *path);

/* The same, but the machine stays stopped once it is saved (running on would change the disk under the
   state): the process has nothing left to do but end. When saving fails the machine runs on. */
int hv_state_save_stop(HvVmapple *b, const char *path);

/* Deletes the state at path and what goes with it; sweep: only what broken-off saves and loads left. */
void hv_state_discard(const char *path);
void hv_state_sweep(const char *path);

#endif
