#ifndef HENGEVM_XHCI_H
#define HENGEVM_XHCI_H

#include <pthread.h>

#include "pcie.h"
#include "state_io.h"

/* An xHCI USB host controller (xHCI 1.0, 32-byte contexts, INTx) with a USB HID
   boot keyboard on port 1: what Virtualization.framework gives a macOS guest as its
   "Virtual USB Keyboard", and so the keyboard path macOS takes; on port 2 an
   absolute pointing device (a "tablet", as QEMU's usb-tablet), which puts the pointer
   where a finger touches; and on port 3 a USB HID 10-point multi-touch digitizer
   (Usage Page 0x0D / Usage 0x04 Touch Screen) for native direct multi-touch.
   Input changes come from the host UI on any thread (hv_xhci_key, hv_xhci_tablet,
   hv_xhci_touch); the CPU thread delivers them (hv_xhci_poll). */
#define HV_XHCI_SLOTS 8
#define HV_XHCI_PORTS 3
#define HV_XHCI_DEVS 3 /* 0 keyboard (port 1), 1 tablet (port 2), 2 multi-touch digitizer (port 3) */
#define HV_XHCI_INTRS 4
#define HV_XHCI_EPS 32 /* device context index 1..31 */
#define HV_XHCI_REPORTS 1024
#define HV_XHCI_REPORT_MAX 64
#define HV_XHCI_TOUCH_MAX 10
#define HV_XHCI_HELD 1024 /* events that wait for room in a full event ring */

typedef struct HvTouchPoint {
    uint8_t id;
    uint8_t state; /* bit 0: tip switch, bit 1: in range, bit 2: confidence */
    uint16_t x;    /* 0..32767 */
    uint16_t y;    /* 0..32767 */
} HvTouchPoint;

typedef struct HvXhciRing {
    uint64_t dequeue; /* guest PA of the next TRB */
    int ccs;          /* consumer cycle state */
} HvXhciRing;

typedef struct HvXhci {
    HvPciDev pci;
    HvMachine *m;
    /* operational */
    uint32_t usbcmd, usbsts, dnctrl, config;
    uint64_t dcbaap;
    HvXhciRing cmd;
    int cmd_running;
    uint32_t portsc[HV_XHCI_PORTS];
    uint64_t reset_end[HV_XHCI_PORTS]; /* when a port's reset is over (24 MHz ticks), or 0 */
    /* interrupters and their event rings (macOS's driver wants at least three) */
    struct HvXhciIntr {
        uint32_t iman, imod, erstsz;
        uint64_t erstba, erdp;
        uint64_t seg_base;  /* current event ring segment */
        uint32_t seg_size, seg_index, index;
        int pcs;
        uint32_t held[HV_XHCI_HELD][4]; /* TRBs without their cycle bit, oldest at hhead */
        uint32_t hhead, htail;
    } intr[HV_XHCI_INTRS];
    int slot_used[HV_XHCI_SLOTS + 1];
    int slot_dev[HV_XHCI_SLOTS + 1]; /* 1 + the device a slot was addressed for, or 0 */
    struct HvXhciDev {
        int slot;          /* slot it was addressed in, or 0 */
        HvXhciRing ep[HV_XHCI_EPS];
        int ep_running[HV_XHCI_EPS];
        int configured;
        /* reports waiting for an IN transfer (up to HV_XHCI_REPORT_MAX bytes) */
        uint8_t reports[HV_XHCI_REPORTS][HV_XHCI_REPORT_MAX];
        uint32_t rhead, rtail;
        int tail_moves;    /* the newest waiting report only moves the pointer/touch: a newer move replaces it */
        uint8_t state[HV_XHCI_REPORT_MAX]; /* the current report state */
    } dev[HV_XHCI_DEVS];
    uint16_t touch_w_mm, touch_h_mm;
    pthread_mutex_t mu;
    uint64_t delivered;
} HvXhci;

HvXhci *hv_xhci_create(HvMachine *m, HvPcie *bus);
/* Any thread: a key went down or up (HID usage page 7 usage, e.g. 4 = A; 0xe0-0xe7 are modifiers). */
void hv_xhci_key(HvXhci *x, uint8_t usage, int down);
/* The same, by Linux input key code (what the host UI produces). */
void hv_xhci_key_linux(HvXhci *x, uint16_t code, int down);
/* Any thread: the tablet's pointer at (x, y), 0..32767 across the screen, with buttons (bit 0 left,
   1 right, 2 middle); wheel and pan in steps (up, right positive). */
void hv_xhci_tablet(HvXhci *x, uint16_t ax, uint16_t ay, uint8_t buttons, int8_t wheel, int8_t pan);
/* Any thread: a multi-touch digitizer frame with count (0..HV_XHCI_TOUCH_MAX) contacts and
   monotonic scan_time in 100 us ticks. */
void hv_xhci_touch(HvXhci *x, const HvTouchPoint *pts, int count, uint16_t scan_time);
/* Set physical screen dimensions (in mm) advertised in the HID multi-touch report descriptor. */
void hv_xhci_set_touch_size_mm(HvXhci *x, uint16_t w_mm, uint16_t h_mm);
/* CPU thread: hand waiting reports to the guest. */
void hv_xhci_poll(HvXhci *x);
/* Snapshot save/load (returns 0 on success, -1 on error). */
int hv_xhci_save(HvXhci *x, HvStateBuf *b);
int hv_xhci_load(HvXhci *x, HvStateReader *r, int dry_run);

#endif
