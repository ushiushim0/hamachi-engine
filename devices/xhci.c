#include "xhci.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <mach/mach_time.h>

#include "machine.h"

/* Register layout in BAR 0. */
#define CAPLENGTH 0x40
#define OP 0x40          /* operational registers */
#define PORTREGS 0x440   /* OP + 0x400 */
#define RT 0x1000        /* runtime registers */
#define DB 0x2000        /* doorbells */
#define XECP 0x800       /* extended capabilities */
#define BAR_SIZE 0x4000

/* TRB types. */
enum {
    TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_LINK = 6, TRB_EVENT_DATA = 7, TRB_NOOP = 8,
    TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS_DEVICE = 11, TRB_CONFIGURE_EP = 12, TRB_EVALUATE_CTX = 13,
    TRB_RESET_EP = 14, TRB_STOP_EP = 15, TRB_SET_TR_DEQUEUE = 16, TRB_RESET_DEVICE = 17, TRB_NOOP_CMD = 23,
    TRB_TRANSFER_EVENT = 32, TRB_CMD_COMPLETION = 33, TRB_PORT_STATUS = 34,
};
/* Completion codes. */
enum { CC_SUCCESS = 1, CC_TRB_ERROR = 5, CC_STALL = 6, CC_SLOTS_FULL = 9, CC_SHORT_PACKET = 13, CC_CONTEXT_STATE = 19 };

/* PORTSC bits. */
#define PORT_CCS (1u << 0)
#define PORT_PED (1u << 1)
#define PORT_PR (1u << 4)
#define PORT_PLS_SHIFT 5
#define PORT_PP (1u << 9)
#define PORT_SPEED_SHIFT 10
#define PORT_LWS (1u << 16)
#define PORT_CSC (1u << 17)
#define PORT_PEC (1u << 18)
#define PORT_WRC (1u << 19)
#define PORT_OCC (1u << 20)
#define PORT_PRC (1u << 21)
#define PORT_PLC (1u << 22)
#define PORT_CEC (1u << 23)
#define PORT_CHANGES (PORT_CSC | PORT_PEC | PORT_WRC | PORT_OCC | PORT_PRC | PORT_PLC | PORT_CEC)
#define SPEED_FULL 1
#define PORT_RESET_TICKS 240000u /* a port reset takes 10 ms (USB 2.0, 7.1.7.5: TDRST), at 24 MHz */

#define DCI_IN 3 /* endpoint 1 IN, on both devices */

/* ---- the keyboard's descriptors (USB HID 1.11 boot keyboard) ---- */

static const uint8_t report_desc[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x81, 0x00, 0xc0,
};

static const uint8_t device_desc[18] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 64, /* USB 2.0, class per interface, EP0 64 bytes */
    0xac, 0x05, 0x20, 0x02,         /* vendor Apple, product 0x0220 (an ANSI keyboard): macOS knows its layout, no Keyboard Setup Assistant */
    0x00, 0x01, 1, 2, 3, 1,         /* bcdDevice 1.00, strings 1-3, one configuration */
};

static const uint8_t config_desc[34] = {
    9, 2, 34, 0, 1, 1, 0, 0xa0, 50,           /* one interface, remote wakeup, 100 mA */
    9, 4, 0, 0, 1, 3, 1, 1, 0,                /* interface 0: HID, boot, keyboard */
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof report_desc, 0, /* HID 1.11, one report descriptor */
    7, 5, 0x81, 3, 8, 0, 10,                  /* EP1 IN, interrupt, 8 bytes, every 10 ms */
};

static const char *const strings[] = {NULL, "HengeVM", "HengeVM USB Keyboard", "1"};

/* ---- the tablet's (an absolute pointer, as QEMU's usb-tablet; macOS's generic HID driver takes it):
   reports of 7 bytes, buttons, x, y (0..32767 across the screen), wheel, pan ---- */

static const uint8_t tab_report_desc[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01,       /* Generic Desktop, Mouse, Application */
    0x09, 0x01, 0xa1, 0x00,                   /* Pointer, Physical */
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, /* 3 buttons */
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,       /* 5 bits of padding */
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, /* X, Y absolute */
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, /* wheel, relative */
    0x05, 0x0c, 0x0a, 0x38, 0x02, 0x81, 0x06, /* Consumer AC Pan, relative */
    0xc0, 0xc0,
};

static const uint8_t tab_device_desc[18] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 64,
    0x27, 0x06, 0x01, 0x00,                   /* QEMU's tablet: vendor 0x0627, product 0x0001 */
    0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t tab_config_desc[34] = {
    9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 3, 0, 0, 0,                /* interface 0: HID, no boot protocol */
    9, 0x21, 0x11, 0x01, 0, 1, 0x22, sizeof tab_report_desc, 0,
    7, 5, 0x81, 3, 8, 0, 4,                   /* EP1 IN, interrupt, 8 bytes, every 4 ms: a touch follows the finger */
};

static const char *const tab_strings[] = {NULL, "HengeVM", "HengeVM Touch Screen", "1"};

/* ---- the multi-touch digitizer (port 3: USB HID 1.11 Touch Screen, 10 parallel contacts,
   64-byte input report ID 1 + 2-byte feature report ID 2 ContactCountMaximum) ---- */

#define TOUCH_REPORT_LEN 64 /* 1 (ID) + 10*6 (fingers) + 2 (scanTime) + 1 (count) */
#define TOUCH_HDR_LEN    8  /* UsagePage/Usage/Collection + ReportID */
#define TOUCH_SLOT_LEN   75 /* bytes per TOUCH_FINGER_SLOT */

#define TOUCH_FINGER_SLOT(w_lo, w_hi, h_lo, h_hi) \
    0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02, /* Digitizers, Finger, Logical */ \
    0x09, 0x42, 0x09, 0x32, 0x09, 0x47, /* TipSwitch, InRange, Confidence(TouchValid) */ \
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02, \
    0x95, 0x05, 0x81, 0x03,             /* 5-bit pad */ \
    0x09, 0x51, 0x75, 0x08, 0x95, 0x01, 0x26, 0xff, 0x00, 0x81, 0x02, /* ContactID */ \
    0x05, 0x01, 0x55, 0x0f, 0x65, 0x11, /* Generic Desktop, UnitExp -1, cm -> mm */ \
    0x35, 0x00, 0x46, (w_lo), (w_hi), 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x01, \
    0x09, 0x30, 0x81, 0x02,             /* X (0..32767 -> 0..w_mm) */ \
    0x46, (h_lo), (h_hi), 0x09, 0x31, 0x81, 0x02, /* Y (0..32767 -> 0..h_mm) */ \
    0x35, 0x00, 0x45, 0x00, 0x55, 0x00, 0x65, 0x00, /* Reset Physical & Unit globals */ \
    0xc0

static const uint8_t touch_report_desc[] = {
    0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, /* Digitizers, Touch Screen, Application */
    0x85, 0x01,                         /* Report ID 1 (Input) */
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00), /* default 400 x 225 mm */
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    TOUCH_FINGER_SLOT(0x90, 0x01, 0xe1, 0x00),
    0x05, 0x0d, 0x55, 0x0c, 0x66, 0x01, 0x10, /* UnitExp -4, SI Linear Time (s) -> 100 us */
    0x15, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00, 0x75, 0x10, 0x95, 0x01,
    0x09, 0x56, 0x81, 0x02,             /* Relative Scan Time (uint16 LE) */
    0x55, 0x00, 0x65, 0x00,
    0x25, HV_XHCI_TOUCH_MAX, 0x75, 0x08, 0x95, 0x01,
    0x09, 0x54, 0x81, 0x02,             /* Contact Count (uint8) */
    0x85, 0x02,                         /* Report ID 2 (Feature) */
    0x09, 0x55, 0x25, HV_XHCI_TOUCH_MAX, 0x75, 0x08, 0x95, 0x01,
    0xb1, 0x02,                         /* Contact Count Maximum -> GET_REPORT(0x0302) = {0x02, 10} */
    0xc0,
};

static const uint8_t touch_device_desc[18] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 64,
    0x27, 0x06, 0x02, 0x00,             /* vendor 0x0627, product 0x0002 (distinct from tablet 0x0001) */
    0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t touch_config_desc[34] = {
    9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 3, 0, 0, 0,          /* interface 0: HID, no boot protocol */
    9, 0x21, 0x11, 0x01, 0, 1, 0x22,
    (uint8_t)(sizeof touch_report_desc & 0xff), (uint8_t)(sizeof touch_report_desc >> 8),
    7, 5, 0x81, 3, TOUCH_REPORT_LEN, 0, 4, /* EP1 IN, interrupt, 64 bytes, every 4 ms */
};

