/* The guest driver's view of the graphics device, worked out from its symbols
   and from tracing ParavirtualizedGraphics.framework (HV_PVG_TRACE=2):

   gfx registers
     +1000 enable, +1004 FIFO buffer size, +1010 ring offset in it (0x4000),
     +1030 FIFO buffer page (<< 14), +101c root page (<< 14)
     +1008 root ring write pointer (doorbell), +100c read pointer
     +1020 channel doorbell (the value is the channel)
     +1018 stamps-updated bits (1 << channel), +1014 display bits, +102c faults
     +1034 protocol version (the driver offers one, the device answers),
     +122c number of displays

   FIFO buffer: a control area where stamp[channel] is at +4 * channel, then
   the root ring. Root page: channel records at 0x400 + 0x14 * (channel - 1)
   of {write, read, -1, id, page table page}; the table lists the ring's 16 KB
   pages as 32-bit page numbers, zero after the last.

   Every command, on every ring, starts {op, length, stamp}. It is complete
   when the device has stored its stamp and moved the read pointer.

   Display: channel 4 op 1 names a shared state page the device fills in
   (modes, seq at +200, ack pending at +fa9, state at +fc0); the guest reads
   +100 once it has set its mask at +104, acks with op 2. Swaps are op 8:
   {port, 0, u64 mapping id, u64 gamma offset, u64 gamma length, count, sum},
   and the device counts them at +f98 with the mapping id at +fb0.

   A command with bit 16 of its op set first carries a barrier: {channel, stamp}.

   iosurface mapper: +1028 queue count, +1030 enable, +1000 ring, +1010
   descriptor table, +1008 size, +1018 submitted index, +1020 completed index.
   Ring entries are {op (1 map, 2 unmap, 3 test), mapping id, result, 0}. */

#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>
#include <os/lock.h>
#include <stdatomic.h>
#include "pvg_lite.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/machine.h"
#ifdef __ANDROID__
#include "android_host.h" /* HV_PVG_CAPTURE */
#endif

#define MAX_CHANNELS 16

struct HvPvgLite {
    HvMachine *m;
    HvGic *gic;
    pthread_mutex_t mu; /* serializes gfx/iosurface MMIO and polls without holding m->dev_mu */
    int gfx_irq, iosfc_irq;
    int log;
    uint32_t regs[0x1000 / 4]; /* +1000.. */
    uint64_t io_regs[0x40 / 8];
    uint32_t root_rp, status, disp_status, chan_pending;
    int root_pending, iosfc_pending;
    uint64_t display_pa;
    uint32_t display_seq;
    os_unfair_lock display_lock;
    uint64_t swaps;
    /* The last stamp handed to the worker per channel, and who is being drained. */
    uint32_t submitted[MAX_CHANNELS];
    uint32_t draining;
    uint32_t barrier_waits[MAX_CHANNELS];
    uint64_t barriers, barrier_drains, barrier_retries, barrier_timeouts;
    CFTypeRef layer; /* retained until replaced; layer_lock serializes lazy replay handoff */
    os_unfair_lock layer_lock;
    int layer_set; /* an explicit NULL also overrides the renderer's Mac test layer */
    uint32_t task_root[512]; /* page of each task's root, by the id in commands */
    uint64_t task_objects[512], task_placement[512]; /* task offsets of its object lists */
#ifdef __ANDROID__
    uint32_t task_objects_len[512]; /* what op 0x44 says of each list's length (android/host/pvg_capture.c) */
#endif
    uint8_t obj_seen[512][8192];
    int tally;
    uint64_t counts[6][256];
    uint64_t execs, bad;
    double last_tally;
    _Atomic(HvPvgMetal *) metal; /* release-published after the cached layer is applied */
    int metal_tried;
    int desc_kind; /* how the guest lays out surface descriptors (DESC_*), told from the first ones mapped */
    uint32_t stamps_pending; /* channels Metal finished, for the next poll */
};

/* What the guest's GetDeviceInfo asks for: key, value pairs, as the framework
   answers on an Apple GPU. */
static const uint32_t device_info[][2] = {
    {0x01, 4},      {0x02, 0},     {0x03, 0x400},  {0x04, 0x400},  {0x05, 0x400},  {0x06, 0x8000}, {0x07, 1},
    {0x08, 1},      {0x09, 1},     {0x0a, 8},      {0x0b, 0x1ff},  {0x0c, 1},      {0x0d, 0x10},   {0x0e, 1},
    {0x0f, 0x100},  {0x10, 1},     {0x11, 1},      {0x12, 0x20007}, {0x13, 1},     {0x14, 2},      {0x15, 1},
    {0x16, 2},      {0x17, 1},     {0x18, 1},      {0x19, 1},      {0x1a, 1},      {0x1b, 1},      {0x1c, 7},
    {0x21, 0xfff},  {0x24, 0xffffffff}, {0x1d, 0x400}, {0x1e, 0x1f}, {0x1f, 0x10000}, {0x20, 0x10}, {0x22, 5},
    {0x29, 7},      {0x23, 0x800}, {0x25, 0x3f1},  {0x28, 0x10},
};

static uint32_t *guest32(HvPvgLite *p, uint64_t pa) { return hv_phys_ptr(p->m, pa, 4); }

static uint32_t reg(HvPvgLite *p, uint32_t off) { return p->regs[(off - 0x1000) / 4]; }

/* Op 0x33 (macOS 13; later systems: 0x44), {task, page, count}: the task offset of its object list, in 16 KB
   pages. The entries are the same. */
static void old_object_list(HvPvgLite *p, uint32_t task, uint32_t page) {
    if (p->log) fprintf(stderr, "hengevm: pvg-lite: object list of task %u at page %x\n", task, page);
    if (task < 512) __atomic_store_n(&p->task_objects[task], (uint64_t)page << 14, __ATOMIC_RELEASE);
}

static void do_root(HvPvgLite *p) {
    uint64_t buf = (uint64_t)reg(p, 0x1030) << 14;
    uint32_t off = reg(p, 0x1010), size = reg(p, 0x1004), wp = reg(p, 0x1008);
    if (!buf || size <= off) return;
    uint32_t ring = size - off;
    while (p->root_rp != wp) {
        uint32_t at = p->root_rp % ring, hdr[3];
        for (int i = 0; i < 3; i++) {
            uint32_t *w = guest32(p, buf + off + (at + 4u * i) % ring);
            hdr[i] = w ? *w : 0;
        }
        if (hdr[1] < 12 || hdr[1] > ring) {
            fprintf(stderr, "hengevm: pvg-lite: bad root command %x length %x\n", hdr[0], hdr[1]);
            p->root_rp = wp;
            break;
        }
        if (p->log) fprintf(stderr, "hengevm: pvg-lite: root op %x len %x stamp %x\n", hdr[0], hdr[1], hdr[2]);
        if ((hdr[0] & 0xffff) == 0x38 && hdr[1] >= 28) {
            uint32_t *id = guest32(p, buf + off + (at + 12) % ring), *page = guest32(p, buf + off + (at + 24) % ring);
            if (id && page && *id >> 1 < 512) __atomic_store_n(&p->task_root[*id >> 1], *page, __ATOMIC_RELEASE);
        }
        if ((hdr[0] & 0xffff) == 0x33 && hdr[1] >= 24) {
            uint32_t *id = guest32(p, buf + off + (at + 12) % ring), *page = guest32(p, buf + off + (at + 16) % ring);
            if (id && page) old_object_list(p, *id, *page);
        }
        if ((hdr[0] & 0xffff) == 0x3a && hdr[1] >= 24) {
            uint32_t *count = guest32(p, buf + off + (at + 12) % ring), *page = guest32(p, buf + off + (at + 20) % ring);
            uint32_t *dst = page ? hv_phys_ptr(p->m, (uint64_t)*page << 14, sizeof device_info) : NULL;
            if (dst && count) {
                uint32_t n = sizeof device_info / sizeof device_info[0];
                memcpy(dst, device_info, sizeof device_info);
                if (p->log) fprintf(stderr, "hengevm: pvg-lite: device info: %u keys (asked %u)\n", n, *count);
            }
        }
        p->root_rp += hdr[1];
        uint32_t *stamp = guest32(p, buf);
        if (stamp) __atomic_store_n(stamp, hdr[2], __ATOMIC_RELEASE);
    }
}

