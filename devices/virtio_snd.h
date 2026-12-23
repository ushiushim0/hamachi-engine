#ifndef HENGEVM_VIRTIO_SND_H
#define HENGEVM_VIRTIO_SND_H

#include <pthread.h>
#include <stdatomic.h>

#include "virtio.h"
#include "state_io.h"

/* virtio-snd (virtio 1.2, section 5.14): what Virtualization.framework's
   VZVirtioSoundDeviceConfiguration gives a macOS guest (AppleVirtIOSound), with
   an output stream, a capture/microphone stream, or both (output first). macOS
   runs all streams of one device together, so the board makes two devices, a
   speaker and a microphone (as Apple's sample does): with one, the phone's
   microphone was open whenever anything played.

   Playback: guest PCM goes into `ring`; host backend pulls it with
   hv_virtio_snd_pull. Capture: host backend pushes mic PCM into `rx_ring` with
   hv_virtio_snd_push_rx; hv_virtio_snd_poll fills and returns RXQ buffers.
   Without a host backend, each stream paces itself by the wall clock. */
#define HV_VSND_RING (1u << 18)   /* bytes: over a second of 48 kHz stereo 16-bit */
#define HV_VSND_PENDING 64

/* HvVirtioSnd.dirs */
#define HV_VSND_OUT 1
#define HV_VSND_IN 2

/* PCM formats and rates, as the spec numbers them (the ones this device offers). */
#define HV_VSND_FMT_S16 5
#define HV_VSND_FMT_S32 17
#define HV_VSND_FMT_FLOAT 19
#define HV_VSND_RATE_44100 6
#define HV_VSND_RATE_48000 7

typedef struct HvVirtioSndBackend {
    /* Output stream: called on the CPU thread. Return 0 if the host can play this. */
    int (*start)(void *opaque, unsigned channels, unsigned format, unsigned rate_hz);
    void (*stop)(void *opaque);
    void *opaque;
    /* Input stream: optional capture backend. Return 0 if the host can record this. */
    int (*rx_start)(void *opaque, unsigned channels, unsigned format, unsigned rate_hz);
    void (*rx_stop)(void *opaque);
} HvVirtioSndBackend;

typedef struct HvVirtioSnd {
    HvVirtio vio;
    HvVirtioSndBackend backend;
    int dirs; /* the streams it has: HV_VSND_OUT, HV_VSND_IN */
    _Atomic int rx_retry; /* the host may record now (it was not allowed to): start the capture backend again */
    /* Output stream parameters (set by PCM_SET_PARAMS) */
    unsigned channels, format, rate, frame_bytes, rate_hz;
    uint32_t buffer_bytes, period_bytes;
    int prepared, running, backend_active;
    /* ring: written by the CPU thread, read by the output backend */
    uint8_t *ring;
    _Atomic uint64_t written, consumed;
    uint64_t clock_start_ns, clock_start_consumed; /* no backend: wall-clock drain */
    /* transmit buffers waiting for their audio to be played, in order */
    HvVirtqElem pending[HV_VSND_PENDING];
    uint64_t pending_end[HV_VSND_PENDING]; /* `written` after this buffer's data */
    uint32_t phead, pcopy, ptail; /* pcopy: next one whose audio is not yet in the ring */
    uint64_t underruns, xfers;

    /* Capture stream parameters (set by PCM_SET_PARAMS) */
    unsigned rx_channels, rx_format, rx_rate, rx_frame_bytes, rx_rate_hz;
    uint32_t rx_buffer_bytes, rx_period_bytes;
    int rx_prepared, rx_running, rx_backend_active;
    /* rx_ring: written by the capture backend, read by the CPU thread */
    uint8_t *rx_ring;
    _Atomic uint64_t rx_written, rx_consumed;
    uint64_t rx_clock_start_ns, rx_clock_start_bytes; /* no backend: wall-clock silence */
    HvVirtqElem rx_pending[HV_VSND_PENDING];
    uint32_t rx_phead, rx_ptail;
    uint64_t rx_overruns, rx_xfers;
} HvVirtioSnd;

HvVirtioSnd *hv_virtio_snd_create(HvMachine *m, HvPcie *bus, int dirs);
/* CPU thread, each tick: return played TX buffers and fill/return RX buffers. */
void hv_virtio_snd_poll(HvVirtioSnd *d);
/* Output backend thread: take up to `len` bytes of PCM; the rest of `buf` is silence. Returns bytes taken. */
uint32_t hv_virtio_snd_pull(HvVirtioSnd *d, void *buf, uint32_t len);
/* Capture backend thread: push `len` bytes of recorded PCM into `rx_ring`. Returns bytes stored. */
uint32_t hv_virtio_snd_push_rx(HvVirtioSnd *d, const void *buf, uint32_t len);
/* Quiesce/resume host audio backends around snapshot save/restore. */
void hv_virtio_snd_quiesce(HvVirtioSnd *d);
void hv_virtio_snd_resume(HvVirtioSnd *d);
/* Snapshot save/load (returns 0 on success, -1 on error). */
int hv_virtio_snd_save(HvVirtioSnd *d, HvStateBuf *b);
int hv_virtio_snd_load(HvVirtioSnd *d, HvStateReader *r, int dry_run);

#endif
