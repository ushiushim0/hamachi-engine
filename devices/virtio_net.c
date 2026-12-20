#include "virtio_net.h"

#include <mach/mach_time.h>
#include <stdlib.h>
#include <string.h>

#define F_MAC (1ull << 5)
#define F_STATUS (1ull << 16)
#define RXQ 0
#define TXQ 1
#define HDR_LEN 12 /* virtio_net_hdr with num_buffers (VERSION_1) */
#define MAX_FRAME 65550

static void notify(HvVirtio *v, int q) {
    HvVirtioNet *n = v->dev;
    if (q != TXQ) return; /* new receive buffers: nothing waiting to deliver */
    static HvVirtqElem e;
    static uint8_t frame[MAX_FRAME];
    int any = 0;
    while (hv_virtq_pop(v, q, &e) > 0) {
        uint32_t len = hv_virtq_read(v, &e, HDR_LEN, frame, sizeof frame);
        if (n->transmit) n->transmit(n->opaque, frame, len);
        n->tx_frames++;
        hv_virtq_push(v, q, &e, 0);
        any = 1;
    }
    if (any) hv_virtio_interrupt(v);
}

int hv_virtio_net_receive(HvVirtioNet *n, const uint8_t *frame, uint32_t len) {
    HvVirtio *v = &n->vio;
    static HvVirtqElem e;
    if (!(v->status & 4) || !v->q[RXQ].enabled || hv_virtq_pop(v, RXQ, &e) <= 0) return 0;
    if (hv_virtq_writable(&e) < HDR_LEN + len) { /* too small for it: drop the frame, return the buffer */
        hv_virtq_push(v, RXQ, &e, 0);
        hv_virtio_interrupt(v);
        n->rx_dropped++;
        return 1;
    }
    uint8_t hdr[HDR_LEN] = {0};
    hdr[10] = 1; /* num_buffers */
    hv_virtq_write(v, &e, 0, hdr, HDR_LEN);
    hv_virtq_write(v, &e, HDR_LEN, frame, len);
    hv_virtq_push(v, RXQ, &e, HDR_LEN + len);
    hv_virtio_interrupt(v);
    n->rx_frames++;
    return 1;
}

static void net_config_read(HvVirtio *v, uint32_t off, unsigned size) {
    HvVirtioNet *n = v->dev;
    if (n->link_bounce == 1 && off < 8 && (uint64_t)off + size > 6) {
        n->link_bounce = 2;
        n->link_bounce_deadline = mach_absolute_time() + 240000ull; /* 10 ms at 24 MHz */
    }
}

HvVirtioNet *hv_virtio_net_create(HvMachine *m, HvPcie *bus, const uint8_t mac[6]) {
    HvVirtioNet *n = calloc(1, sizeof *n);
    HvVirtio *v = &n->vio;
    hv_virtio_init(v, m, 1, 0x020000, 2, F_MAC | F_STATUS);
    v->dev = n;
    v->notify = notify;
    v->config_read = net_config_read;
    memcpy(v->config, mac, 6);
    uint16_t status = 1, pairs = 1; /* link up */
    memcpy(v->config + 6, &status, 2);
    memcpy(v->config + 8, &pairs, 2);
    v->config_len = 12;
    hv_pcie_attach(bus, &v->pci);
    return n;
}

int hv_virtio_net_save(const HvVirtioNet *n, HvStateBuf *b) {
    if (!n || !b) return -1;
    if (hv_virtio_save(&n->vio, b) != 0) return -1;
    hv_sbuf_u64(b, n->tx_frames);
    hv_sbuf_u64(b, n->rx_frames);
    hv_sbuf_u64(b, n->rx_dropped);
    return b->err ? -1 : 0;
}

int hv_virtio_net_load(HvVirtioNet *n, HvStateReader *r, int dry_run) {
    if (!n || !r) return -1;
    HvStateReader vio_r = *r;
    if (hv_virtio_load(&n->vio, r, 1) != 0) return -1;
    uint64_t tx_frames = hv_sread_u64(r);
    uint64_t rx_frames = hv_sread_u64(r);
    uint64_t rx_dropped = hv_sread_u64(r);
    if (r->err) return -1;
    if (!dry_run) {
        if (hv_virtio_load(&n->vio, &vio_r, 0) != 0) return -1;
        n->tx_frames = tx_frames;
        n->rx_frames = rx_frames;
        n->rx_dropped = rx_dropped;
    }
    return 0;
}

void hv_virtio_net_post_load(HvVirtioNet *n) {
    if (!n) return;
    n->link_bounce = 0;
    n->link_bounce_deadline = 0;
    if ((n->vio.driver_features & F_STATUS) && (n->vio.status & 4)) {
        uint16_t down = 0;
        memcpy(n->vio.config + 6, &down, 2);
        n->link_bounce = 1;
        n->link_bounce_deadline = mach_absolute_time() + 2400000ull; /* 100 ms fallback */
        hv_virtio_config_changed(&n->vio);
    }
}

void hv_virtio_net_poll(HvVirtioNet *n) {
    if (!n || !n->link_bounce) return;
    if (mach_absolute_time() >= n->link_bounce_deadline) {
        uint16_t up = 1;
        memcpy(n->vio.config + 6, &up, 2);
        n->link_bounce = 0;
        n->link_bounce_deadline = 0;
        hv_virtio_config_changed(&n->vio);
    }
}
