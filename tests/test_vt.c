/* devices/virtio_vt.c against a guest and a phone's decoder that are both made up here: what macOS's
   driver would send, and a "decoder" whose pictures are one shade each. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "dispatch.h"
#include "machine.h"
#include "state_io.h"
#include "vmapple.h"
#include "vt_codec.h"

#define RAM_SIZE (64ull << 20)
#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define RING (VMAPPLE_MEM + 0x100000)
#define OUT (VMAPPLE_MEM + 0x200000)      /* what the guest says */
#define IN (VMAPPLE_MEM + 0x300000)       /* the buffer for what the host says */
#define TABLE (VMAPPLE_MEM + 0x400000)    /* the surface mapper's */
#define LIST (VMAPPLE_MEM + 0x410000)
#define PICTURE (VMAPPLE_MEM + 0x800000)
#define W 1920
#define H 1080

static HvMachine m;
static HvCpu cpu;
static HvVmapple board;
static int checks, failures;

static void check(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got == want) return;
    failures++;
    printf("FAIL %s: got %#llx, want %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
    if (failures == 12) { /* one out of step makes all the rest fail */
        printf("%d checks, %d failures, given up\n", checks, failures);
        exit(1);
    }
}

/* ---- The decoder ---- */

struct HvVtCodec { HvVtOutput out; void *ctx; };
static int opened, closed, hold; /* hold: keep frames back until the next one */
static int64_t held;
static uint8_t luma[W * H], chroma[W * H / 2];

int hv_vt_codec_supported(uint32_t f) { return f == FCC('a', 'v', 'c', '1') || f == FCC('v', 'p', '0', '9') || f == FCC('a', 'v', '0', '1'); }
HvVtCodec *hv_vt_codec_open(uint32_t f, const uint8_t *c, uint32_t n, uint32_t w, uint32_t h, HvVtOutput out, void *ctx) {
    (void)f, (void)c, (void)n, (void)w, (void)h;
    HvVtCodec *d = calloc(1, sizeof *d);
    d->out = out, d->ctx = ctx, opened++;
    return d;
}
int hv_vt_codec_full_range(const HvVtCodec *c) { (void)c; return 0; }
typedef struct Job { HvVtCodec *c; int64_t key; uint8_t shade; } Job;
static void *work(void *arg) {
    Job j = *(Job *)arg;
    free(arg);
    memset(luma, j.shade, sizeof luma), memset(chroma, j.shade + 1, sizeof chroma);
    HvVtPicture p = {.y = luma, .uv = chroma, .width = W, .height = H, .y_row = W, .uv_row = W};
    j.c->out(j.c->ctx, j.key, j.shade == 0xff ? NULL : &p);
    return NULL;
}
static pthread_t worker;
static int working;
int hv_vt_codec_decode(HvVtCodec *c, int64_t key, const uint8_t *data, uint32_t len) {
    if (len < 6 || data[4] == 0xee) return -1;
    if (data[4] == 0xdd) return 0; /* swallowed */
    if (hold) { held = key; return 0; }
    if (working) pthread_join(worker, NULL);
    Job *j = malloc(sizeof *j);
    *j = (Job){c, key, data[5]};
    working = 1;
    return pthread_create(&worker, NULL, work, j);
}
void hv_vt_codec_close(HvVtCodec *c) {
    if (working) pthread_join(worker, NULL), working = 0;
    closed++;
    free(c);
}

/* ---- The guest ---- */