/* Reads a command's bytes out of a ring made of scattered pages. */
static void ring_read(HvPvgLite *p, const uint32_t *table, uint32_t size, uint32_t at, void *to, uint32_t n) {
    uint8_t *d = to;
    while (n) {
        uint32_t o = at % size, c = 0x4000 - (o & 0x3fff);
        if (c > n) c = n;
        uint8_t *q = hv_phys_ptr(p->m, ((uint64_t)table[o >> 14] << 14) + (o & 0x3fff), c);
        if (q) memcpy(d, q, c);
        else memset(d, 0, c);
        d += c, at += c, n -= c;
    }
}

/* The one mode the display offers. macOS takes the size it is given at boot. */
static uint32_t display_w = 1920, display_h = 1080;
/* The panel's real size, when known: macOS works out the pixel density from it and
   picks HiDPI (2x) for a Retina-dense panel, as on a real Mac. 0 = the old 400 mm. */
static uint32_t display_mm_w, display_mm_h;

void hv_pvg_lite_set_size_mm(uint32_t width_mm, uint32_t height_mm) {
    display_mm_w = width_mm;
    display_mm_h = height_mm;
}

void hv_pvg_lite_set_mode(uint32_t width, uint32_t height) {
    display_w = width;
    display_h = height;
}

static uint32_t display_refresh_hz(void) {
    const char *hz = getenv("HV_HZ");
    return hz && atoi(hz) > 0 ? (uint32_t)atoi(hz) : 60;
}

static void display_write_mode(uint8_t *d, uint32_t w, uint32_t h, uint32_t mm_w, uint32_t mm_h) {
#define PUT32(off, v) (*(uint32_t *)(d + (off)) = (uint32_t)(v))
#define PUTF(off, v) (*(float *)(d + (off)) = (v))
    uint32_t width_mm = 400, height_mm = w ? 400 * h / w : 225; /* the same pixel density at any shape */
    if (mm_w && mm_h) width_mm = mm_w, height_mm = mm_h;
    PUT32(0x14, height_mm << 16 | width_mm);
    PUTF(0x24, (float)width_mm);
    PUTF(0x28, (float)height_mm);
    PUT32(0x208, 1); /* one mode: */
    PUT32(0x210, h << 16 | w);
    PUT32(0x214, display_refresh_hz() << 16);
#undef PUT32
#undef PUTF
}

static void display_set_page(HvPvgLite *p, uint64_t pa) {
    uint8_t *d = hv_phys_ptr(p->m, pa, 0x4000);
    if (!d) return;
    os_unfair_lock_lock(&p->display_lock);
#define PUT32(off, v) (*(uint32_t *)(d + (off)) = (uint32_t)(v))
#define PUTF(off, v) (*(float *)(d + (off)) = (v))
    PUT32(0x00, 1);
    PUT32(0x18, 0x01000100);
    PUT32(0x1c, 0x400);
    PUT32(0x20, 3);
    display_write_mode(d, display_w, display_h, display_mm_w, display_mm_h);
    PUTF(0xa10, 1.0f); /* identity colour matrix */
    PUTF(0xa24, 1.0f);
    PUTF(0xa38, 1.0f);
    d[0xa73] = 1;
    /* The display's UUID as text (read by the driver of macOS 27.2, not by 15.6's). Without it the driver makes up a random one
       at every start, and ColorSync keeps a profile and a record of every display it has ever seen: with 130 of them each
       request for the display's profile took 120 ms, 5 % of a CPU at idle and 14 % of all CPU time while apps open.
       (+0x60 = 1 leaves the UUID out altogether, and 27.2 then shows nothing.) */
    memcpy(d + 0xa74, "48414D41-4348-4920-8000-000000000001", 37);
    p->display_seq = 1;
    __atomic_store_n((uint32_t *)(d + 0x200), p->display_seq, __ATOMIC_RELEASE); /* mode list seq, which the guest acks */
    d[0xfa9] = 1;    /* ack pending */
    PUT32(0xfc0, 1); /* state: told the guest, waiting for the ack */
    __atomic_store_n((uint32_t *)(d + 0x100), 4, __ATOMIC_RELEASE); /* mode change: read when the guest sets its mask */
    __atomic_store_n(&p->display_pa, pa, __ATOMIC_RELEASE); /* after the page is filled in: the display thread reads it */
#undef PUT32
#undef PUTF
    os_unfair_lock_unlock(&p->display_lock);
}

void hv_pvg_lite_resize(HvPvgLite *p, uint32_t width, uint32_t height, uint32_t width_mm, uint32_t height_mm) {
    width &= ~63u; /* rows a multiple of 64 texels: Turnip's linear images take the screens in place */
    height &= ~7u;
    if (width < 320) width = 320;
    if (height < 240) height = 240;
    if (width > 4096) width = 4096;
    if (height > 4096) height = 4096;
    display_w = width;
    display_h = height;
    display_mm_w = width_mm;
    display_mm_h = height_mm;
    if (!p) return;
    os_unfair_lock_lock(&p->display_lock);
    uint64_t pa = __atomic_load_n(&p->display_pa, __ATOMIC_ACQUIRE);
    uint8_t *d = pa ? hv_phys_ptr(p->m, pa, 0x4000) : NULL;
    if (d) {
        display_write_mode(d, width, height, width_mm, height_mm);
        uint32_t seq = ++p->display_seq;
        if (seq == 0) seq = ++p->display_seq;
        __atomic_store_n((uint32_t *)(d + 0x200), seq, __ATOMIC_RELEASE);
        d[0xfa9] = 1;
        __atomic_store_n((uint32_t *)(d + 0xfc0), 1u, __ATOMIC_RELEASE);
        __atomic_fetch_or((uint32_t *)(d + 0x100), 4u, __ATOMIC_RELEASE); /* DISPLAY_ONLINE_EVENT_MASK */
        __atomic_fetch_or(&p->disp_status, 1u, __ATOMIC_ACQ_REL); /* display 0 */
        os_unfair_lock_unlock(&p->display_lock);
        hv_gicv3_pend(p->gic, p->gfx_irq);
        if (p->m->ncpus == 1) hv_machine_wake(p->m);
        fprintf(stderr, "hengevm: pvg-lite: resize %ux%u (%ux%u mm) seq=%u\n", width, height, width_mm, height_mm, seq);
        return;
    }
    os_unfair_lock_unlock(&p->display_lock);
}

static void display_ack(HvPvgLite *p, uint32_t seq) {
    uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (!d) return;
    os_unfair_lock_lock(&p->display_lock); /* against hv_pvg_lite_resize on the app's thread */
    *(uint32_t *)(d + 0xfbc) = seq;
    if (!seq || (int32_t)(seq - p->display_seq) >= 0) { /* not of the mode before the one a resize has just announced */
        d[0xfa9] = 0;
        *(uint32_t *)(d + 0xfc0) = 2;
    }
    os_unfair_lock_unlock(&p->display_lock);
}

