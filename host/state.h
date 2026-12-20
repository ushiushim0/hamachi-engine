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

#endif
