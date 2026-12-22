/* The memory balloon driven by the phone's free memory (balloon_auto.c). */
#ifndef HENGE_ANDROID_BALLOON_AUTO_H
#define HENGE_ANDROID_BALLOON_AUTO_H

#include "machine.h"
#include "virtio_balloon.h"

#include <stdint.h>

void hv_balloon_auto_start(HvVirtioBalloon *b, uint64_t guest_ram, HvMachine *m); /* once: the thread that sets its target */
void hv_balloon_auto_trim(int level);                                /* urgent memory trim hint from Android onTrimMemory */

#endif