static int task_read(HvPvgLite *p, uint32_t task, uint64_t off, void *to, uint32_t n);
static void display_swap(HvPvgLite *p, uint64_t mapping, const uint32_t *args) {
    uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (!d) return;
    memcpy(d + 0xf80, args + 4, 16); /* gamma table offset, length */
    memcpy(d + 0xf90, args + 8, 8);  /* gamma entries, sum */
    {   /* m4 fork: say what the gamma table is whenever it changes (colour is washed out without it) */
        static uint32_t last[6];
        if (p->log && memcmp(last, args + 4, sizeof last)) {
            memcpy(last, args + 4, sizeof last);
            uint64_t off = (uint64_t)args[5] << 32 | args[4], len = (uint64_t)args[7] << 32 | args[6];
            fprintf(stderr, "hvgamma: swap %llu port %u w1 %#x off %#llx len %#llx count %u sum %#x\n",
                    (unsigned long long)p->swaps, args[0], args[1], (unsigned long long)off, (unsigned long long)len, args[8], args[9]);
            fprintf(stderr, "hvgamma: args");
            for (int i = 0; i < 10; i++) fprintf(stderr, " %08x", args[i]);
            fprintf(stderr, "\n");
            const uint8_t *g = off ? hv_phys_ptr(p->m, off, 64) : NULL;
            if (g) {
                fprintf(stderr, "hvgamma: phys@off");
                for (int i = 0; i < 64; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", g[i]);
                fprintf(stderr, "\n");
            }
            if (off && off + 64 <= 0x4000) {
                fprintf(stderr, "hvgamma: page@off");
                for (int i = 0; i < 64; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", d[off + i]);
                fprintf(stderr, "\n");
            }
            for (uint32_t t = 0, shown = 0; off && t < 512 && shown < 8; t++) {
                uint8_t g[96];
                if (task_read(p, t, off, g, sizeof g) != 0) continue;
                shown++;
                fprintf(stderr, "hvgamma: task %u@off", t);
                for (int i = 0; i < 96; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", g[i]);
                fprintf(stderr, "\n");
                uint8_t mid[48]; /* the middle and end of the table too, whatever its layout */
                if (task_read(p, t, off + 0x600, mid, sizeof mid) == 0) {
                    fprintf(stderr, "hvgamma: task %u@off+600", t);
                    for (int i = 0; i < 48; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", mid[i]);
                    fprintf(stderr, "\n");
                }
                if (task_read(p, t, off + 0xbf0, mid, sizeof mid) == 0) {
                    fprintf(stderr, "hvgamma: task %u@off+bf0", t);
                    for (int i = 0; i < 48; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", mid[i]);
                    fprintf(stderr, "\n");
                }
            }
            fprintf(stderr, "hvgamma: state a00..a80");
            for (int i = 0xa00; i < 0xa80; i += 4) fprintf(stderr, " %08x", *(uint32_t *)(d + i));
            fprintf(stderr, "\n");
        }
    }
    p->swaps++;
    *(uint32_t *)(d + 0xf98) = (uint32_t)p->swaps;
    *(uint32_t *)(d + 0xfb0) = (uint32_t)mapping;
    __atomic_fetch_or((uint32_t *)(d + 0x100), 2, __ATOMIC_RELEASE);
    if (p->log) fprintf(stderr, "hengevm: pvg-lite: swap %llu: mapping %llu\n", (unsigned long long)p->swaps, (unsigned long long)mapping);
}

/* Task memory: the root page holds {table page, depth}; each level has 4096
   32-bit page numbers, so one level maps 64 MB. Returns a host pointer valid
   to the end of the guest's 16 KB page. */
static uint8_t *task_ptr(HvPvgLite *p, uint32_t task, uint64_t off, uint32_t *avail) {
    uint32_t troot = task < 512 ? __atomic_load_n(&p->task_root[task], __ATOMIC_ACQUIRE) : 0;
    if (!troot) return NULL;
    uint32_t *root = hv_phys_ptr(p->m, (uint64_t)troot << 14, 0x4000);
    if (!root) return NULL;
    uint32_t page = root[0], depth = root[1];
    if (depth < 1 || depth > 3) return NULL;
    uint64_t vpn = off >> 14;
    for (int level = (int)depth - 1; level >= 0; level--) {
        uint32_t *t = page ? hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000) : NULL;
        if (!t) return NULL;
        page = t[(vpn >> (12 * level)) & 0xfff] & 0x7fffffff; /* bit 31 is a flag */
    }
    if (!page) return NULL;
    uint32_t in = (uint32_t)(off & 0x3fff);
    if (avail) *avail = 0x4000 - in;
    return hv_phys_ptr(p->m, ((uint64_t)page << 14) + in, 0x4000 - in);
}

static int task_read(HvPvgLite *p, uint32_t task, uint64_t off, void *to, uint32_t n) {
    uint8_t *d = to;
    while (n) {
        uint32_t avail = 0;
        uint8_t *q = task_ptr(p, task, off, &avail);
        if (!q) return -1;
        uint32_t c = n < avail ? n : avail;
        memcpy(d, q, c);
        d += c, off += c, n -= c;
    }
    return 0;
}

int hv_pvg_lite_task_read(HvPvgLite *p, uint32_t task, uint64_t offset, void *to, uint32_t length) {
    return task_read(p, task, offset, to, length);
}

uint32_t hv_pvg_lite_task_page(HvPvgLite *p, uint32_t task, uint64_t offset) {
    uint32_t troot = task < 512 ? __atomic_load_n(&p->task_root[task], __ATOMIC_ACQUIRE) : 0;
    if (!troot) return 0;
    uint32_t *root = hv_phys_ptr(p->m, (uint64_t)troot << 14, 0x4000);
    if (!root) return 0;
    uint32_t page = root[0], depth = root[1];
    if (depth < 1 || depth > 3) return 0;
    uint64_t vpn = offset >> 14;
    for (int level = (int)depth - 1; level >= 0; level--) {
        uint32_t *t = page ? hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000) : NULL;
        if (!t) return 0;
        page = t[(vpn >> (12 * level)) & 0xfff] & 0x7fffffff;
    }
    return page;
}

/* n pages' numbers from a task page on, 0 for those not mapped: a table at a time, for it is asked often. */
void hv_pvg_lite_task_pages(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, uint32_t *out) {
    memset(out, 0, n * 4);
    uint32_t troot = task < 512 ? __atomic_load_n(&p->task_root[task], __ATOMIC_ACQUIRE) : 0;
    if (!troot) return;
    uint32_t *root = hv_phys_ptr(p->m, (uint64_t)troot << 14, 0x4000);
    if (!root) return;
    uint32_t top = root[0], depth = root[1];
    if (depth < 1 || depth > 3) return;
    for (uint64_t i = 0; i < n;) {
        uint64_t vpn = first + i;
        uint32_t page = top;
        for (int level = (int)depth - 1; level >= 1 && page; level--) {
            uint32_t *t = hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000);
            page = t ? t[(vpn >> (12 * level)) & 0xfff] & 0x7fffffff : 0;
        }
        uint32_t *leaf = page ? hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000) : NULL;
        uint64_t in = vpn & 0xfff, run = 4096 - in;
        if (run > n - i) run = n - i;
        if (leaf)
            for (uint64_t k = 0; k < run; k++) out[i + k] = leaf[in + k] & 0x7fffffff;
        i += run;
    }
}

uint8_t *hv_pvg_lite_page(HvPvgLite *p, uint32_t guest_page) {
    return hv_phys_ptr(p->m, (uint64_t)guest_page << 14, 0x4000);
}

void *hv_pvg_lite_phys(HvPvgLite *p, uint64_t pa, uint64_t length) {
    return hv_phys_ptr(p->m, pa, length);
}

uint64_t hv_pvg_lite_task_objects(HvPvgLite *p, uint32_t task) {
    return task < 512 ? __atomic_load_n(&p->task_objects[task], __ATOMIC_ACQUIRE) : 0;
}

#ifdef __ANDROID__
uint32_t hv_pvg_lite_task_objects_len(HvPvgLite *p, uint32_t task) {
    return task < 512 ? p->task_objects_len[task] : 0;
}
#endif

/* A stamp Metal finished: the guest sees it and the next poll raises the interrupt. */
void hv_pvg_lite_complete(HvPvgLite *p, uint32_t ch, uint32_t stamp) {
    uint64_t buf = (uint64_t)reg(p, 0x1030) << 14;
    uint32_t *s = buf ? guest32(p, buf + 4 * ch) : NULL;
    if (s) __atomic_store_n(s, stamp, __ATOMIC_RELEASE);
    /* The interrupt now, from this thread: the GIC wakes the CPU it goes to. Left for
       CPU 0's next poll this could wait for its timer, up to 10 ms if it is idle, and
       the guest waits for this between the many batches of work in a frame. */
    __atomic_fetch_or(&p->status, 1u << ch, __ATOMIC_ACQ_REL);
    hv_gicv3_pend(p->gic, p->gfx_irq);
    if (p->m->ncpus == 1) hv_machine_wake(p->m);
}

void hv_pvg_lite_set_layer(HvPvgLite *p, void *layer) {
    if (!p) return;
    CFTypeRef retained = layer ? CFRetain(layer) : NULL;
    os_unfair_lock_lock(&p->layer_lock);
    CFTypeRef previous = p->layer;
    p->layer = retained;
    p->layer_set = 1;
    HvPvgMetal *metal = atomic_load_explicit(&p->metal, memory_order_acquire);
    if (metal) hv_pvg_metal_set_layer(metal, layer);
    os_unfair_lock_unlock(&p->layer_lock);
    if (previous) CFRelease(previous);
}

void hv_pvg_lite_barrier_stats(HvPvgLite *p, uint64_t out[4]) {
    out[0] = p->barriers, out[1] = p->barrier_drains, out[2] = p->barrier_retries, out[3] = p->barrier_timeouts;
}

uint64_t hv_pvg_lite_gpu_frames(HvPvgLite *p) {
    return p && p->metal ? hv_pvg_metal_gpu_frames(p->metal) : 0;
}

int hv_pvg_lite_snapshot(HvPvgLite *p, uint8_t *bgra, uint32_t width, uint32_t height) {
    return p && p->metal ? hv_pvg_metal_snapshot(p->metal, bgra, width, height) : -1;
}

int hv_pvg_lite_frame(HvPvgLite *p, const uint8_t **pixels, uint32_t *width, uint32_t *height) {
    return p && p->metal ? hv_pvg_metal_frame(p->metal, pixels, width, height) : -1;
}

static void tally_object(HvPvgLite *p, uint32_t task, uint32_t ref, const char *why) {
    if (task >= 512 || ref >= 8192 || !ref || p->obj_seen[task][ref]) return;
    p->obj_seen[task][ref] = 1;
    uint32_t e[3] = {0}, pl[6] = {0};
    if (task_read(p, task, p->task_objects[task] + ref * 12ull, e, 12)) return;
    task_read(p, task, p->task_placement[task] + ref * 24ull, pl, 24);
    uint64_t off = (uint64_t)e[2] << 32 | e[1];
    uint32_t d[36] = {0};
    int have = task_read(p, task, off, d, sizeof d) == 0;
    fprintf(stderr, "pvgobj %s task %u ref %u entry %08x %08x %08x placement %08x %08x %08x %08x %08x %08x data(%d)", why, task, ref, e[0], e[1], e[2], pl[0], pl[1], pl[2], pl[3], pl[4], pl[5], have);
    if (have) for (int i = 0; i < 36; i++) fprintf(stderr, " %08x", d[i]);
    fprintf(stderr, "\n");
}

/* HV_PVG_TALLY: which serialized commands the guest uses. Encoder types: 0
   render, 1 compute, 2 blit, 4 info. */
static void tally_buffer(HvPvgLite *p, uint32_t task, uint64_t off, uint64_t len) {
    uint32_t hdr[2];
    uint64_t at = off, end = off + len;
    if (task_read(p, task, at, hdr, 8)) {
        if (p->bad++ < 6) {
            uint32_t *root = task < 512 && p->task_root[task] ? hv_phys_ptr(p->m, (uint64_t)p->task_root[task] << 14, 0x4000) : NULL;
            uint32_t *t0 = root ? hv_phys_ptr(p->m, (uint64_t)root[0] << 14, 0x4000) : NULL;
            if (t0) {
                fprintf(stderr, "pvgtally top:");
                for (int i = 0; i < 8; i++) fprintf(stderr, " %x", t0[i]);
                uint32_t *t1 = t0[0] ? hv_phys_ptr(p->m, (uint64_t)(t0[0] & 0x7fffffff) << 14, 0x4000) : NULL;
                if (t1) {
                    fprintf(stderr, " leaf[%llx]:", (unsigned long long)(off >> 14));
                    for (int i = -2; i < 4; i++) fprintf(stderr, " %x", t1[(off >> 14) + i]);
                }
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "pvgtally read failed: task %u off %llx len %llx root page %x root %x %x %x %x %x %x\n", task, (unsigned long long)off, (unsigned long long)len,
                    task < 512 ? p->task_root[task] : 0, root ? root[0] : 0, root ? root[1] : 0, root ? root[2] : 0, root ? root[3] : 0, root ? root[4] : 0, root ? root[5] : 0);
        }
        return;
    }
    at += 8;
    uint32_t type = hdr[1] & 0xff, cont = (hdr[1] >> 8) & 0xff;
    if (type == 5) { /* protection options, then the real header */
        at += 8;
        if (task_read(p, task, at, hdr, 8)) { p->bad++; return; }
        at += 8;
        type = hdr[1] & 0xff, cont = (hdr[1] >> 8) & 0xff;
    }
    if (type > 5) { p->bad++; return; }
    uint64_t seg_end = at + hdr[0];
    if (seg_end > end) seg_end = end;
    if (type == 0 && !cont) { /* a render pass description comes first: {tag, size} records until tag 0xffffffff? */
        uint32_t r[2];
        if (task_read(p, task, at, r, 8)) { p->bad++; return; }
        p->counts[5][r[0] & 0xff]++; /* its first word, to learn its shape */
        static int shown;
        if (shown++ < 3) {
            uint32_t w[72] = {0};
            task_read(p, task, at, w, sizeof w);
            fprintf(stderr, "pvgpass");
            for (int i = 0; i < 72; i++) fprintf(stderr, " %08x", w[i]);
            fprintf(stderr, "\n");
        }
    }
    while (at + 8 <= seg_end) {
        uint32_t r[2];
        if (task_read(p, task, at, r, 8)) { p->bad++; return; }
        if (r[1] < 8 || at + r[1] > seg_end) { p->bad++; break; }
        if (r[0] < 256) p->counts[type][r[0]]++;
        if (type == 0) { /* the objects it names */
            uint32_t a[32] = {0}, c = r[1] - 8 > sizeof a ? sizeof a : r[1] - 8;
            task_read(p, task, at + 8, a, c);
            if (r[0] == 116) tally_object(p, task, a[0], "pipeline");
            if (r[0] == 114 || r[0] == 161) for (uint32_t i = 0; i < a[1] && i < 16; i++) tally_object(p, task, a[2 + i], "texture");
            if (r[0] == 112) for (uint32_t i = 0; i < a[1] && i < 16; i++) tally_object(p, task, a[2 + i], "sampler");
            if (r[0] == 125 || r[0] == 110 || r[0] == 157)
                for (uint32_t i = 0; i < a[1] && i < 6; i++) tally_object(p, task, *(uint32_t *)((uint8_t *)a + 8 + i * 12), "buffer");
            if (r[0] == 7) tally_object(p, task, a[1], "indexbuf");
        }
        at += r[1];
    }
}

static void tally_exec(HvPvgLite *p, const uint32_t *table, uint32_t size, uint32_t rd, uint32_t len, uint32_t skip) {
    uint32_t a[3];
    ring_read(p, table, size, rd + 12 + skip, a, 12);
    uint32_t task = a[0], resources = a[1], buffers = a[2];
    if (buffers > 64 || 12 + skip + 12 + resources * 8 + buffers * 16 > len) { p->bad++; return; }
    for (uint32_t i = 0; i < buffers; i++) {
        uint64_t b[2];
        ring_read(p, table, size, rd + 12 + skip + 12 + resources * 8 + i * 16, b, 16);
        tally_buffer(p, task, b[0], b[1]);
    }
    p->execs++;
    if (p->execs % 2000 == 0) {
        fprintf(stderr, "pvgtally execs %llu bad %llu\n", (unsigned long long)p->execs, (unsigned long long)p->bad);
        for (int t = 0; t < 6; t++)
            for (int i = 0; i < 256; i++)
                if (p->counts[t][i]) fprintf(stderr, "pvgtally %d %d %llu\n", t, i, (unsigned long long)p->counts[t][i]);
    }
}

/* Commands that do something even without a GPU to run them. */
static void channel_command(HvPvgLite *p, const uint32_t *table, uint32_t size, uint32_t rd, const uint32_t *hdr) {
    uint32_t op = hdr[0] & 0xffff, args[32], skip = (hdr[0] >> 16) * 8; /* the barriers come first */
    uint32_t n = hdr[1] > 12 + skip ? hdr[1] - 12 - skip : 0;
    if (n > sizeof args) n = sizeof args;
    if (op == 0x38) {
        ring_read(p, table, size, rd + 12 + skip, args, 16);
        if (args[0] >> 1 < 512) __atomic_store_n(&p->task_root[args[0] >> 1], args[3], __ATOMIC_RELEASE);
        return;
    }
    if (op == 0x33) {
        ring_read(p, table, size, rd + 12 + skip, args, 12);
        old_object_list(p, args[0], args[1]);
        return;
    }
    if (op == 0x44) {
        ring_read(p, table, size, rd + 12 + skip, args, 28);
        if (args[0] < 512) {
            __atomic_store_n(&p->task_objects[args[0]], (uint64_t)args[2] << 32 | args[1], __ATOMIC_RELEASE);
            p->task_placement[args[0]] = (uint64_t)args[4] << 32 | args[3];
#ifdef __ANDROID__
            p->task_objects_len[args[0]] = args[5];
#endif
            if (p->tally) fprintf(stderr, "pvgobj list task %u objects %llx len %x placement %llx len %x\n", args[0], (unsigned long long)p->task_objects[args[0]], args[5], (unsigned long long)p->task_placement[args[0]], args[6]);
        }
        return;
    }
    if (op == 0x43 && p->tally) tally_exec(p, table, size, rd, hdr[1], skip);
    if (p->metal) return; /* in order, on its worker */
    if (op != 1 && op != 2 && op != 8) return;
    memset(args, 0, sizeof args);
    ring_read(p, table, size, rd + 12 + skip, args, n);
    if (op == 1) display_set_page(p, (uint64_t)args[1] << 14);
    else if (op == 2) display_ack(p, args[1]);
    else display_swap(p, (uint64_t)args[3] << 32 | args[2], args);
}

/* The mapper's table: a u32 per 16 KB of descriptors (16 of them), physical
   address >> 12 with bit 0 meaning present. */
static const uint8_t *descriptor(HvPvgLite *p, uint32_t mapping, uint32_t bytes) {
    uint64_t table = p->io_regs[0x10 / 8];
    uint32_t per_page = 0x4000 / bytes;
    uint32_t *e = table ? hv_phys_ptr(p->m, table + (mapping / per_page) * 4ull, 4) : NULL;
    if (!e || !(*e & 1)) return NULL;
    return hv_phys_ptr(p->m, ((uint64_t)(*e & ~1u) << 12) + (mapping % per_page) * (uint64_t)bytes, bytes);
}

/* macOS 13's descriptors are 0x200 bytes (32 to a page) with 32-bit fields: page list, fourcc, offset, offset,
   size, width << 8 | 0x80, height << 8 | 0x80, bytes per row, bytes per element, plane count. Each plane has the
   same fields from 0x40 on, 0x40 apart. Later systems': 0x400 bytes, 64-bit fields (what is read of them is in
   new_descriptor). Nothing seen so far says which one a guest uses but the descriptors themselves. */
enum { DESC_UNKNOWN, DESC_OLD, DESC_NEW };
#define OLD_DESC 0x200
#define NEW_DESC 0x400

static int plausible(uint64_t size, uint64_t width, uint64_t height, uint64_t row) {
    return width && height && width <= 65536 && height <= 65536 && row && row <= 1u << 24 && size >= row * height;
}

static void tell_descriptors(HvPvgLite *p, uint32_t mapping) {
    if (p->desc_kind != DESC_UNKNOWN) return;
    const uint8_t *n = descriptor(p, mapping, NEW_DESC), *o = descriptor(p, mapping, OLD_DESC);
    if (n && (*(const uint32_t *)n & 1)) {
        const uint64_t *q = (const uint64_t *)n;
        if (plausible(q[3], q[4], q[5], q[6])) __atomic_store_n(&p->desc_kind, DESC_NEW, __ATOMIC_RELEASE);
    }
    if (p->desc_kind == DESC_UNKNOWN && o && (*(const uint32_t *)o & 1)) {
        const uint32_t *w = (const uint32_t *)o;
        if ((w[5] & 0xff) == 0x80 && (w[6] & 0xff) == 0x80 &&
            (w[9] > 1 || plausible(w[4], w[5] >> 8, w[6] >> 8, w[7]))) {
            __atomic_store_n(&p->desc_kind, DESC_OLD, __ATOMIC_RELEASE);
            fprintf(stderr, "hengevm: pvg-lite: surface descriptors of the old kind (macOS 13)\n");
        }
    }
}

/* An old descriptor as a new one, in the calling thread's own buffer (good until its next call). */
static const uint8_t *new_descriptor(const uint8_t *old) {
    static _Thread_local uint64_t to[NEW_DESC / 8];
    uint32_t w[OLD_DESC / 4];
    uint8_t *b = (uint8_t *)to;
    memcpy(w, old, sizeof w);
    memset(to, 0, sizeof to);
    ((uint32_t *)to)[0] = w[0];
    ((uint32_t *)to)[1] = w[1];
    to[0x18 / 8] = w[4];
    to[0x20 / 8] = w[5] >> 8;
    to[0x28 / 8] = w[6] >> 8;
    to[0x30 / 8] = w[7];
    uint32_t planes = w[9] <= 4 ? w[9] : 0;
    b[0x3e] = (uint8_t)planes;
    ((uint32_t *)to)[0x60 / 4] = w[2];
    for (uint32_t i = 0; i < planes; i++) {
        const uint32_t *q = w + (0x40 + 0x40 * i) / 4;
        uint64_t *t = to + (0x80 + 0x80 * i) / 8;
        t[1] = q[2];
        t[4] = q[5] >> 8;
        t[5] = q[6] >> 8;
        t[6] = q[7];
    }
    return b;
}

const uint8_t *hv_pvg_lite_surface(HvPvgLite *p, uint32_t mapping) {
    if (__atomic_load_n(&p->desc_kind, __ATOMIC_ACQUIRE) != DESC_OLD) return descriptor(p, mapping, NEW_DESC);
    const uint8_t *d = descriptor(p, mapping, OLD_DESC);
    return d ? new_descriptor(d) : NULL;
}

uint8_t *hv_pvg_lite_display_page(HvPvgLite *p) {
    uint64_t pa = __atomic_load_n(&p->display_pa, __ATOMIC_ACQUIRE);
    return pa ? hv_phys_ptr(p->m, pa, 0x4000) : NULL;
}

void hv_pvg_lite_command(HvPvgLite *p, const uint32_t *cmd, uint32_t len) {
    uint32_t op = cmd[0] & 0xffff, skip = (cmd[0] >> 16) * 8;
    uint32_t n = len > 12 + skip ? len - 12 - skip : 0;
    const uint32_t *args = (const uint32_t *)((const uint8_t *)cmd + 12 + skip);
    if (op == 1 && n >= 8) display_set_page(p, (uint64_t)args[1] << 14);
    else if (op == 2 && n >= 8) display_ack(p, args[1]);
    else if (op == 8 && n >= 16) {
        uint32_t a[10] = {0}; /* display_swap reads ten words; a shorter command reads zeros */
        memcpy(a, args, n < sizeof a ? n : sizeof a);
        display_swap(p, (uint64_t)a[3] << 32 | a[2], a);
    }
}

/* The GPU's set-up takes a while: done outside layer_lock, which the UI thread takes to hand over its surface
   (only the device channel's CPU, under the device lock, or a resume before any CPU runs, gets here). */
static void start_metal(HvPvgLite *p) {
    if (p->metal_tried) return;
    p->metal_tried = 1;
    HvPvgMetal *metal = getenv("HV_PVG_NO_METAL") ? NULL : hv_pvg_metal_create(p);
    os_unfair_lock_lock(&p->layer_lock);
    if (metal && p->layer_set) hv_pvg_metal_set_layer(metal, (void *)p->layer);
    atomic_store_explicit(&p->metal, metal, memory_order_release);
    os_unfair_lock_unlock(&p->layer_lock);
}

static void do_channel(HvPvgLite *p, uint32_t ch) {
    uint64_t root = (uint64_t)reg(p, 0x101c) << 14, buf = (uint64_t)reg(p, 0x1030) << 14;
    if (!root || !buf || !ch) return;
    uint32_t *rec = hv_phys_ptr(p->m, root + 0x400 + 0x14 * (ch - 1), 0x14);
    if (!rec) return;
    uint32_t *table = hv_phys_ptr(p->m, (uint64_t)rec[4] << 14, 0x4000);
    if (!table) return;
    uint32_t pages = 0;
    while (pages < 0x1000 && table[pages]) pages++;
    if (!pages) return;
    if (ch >= MAX_CHANNELS || (p->draining & (1u << ch))) return; /* already being drained, further up */
    p->draining |= 1u << ch;
    uint32_t size = pages << 14, wr = __atomic_load_n(&rec[0], __ATOMIC_ACQUIRE), rd = rec[1], last = 0;
    int any = 0;
    while (rd != wr) {
        uint32_t hdr[3];
        for (int i = 0; i < 3; i++) {
            uint32_t at = (rd + 4u * i) % size;
            uint32_t *w = guest32(p, ((uint64_t)table[at >> 14] << 14) + (at & 0x3fff));
            hdr[i] = w ? *w : 0;
        }
        if (hdr[1] < 12 || hdr[1] > size) {
            fprintf(stderr, "hengevm: pvg-lite: channel %u: bad command %x length %x at %x\n", ch, hdr[0], hdr[1], rd);
            rd = wr;
            break;
        }
        if (p->log) fprintf(stderr, "hengevm: pvg-lite: ch %u op %x len %x stamp %x\n", ch, hdr[0], hdr[1], hdr[2]);
        {   /* HV_PVG_TRACE_FILE exists: the order commands reach the device in, with what a swap says */
            static const char *tf; static int tf_read;
            if (!tf_read) tf_read = 1, tf = getenv("HV_PVG_TRACE_FILE");
            if (tf && access(tf, F_OK) == 0) {
                uint32_t w[12] = {0};
                ring_read(p, table, size, rd + 12, w, hdr[1] - 12 < sizeof w ? hdr[1] - 12 : sizeof w);
                fprintf(stderr, "trace: dev ch %u op %x len %u stamp %x sub %x args %x %x %x %x %x %x %x %x\n", ch, hdr[0], hdr[1], hdr[2], p->submitted[ch], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
            }
        }
        start_metal(p);
        int blocked = 0;
        for (uint32_t k = 0; p->metal && k < hdr[0] >> 16 && !blocked; k++) {
            /* {channel, stamp}, as many as bits 31..16 say: this waits for that channel's
               work, such as a swap for the drawing of the frame it shows. All of it goes
               through one worker in order, so everything up to the stamp has to be handed
               over first, or the screen shows a frame half drawn. */
            uint32_t b[2] = {0, 0};
            ring_read(p, table, size, rd + 12 + 8 * k, b, 8);
            if (b[0] && b[0] < MAX_CHANNELS && b[0] != ch) {
                p->barriers++;
                if ((int32_t)(p->submitted[b[0]] - b[1]) < 0) {
                    p->barrier_drains++;
                    do_channel(p, b[0]);
                }
                if ((int32_t)(p->submitted[b[0]] - b[1]) < 0) {
                    if (++p->barrier_waits[ch] < 20000) { /* not written yet: this channel waits for a later poll */
                        p->barrier_retries++;
                        __atomic_fetch_or(&p->chan_pending, 1u << ch, __ATOMIC_RELEASE);
                        blocked = 1;
                        break;
                    }
                    p->barrier_timeouts++;
                    fprintf(stderr, "hengevm: pvg-lite: channel %u gave up waiting for channel %u stamp %x (at %x)\n", ch, b[0], b[1], p->submitted[b[0]]);
                }
                p->barrier_waits[ch] = 0;
            }
        }
        if (blocked) break;
        channel_command(p, table, size, rd, hdr);
        p->submitted[ch] = hdr[2];
        if (p->metal) {
            uint32_t *copy = malloc(hdr[1]);
            ring_read(p, table, size, rd, copy, hdr[1]);
            hv_pvg_metal_submit(p->metal, p, ch, copy, hdr[1]);
        } else {
#ifdef __ANDROID__
            if (hv_pvg_capture_enabled()) { /* no replayer: keep what it would have been given */
                uint32_t *copy = malloc(hdr[1]);
                if (copy) {
                    ring_read(p, table, size, rd, copy, hdr[1]);
                    hv_pvg_capture_command(p, ch, copy, hdr[1]);
                    free(copy);
                }
            }
#endif
            last = hdr[2], any = 1;
        }
        rd += hdr[1];
    }
    __atomic_store_n(&rec[1], rd, __ATOMIC_RELEASE);
    p->draining &= ~(1u << ch);
    if (any) {
        uint32_t *stamp = guest32(p, buf + 4 * ch);
        if (stamp) __atomic_store_n(stamp, last, __ATOMIC_RELEASE);
        __atomic_fetch_or(&p->status, 1u << ch, __ATOMIC_ACQ_REL);
    }
}

/* The mapper's ring: surfaces coming and going. The guest waits for its interrupt. */
static void do_mapper(HvPvgLite *p) {
    if (p->tally) {
        uint64_t ring = p->io_regs[0], table = p->io_regs[0x10 / 8], size = p->io_regs[0x8 / 8], want = p->io_regs[0x18 / 8];
        for (uint64_t i = p->io_regs[0x20 / 8]; i < want && size; i++) {
            uint32_t *e = hv_phys_ptr(p->m, ring + (i % size) * 16, 16);
            uint32_t *t = table ? hv_phys_ptr(p->m, table, 64) : NULL;
            if (!e || !t) continue;
            fprintf(stderr, "pvgmap op %u id %u table %x %x %x %x\n", e[0], e[1], t[0], t[1], t[2], t[3]);
            uint32_t seg = e[1] / 16, idx = e[1] % 16;
            uint32_t *ta = hv_phys_ptr(p->m, table + seg * 4, 4);
            uint32_t *d = ta ? hv_phys_ptr(p->m, ((uint64_t)(*ta & ~1u) << 12) + idx * 0x400ull, 0x400) : NULL;
            if (d && e[0] == 1) {
                fprintf(stderr, "pvgdesc");
                for (int k = 0; k < 64; k++) fprintf(stderr, " %08x", d[k]);
                fprintf(stderr, "\n");
            }
        }
    }
    if (p->desc_kind == DESC_UNKNOWN) {
        uint64_t ring = p->io_regs[0], size = p->io_regs[0x8 / 8], want = p->io_regs[0x18 / 8];
        for (uint64_t i = p->io_regs[0x20 / 8]; i < want && size; i++) {
            uint32_t *e = hv_phys_ptr(p->m, ring + (i % size) * 16, 16);
            if (e && e[0] == 1) tell_descriptors(p, e[1]);
        }
    }
    if (p->metal) {
        uint64_t ring = p->io_regs[0], size = p->io_regs[0x8 / 8], want = p->io_regs[0x18 / 8];
        for (uint64_t i = p->io_regs[0x20 / 8]; i < want && size; i++) {
            uint32_t *e = hv_phys_ptr(p->m, ring + (i % size) * 16, 16);
            if (e && e[0] == 2) hv_pvg_metal_unmap(p->metal, e[1]);
        }
    }
    p->io_regs[0x20 / 8] = p->io_regs[0x18 / 8];
    hv_gicv3_pend(p->gic, p->iosfc_irq);
}

/* Device work no doorbell took care of: a channel that had to wait for another one's work. */
void hv_pvg_lite_poll(HvPvgLite *p) {
    if (!p || !__atomic_load_n(&p->chan_pending, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&p->mu);
    uint32_t chans = __atomic_exchange_n(&p->chan_pending, 0, __ATOMIC_ACQ_REL);
    if (chans) {
        for (uint32_t ch = 1; ch < MAX_CHANNELS; ch++)
            if (chans & (1u << ch)) do_channel(p, ch);
        if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE)) hv_gicv3_pend(p->gic, p->gfx_irq);
    }
    pthread_mutex_unlock(&p->mu);
}

static uint64_t gfx_read(void *opaque, uint64_t off, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    if (off == 0x1014) return __atomic_exchange_n(&p->disp_status, 0, __ATOMIC_ACQ_REL);
    if (off == 0x1018) return __atomic_exchange_n(&p->status, 0, __ATOMIC_ACQ_REL);
    if (off == 0x122c) return 1;
    pthread_mutex_lock(&p->mu);
    uint64_t v = 0;
    if (off == 0x100c) {
        do_root(p); /* the driver spins on this waiting for ring space */
        v = p->root_rp;
    } else if (off >= 0x1000 && off < 0x2000) {
        v = p->regs[(off - 0x1000) / 4];
    }
    pthread_mutex_unlock(&p->mu);
    return v;
}

static void gfx_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    if (off == 0x1014) {
        __atomic_fetch_and(&p->disp_status, ~(uint32_t)v, __ATOMIC_ACQ_REL);
        return;
    }
    if (off == 0x1018) {
        __atomic_fetch_and(&p->status, ~(uint32_t)v, __ATOMIC_ACQ_REL);
        return;
    }
    pthread_mutex_lock(&p->mu);
    if (off >= 0x1000 && off < 0x2000) p->regs[(off - 0x1000) / 4] = (uint32_t)v;
    /* Doorbells are answered here, on the CPU that rang: no waiting for CPU 0 to come by. */
    if (off == 0x1008) {
        do_root(p);
        hv_gicv3_pend(p->gic, p->gfx_irq);
    } else if (off == 0x1020 && v < MAX_CHANNELS) {
        do_channel(p, (uint32_t)v);
        /* a channel waiting for this one's work (a swap for its drawing) goes now, not at CPU 0's next tick */
        uint32_t chans = __atomic_load_n(&p->chan_pending, __ATOMIC_ACQUIRE) & ~(1u << v);
        if (chans) {
            __atomic_fetch_and(&p->chan_pending, ~chans, __ATOMIC_ACQ_REL);
            for (uint32_t ch = 1; ch < MAX_CHANNELS; ch++)
                if (chans & (1u << ch)) do_channel(p, ch);
        }
        if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE)) hv_gicv3_pend(p->gic, p->gfx_irq);
    } else if (p->log && off != 0x1020) {
        fprintf(stderr, "hengevm: pvg-lite: write +%llx = %llx\n", (unsigned long long)off, (unsigned long long)v);
    }
    HvPvgMetal *metal = off == 0x1220 ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
    pthread_mutex_unlock(&p->mu);
    if (metal) hv_pvg_metal_cursor_moved(metal); /* the display's doorbell: the pointer moved */
}