static uint64_t bar = VMAPPLE_PCIE_MMIO + 0x200000;
static uint8_t *ram(uint64_t pa) { return hv_phys_ptr(&m, pa, 1); }
static uint32_t rd32(uint64_t pa) { uint32_t v = 0; hv_phys_read(&m, pa, &v, 4); return v; }
static void wr(uint64_t pa, uint64_t v, unsigned n) { hv_phys_write(&m, pa, &v, n); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

static uint8_t say[4 << 20];
static uint32_t said;
static void begin(uint32_t type, uint32_t flags, uint8_t who, uint32_t number, uint32_t surface) {
    said = 0;
    if (surface) {
        memset(say, 0, 48);
        put32(say, 48), put32(say + 4, FCC('s', 'u', 'b', 's')), put32(say + 12, surface);
        said = 48;
    }
    uint8_t *p = say + said;
    memset(p, 0, 48);
    put32(p, 48), put32(p + 4, FCC('v', 't', 'p', 'v')), put32(p + 8, type), put32(p + 12, flags), put32(p + 36, number);
    memset(p + 16, who, 16);
    said += 48;
}
static uint8_t *box(uint32_t key, const char *type, uint32_t n) {
    uint8_t *p = say + said;
    put32(p, 16 + n), put32(p + 4, FCC('p', 'a', 'r', 'a')), put32(p + 8, key), memcpy(p + 12, type, 4);
    said += 16 + n;
    return p + 16;
}
static void value(uint32_t key, const char *type, uint32_t v) { put32(box(key, type, 4), v); }

static void desc(uint64_t table, int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next) {
    uint8_t *d = ram(table + 16u * (uint64_t)i);
    memcpy(d, &addr, 8), memcpy(d + 8, &len, 4), memcpy(d + 12, &flags, 2), memcpy(d + 14, &next, 2);
}
static void offer(uint64_t ring, uint16_t head) {
    uint16_t *a = (uint16_t *)ram(ring + 0x1000);
    a[2 + a[1] % 16] = head, a[1]++;
}
static uint16_t used(uint64_t ring) { return ((uint16_t *)ram(ring + 0x2000))[1]; }

static uint32_t send(void) { /* returns the driver's status */
    static uint16_t n;
    memcpy(ram(OUT), say, said);
    memset(ram(OUT - 16), 0xaa, 4);
    desc(RING, 0, OUT, said, 1, 1), desc(RING, 1, OUT - 16, 4, 2, 0);
    offer(RING, 0);
    wr(bar + 0x3000, 0, 2);
    check("the message is taken at once", used(RING), ++n);
    return rd32(OUT - 16);
}

static const uint8_t *heard; /* the last message */
static uint32_t heard_len, rels; /* rels: surfaces given back since given() was asked */
static int waiting; /* `heard` is a message nobody has asked for yet */
static void ready(void) {
    desc(RING + 0x4000, 0, IN - 16, 8, 1, 1), desc(RING + 0x4000, 1, IN, 0x4000, 2, 0);
    offer(RING + 0x4000, 0);
    wr(bar + 0x3004, 1, 2);
}
static uint16_t taken; /* messages taken from the ring */
static int next(int ms) { /* waits for a message: 1 if one came */
    if (waiting) { waiting = 0; return 1; }
    for (int i = 0; i < ms && used(RING + 0x4000) == taken; i++) usleep(1000), hv_virtio_vt_poll(board.vt);
    if (used(RING + 0x4000) == taken) return 0;
    taken++;
    heard_len = *(uint32_t *)ram(RING + 0x4000 + 0x2000 + 4 + 8 * ((taken - 1) % 16) + 4);
    static uint8_t copy[0x4000];
    memcpy(copy, ram(IN), sizeof copy), heard = copy;
    ready();
    return 1;
}
/* As macOS's driver has it: 'rels' is all of its message, or the message is thrown away (27.2; a frame's news behind it never arrived). */
static int is_rels(void) {
    if (be32(heard + 4) != FCC('r', 'e', 'l', 's')) return 0;
    check("'rels' is alone in its message", be32(heard), heard_len);
    rels += be32(heard) / 8 - 1;
    return 1;
}
static int hear(uint32_t type, uint32_t flags) { /* waits for the next message but 'rels', which is to be this one */
    char what[64];
    snprintf(what, sizeof what, "message '%c%c%c%c'", type >> 24, type >> 16 & 255, type >> 8 & 255, type & 255);
    do if (!next(3000)) { check(what, 0, 1); return 0; }
    while (is_rels());
    check(what, be32(heard + 8), type);
    check("...its flags", be32(heard + 12), flags);
    return be32(heard + 8) == type;
}
static uint32_t given(void) { /* how many surfaces came back; heard is another message after this */
    while (!rels && next(150))
        if (!is_rels()) { waiting = 1; break; }
    uint32_t count = rels;
    rels = 0;
    return count;
}
static const uint8_t *get(uint32_t key, uint32_t *n) {
    for (uint32_t at = 48; at + 16 <= heard_len; at += be32(heard + at))
        if (be32(heard + at + 8) == key) { *n = be32(heard + at) - 16; return heard + at + 16; }
    return NULL;
}
static uint32_t val(uint32_t key) { uint32_t n; const uint8_t *p = get(key, &n); return p ? be32(p + n - 4) : 0xdead; }

#define ERR FCC(',', 'e', 'r', 'r')
#define ASK 1
#define HOST_SAYS 4
#define ASK_GUEST 2
#define GUEST_SAYS 8

static void create(uint8_t who, uint32_t codec) {
    begin(FCC('+', 'd', 'e', 'c'), ASK, who, 7, 0), value(FCC(',', 'c', 'o', 'd'), "=s32", codec);
    send(), hear(FCC('+', 'd', 'e', 'c'), HOST_SAYS);
}
static void describe(uint32_t key, int profile) {
    static const uint8_t avcc[] = {1, 100, 0, 40, 0xff, 0xe1, 0, 4, 0x67, 100, 0, 40, 1, 0, 2, 0x68, 0xee};
    uint8_t *p = box(key, "=fds", 86 + 8 + sizeof avcc);
    memset(p, 0, 86), put32(p, 86 + 8 + sizeof avcc), put32(p + 4, FCC('a', 'v', 'c', '1'));
    p[32] = W >> 8, p[33] = W & 255, p[34] = H >> 8, p[35] = H & 255;
    put32(p + 86, 8 + sizeof avcc), put32(p + 90, FCC('a', 'v', 'c', 'C')), memcpy(p + 94, avcc, sizeof avcc);
    p[95] = (uint8_t)profile;
}
static void describe_as(uint32_t kind, uint32_t atom, const uint8_t *record, uint32_t len) {
    uint8_t *p = box(FCC(',', 'f', 'd', 's'), "=fds", 86 + 8 + len);
    memset(p, 0, 86), put32(p, 86 + 8 + len), put32(p + 4, kind);
    p[32] = W >> 8, p[33] = W & 255, p[34] = H >> 8, p[35] = H & 255;
    put32(p + 86, 8 + len), put32(p + 90, atom), memcpy(p + 94, record, len);
}
static uint64_t takes(uint32_t kind, uint32_t atom, const uint8_t *record, uint32_t len) {
    begin(FCC('d', 'c', 'a', 'n'), ASK, 1, 8, 0), describe_as(kind, atom, record, len), send(), hear(FCC('d', 'c', 'a', 'n'), HOST_SAYS);
    return (uint64_t)val(FCC(',', 'c', 'a', 'n'));
}
/* A frame; its first NAL's second byte is the shade the made-up decoder paints. pad: extra bytes, to be cut in two. */
static void frame(uint8_t who, uint32_t id, uint32_t flags, uint8_t kind, uint8_t shade, uint32_t pad) {
    uint32_t n = 8 + 32 + 8 + 6 + pad;
    uint8_t *all = calloc(1, n);
    put32(all, n), put32(all + 4, FCC('s', 'b', 'u', 'f')), put32(all + 8, 32), put32(all + 12, FCC('o', 'p', 't', 's'));
    put32(all + 40, 14 + pad), put32(all + 44, FCC('s', 'd', 'a', 't')), put32(all + 48, 2 + pad), all[52] = kind, all[53] = shade;
    uint32_t cut = pad ? n / 2 : 0;
    if (cut) {
        begin(FCC('d', 'f', 'r', 'm'), 0x10, who, id, 0);
        memcpy(box(FCC(',', 's', 'b', 'f'), "=sbf", cut), all, cut), send();
    }
    begin(FCC('d', 'f', 'r', 'm'), ASK, who, id, 0);
    put32(box(FCC(',', 'f', 'r', 'm'), "=s64", 8), 0), put32(say + said - 4, id), value(FCC(',', 'd', 'f', 'l'), "=u32", flags);
    memcpy(box(FCC(',', 's', 'b', 'f'), "=sbf", n - cut), all + cut, n - cut);
    check("a frame's status", send(), 0);
    free(all);
}
/* The guest's part of a frame's way: a buffer when asked for one. Returns 1 if the picture came. */
static int follow(uint8_t who, uint32_t id, uint32_t surface) {
    if (!hear(FCC('D', 'b', 'u', 'f'), ASK_GUEST)) return -1;
    uint32_t q = be32(heard + 36);
    check("asks for this frame's buffer", val(FCC(',', 'f', 'r', 'm')), id);
    hear(FCC('d', 'f', 'r', 'm'), HOST_SAYS);
    check("the frame is accepted", val(ERR), 0);
    begin(FCC('D', 'b', 'u', 'f'), GUEST_SAYS, who, q, surface), value(ERR, "=s32", surface ? 0 : (uint32_t)-1);
    if (surface) memset(box(FCC(',', 'u', 'u', 'i'), "=uui", 16), 0x40 + surface, 16);
    send();
    return 1;
}
static uint32_t came_back;
static uint32_t emitted(uint8_t who, uint32_t id) { /* what ',inf' says */
    hear(FCC('D', 'e', 'm', 't'), ASK_GUEST);
    check("the picture is this frame's", val(FCC(',', 'f', 'r', 'm')), id);
    uint32_t inf = val(FCC(',', 'i', 'n', 'f'));
    begin(FCC('D', 'e', 'm', 't'), GUEST_SAYS, who, be32(heard + 36), 0), value(ERR, "=s32", 0), send();
    came_back = given();
    return inf;
}

/* Surface n of the mapper's: NV12 with rows of 2048 bytes, its pages scattered (every second one). */
static void surface(uint32_t n, uint64_t at) {
    uint32_t *t = (uint32_t *)ram(TABLE);
    t[0] = (uint32_t)((TABLE + 0x4000) >> 12) | 1;
    uint8_t *d = ram(TABLE + 0x4000 + 0x400 * n);
    uint64_t *q = (uint64_t *)d, size = 2048 * (H + H / 2) + 0x4000;
    memset(d, 0, 0x400);
    ((uint32_t *)d)[0] = (uint32_t)((LIST + 0x4000 * n) >> 12) | 1, ((uint32_t *)d)[1] = FCC('4', '2', '0', 'v');
    q[3] = size, q[4] = W, q[5] = H, q[6] = 2048, d[0x3e] = 2;
    q[16 + 1] = 0, q[16 + 4] = W, q[16 + 5] = H, q[16 + 6] = 2048;
    q[32 + 1] = 2048 * H, q[32 + 4] = W / 2, q[32 + 5] = H / 2, q[32 + 6] = 2048;
    uint32_t *list = (uint32_t *)ram(LIST + 0x4000 * n);
    for (uint32_t i = 0; i < (size + 0x3fff) >> 14; i++) list[i] = (uint32_t)((at + 0x8000ull * i) >> 12) | 1;
}
static uint8_t pixel(uint64_t at, uint64_t offset) { return *ram(at + 0x8000 * (offset >> 14) + (offset & 0x3fff)); }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (hv_machine_init(&m, 4 << 20) != 0) return 1;
    setenv("HV_RAM_NO_PREFAULT", "1", 1);
    static HvDisk none;
    HvCfgParams cfg = {.nr_cpus = 1, .ecid = 0x1234, .mac_en0 = {2, 0, 0, 0x12, 0x34, 0x56}};
    static const uint8_t mac[6] = {2, 0, 0, 0x12, 0x34, 0x56};
    if (hv_vmapple_create(&board, &m, &cpu, RAM_SIZE, &none, &none, &cfg, mac) != 0 || !board.vt) {
        printf("no board with the device\n");
        return 1;
    }
    int slot = -1;
    for (int s = 0; s < 32; s++)
        if (rd32(VMAPPLE_PCIE_ECAM + ((uint64_t)s << 15)) == (0x1a03u << 16 | 0x106b)) slot = s;
    check("Apple's video device is there", slot >= 0, 1);
    if (slot < 0) return 1;
    uint64_t c = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
    wr(c + 0x20, (uint32_t)bar, 4), wr(c + 0x24, 0, 4), wr(c + 4, 6, 2);
    wr(bar + 0x14, 3, 1), wr(bar + 8, 1, 4), wr(bar + 12, 1, 4), wr(bar + 0x14, 11, 1);
    for (uint64_t q = 0; q < 2; q++) {
        uint64_t r = RING + q * 0x4000;
        wr(bar + 0x16, q, 2), wr(bar + 0x18, 16, 2), wr(bar + 0x20, r, 8), wr(bar + 0x28, r + 0x1000, 8), wr(bar + 0x30, r + 0x2000, 8), wr(bar + 0x1c, 1, 2);
    }
    wr(bar + 0x14, 15, 1);
    wr(VMAPPLE_IOSFC + 0x1010, TABLE, 8);
    surface(1, PICTURE), surface(2, PICTURE + 0x1000000);
    ready();
    uint32_t n = 0;

    /* what there is */
    begin(FCC('d', 'e', 'c', 's'), ASK, 9, 100, 0), value(FCC(',', 'v', 'e', 'r'), "=u32", 6);
    check("status", send(), 0);
    hear(FCC('d', 'e', 'c', 's'), HOST_SAYS);
    check("the question's number", be32(heard + 36), 100);
    check("the version", val(FCC(',', 'v', 'e', 'r')), 6);
    const uint8_t *list = get(FCC(',', 'd', 'e', 'c'), &n);
    char text[4096] = "";
    if (list && n < sizeof text) memcpy(text, list, n);
    check("H.264 is listed", strstr(text, "<string>avc1</string>") != NULL, 1);
    check("HEVC is not (this decoder has none)", strstr(text, "hvc1") == NULL, 1);
    check("VP9 and AV1 are", strstr(text, "<string>vp09</string>") && strstr(text, "<string>av01</string>") && strstr(text, "</array>"), 1);
    begin(FCC('e', 'n', 'c', 's'), ASK, 9, 101, 0), send(), hear(FCC('e', 'n', 'c', 's'), HOST_SAYS);
    check("no encoders", get(FCC(',', 'e', 'n', 'c'), &n) != NULL, 1);

    begin(FCC('d', 'c', 'a', 'p'), ASK, 9, 102, 0), value(FCC(',', 'c', 'o', 'd'), "=s32", FCC('a', 'v', '0', '1')), send(), hear(FCC('d', 'c', 'a', 'p'), HOST_SAYS);
    list = get(FCC(',', 'd', 'c', 'a'), &n), memset(text, 0, sizeof text);
    if (list && n < sizeof text) memcpy(text, list, n);
    check("what AV1 it takes", strstr(text, "<key>VTPerProfileSupport</key><dict><key>0</key>") && strstr(text, "</dict></dict></dict>"), 1);
    begin(FCC('d', 'c', 'a', 'p'), ASK, 9, 103, 0), value(FCC(',', 'c', 'o', 'd'), "=s32", FCC('h', 'v', 'c', '1')), send(), hear(FCC('d', 'c', 'a', 'p'), HOST_SAYS);
    check("none of a kind we lack", val(ERR) != 0, 1);

    /* one decoder */
    create(1, FCC('a', 'p', '4', 'h')), check("a kind we lack is refused", val(ERR) != 0, 1);
    create(1, FCC('a', 'v', 'c', '1')), check("a decoder", val(ERR), 0);
    begin(FCC('d', 'c', 'a', 'n'), ASK, 1, 8, 0), describe(FCC(',', 'f', 'd', 's'), 100), send(), hear(FCC('d', 'c', 'a', 'n'), HOST_SAYS);
    check("takes High", val(FCC(',', 'c', 'a', 'n')), 1);
    begin(FCC('d', 'c', 'a', 'n'), ASK, 1, 8, 0), describe(FCC(',', 'f', 'd', 's'), 110), send(), hear(FCC('d', 'c', 'a', 'n'), HOST_SAYS);
    check("does not take 10 bits", val(FCC(',', 'c', 'a', 'n')), 0);
    const uint32_t vp = FCC('v', 'p', '0', '9'), vpcc = FCC('v', 'p', 'c', 'C'), av = FCC('a', 'v', '0', '1'), av1c = FCC('a', 'v', '1', 'C');
    uint8_t v[12] = {1, 0, 0, 0, 0, 41, 0x82, 1, 1, 1, 0, 0}, a1[8] = {0x81, 0x09, 0x0c, 0, 0x0a, 0x0b, 0, 0};
    check("takes VP9", takes(vp, vpcc, v, 12), 1), v[6] = 0xa2, v[4] = 2, check("not in 10 bits", takes(vp, vpcc, v, 12), 0);
    v[6] = 0x86, v[4] = 1, check("nor with whole chroma", takes(vp, vpcc, v, 12), 0), v[4] = 0, v[6] = 0x82, check("nor cut short", takes(vp, vpcc, v, 6), 0);
    check("takes AV1", takes(av, av1c, a1, 8), 1), a1[2] = 0x4c, check("not in 10 bits", takes(av, av1c, a1, 8), 0), a1[2] = 0x1c, check("nor in grey", takes(av, av1c, a1, 8), 0);
    a1[2] = 0x0c, check("nor without its record", takes(av, vpcc + 1, a1, 8), 0);
    frame(1, 1, 1, 0, 50, 0), hear(FCC('d', 'f', 'r', 'm'), HOST_SAYS), check("a frame before the start is an error", val(ERR) != 0, 1);
    begin(FCC('d', 's', 't', 'a'), ASK, 1, 9, 0), describe(FCC(',', 'f', 'd', 's'), 100), send();
    hear(FCC('D', 'p', 'b', 'a'), 0), check("says what buffers it wants", get(FCC(',', 'p', 'b', 'a'), &n) != NULL, 1);
    hear(FCC('d', 's', 't', 'a'), HOST_SAYS), check("started", val(ERR), 0), check("the phone's decoder is open", opened, 1);

    /* frames */
    follow((frame(1, 2, 1, 0, 60, 0), 1), 2, 1), check("shown", emitted(1, 2), 1), check("the surface comes back with it", came_back, 1);
    check("luma, first", pixel(PICTURE, 0), 60), check("luma, last", pixel(PICTURE, 2048 * (H - 1) + W - 1), 60);
    check("nothing beside it", pixel(PICTURE, W), 0);
    check("chroma, first", pixel(PICTURE, 2048 * H), 61), check("chroma, last", pixel(PICTURE, 2048 * (H + H / 2 - 1) + W - 1), 61);
    check("only its own pages", *ram(PICTURE + 0x4000), 0);
    follow((frame(1, 3, 1, 0, 70, 300000), 1), 3, 2), check("a frame in two pieces", emitted(1, 3), 1), check("...", pixel(PICTURE + 0x1000000, 5000), 70);
    follow((frame(1, 4, 1, 0, 80, 0), 1), 4, 0), check("without a buffer it is dropped", emitted(1, 4) & 2, 2), check("...no surface to give back", came_back, 0);
    follow((frame(1, 5, 1, 0, 0xff, 0), 1), 5, 1), hear(FCC('D', 'f', 'u', 'b'), 0), check("no picture: dropped, its buffer let go", emitted(1, 5) & 2, 2);
    frame(1, 6, 1, 0xee, 0, 0), hear(FCC('D', 'b', 'u', 'f'), ASK_GUEST);
    uint32_t q = be32(heard + 36);
    begin(FCC('D', 'b', 'u', 'f'), GUEST_SAYS, 1, q, 1), value(ERR, "=s32", 0), memset(box(FCC(',', 'u', 'u', 'i'), "=uui", 16), 1, 16), send();
    hear(FCC('D', 'f', 'u', 'b'), 0), check("one the decoder refuses: dropped", emitted(1, 6) & 2, 2);
    hear(FCC('d', 'f', 'r', 'm'), HOST_SAYS);
    begin(FCC('d', 'f', 'i', 'n'), ASK, 1, 10, 0), send(), hear(FCC('d', 'f', 'i', 'n'), HOST_SAYS), check("finished", val(ERR), 0);
    follow((frame(1, 7, 1, 0xdd, 0, 0), 1), 7, 1);
    begin(FCC('d', 'f', 'i', 'n'), ASK, 1, 10, 0), send(), hear(FCC('D', 'f', 'u', 'b'), 0);
    check("a frame the decoder swallowed is dropped at the end", emitted(1, 7) & 2, 2), hear(FCC('d', 'f', 'i', 'n'), HOST_SAYS);
    follow((frame(1, 8, 1, 0xdd, 0, 0), 1), 8, 1);
    for (uint32_t i = 0; i < 18; i++) follow((frame(1, 20 + i, 1, 0, 30, 0), 1), 20 + i, 1), emitted(1, 20 + i);
    hear(FCC('D', 'f', 'u', 'b'), 0), check("or when 17 more have come out", emitted(1, 8) & 2, 2);
    uint32_t back = 0;
    for (uint32_t i = 0; i < 100; i++) {
        follow((frame(1, 100 + i, 1, 0, (uint8_t)i, 0), 1), 100 + i, 1);
        emitted(1, 100 + i), back += came_back;
    }
    check("every surface goes back", back, 100);

    /* nonsense */
    memset(say, 0xff, 64), said = 64, check("no boxes: taken, ignored", send(), 0);
    begin(FCC('d', 'f', 'r', 'm'), ASK, 1, 11, 0), put32(box(FCC(',', 's', 'b', 'f'), "=sbf", 20), 1000), send();
    hear(FCC('d', 'f', 'r', 'm'), HOST_SAYS), check("a frame that is none is an error", val(ERR) != 0, 1);
    begin(FCC('d', 'f', 'i', 'n'), ASK, 5, 12, 0), send(), hear(FCC('d', 'f', 'i', 'n'), HOST_SAYS), check("a decoder nobody made", val(ERR) != 0, 1);
    begin(FCC('d', 'c', 'o', 'p'), ASK, 1, 13, 0), send(), hear(FCC('d', 'c', 'o', 'p'), HOST_SAYS), check("a property we do not know", val(ERR), (uint32_t)-12900);

    /* the end of one, and a suspend with another at work */
    follow((frame(1, 300, 1, 0xdd, 0, 0), 1), 300, 1); /* one the decoder never gives back */
    begin(FCC('-', 'd', 'e', 'c'), 0, 1, 0, 0), send();
    check("its surface goes back", given(), 1);
    begin(FCC('D', 'b', 'u', 'f'), GUEST_SAYS, 1, 12345, 2), value(ERR, "=s32", 0), send();
    check("so does one that comes too late", given(), 1), check("the phone's decoder is closed", closed, 1);
    create(2, FCC('a', 'v', 'c', '1'));
    begin(FCC('d', 's', 't', 'a'), ASK, 2, 9, 0), describe(FCC(',', 'f', 'd', 's'), 77), send();
    hear(FCC('D', 'p', 'b', 'a'), 0), hear(FCC('d', 's', 't', 'a'), HOST_SAYS);
    hold = 1, frame(2, 1, 1, 0, 90, 0), follow(2, 1, 2);
    hv_virtio_vt_quiesce(board.vt);
    check("all decoders ended", closed, opened);
    HvStateBuf b;
    hv_sbuf_init(&b);
    check("saved", (uint64_t)hv_virtio_vt_save(board.vt, &b), 0);
    HvStateReader r = {.data = b.data, .len = b.len};
    uint16_t *avail = (uint16_t *)ram(RING + 0x5000) + 1, *done = (uint16_t *)ram(RING + 0x6000) + 1, was[3] = {*avail, *done, taken}; /* the guest's side of the ring */
    hear(FCC('B', 'y', 'e', '!'), 0), check("the surface of the frame on its way goes back", given(), 1);
    *avail = was[0], *done = was[1], taken = was[2];
    check("loaded", (uint64_t)hv_virtio_vt_load(board.vt, &r, 0), 0);
    hear(FCC('B', 'y', 'e', '!'), 0), check("and so after a resume", given(), 1);
    hv_sbuf_free(&b);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
