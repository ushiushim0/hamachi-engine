#ifndef HENGEVM_AUDIO_MAC_H
#define HENGEVM_AUDIO_MAC_H

#include "virtio_snd.h"

/* Play the guest's virtio-snd output on the Mac's default output device (Android: and its input from the microphone).
   Once for each sound device. */
void hv_audio_attach(HvVirtioSnd *d);
/* Android: whether something in the guest has started to record, so that the app asks for the microphone then and not
   before; and that the app may use it now. */
int hv_audio_mic_wanted(void);
void hv_audio_mic_allowed(void);

#endif