static uint64_t iosfc_read(void *opaque, uint64_t off, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    if (off == 0x1028) return 1;
    pthread_mutex_lock(&p->mu);
    uint64_t v = off >= 0x1000 && off < 0x1040 ? p->io_regs[(off - 0x1000) / 8] : 0;
    pthread_mutex_unlock(&p->mu);
    return v;
}

static void iosfc_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    pthread_mutex_lock(&p->mu);
    if (off >= 0x1000 && off < 0x1040) p->io_regs[(off - 0x1000) / 8] = v;
    if (off == 0x1018) do_mapper(p);
    pthread_mutex_unlock(&p->mu);
}

__attribute__((weak)) void hv_pvg_metal_quiesce(HvPvgMetal *m) { (void)m; }

__attribute__((weak)) int hv_pvg_metal_save(HvPvgMetal *m, uint8_t **out_buf, size_t *out_len) {
    (void)m;
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    return 0;
}

__attribute__((weak)) int hv_pvg_metal_load(HvPvgMetal *m, const uint8_t *buf, size_t len) {
    (void)m;
    (void)buf;
    (void)len;
    return 0;
}

void hv_pvg_lite_get_mode(uint32_t *width, uint32_t *height) {
    if (width) *width = display_w;
    if (height) *height = display_h;
}