static const char *const touch_strings[] = {NULL, "HengeVM", "HengeVM Multi-Touch Display", "1"};

static const struct UsbDesc {
    const uint8_t *device, *config, *report;
    int report_len, input_len;
    const char *const *strings;
} descs[HV_XHCI_DEVS] = {
    {device_desc, config_desc, report_desc, sizeof report_desc, 8, strings},
    {tab_device_desc, tab_config_desc, tab_report_desc, sizeof tab_report_desc, 7, tab_strings},
    {touch_device_desc, touch_config_desc, touch_report_desc, sizeof touch_report_desc, TOUCH_REPORT_LEN, touch_strings},
};

static int xlog(void) {
    static int on = -1;
    if (on < 0) on = getenv("HV_XHCI_LOG") != NULL;
    return on;
}

/* ---- guest memory ---- */

static void rd(HvXhci *x, uint64_t pa, void *buf, unsigned len) {
    if (hv_phys_read(x->m, pa, buf, len) != 0) memset(buf, 0, len);
}

static void wr(HvXhci *x, uint64_t pa, const void *buf, unsigned len) {
    hv_phys_write(x->m, pa, buf, len);
}

static uint32_t rd32(HvXhci *x, uint64_t pa) {
    uint32_t v;
    rd(x, pa, &v, 4);
    return v;
}

/* ---- interrupts and the event ring ---- */

static void update_irq(HvXhci *x) {
    int level = 0;
    for (int i = 0; i < HV_XHCI_INTRS; i++) level |= (x->intr[i].iman & 1) && (x->intr[i].iman & 2); /* IP, IE */
    hv_pci_set_intx(&x->pci, level && (x->usbcmd & 4)); /* INTE */
}

static void load_segment(HvXhci *x, struct HvXhciIntr *it) {
    uint64_t entry[2];
    rd(x, it->erstba + 16ull * it->seg_index, entry, 16);
    it->seg_base = entry[0] & ~0x3full;
    it->seg_size = (uint32_t)entry[1] & 0xffff;
    it->index = 0;
}

/* Is there no room for one more event? The place after it must not be the one the guest reads
   next (ERDP): a full ring and an empty one would look the same to it. */
static int ring_full(HvXhci *x, struct HvXhciIntr *it) {
    uint64_t next = it->seg_base + 16ull * (it->index + 1);
    if (it->index + 1 == it->seg_size) {
        uint64_t entry;
        rd(x, it->erstba + 16ull * (it->seg_index + 1 < it->erstsz ? it->seg_index + 1 : 0), &entry, 8);
        next = entry & ~0x3full;
    }
    return next == (it->erdp & ~0xfull);
}

static void put_event(HvXhci *x, struct HvXhciIntr *it, const uint32_t ev[4]) {
    uint32_t trb[4] = {ev[0], ev[1], ev[2], (ev[3] & ~1u) | (uint32_t)it->pcs};
    wr(x, it->seg_base + 16ull * it->index, trb, 16);
    if (++it->index == it->seg_size) { /* next segment, or wrap and flip the cycle */
        if (++it->seg_index >= it->erstsz) {
            it->seg_index = 0;
            it->pcs ^= 1;
        }
        load_segment(x, it);
    }
    it->iman |= 1;        /* IP */
    x->usbsts |= 1u << 3; /* EINT */
}

/* The guest has read some events: give it the ones that were waiting for room. */
static void flush_held(HvXhci *x, struct HvXhciIntr *it) {
    if (it->hhead == it->htail) return;
    while (it->hhead != it->htail && !ring_full(x, it)) put_event(x, it, it->held[it->hhead++ % HV_XHCI_HELD]);
    update_irq(x);
}

/* Writing on over events the guest has not read yet made it lose its place in the ring: it saw
   no more events until the writer came round again (macOS 13 waited 4 minutes for its pointer). */
static void event_to(HvXhci *x, int target, uint64_t param, uint32_t status, uint32_t control) {
    struct HvXhciIntr *it = &x->intr[target < HV_XHCI_INTRS ? target : 0];
    if (!it->erstsz || !it->seg_size) return;
    uint32_t ev[4] = {(uint32_t)param, (uint32_t)(param >> 32), status, control & ~1u};
    if (it->hhead != it->htail || ring_full(x, it)) {
        if (it->htail - it->hhead < HV_XHCI_HELD) memcpy(it->held[it->htail++ % HV_XHCI_HELD], ev, sizeof ev);
        else fprintf(stderr, "hengevm: xhci: an event was lost (ring %d full)\n", target);
        return;
    }
    put_event(x, it, ev);
    update_irq(x);
}

static void event(HvXhci *x, uint64_t param, uint32_t status, uint32_t control) {
    event_to(x, 0, param, status, control);
}

static void port_event(HvXhci *x, int port) {
    event(x, (uint64_t)(port + 1) << 24, (uint32_t)CC_SUCCESS << 24, TRB_PORT_STATUS << 10);
}

static void cmd_completion(HvXhci *x, uint64_t trb_pa, int cc, int slot) {
    event(x, trb_pa, (uint32_t)cc << 24, TRB_CMD_COMPLETION << 10 | (uint32_t)slot << 24);
}

static void transfer_event(HvXhci *x, uint64_t trb_pa, int cc, uint32_t residual, int slot, int dci) {
    uint32_t dw2 = rd32(x, trb_pa + 8); /* each transfer TRB names its interrupter (bits 31:22) */
    event_to(x, (int)(dw2 >> 22), trb_pa, (uint32_t)cc << 24 | (residual & 0xffffff), TRB_TRANSFER_EVENT << 10 | (uint32_t)dci << 16 | (uint32_t)slot << 24);
}

/* ---- rings ---- */

/* Next TRB the guest owns on a ring, following links; 0 if the ring is empty. */
static int ring_peek(HvXhci *x, HvXhciRing *r, uint32_t trb[4], uint64_t *at) {
    for (int guard = 0; guard < 64; guard++) {
        /* The guest writes the TRB, then its cycle bit, from another core:
           read the control word first (acquire), then the rest. */
        uint32_t *ctl = hv_phys_ptr(x->m, r->dequeue + 12, 4);
        uint32_t c = ctl ? __atomic_load_n(ctl, __ATOMIC_ACQUIRE) : 0;
        if ((c & 1) != (uint32_t)r->ccs) return 0;
        rd(x, r->dequeue, trb, 12);
        trb[3] = c;
        if (((trb[3] >> 10) & 0x3f) == TRB_LINK) {
            if (trb[3] & 2) r->ccs ^= 1; /* toggle cycle */
            r->dequeue = ((uint64_t)trb[1] << 32 | trb[0]) & ~0xfull;
            continue;
        }
        *at = r->dequeue;
        return 1;
    }
    return 0;
}

static void ring_advance(HvXhciRing *r) {
    r->dequeue += 16;
}

/* ---- device contexts (32 bytes each; the output context is at DCBAA[slot]) ---- */

static uint64_t out_ctx(HvXhci *x, int slot) {
    uint64_t p;
    rd(x, x->dcbaap + 8ull * slot, &p, 8);
    return p & ~0x3full;
}

static void set_ep_state(HvXhci *x, int slot, int dci, uint32_t state) {
    uint64_t ctx = out_ctx(x, slot) + 32ull * dci;
    uint32_t dw0 = rd32(x, ctx);
    dw0 = (dw0 & ~7u) | state;
    wr(x, ctx, &dw0, 4);
}

/* ---- the keyboard's control requests ---- */

/* Answer a SETUP on endpoint 0. Returns the reply length (data to send for IN
   requests), or -1 to stall. */
