#ifndef HENGEVM_VIRTIO_VT_H
#define HENGEVM_VIRTIO_VT_H

#include "pvg_lite.h"
#include "state_io.h"
#include "virtio.h"

/* Video decoding for macOS by the phone's hardware: the device behind macOS's own
   AppleVideoToolboxParavirtualization driver (PCI 0x106b:0x1a03). VideoToolbox asks the host which
   decoders it has and uses them like a Mac's own.

   Queue 0 (guest -> host): a message and a 4-byte status to write (0: fine). Queue 1 (host -> guest):
   buffers for messages. A message is boxes {u32 size, u32 type, data}, big-endian:
     'subs' (guest -> host, first): five u64 ids of surfaces that come with it, as the surface mapper
       (pvg_lite.c) knows them;
     'rels' (host -> guest, a message of its own): u64 ids the host is done with;
     'vtpv': u32 message, u32 flags (1, 2: guest, host wants an answer; 4, 8: the host's, the guest's
       answer; 0x10: more of this one follows), 16 bytes whose (a decoder, a process), u64 the question's
       number, 8 bytes 0;
     'para': u32 name, 4 characters type ("=s32", "=u32", "=s64", "=uui", "=+iu" uuids, "=pls" property list,
       "=fds" an ImageDescription, "=sbf" a sample buffer in atoms), value.
   The messages are in virtio_vt.c. */
typedef struct HvVirtioVt HvVirtioVt;

/* NULL where the host has no decoder to offer. */
HvVirtioVt *hv_virtio_vt_create(HvMachine *m, HvPcie *bus, HvPvgLite *pvg);
/* CPU thread (board tick): finished messages into the guest's buffers. */
void hv_virtio_vt_poll(HvVirtioVt *d);
/* The machine is stopped: ends every decoder. The guest is told once it runs again, and makes new ones. */
void hv_virtio_vt_quiesce(HvVirtioVt *d);
int hv_virtio_vt_save(HvVirtioVt *d, HvStateBuf *b);
int hv_virtio_vt_load(HvVirtioVt *d, HvStateReader *r, int dry_run);
/* Frames decoded so far (statistics). */
uint64_t hv_virtio_vt_frames(HvVirtioVt *d);

#endif