HvPvgMetal *hv_pvg_lite_start_metal(HvPvgLite *p) {
    if (!p) return NULL;
    start_metal(p);
    return hv_pvg_lite_get_metal(p);
}

HvPvgMetal *hv_pvg_lite_get_metal(HvPvgLite *p) {
    return p ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
}

void hv_pvg_lite_quiesce(HvPvgLite *p) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    do_root(p);
    /* Bound iterations so an unresolvable cross-channel barrier cannot hang quiesce. */
    for (int iter = 0; iter < 64; iter++) {
        uint32_t chans = __atomic_exchange_n(&p->chan_pending, 0, __ATOMIC_ACQ_REL);
        if (!chans) break;
        for (uint32_t ch = 1; ch < MAX_CHANNELS; ch++) {
            if (chans & (1u << ch)) do_channel(p, ch);
        }
        uint32_t remaining = __atomic_load_n(&p->chan_pending, __ATOMIC_ACQUIRE);
        if (!remaining || remaining == chans) break;
    }
    HvPvgMetal *metal = atomic_load_explicit(&p->metal, memory_order_acquire);
    /* Unlock p->mu before waiting on the GPU worker so callbacks cannot deadlock. */
    pthread_mutex_unlock(&p->mu);
    if (metal) hv_pvg_metal_quiesce(metal);
    pthread_mutex_lock(&p->mu);
    if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE)) hv_gicv3_pend(p->gic, p->gfx_irq);
    pthread_mutex_unlock(&p->mu);
}

