/* No network (android/Makefile with NET=0, and the device tests): the guest's virtio-net has no
   other end. NET=1 links host/net_slirp.c, user-mode NAT through libslirp, instead. */
#include <stddef.h>
#include <stdint.h>

#include "net_slirp.h"

uint64_t hv_net_tx_frames, hv_net_rx_frames;
void hv_net_set_share_socket(const char *path) { (void)path; }
int hv_net_attach(HvMachine *m, HvVirtioNet *n) {
    (void)m, (void)n;
    return -1;
}
void hv_net_poll(void) {}
void hv_net_quiesce(void) {}
void hv_net_resume(void) {}
void hv_net_reset(void) {}