static int control(HvXhci *x, int dev, const uint8_t setup[8], uint8_t *out, int max) {
    struct HvXhciDev *d = &x->dev[dev];
    const struct UsbDesc *u = &descs[dev];
    uint8_t type = setup[0], req = setup[1];
    uint16_t value = (uint16_t)(setup[2] | setup[3] << 8);
    if (xlog()) fprintf(stderr, "xhci: request %02x %02x value %04x len %u\n", type, req, value, setup[6] | setup[7] << 8);
    const uint8_t *src = NULL;
    int len = 0;
    uint8_t tmp[64];
    uint8_t patched_touch[sizeof touch_report_desc];
    if (type == 0x80 && req == 6) { /* GET_DESCRIPTOR (device) */
        uint8_t dt = value >> 8, idx = value & 0xff;
        if (dt == 1) src = u->device, len = 18;
        else if (dt == 2) src = u->config, len = 34;
        else if (dt == 3) {
            if (idx == 0) {
                tmp[0] = 4, tmp[1] = 3, tmp[2] = 0x09, tmp[3] = 0x04; /* English (US) */
                src = tmp, len = 4;
            } else if (idx < 4) {
                const char *s = u->strings[idx];
                int n = (int)strlen(s);
                tmp[0] = (uint8_t)(2 + 2 * n), tmp[1] = 3;
                for (int i = 0; i < n; i++) tmp[2 + 2 * i] = (uint8_t)s[i], tmp[3 + 2 * i] = 0;
                src = tmp, len = 2 + 2 * n;
            } else
                return -1;
        } else
            return -1; /* no device qualifier: full speed only */
    } else if (type == 0x81 && req == 6) { /* GET_DESCRIPTOR (interface): HID, report */
        if ((value >> 8) == 0x22) {
            if (dev == 2 && x->touch_w_mm > 0 && x->touch_h_mm > 0) {
                memcpy(patched_touch, touch_report_desc, sizeof touch_report_desc);
                uint16_t wm = x->touch_w_mm > 32767 ? 32767 : x->touch_w_mm;
                uint16_t hm = x->touch_h_mm > 32767 ? 32767 : x->touch_h_mm;
                for (int i = 0; i < HV_XHCI_TOUCH_MAX; i++) {
                    size_t base = (size_t)TOUCH_HDR_LEN + (size_t)i * TOUCH_SLOT_LEN;
                    if (base + 61 < sizeof patched_touch && patched_touch[base + 45] == 0x46 && patched_touch[base + 59] == 0x46) {
                        patched_touch[base + 46] = (uint8_t)(wm & 0xff);
                        patched_touch[base + 47] = (uint8_t)(wm >> 8);
                        patched_touch[base + 60] = (uint8_t)(hm & 0xff);
                        patched_touch[base + 61] = (uint8_t)(hm >> 8);
                    }
                }
                src = patched_touch, len = (int)sizeof patched_touch;
            } else {
                src = u->report, len = u->report_len;
            }
        } else if ((value >> 8) == 0x21) src = u->config + 18, len = 9;
        else return -1;
    } else if (type == 0x80 && req == 0) { /* GET_STATUS */
        tmp[0] = 0, tmp[1] = 0;
        src = tmp, len = 2;
    } else if ((type == 0x81 || type == 0x82) && req == 0) {
        tmp[0] = 0, tmp[1] = 0;
        src = tmp, len = 2;
    } else if (type == 0x80 && req == 8) { /* GET_CONFIGURATION */
        tmp[0] = (uint8_t)d->configured;
        src = tmp, len = 1;
    } else if (type == 0x00 && req == 9) { /* SET_CONFIGURATION */
        d->configured = value & 0xff;
        return 0;
    } else if (type == 0x81 && req == 10) { /* GET_INTERFACE */
        tmp[0] = 0;
        src = tmp, len = 1;
    } else if (type == 0xa1 && req == 1) { /* GET_REPORT */
        if (dev == 2 && value == 0x0302) { /* Feature Report ID 2: ContactCountMaximum */
            tmp[0] = 0x02;
            tmp[1] = HV_XHCI_TOUCH_MAX;
            src = tmp, len = 2;
        } else {
            src = d->state, len = u->input_len;
        }
    } else if (type == 0xa1 && (req == 2 || req == 3)) { /* GET_IDLE, GET_PROTOCOL */
        tmp[0] = req == 3 ? 1 : 0;
        src = tmp, len = 1;
    } else if ((type & 0x60) == 0x20 || (type == 0x00 && (req == 1 || req == 3)) || (type == 0x01 && req == 11) ||
               (type == 0x02 && (req == 1 || req == 3))) {
        return 0; /* SET_IDLE, SET_PROTOCOL, SET_REPORT (LEDs), features, SET_INTERFACE: accepted */
    } else {
        if (x->m->log) fprintf(stderr, "hengevm: xhci: unhandled request %02x %02x value %04x\n", type, req, value);
        return -1;
    }
    if (len > max) len = max;
    memcpy(out, src, (size_t)len);
    return len;
}

/* Run the control transfers queued on a device's endpoint 0. */
static void run_ep0(HvXhci *x, int dev) {
    struct HvXhciDev *d = &x->dev[dev];
    int slot = d->slot;
    HvXhciRing *r = &d->ep[1];
    uint32_t trb[4];
    uint64_t at;
    uint8_t setup[8], reply[1024];
    int reply_len = 0, stalled = 0;
    while (ring_peek(x, r, trb, &at)) {
        int type = (trb[3] >> 10) & 0x3f;
        int ioc = (trb[3] >> 5) & 1;
        if (type == TRB_SETUP) {
            memcpy(setup, trb, 8);
            uint16_t wlen = (uint16_t)(setup[6] | setup[7] << 8);
            reply_len = control(x, dev, setup, reply, wlen < sizeof reply ? wlen : (int)sizeof reply);
            stalled = reply_len < 0;
            ring_advance(r);
            if (stalled) {
                transfer_event(x, at, CC_STALL, 0, slot, 1);
                set_ep_state(x, slot, 1, 2); /* halted */
                d->ep_running[1] = 0;
                return;
            }
            if (ioc) transfer_event(x, at, CC_SUCCESS, 0, slot, 1);
        } else if (type == TRB_DATA) {
            uint64_t buf = (uint64_t)trb[1] << 32 | trb[0];
            uint32_t want = trb[2] & 0x1ffff;
            int in = (trb[3] >> 16) & 1;
            uint32_t n = 0;
            if (in) {
                n = reply_len < 0 ? 0 : (uint32_t)reply_len < want ? (uint32_t)reply_len : want;
                if (n) wr(x, buf, reply, n);
            } else {
                n = want; /* SET_REPORT and friends: take the data and ignore it */
            }
            ring_advance(r);
            int isp = (trb[3] >> 2) & 1;
            if (ioc || (isp && n < want)) transfer_event(x, at, n < want ? CC_SHORT_PACKET : CC_SUCCESS, want - n, slot, 1);
        } else if (type == TRB_STATUS) {
            ring_advance(r);
            if (ioc) transfer_event(x, at, CC_SUCCESS, 0, slot, 1);
        } else {
            ring_advance(r);
            if (ioc) transfer_event(x, at, CC_SUCCESS, 0, slot, 1);
        }
    }
}

/* Give a device's waiting reports to its interrupt IN endpoint's posted transfers. */
static void run_ep_in(HvXhci *x, int dev) {
    struct HvXhciDev *d = &x->dev[dev];
    int slot = d->slot;
    if (!slot || !d->ep_running[DCI_IN]) return;
    HvXhciRing *r = &d->ep[DCI_IN];
    uint32_t trb[4];
    uint64_t at;
    uint32_t len = (uint32_t)descs[dev].input_len;
    pthread_mutex_lock(&x->mu);
    while (d->rhead != d->rtail && ring_peek(x, r, trb, &at)) {
        int type = (trb[3] >> 10) & 0x3f;
        ring_advance(r);
        if (type != TRB_NORMAL) continue;
        uint64_t buf = (uint64_t)trb[1] << 32 | trb[0];
        uint32_t want = trb[2] & 0x1ffff;
        uint32_t n = want < len ? want : len;
        wr(x, buf, d->reports[d->rhead % HV_XHCI_REPORTS], n);
        d->rhead++;
        if (d->rhead == d->rtail) d->tail_moves = 0;
        x->delivered++;
        transfer_event(x, at, n < want ? CC_SHORT_PACKET : CC_SUCCESS, want - n, slot, DCI_IN);
    }
    pthread_mutex_unlock(&x->mu);
}

/* ---- commands ---- */

static void init_ring_from_ctx(HvXhci *x, struct HvXhciDev *d, int slot, int dci) {
    uint64_t ctx = out_ctx(x, slot) + 32ull * dci;
    uint64_t deq;
    rd(x, ctx + 8, &deq, 8);
    d->ep[dci].dequeue = deq & ~0xfull;
    d->ep[dci].ccs = (int)(deq & 1);
    d->ep_running[dci] = 1;
}