int hv_pvg_lite_save(HvPvgLite *p, HvStateBuf *b) {
    if (!p || !b) {
        if (b) b->err = 1;
        return -1;
    }
    pthread_mutex_lock(&p->mu);
    os_unfair_lock_lock(&p->display_lock);
    for (size_t i = 0; i < 0x1000 / 4; i++) hv_sbuf_u32(b, p->regs[i]);
    for (size_t i = 0; i < 0x40 / 8; i++) hv_sbuf_u64(b, p->io_regs[i]);
    hv_sbuf_u32(b, p->root_rp);
    hv_sbuf_u32(b, __atomic_load_n(&p->status, __ATOMIC_ACQUIRE));
    hv_sbuf_u32(b, __atomic_load_n(&p->disp_status, __ATOMIC_ACQUIRE));
    hv_sbuf_u32(b, __atomic_load_n(&p->chan_pending, __ATOMIC_ACQUIRE));
    hv_sbuf_i32(b, (int32_t)p->root_pending);
    hv_sbuf_i32(b, (int32_t)p->iosfc_pending);
    hv_sbuf_u64(b, __atomic_load_n(&p->display_pa, __ATOMIC_ACQUIRE));
    hv_sbuf_u32(b, p->display_seq);
    hv_sbuf_u64(b, p->swaps);
    for (size_t i = 0; i < MAX_CHANNELS; i++) hv_sbuf_u32(b, p->submitted[i]);
    for (size_t i = 0; i < MAX_CHANNELS; i++) hv_sbuf_u32(b, p->barrier_waits[i]);
    hv_sbuf_u64(b, p->barriers);
    hv_sbuf_u64(b, p->barrier_drains);
    hv_sbuf_u64(b, p->barrier_retries);
    hv_sbuf_u64(b, p->barrier_timeouts);
    for (size_t i = 0; i < 512; i++) hv_sbuf_u32(b, __atomic_load_n(&p->task_root[i], __ATOMIC_ACQUIRE));
    for (size_t i = 0; i < 512; i++) hv_sbuf_u64(b, __atomic_load_n(&p->task_objects[i], __ATOMIC_ACQUIRE));
    for (size_t i = 0; i < 512; i++) hv_sbuf_u64(b, p->task_placement[i]);
    for (size_t i = 0; i < 512; i++) {
#ifdef __ANDROID__
        hv_sbuf_u32(b, p->task_objects_len[i]);
#else
        hv_sbuf_u32(b, 0u);
#endif
    }
    hv_sbuf_i32(b, (int32_t)__atomic_load_n(&p->desc_kind, __ATOMIC_ACQUIRE));
    hv_sbuf_u32(b, __atomic_load_n(&p->stamps_pending, __ATOMIC_ACQUIRE));
    hv_sbuf_u32(b, display_w);
    hv_sbuf_u32(b, display_h);
    hv_sbuf_u32(b, display_mm_w);
    hv_sbuf_u32(b, display_mm_h);
    os_unfair_lock_unlock(&p->display_lock);
    pthread_mutex_unlock(&p->mu);
    return b->err ? -1 : 0;
}

