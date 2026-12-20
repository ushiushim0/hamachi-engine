#ifndef HENGEVM_VIRTIO_NET_H
#define HENGEVM_VIRTIO_NET_H

#include "virtio.h"

/* virtio-net with one queue pair. The host side of the network is a pair of
   hooks: `transmit` gets every frame the guest sends, and frames for the guest
   go in through hv_virtio_net_receive. No backend is attached yet. */
typedef struct HvVirtioNet {
    HvVirtio vio;
    void (*transmit)(void *opaque, const uint8_t *frame, uint32_t len);
    void *opaque;
    uint64_t tx_frames, rx_frames, rx_dropped;
    int link_bounce;               /* host-only: post-load link down/up bounce state (0 idle, 1 down, 2 read) */
    uint64_t link_bounce_deadline; /* host-only: mach_absolute_time() deadline for next bounce transition */
} HvVirtioNet;

HvVirtioNet *hv_virtio_net_create(HvMachine *m, HvPcie *bus, const uint8_t mac[6]);
/* Returns 0 if the guest had no receive buffer posted (the caller keeps the frame for later). */
int hv_virtio_net_receive(HvVirtioNet *n, const uint8_t *frame, uint32_t len);
int hv_virtio_net_save(const HvVirtioNet *n, HvStateBuf *b);
int hv_virtio_net_load(HvVirtioNet *n, HvStateReader *r, int dry_run);
void hv_virtio_net_post_load(HvVirtioNet *n);
void hv_virtio_net_poll(HvVirtioNet *n);

#endif