/* The device a slot was addressed for, or NULL. */
static struct HvXhciDev *slot_dev(HvXhci *x, int slot) {
    return slot >= 1 && slot <= HV_XHCI_SLOTS && x->slot_dev[slot] ? &x->dev[x->slot_dev[slot] - 1] : NULL;
}

static int address_device(HvXhci *x, int slot, uint64_t input, int bsr) {
    uint64_t out = out_ctx(x, slot);
    uint8_t slot_ctx[32], ep0[32];
    rd(x, input + 32, slot_ctx, 32);
    rd(x, input + 64, ep0, 32);
    int port = slot_ctx[6]; /* root hub port number, dword 1 bits 23:16 */
    if (port < 1 || port > HV_XHCI_DEVS) return CC_TRB_ERROR;
    struct HvXhciDev *d = &x->dev[port - 1];
    uint32_t dw3 = (uint32_t)(bsr ? 1 : 2) << 27 | (uint32_t)(bsr ? 0 : slot); /* default or addressed; address = slot */
    memcpy(slot_ctx + 12, &dw3, 4);
    uint32_t e0 = 0;
    memcpy(&e0, ep0, 4);
    e0 = (e0 & ~7u) | 1; /* running */
    memcpy(ep0, &e0, 4);
    wr(x, out, slot_ctx, 32);
    wr(x, out + 32, ep0, 32);
    d->slot = slot;
    x->slot_dev[slot] = port;
    init_ring_from_ctx(x, d, slot, 1);
    return CC_SUCCESS;
}

static int configure_endpoints(HvXhci *x, int slot, uint64_t input, int deconfigure) {
    struct HvXhciDev *d = slot_dev(x, slot);
    if (!d) return CC_TRB_ERROR;
    uint64_t out = out_ctx(x, slot);
    if (deconfigure) {
        for (int dci = 2; dci < HV_XHCI_EPS; dci++) d->ep_running[dci] = 0;
        return CC_SUCCESS;
    }
    uint32_t drop = rd32(x, input), add = rd32(x, input + 4);
    for (int dci = 2; dci < HV_XHCI_EPS; dci++) {
        if (drop & (1u << dci)) {
            d->ep_running[dci] = 0;
            uint8_t zero[32] = {0};
            wr(x, out + 32ull * dci, zero, 32);
        }
        if (add & (1u << dci)) {
            uint8_t ep[32];
            rd(x, input + 32ull * (dci + 1), ep, 32);
            uint32_t e0;
            memcpy(&e0, ep, 4);
            e0 = (e0 & ~7u) | 1;
            memcpy(ep, &e0, 4);
            wr(x, out + 32ull * dci, ep, 32);
            init_ring_from_ctx(x, d, slot, dci);
        }
    }
    if (add & 1) { /* slot context: context entries and friends */
        uint8_t slot_ctx[32];
        rd(x, input + 32, slot_ctx, 32);
        uint32_t dw3 = (uint32_t)3 << 27 | (uint32_t)slot; /* configured */
        memcpy(slot_ctx + 12, &dw3, 4);
        wr(x, out, slot_ctx, 32);
    } else {
        uint32_t dw3 = (uint32_t)3 << 27 | (uint32_t)slot;
        wr(x, out + 12, &dw3, 4);
    }
    return CC_SUCCESS;
}

static void run_commands(HvXhci *x) {
    uint32_t trb[4];
    uint64_t at;
    while (ring_peek(x, &x->cmd, trb, &at)) {
        ring_advance(&x->cmd);
        int type = (trb[3] >> 10) & 0x3f;
        int slot = (int)(trb[3] >> 24);
        uint64_t ptr = ((uint64_t)trb[1] << 32 | trb[0]) & ~0xfull;
        int cc = CC_SUCCESS;
        struct HvXhciDev *d = slot_dev(x, slot);
        if (xlog()) fprintf(stderr, "xhci: command %d slot %d ptr %llx dw3 %08x\n", type, slot, (unsigned long long)ptr, trb[3]);
        switch (type) {
        case TRB_ENABLE_SLOT: {
            int s = 1;
            while (s <= HV_XHCI_SLOTS && x->slot_used[s]) s++;
            if (s > HV_XHCI_SLOTS) {
                cmd_completion(x, at, CC_SLOTS_FULL, 0);
                continue;
            }
            x->slot_used[s] = 1;
            cmd_completion(x, at, CC_SUCCESS, s);
            continue;
        }
        case TRB_DISABLE_SLOT:
            if (d) {
                d->slot = 0;
                memset(d->ep_running, 0, sizeof d->ep_running);
            }
            if (slot >= 1 && slot <= HV_XHCI_SLOTS) x->slot_used[slot] = 0, x->slot_dev[slot] = 0;
            break;
        case TRB_ADDRESS_DEVICE:
            cc = address_device(x, slot, ptr, (trb[3] >> 9) & 1);
            break;
        case TRB_CONFIGURE_EP:
            cc = configure_endpoints(x, slot, ptr, (trb[3] >> 9) & 1);
            break;
        case TRB_EVALUATE_CTX: { /* EP0 max packet size, slot fields: copy what was added */
            uint32_t add = rd32(x, ptr + 4);
            uint64_t out = out_ctx(x, slot);
            if (add & 2) {
                uint32_t dw1 = rd32(x, ptr + 64 + 4);
                wr(x, out + 32 + 4, &dw1, 4);
            }
            break;
        }
        case TRB_RESET_EP: {
            int dci = (trb[3] >> 16) & 0x1f;
            set_ep_state(x, slot, dci, 3); /* stopped */
            break;
        }
        case TRB_STOP_EP: {
            int dci = (trb[3] >> 16) & 0x1f;
            if (!d) break;
            d->ep_running[dci] = 0;
            set_ep_state(x, slot, dci, 3);
            /* The dequeue pointer goes back into the context for the driver to read. */
            uint64_t deq = d->ep[dci].dequeue | (uint64_t)d->ep[dci].ccs;
            wr(x, out_ctx(x, slot) + 32ull * dci + 8, &deq, 8);
            break;
        }
        case TRB_SET_TR_DEQUEUE: {
            int dci = (trb[3] >> 16) & 0x1f;
            uint64_t p = (uint64_t)trb[1] << 32 | trb[0];
            if (!d) break;
            d->ep[dci].dequeue = p & ~0xfull;
            d->ep[dci].ccs = (int)(p & 1);
            wr(x, out_ctx(x, slot) + 32ull * dci + 8, &p, 8);
            break;
        }
        case TRB_RESET_DEVICE: {
            if (!d) break;
            for (int dci = 2; dci < HV_XHCI_EPS; dci++) d->ep_running[dci] = 0;
            uint32_t dw3 = (uint32_t)1 << 27; /* default state, address 0 */
            wr(x, out_ctx(x, slot) + 12, &dw3, 4);
            d->configured = 0;
            break;
        }
        case TRB_NOOP_CMD:
            break;
        default:
            if (x->m->log) fprintf(stderr, "hengevm: xhci: unhandled command TRB type %d\n", type);
            cc = CC_TRB_ERROR;
            break;
        }
        cmd_completion(x, at, cc, slot);
    }
}

/* ---- ports ---- */

static void port_connect(HvXhci *x) {
    for (int p = 0; p < HV_XHCI_PORTS; p++) {
        x->portsc[p] = PORT_PP | PORT_CCS | PORT_CSC | (uint32_t)SPEED_FULL << PORT_SPEED_SHIFT | 7u << PORT_PLS_SHIFT;
        port_event(x, p);
    }
}

/* End the resets whose time is over: the port is enabled, in U0. */
static void port_resets(HvXhci *x) {
    for (int p = 0; p < HV_XHCI_PORTS; p++) {
        if (!x->reset_end[p] || mach_absolute_time() < x->reset_end[p]) continue;
        x->reset_end[p] = 0;
        x->portsc[p] = (x->portsc[p] & ~(PORT_PR | 0xfu << PORT_PLS_SHIFT)) | PORT_PED | PORT_PRC;
        port_event(x, p);
    }
}