typedef struct HvPvgLiteStateTmp {
    uint32_t regs[0x1000 / 4];
    uint64_t io_regs[0x40 / 8];
    uint32_t root_rp, status, disp_status, chan_pending;
    int32_t root_pending, iosfc_pending;
    uint64_t display_pa;
    uint32_t display_seq;
    uint64_t swaps;
    uint32_t submitted[MAX_CHANNELS];
    uint32_t barrier_waits[MAX_CHANNELS];
    uint64_t barriers, barrier_drains, barrier_retries, barrier_timeouts;
    uint32_t task_root[512];
    uint64_t task_objects[512];
    uint64_t task_placement[512];
    uint32_t task_objects_len[512];
    int32_t desc_kind;
    uint32_t stamps_pending;
    uint32_t display_w, display_h, display_mm_w, display_mm_h;
} HvPvgLiteStateTmp;

int hv_pvg_lite_load(HvPvgLite *p, HvStateReader *r, int dry_run) {
    if (!p || !r) return -1;
    HvPvgLiteStateTmp *s = malloc(sizeof *s);
    if (!s) return -1;
    for (size_t i = 0; i < 0x1000 / 4; i++) s->regs[i] = hv_sread_u32(r);
    for (size_t i = 0; i < 0x40 / 8; i++) s->io_regs[i] = hv_sread_u64(r);
    s->root_rp = hv_sread_u32(r);
    s->status = hv_sread_u32(r);
    s->disp_status = hv_sread_u32(r);
    s->chan_pending = hv_sread_u32(r);
    s->root_pending = hv_sread_i32(r);
    s->iosfc_pending = hv_sread_i32(r);
    s->display_pa = hv_sread_u64(r);
    s->display_seq = hv_sread_u32(r);
    s->swaps = hv_sread_u64(r);
    for (size_t i = 0; i < MAX_CHANNELS; i++) s->submitted[i] = hv_sread_u32(r);
    for (size_t i = 0; i < MAX_CHANNELS; i++) s->barrier_waits[i] = hv_sread_u32(r);
    s->barriers = hv_sread_u64(r);
    s->barrier_drains = hv_sread_u64(r);
    s->barrier_retries = hv_sread_u64(r);
    s->barrier_timeouts = hv_sread_u64(r);
    for (size_t i = 0; i < 512; i++) s->task_root[i] = hv_sread_u32(r);
    for (size_t i = 0; i < 512; i++) s->task_objects[i] = hv_sread_u64(r);
    for (size_t i = 0; i < 512; i++) s->task_placement[i] = hv_sread_u64(r);
    for (size_t i = 0; i < 512; i++) s->task_objects_len[i] = hv_sread_u32(r);
    s->desc_kind = hv_sread_i32(r);
    s->stamps_pending = hv_sread_u32(r);
    s->display_w = hv_sread_u32(r);
    s->display_h = hv_sread_u32(r);
    s->display_mm_w = hv_sread_u32(r);
    s->display_mm_h = hv_sread_u32(r);

    int ok = !r->err &&
             s->desc_kind >= (int32_t)DESC_UNKNOWN && s->desc_kind <= (int32_t)DESC_NEW &&
             s->display_w <= 8192 && s->display_h <= 8192;
    if (!ok || dry_run) {
        free(s);
        return ok ? 0 : -1;
    }

    pthread_mutex_lock(&p->mu);
    os_unfair_lock_lock(&p->display_lock);
    for (size_t i = 0; i < 0x1000 / 4; i++) p->regs[i] = s->regs[i];
    for (size_t i = 0; i < 0x40 / 8; i++) p->io_regs[i] = s->io_regs[i];
    p->root_rp = s->root_rp;
    __atomic_store_n(&p->status, s->status, __ATOMIC_RELEASE);
    __atomic_store_n(&p->disp_status, s->disp_status, __ATOMIC_RELEASE);
    __atomic_store_n(&p->chan_pending, s->chan_pending, __ATOMIC_RELEASE);
    p->root_pending = s->root_pending;
    p->iosfc_pending = s->iosfc_pending;
    __atomic_store_n(&p->display_pa, s->display_pa, __ATOMIC_RELEASE);
    p->display_seq = s->display_seq;
    p->swaps = s->swaps;
    for (size_t i = 0; i < MAX_CHANNELS; i++) p->submitted[i] = s->submitted[i];
    for (size_t i = 0; i < MAX_CHANNELS; i++) p->barrier_waits[i] = s->barrier_waits[i];
    p->barriers = s->barriers;
    p->barrier_drains = s->barrier_drains;
    p->barrier_retries = s->barrier_retries;
    p->barrier_timeouts = s->barrier_timeouts;
    for (size_t i = 0; i < 512; i++) __atomic_store_n(&p->task_root[i], s->task_root[i], __ATOMIC_RELEASE);
    for (size_t i = 0; i < 512; i++) __atomic_store_n(&p->task_objects[i], s->task_objects[i], __ATOMIC_RELEASE);
    for (size_t i = 0; i < 512; i++) p->task_placement[i] = s->task_placement[i];
#ifdef __ANDROID__
    for (size_t i = 0; i < 512; i++) p->task_objects_len[i] = s->task_objects_len[i];
#endif
    __atomic_store_n(&p->desc_kind, (int)s->desc_kind, __ATOMIC_RELEASE);
    __atomic_store_n(&p->stamps_pending, s->stamps_pending, __ATOMIC_RELEASE);
    display_w = s->display_w;
    display_h = s->display_h;
    display_mm_w = s->display_mm_w;
    display_mm_h = s->display_mm_h;
    p->draining = 0;
    memset(p->obj_seen, 0, sizeof p->obj_seen);
    memset(p->counts, 0, sizeof p->counts);
    p->execs = 0;
    p->bad = 0;
    p->last_tally = 0;
    os_unfair_lock_unlock(&p->display_lock);
    pthread_mutex_unlock(&p->mu);
    free(s);
    return 0;
}

HvPvgLite *hv_pvg_lite_create(HvMachine *m, HvGic *gic, uint64_t gfx_pa, uint64_t iosfc_pa, int gfx_irq, int iosfc_irq) {
    HvPvgLite *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->mu, NULL);
    p->layer_lock = OS_UNFAIR_LOCK_INIT;
    p->display_lock = OS_UNFAIR_LOCK_INIT;
    atomic_init(&p->metal, NULL);
    p->m = m;
    p->gic = gic;
    p->gfx_irq = gfx_irq;
    p->iosfc_irq = iosfc_irq;
    p->log = getenv("HV_PVG_LITE_LOG") != NULL;
    p->tally = getenv("HV_PVG_TALLY") != NULL;
    hv_machine_add_mmio(m, gfx_pa, 0x10000, p, gfx_read, gfx_write, "gfx");
    m->mmio[m->nmmio - 1].self_locked = 1;
    hv_machine_add_mmio(m, iosfc_pa, 0x10000, p, iosfc_read, iosfc_write, "iosurface");
    m->mmio[m->nmmio - 1].self_locked = 1;
    return p;
}
