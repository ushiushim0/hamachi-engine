#ifndef HENGEVM_NET_SLIRP_H
#define HENGEVM_NET_SLIRP_H

#include "machine.h"
#include "virtio_net.h"

/* Before hv_net_attach: the Unix socket behind the guest's 10.0.2.4:80 (share.c). */
void hv_net_set_share_socket(const char *path);
/* User-mode NAT for the guest's virtio-net (see net_slirp.c). Returns 0 on success. */
int hv_net_attach(HvMachine *m, HvVirtioNet *n);
/* CPU thread, from the board's tick: hand frames for the guest to the device. */
void hv_net_poll(void);
/* Pause/resume the libslirp thread around snapshot save/restore (nestable). */
void hv_net_quiesce(void);
void hv_net_resume(void);
/* Drop queued frames and recreate the libslirp instance (e.g. after restore). */
void hv_net_reset(void);

extern uint64_t hv_net_tx_frames, hv_net_rx_frames;

#endif