static void port_write(HvXhci *x, int p, uint32_t v) {
    if (xlog()) fprintf(stderr, "xhci: portsc write %08x (was %08x)\n", v, x->portsc[p]);
    uint32_t s = x->portsc[p];
    s &= ~(v & PORT_CHANGES); /* write 1 to clear */
    if (v & PORT_PED) s &= ~PORT_PED;
    if (s & PORT_PR) { /* a reset is under way: it goes on to its end */
        x->portsc[p] = s;
        return;
    }
    if (v & PORT_PR) {
        /* macOS 13 resets a port again and again until 50 ms have passed. A reset that was over at
           once made that thousands of resets, each with its event, far more than the ring holds. */
        x->portsc[p] = (s & ~PORT_PED) | PORT_PR;
        x->reset_end[p] = mach_absolute_time() + PORT_RESET_TICKS;
        return;
    }
    if ((v & PORT_LWS) && (s & PORT_CCS)) {
        uint32_t pls = (v >> PORT_PLS_SHIFT) & 0xf;
        s = (s & ~(0xfu << PORT_PLS_SHIFT)) | pls << PORT_PLS_SHIFT;
        if (pls == 0 || pls == 15) { /* U0 or resume: report the link change */
            s = (s & ~(0xfu << PORT_PLS_SHIFT)) | PORT_PLC;
            x->portsc[p] = s;
            port_event(x, p);
            return;
        }
    }
    s = (s & ~PORT_PP) | (v & PORT_PP);
    x->portsc[p] = s;
}

/* ---- registers ---- */

static void reset(HvXhci *x) {
    x->usbcmd = 0;
    x->usbsts = 1; /* halted */
    x->dnctrl = x->config = 0;
    x->dcbaap = 0;
    memset(&x->cmd, 0, sizeof x->cmd);
    memset(x->intr, 0, sizeof x->intr);
    for (int i = 0; i < HV_XHCI_INTRS; i++) x->intr[i].pcs = 1;
    memset(x->slot_used, 0, sizeof x->slot_used);
    memset(x->slot_dev, 0, sizeof x->slot_dev);
    for (int i = 0; i < HV_XHCI_DEVS; i++) {
        struct HvXhciDev *d = &x->dev[i];
        d->slot = 0;
        d->configured = 0;
        memset(d->ep_running, 0, sizeof d->ep_running);
    }
    x->dev[2].state[0] = 0x01; /* Report ID 1 */
    memset(x->reset_end, 0, sizeof x->reset_end);
    for (int p = 0; p < HV_XHCI_PORTS; p++)
        x->portsc[p] = PORT_PP | PORT_CCS | PORT_CSC | (uint32_t)SPEED_FULL << PORT_SPEED_SHIFT | 7u << PORT_PLS_SHIFT;
    update_irq(x);
}

static uint64_t bar_read(HvPciDev *d, int bar, uint64_t off, unsigned size) {
    HvXhci *x = d->opaque;
    if (bar != 0) return 0;
    uint64_t v = 0;
    if (xlog()) {
        static int n;
        if (n++ < 60) fprintf(stderr, "xhci: read +%llx (%u)\n", (unsigned long long)off, size);
    }
    if (off < CAPLENGTH) {
        static const uint32_t cap[8] = {
            CAPLENGTH | 0x0100u << 16,                           /* CAPLENGTH, HCIVERSION 1.0 */
            HV_XHCI_SLOTS | (uint32_t)HV_XHCI_INTRS << 8 | (uint32_t)HV_XHCI_PORTS << 24, /* slots, interrupters, ports */
            1u << 4,                                             /* ERST max 2 segments */
            0,
            1u | (uint32_t)(XECP / 4) << 16,                     /* 64-bit addressing, extended caps */
            DB,
            RT,
            0,
        };
        uint32_t i = (uint32_t)off / 4;
        v = cap[i];
        if (size == 8 && i + 1 < 8) v |= (uint64_t)cap[i + 1] << 32;
        v >>= 8 * (off & 3);
    } else if (off >= XECP && off < XECP + 16) { /* Supported Protocol: USB 2.0 on port 1 */
        static const uint32_t ext[4] = {2u | 0x0200u << 16, 0x20425355, 1u | (uint32_t)HV_XHCI_PORTS << 8, 0};
        uint32_t i = (uint32_t)(off - XECP) / 4;
        v = ext[i];
        if (size == 8 && i + 1 < 4) v |= (uint64_t)ext[i + 1] << 32;
    } else if (off >= OP && off < PORTREGS) {
        switch (off - OP) {
        case 0x00: v = x->usbcmd; break;
        case 0x04: v = x->usbsts; break;
        case 0x08: v = 1; break; /* 4 KB pages */
        case 0x14: v = x->dnctrl; break;
        case 0x18: v = x->cmd_running ? 8 : 0; break; /* CRCR reads CRR only */
        case 0x1c: v = 0; break;
        case 0x30: v = size == 8 ? x->dcbaap : (uint32_t)x->dcbaap; break;
        case 0x34: v = x->dcbaap >> 32; break;
        case 0x38: v = x->config; break;
        }
    } else if (off >= PORTREGS && off < PORTREGS + 16u * HV_XHCI_PORTS) {
        int p = (int)(off - PORTREGS) / 16;
        port_resets(x);
        v = (off - PORTREGS) % 16 == 0 ? x->portsc[p] : 0;
    } else if (off >= RT && off < RT + 0x20 + 32u * HV_XHCI_INTRS) {
        if (off - RT < 0x20) return 0; /* MFINDEX */
        struct HvXhciIntr *it = &x->intr[(off - RT - 0x20) / 32];
        switch ((off - RT - 0x20) % 32) {
        case 0x00: v = it->iman; break;
        case 0x04: v = it->imod; break;
        case 0x08: v = it->erstsz; break;
        case 0x10: v = size == 8 ? it->erstba : (uint32_t)it->erstba; break;
        case 0x14: v = it->erstba >> 32; break;
        case 0x18: v = size == 8 ? it->erdp : (uint32_t)it->erdp; break;
        case 0x1c: v = it->erdp >> 32; break;
        }
    }
    return v;
}

static void set64(uint64_t *f, uint64_t off_in_reg, uint64_t v, unsigned size) {
    if (size == 8) *f = v;
    else if (off_in_reg) *f = (*f & 0xffffffffull) | v << 32;
    else *f = (*f & ~0xffffffffull) | (uint32_t)v;
}

static void bar_write(HvPciDev *d, int bar, uint64_t off, uint64_t v, unsigned size) {
    HvXhci *x = d->opaque;
    if (bar != 0) return;
    if (xlog() && off < DB) fprintf(stderr, "xhci: write +%llx = %llx (%u)\n", (unsigned long long)off, (unsigned long long)v, size);
    if (off >= OP && off < PORTREGS) {
        uint64_t r = off - OP;
        switch (r) {
        case 0x00:
            if (v & 2) { /* HCRST */
                reset(x);
                port_connect(x);
                x->usbsts |= 1;
                return;
            }
            if ((v & 1) && !(x->usbcmd & 1)) { /* run */
                x->usbcmd = (uint32_t)v;
                x->usbsts &= ~1u;
                for (int p = 0; p < HV_XHCI_PORTS; p++)
                    if (x->portsc[p] & PORT_CSC) port_event(x, p);
            } else if (!(v & 1)) {
                x->usbcmd = (uint32_t)v;
                x->usbsts |= 1;
            } else
                x->usbcmd = (uint32_t)v;
            update_irq(x);
            break;
        case 0x04:
            x->usbsts &= ~((uint32_t)v & (1u << 2 | 1u << 3 | 1u << 4 | 1u << 10)); /* HSE, EINT, PCD, SRE: write 1 to clear */
            break;
        case 0x14: x->dnctrl = (uint32_t)v; break;
        case 0x18:
        case 0x1c: {
            uint64_t crcr = 0;
            set64(&crcr, r - 0x18, v, size);
            if (r == 0x18 && size == 4) { /* low half: pointer low bits and RCS */
                x->cmd.dequeue = (x->cmd.dequeue & ~0xffffffffull) | ((uint32_t)v & ~0x3fu);
                x->cmd.ccs = (int)(v & 1);
            } else if (r == 0x1c) {
                x->cmd.dequeue = (x->cmd.dequeue & 0xffffffffull) | v << 32;
            } else {
                x->cmd.dequeue = v & ~0x3full;
                x->cmd.ccs = (int)(v & 1);
            }
            break;
        }
        case 0x30:
        case 0x34: set64(&x->dcbaap, r - 0x30, v, size); x->dcbaap &= ~0x3full; break;
        case 0x38: x->config = (uint32_t)v; break;
        }
    } else if (off >= PORTREGS && off < PORTREGS + 16u * HV_XHCI_PORTS) {
        port_resets(x);
        if ((off - PORTREGS) % 16 == 0) port_write(x, (int)(off - PORTREGS) / 16, (uint32_t)v);
    } else if (off >= RT + 0x20 && off < RT + 0x20 + 32u * HV_XHCI_INTRS) {
        struct HvXhciIntr *it = &x->intr[(off - RT - 0x20) / 32];
        uint64_t r = (off - RT - 0x20) % 32;
        switch (r) {
        case 0x00:
            if (v & 1) it->iman &= ~1u; /* IP: write 1 to clear */
            it->iman = (it->iman & 1) | ((uint32_t)v & 2);
            update_irq(x);
            break;
        case 0x04: it->imod = (uint32_t)v; break;
        case 0x08: it->erstsz = (uint32_t)v & 0xffff; break;
        case 0x10:
        case 0x14:
            set64(&it->erstba, r - 0x10, v, size);
            if (r == 0x14 || size == 8) { /* the high half (or all of it) is written last */
                it->erstba &= ~0x3full;
                it->seg_index = 0;
                it->pcs = 1;
                it->hhead = it->htail = 0;
                load_segment(x, it);
            }
            break;
        case 0x18:
        case 0x1c:
            set64(&it->erdp, r - 0x18, v, size);
            if (r == 0x18 && (v & 8)) it->erdp &= ~8ull; /* EHB: write 1 to clear */
            if (r == 0x1c || size == 8) flush_held(x, it);
            break;
        }
    } else if (off >= DB && off < DB + 4u * (HV_XHCI_SLOTS + 1)) {
        int slot = (int)(off - DB) / 4;
        if (slot == 0) {
            x->cmd_running = 1;
            run_commands(x);
        } else if (slot_dev(x, slot) && slot_dev(x, slot)->slot == slot) {
            struct HvXhciDev *d = slot_dev(x, slot);
            int dev = (int)(d - x->dev);
            int dci = (int)(v & 0xff);
            if (dci < 1 || dci >= HV_XHCI_EPS) return;
            /* A doorbell starts a stopped endpoint again (a halted one waits for Reset Endpoint). */
            uint32_t state = rd32(x, out_ctx(x, slot) + 32ull * dci) & 7;
            if (state == 2) return;
            if (state != 1) set_ep_state(x, slot, dci, 1);
            d->ep_running[dci] = 1;
            if (dci == 1) run_ep0(x, dev);
            else if (dci == DCI_IN) run_ep_in(x, dev);
        }
    }
}

void hv_xhci_key(HvXhci *x, uint8_t usage, int down) {
    if (!x || !usage) return;
    pthread_mutex_lock(&x->mu);
    struct HvXhciDev *d = &x->dev[0];
    uint8_t *s = d->state;
    if (usage >= 0xe0 && usage <= 0xe7) { /* modifiers live in byte 0 */
        uint8_t bit = (uint8_t)(1u << (usage - 0xe0));
        s[0] = down ? s[0] | bit : s[0] & ~bit;
    } else {
        int i;
        for (i = 2; i < 8 && s[i] != usage; i++) {}
        if (down && i == 8) { /* not held yet: take a free place */
            for (i = 2; i < 8 && s[i]; i++) {}
            if (i < 8) s[i] = usage;
        } else if (!down && i < 8) { /* let go: close the gap */
            memmove(s + i, s + i + 1, (size_t)(7 - i));
            s[7] = 0;
        }
    }
    /* With the queue full (a busy guest that is sent much typing), the newest report takes the
       last place: a keystroke between may be lost, but the keys' final state always arrives
       (dropping it left a key held, which macOS then repeated without end). */
    if (d->rtail - d->rhead < HV_XHCI_REPORTS) memcpy(d->reports[d->rtail++ % HV_XHCI_REPORTS], s, 8);
    else memcpy(d->reports[(d->rtail - 1) % HV_XHCI_REPORTS], s, 8);
    pthread_mutex_unlock(&x->mu);
    hv_machine_wake(x->m);
}

void hv_xhci_tablet(HvXhci *x, uint16_t ax, uint16_t ay, uint8_t buttons, int8_t wheel, int8_t pan) {
    if (!x) return;
    if (ax > 32767) ax = 32767;
    if (ay > 32767) ay = 32767;
    uint8_t rep[8] = {buttons & 7, (uint8_t)ax, (uint8_t)(ax >> 8), (uint8_t)ay, (uint8_t)(ay >> 8), (uint8_t)wheel, (uint8_t)pan, 0};
    pthread_mutex_lock(&x->mu);
    struct HvXhciDev *d = &x->dev[1];
    int moves = rep[0] == d->state[0] && !wheel && !pan; /* only the position changed */
    memcpy(d->state, rep, 8);
    d->state[5] = d->state[6] = 0;
    if (moves && d->tail_moves && d->rhead != d->rtail) /* a newer position replaces the waiting one */
        memcpy(d->reports[(d->rtail - 1) % HV_XHCI_REPORTS], rep, 8);
    else if (d->rtail - d->rhead < HV_XHCI_REPORTS) {
        memcpy(d->reports[d->rtail++ % HV_XHCI_REPORTS], rep, 8);
        d->tail_moves = moves;
    } else { /* full: the newest state takes the last place, so a released button is never lost */
        memcpy(d->reports[(d->rtail - 1) % HV_XHCI_REPORTS], rep, 8);
        d->tail_moves = 0;
    }
    pthread_mutex_unlock(&x->mu);
    hv_machine_wake(x->m);
}

void hv_xhci_set_touch_size_mm(HvXhci *x, uint16_t w_mm, uint16_t h_mm) {
    if (!x) return;
    x->touch_w_mm = w_mm >= 10 ? (w_mm > 32767 ? 32767 : w_mm) : 400;
    x->touch_h_mm = h_mm >= 10 ? (h_mm > 32767 ? 32767 : h_mm) : 225;
}

void hv_xhci_touch(HvXhci *x, const HvTouchPoint *pts, int count, uint16_t scan_time) {
    if (!x) return;
    if (count < 0) count = 0;
    if (count > HV_XHCI_TOUCH_MAX) count = HV_XHCI_TOUCH_MAX;
    uint8_t rep[TOUCH_REPORT_LEN];
    memset(rep, 0, sizeof rep);
    rep[0] = 0x01; /* Report ID 1 */
    for (int i = 0; i < count; i++) {
        uint16_t cx = pts[i].x > 32767 ? 32767 : pts[i].x;
        uint16_t cy = pts[i].y > 32767 ? 32767 : pts[i].y;
        uint8_t *slot = rep + 1 + i * 6;
        slot[0] = pts[i].state & 7;
        slot[1] = pts[i].id;
        slot[2] = (uint8_t)(cx & 0xff);
        slot[3] = (uint8_t)(cx >> 8);
        slot[4] = (uint8_t)(cy & 0xff);
        slot[5] = (uint8_t)(cy >> 8);
    }
    rep[61] = (uint8_t)(scan_time & 0xff);
    rep[62] = (uint8_t)(scan_time >> 8);
    rep[63] = (uint8_t)count;

    pthread_mutex_lock(&x->mu);
    struct HvXhciDev *d = &x->dev[2];
    /* Only coalesce pure move frames where active contact IDs and tip/range bits are unchanged,
       never coalescing a touch-down, touch-up, or cancel transition. */
    int moves = (count > 0 && rep[63] == d->state[63]);
    for (int i = 0; moves && i < count; i++) {
        const uint8_t *ns = rep + 1 + i * 6;
        const uint8_t *os = d->state + 1 + i * 6;
        if (!(ns[0] & 1) || ns[0] != os[0] || ns[1] != os[1]) moves = 0;
    }
    memcpy(d->state, rep, TOUCH_REPORT_LEN);
    if (moves && d->tail_moves && d->rhead != d->rtail)
        memcpy(d->reports[(d->rtail - 1) % HV_XHCI_REPORTS], rep, TOUCH_REPORT_LEN);
    else if (d->rtail - d->rhead < HV_XHCI_REPORTS) {
        memcpy(d->reports[d->rtail++ % HV_XHCI_REPORTS], rep, TOUCH_REPORT_LEN);
        d->tail_moves = moves;
    } else {
        memcpy(d->reports[(d->rtail - 1) % HV_XHCI_REPORTS], rep, TOUCH_REPORT_LEN);
        d->tail_moves = 0;
    }
    pthread_mutex_unlock(&x->mu);
    hv_machine_wake(x->m);
}

/* Linux input key codes to HID keyboard usages (the same table macOS's virtio
   keyboard driver uses), modifiers included. */
static const uint8_t linux_to_hid[256] = {
    0x00, 0x29, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2d, 0x2e, 0x2a, 0x2b,
    0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13, 0x2f, 0x30, 0x28, 0xe0, 0x04, 0x16,
    0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f, 0x33, 0x34, 0x35, 0xe1, 0x31, 0x1d, 0x1b, 0x06, 0x19,
    0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xe5, 0x55, 0xe2, 0x2c, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e,
    0x3f, 0x40, 0x41, 0x42, 0x43, 0x53, 0x47, 0x5f, 0x60, 0x61, 0x56, 0x5c, 0x5d, 0x5e, 0x57, 0x59,
    0x5a, 0x5b, 0x62, 0x63, 0x00, 0x00, 0x00, 0x44, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x58, 0xe4, 0x54, 0x00, 0xe6, 0x00, 0x4a, 0x52, 0x4b, 0x50, 0x4f, 0x4d, 0x51, 0x4e, 0x49, 0x4c,
    0x00, 0x7f, 0x81, 0x80, 0x66, 0x67, 0x00, 0x48, 0x00, 0x85, 0x00, 0x00, 0x00, 0xe3, 0xe7, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70,
    0x71, 0x72, 0x73, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

void hv_xhci_key_linux(HvXhci *x, uint16_t code, int down) {
    if (code < 256) hv_xhci_key(x, linux_to_hid[code], down);
}

void hv_xhci_poll(HvXhci *x) {
    if (!x) return;
    port_resets(x);
    for (int i = 0; i < HV_XHCI_INTRS; i++) flush_held(x, &x->intr[i]);
    for (int i = 0; i < HV_XHCI_DEVS; i++)
        if (x->dev[i].rhead != x->dev[i].rtail) run_ep_in(x, i);
}

HvXhci *hv_xhci_create(HvMachine *m, HvPcie *bus) {
    HvXhci *x = calloc(1, sizeof *x);
    x->m = m;
    x->touch_w_mm = 400;
    x->touch_h_mm = 225;
    pthread_mutex_init(&x->mu, NULL);
    /* QEMU's xHCI IDs. Class 0x0c0330 with revision 0: macOS's IOPCIClassMatch compares all 32 bits. */
    hv_pci_init(&x->pci, 0x1b36, 0x000d, 0x0c033000, 0x1af4, 0x1100);
    x->pci.opaque = x;
    x->pci.bar_read = bar_read;
    x->pci.bar_write = bar_write;
    hv_pci_add_bar(&x->pci, 0, BAR_SIZE, 1);
    x->pci.config[0x60] = 0x30; /* SBRN: USB 3.0 controller */
    x->pci.config[0x61] = 0x20; /* FLADJ default */
    if (hv_pcie_attach(bus, &x->pci) < 0) {
        free(x);
        return NULL;
    }
    reset(x);
    return x;
}

int hv_xhci_save(HvXhci *x, HvStateBuf *b) {
    if (!x || !b) return -1;
    pthread_mutex_lock(&x->mu);
    uint64_t now = mach_absolute_time();
    if (hv_pci_dev_save(&x->pci, b) != 0) {
        pthread_mutex_unlock(&x->mu);
        return -1;
    }
    hv_sbuf_u32(b, x->usbcmd);
    hv_sbuf_u32(b, x->usbsts);
    hv_sbuf_u32(b, x->dnctrl);
    hv_sbuf_u32(b, x->config);
    hv_sbuf_u64(b, x->dcbaap);
    hv_sbuf_u64(b, x->cmd.dequeue);
    hv_sbuf_i32(b, x->cmd.ccs);
    hv_sbuf_i32(b, x->cmd_running);
    for (int p = 0; p < HV_XHCI_PORTS; p++) hv_sbuf_u32(b, x->portsc[p]);
    for (int p = 0; p < HV_XHCI_PORTS; p++) {
        uint8_t active = x->reset_end[p] != 0 ? 1 : 0;
        uint64_t rem = (active && x->reset_end[p] > now) ? x->reset_end[p] - now : 0;
        hv_sbuf_u8(b, active);
        hv_sbuf_u64(b, rem);
    }
    for (int i = 0; i < HV_XHCI_INTRS; i++) {
        const struct HvXhciIntr *it = &x->intr[i];
        uint32_t hcount = it->htail - it->hhead;
        if (hcount > HV_XHCI_HELD) {
            b->err = 1;
            pthread_mutex_unlock(&x->mu);
            return -1;
        }
        hv_sbuf_u32(b, it->iman);
        hv_sbuf_u32(b, it->imod);
        hv_sbuf_u32(b, it->erstsz);
        hv_sbuf_u64(b, it->erstba);
        hv_sbuf_u64(b, it->erdp);
        hv_sbuf_u64(b, it->seg_base);
        hv_sbuf_u32(b, it->seg_size);
        hv_sbuf_u32(b, it->seg_index);
        hv_sbuf_u32(b, it->index);
        hv_sbuf_i32(b, it->pcs);
        hv_sbuf_u32(b, hcount);
        for (uint32_t j = 0; j < hcount; j++) {
            uint32_t slot = (it->hhead + j) % HV_XHCI_HELD;
            for (int k = 0; k < 4; k++) hv_sbuf_u32(b, it->held[slot][k]);
        }
    }
    for (int s = 0; s <= HV_XHCI_SLOTS; s++) hv_sbuf_i32(b, x->slot_used[s]);
    for (int s = 0; s <= HV_XHCI_SLOTS; s++) hv_sbuf_i32(b, x->slot_dev[s]);
    for (int i = 0; i < HV_XHCI_DEVS; i++) {
        const struct HvXhciDev *d = &x->dev[i];
        uint32_t rcount = d->rtail - d->rhead;
        if (rcount > HV_XHCI_REPORTS) {
            b->err = 1;
            pthread_mutex_unlock(&x->mu);
            return -1;
        }
        hv_sbuf_i32(b, d->slot);
        for (int e = 0; e < HV_XHCI_EPS; e++) {
            hv_sbuf_u64(b, d->ep[e].dequeue);
            hv_sbuf_i32(b, d->ep[e].ccs);
        }
        for (int e = 0; e < HV_XHCI_EPS; e++) hv_sbuf_i32(b, d->ep_running[e]);
        hv_sbuf_i32(b, d->configured);
        hv_sbuf_u32(b, rcount);
        for (uint32_t j = 0; j < rcount; j++) {
            uint32_t slot = (d->rhead + j) % HV_XHCI_REPORTS;
            hv_sbuf_bytes(b, d->reports[slot], HV_XHCI_REPORT_MAX);
        }
        hv_sbuf_i32(b, d->tail_moves);
        hv_sbuf_bytes(b, d->state, HV_XHCI_REPORT_MAX);
    }
    hv_sbuf_u16(b, x->touch_w_mm);
    hv_sbuf_u16(b, x->touch_h_mm);
    hv_sbuf_u64(b, x->delivered);
    int err = b->err;
    pthread_mutex_unlock(&x->mu);
    return err ? -1 : 0;
}

int hv_xhci_load(HvXhci *x, HvStateReader *r, int dry_run) {
    if (!x || !r) return -1;
    size_t pci_pos = r->pos;
    if (hv_pci_dev_load(&x->pci, r, 1) != 0) return -1;

    uint32_t usbcmd = hv_sread_u32(r);
    uint32_t usbsts = hv_sread_u32(r);
    uint32_t dnctrl = hv_sread_u32(r);
    uint32_t config = hv_sread_u32(r);
    uint64_t dcbaap = hv_sread_u64(r);
    uint64_t cmd_deq = hv_sread_u64(r);
    int32_t cmd_ccs = hv_sread_i32(r);
    int32_t cmd_running = hv_sread_i32(r);

    if (r->err || (cmd_ccs != 0 && cmd_ccs != 1) || (cmd_running != 0 && cmd_running != 1)) {
        r->err = 1;
        return -1;
    }

    uint32_t portsc[HV_XHCI_PORTS];
    uint8_t port_active[HV_XHCI_PORTS];
    uint64_t port_rem[HV_XHCI_PORTS];
    for (int p = 0; p < HV_XHCI_PORTS; p++) portsc[p] = hv_sread_u32(r);
    for (int p = 0; p < HV_XHCI_PORTS; p++) {
        port_active[p] = hv_sread_u8(r);
        port_rem[p] = hv_sread_u64(r);
        if (r->err || port_active[p] > 1) {
            r->err = 1;
            return -1;
        }
    }

    struct {
        uint32_t iman, imod, erstsz;
        uint64_t erstba, erdp, seg_base;
        uint32_t seg_size, seg_index, index;
        int32_t pcs;
        uint32_t hcount;
        size_t held_pos;
    } intr_meta[HV_XHCI_INTRS];
    for (int i = 0; i < HV_XHCI_INTRS; i++) {
        intr_meta[i].iman = hv_sread_u32(r);
        intr_meta[i].imod = hv_sread_u32(r);
        intr_meta[i].erstsz = hv_sread_u32(r);
        intr_meta[i].erstba = hv_sread_u64(r);
        intr_meta[i].erdp = hv_sread_u64(r);
        intr_meta[i].seg_base = hv_sread_u64(r);
        intr_meta[i].seg_size = hv_sread_u32(r);
        intr_meta[i].seg_index = hv_sread_u32(r);
        intr_meta[i].index = hv_sread_u32(r);
        intr_meta[i].pcs = hv_sread_i32(r);
        intr_meta[i].hcount = hv_sread_u32(r);
        if (r->err || (intr_meta[i].pcs != 0 && intr_meta[i].pcs != 1) ||
            (intr_meta[i].seg_size > 0 && intr_meta[i].index >= intr_meta[i].seg_size) ||
            intr_meta[i].hcount > HV_XHCI_HELD) {
            r->err = 1;
            return -1;
        }
        intr_meta[i].held_pos = r->pos;
        if (hv_sread_bytes(r, NULL, (size_t)intr_meta[i].hcount * 16u) != 0) return -1;
    }

    int32_t slot_used[HV_XHCI_SLOTS + 1];
    int32_t slot_dev_id[HV_XHCI_SLOTS + 1];
    for (int s = 0; s <= HV_XHCI_SLOTS; s++) {
        slot_used[s] = hv_sread_i32(r);
        if (r->err || (slot_used[s] != 0 && slot_used[s] != 1)) {
            r->err = 1;
            return -1;
        }
    }
    for (int s = 0; s <= HV_XHCI_SLOTS; s++) {
        slot_dev_id[s] = hv_sread_i32(r);
        if (r->err || slot_dev_id[s] < 0 || slot_dev_id[s] > HV_XHCI_DEVS) {
            r->err = 1;
            return -1;
        }
    }

    struct {
        int32_t slot;
        uint64_t ep_deq[HV_XHCI_EPS];
        int32_t ep_ccs[HV_XHCI_EPS];
        int32_t ep_running[HV_XHCI_EPS];
        int32_t configured;
        uint32_t rcount;
        size_t rep_pos;
        int32_t tail_moves;
        uint8_t state[HV_XHCI_REPORT_MAX];
    } dev_meta[HV_XHCI_DEVS];
    for (int i = 0; i < HV_XHCI_DEVS; i++) {
        dev_meta[i].slot = hv_sread_i32(r);
        if (r->err || dev_meta[i].slot < 0 || dev_meta[i].slot > HV_XHCI_SLOTS) {
            r->err = 1;
            return -1;
        }
        for (int e = 0; e < HV_XHCI_EPS; e++) {
            dev_meta[i].ep_deq[e] = hv_sread_u64(r);
            dev_meta[i].ep_ccs[e] = hv_sread_i32(r);
        }
        for (int e = 0; e < HV_XHCI_EPS; e++) dev_meta[i].ep_running[e] = hv_sread_i32(r);
        dev_meta[i].configured = hv_sread_i32(r);
        dev_meta[i].rcount = hv_sread_u32(r);
        if (r->err || dev_meta[i].rcount > HV_XHCI_REPORTS) {
            r->err = 1;
            return -1;
        }
        dev_meta[i].rep_pos = r->pos;
        if (hv_sread_bytes(r, NULL, (size_t)dev_meta[i].rcount * HV_XHCI_REPORT_MAX) != 0) return -1;
        dev_meta[i].tail_moves = hv_sread_i32(r);
        if (hv_sread_bytes(r, dev_meta[i].state, HV_XHCI_REPORT_MAX) != 0) return -1;
    }

    uint16_t touch_w_mm = hv_sread_u16(r);
    uint16_t touch_h_mm = hv_sread_u16(r);
    uint64_t delivered = hv_sread_u64(r);
    if (r->err) return -1;
    if (dry_run) return 0;

    pthread_mutex_lock(&x->mu);
    HvStateReader pr = *r;
    pr.pos = pci_pos;
    if (hv_pci_dev_load(&x->pci, &pr, 0) != 0) {
        pthread_mutex_unlock(&x->mu);
        return -1;
    }
    x->usbcmd = usbcmd;
    x->usbsts = usbsts;
    x->dnctrl = dnctrl;
    x->config = config;
    x->dcbaap = dcbaap;
    x->cmd.dequeue = cmd_deq;
    x->cmd.ccs = cmd_ccs;
    x->cmd_running = cmd_running;
    uint64_t now2 = mach_absolute_time();
    for (int p = 0; p < HV_XHCI_PORTS; p++) {
        x->portsc[p] = portsc[p];
        if (!port_active[p]) x->reset_end[p] = 0;
        else if (!port_rem[p]) x->reset_end[p] = 1;
        else x->reset_end[p] = port_rem[p] > UINT64_MAX - now2 ? UINT64_MAX : now2 + port_rem[p];
    }
    for (int i = 0; i < HV_XHCI_INTRS; i++) {
        struct HvXhciIntr *it = &x->intr[i];
        it->iman = intr_meta[i].iman;
        it->imod = intr_meta[i].imod;
        it->erstsz = intr_meta[i].erstsz;
        it->erstba = intr_meta[i].erstba;
        it->erdp = intr_meta[i].erdp;
        it->seg_base = intr_meta[i].seg_base;
        it->seg_size = intr_meta[i].seg_size;
        it->seg_index = intr_meta[i].seg_index;
        it->index = intr_meta[i].index;
        it->pcs = intr_meta[i].pcs;
        memset(it->held, 0, sizeof it->held);
        HvStateReader hr = *r;
        hr.pos = intr_meta[i].held_pos;
        for (uint32_t j = 0; j < intr_meta[i].hcount; j++) {
            for (int k = 0; k < 4; k++) it->held[j][k] = hv_sread_u32(&hr);
        }
        it->hhead = 0;
        it->htail = intr_meta[i].hcount;
    }
    for (int s = 0; s <= HV_XHCI_SLOTS; s++) {
        x->slot_used[s] = slot_used[s];
        x->slot_dev[s] = slot_dev_id[s];
    }
    for (int i = 0; i < HV_XHCI_DEVS; i++) {
        struct HvXhciDev *d = &x->dev[i];
        d->slot = dev_meta[i].slot;
        for (int e = 0; e < HV_XHCI_EPS; e++) {
            d->ep[e].dequeue = dev_meta[i].ep_deq[e];
            d->ep[e].ccs = dev_meta[i].ep_ccs[e];
            d->ep_running[e] = dev_meta[i].ep_running[e];
        }
        d->configured = dev_meta[i].configured;
        memset(d->reports, 0, sizeof d->reports);
        HvStateReader rr = *r;
        rr.pos = dev_meta[i].rep_pos;
        for (uint32_t j = 0; j < dev_meta[i].rcount; j++) {
            hv_sread_bytes(&rr, d->reports[j], HV_XHCI_REPORT_MAX);
        }
        d->rhead = 0;
        d->rtail = dev_meta[i].rcount;
        d->tail_moves = dev_meta[i].tail_moves;
        memcpy(d->state, dev_meta[i].state, HV_XHCI_REPORT_MAX);
    }
    x->touch_w_mm = touch_w_mm;
    x->touch_h_mm = touch_h_mm;
    x->delivered = delivered;
    pthread_mutex_unlock(&x->mu);
    return 0;
}
