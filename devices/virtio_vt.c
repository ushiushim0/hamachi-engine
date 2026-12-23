#include "virtio_vt.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vt_codec.h"

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define TOGUEST 1
#define TOHOST 0
#define F_ASK_HOST 1u   /* the guest waits for an answer */
#define F_ASK_GUEST 2u
#define F_HOST_SAYS 4u
#define F_GUEST_SAYS 8u
#define F_MORE 0x10u
#define PROTOCOL 6
#define MAX_IDS 5
#define LENT 128

enum { E_PROPERTY = -12900, E_BAD_DATA = -12909, E_FORMAT = -12910, E_MALFUNCTION = -12911 }; /* VideoToolbox's: with E_FORMAT it tries its next decoder */

typedef struct Msg { /* one on its way: to a thread, or to the guest */
    struct Msg *next;
    uint32_t len, box; /* where 'vtpv' starts */
    uint32_t type, flags;
    uint8_t who[16];
    uint64_t number;
    uint64_t ids[MAX_IDS];
    uint8_t data[];
} Msg;

typedef struct Queue {
    Msg *first, **last;
} Queue;

typedef struct Frame {
    struct Frame *next;
    int64_t key, id;     /* ours for the codec, the guest's */
    uint64_t ask;        /* the number of our question for a picture buffer */
    int answered;        /* 1: there is one, -1: refused, -2: we no longer wait */
    uint8_t uuid[16];
    uint64_t surface;    /* the guest's pool does not use it again until we say 'rels' */
    int taken;           /* its picture (or that there is none) is on its way */
    uint64_t told;       /* the number the guest was told with */
} Frame;

typedef struct Session {
    struct Session *next;
    struct HvVirtioVt *d;
    uint8_t who[16];
    uint32_t fourcc;
    pthread_t thread;
    pthread_cond_t cv;   /* with d->mu */
    Queue work;
    int closing;
    HvVtCodec *codec;
    uint8_t *config;
    uint32_t config_len, width, height;
    Frame *frames;       /* in the order they came */
    int64_t keys;
    Msg *part;           /* a frame that comes in more than one message */
    uint64_t decoded, dropped;
} Session;

struct HvVirtioVt {
    HvVirtio vio;
    HvPvgLite *pvg;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t thread;
    Queue in, out;
    int out_any;         /* atomic: something for poll to do */
    int busy;            /* the dispatcher has a message in hand */
    int greeted;         /* some process asked for the list: it wants to know when the decoders end */
    Session *sessions;
    uint64_t lent[LENT]; /* surfaces the guest keeps mapped for us: until the 'rels' message is in its hands */
    int nlent;
    uint64_t numbers;
    uint64_t frames;
    int log;
};

/* A host without a decoder of its own (android/host/vt_android.c has the phone's). */
__attribute__((weak)) int hv_vt_codec_supported(uint32_t fourcc) { (void)fourcc; return 0; }
__attribute__((weak)) HvVtCodec *hv_vt_codec_open(uint32_t fourcc, const uint8_t *config, uint32_t len, uint32_t width, uint32_t height, HvVtOutput out, void *ctx) {
    (void)fourcc, (void)config, (void)len, (void)width, (void)height, (void)out, (void)ctx;
    return NULL;
}
__attribute__((weak)) int hv_vt_codec_full_range(const HvVtCodec *c) { (void)c; return 0; }
__attribute__((weak)) int hv_vt_codec_decode(HvVtCodec *c, int64_t key, const uint8_t *data, uint32_t len) {
    (void)c, (void)key, (void)data, (void)len;
    return -1;
}
__attribute__((weak)) void hv_vt_codec_close(HvVtCodec *c) { (void)c; }

/* ---- Bytes ---- */

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)), put32(p + 4, (uint32_t)v); }

static const char *name(uint32_t t, char s[5]) {
    for (int i = 0; i < 4; i++) {
        uint8_t c = (uint8_t)(t >> (24 - 8 * i));
        s[i] = c >= 32 && c < 127 ? (char)c : '.';
    }
    s[4] = 0;
    return s;
}

static void push(Queue *q, Msg *m) {
    m->next = NULL;
    if (!q->first) q->last = &q->first;
    *q->last = m;
    q->last = &m->next;
}

static Msg *shift(Queue *q) {
    Msg *m = q->first;
    if (m) q->first = m->next;
    return m;
}

static void drop(Queue *q) {
    for (Msg *m; (m = shift(q)) != NULL;) free(m);
}

/* A parameter of a message, or NULL. */
static const uint8_t *param(const Msg *m, uint32_t want, uint32_t *len) {
    const uint8_t *p = m->data + m->box + 48;
    uint32_t left = m->len - m->box - 48;
    while (left >= 16) {
        uint32_t n = be32(p);
        if (n < 8 || n > left) return NULL;
        if (n >= 16 && be32(p + 4) == FCC('p', 'a', 'r', 'a') && be32(p + 8) == want) {
            *len = n - 16;
            return p + 16;
        }
        p += n, left -= n;
    }
    return NULL;
}

static int64_t number(const Msg *m, uint32_t want, int64_t otherwise) {
    uint32_t n;
    const uint8_t *p = param(m, want, &n);
    return !p ? otherwise : n == 4 ? (int32_t)be32(p) : n == 8 ? (int64_t)be64(p) : otherwise;
}

/* ---- Messages to the guest ---- */

typedef struct Writer { HvStateBuf b; } Writer;

static void start(Writer *w, uint32_t type, uint32_t flags, const uint8_t who[16], uint64_t num) {
    uint8_t h[48] = {0};
    hv_sbuf_init(&w->b);
    put32(h, 48), put32(h + 4, FCC('v', 't', 'p', 'v')), put32(h + 8, type), put32(h + 12, flags);
    if (who) memcpy(h + 16, who, 16);
    put64(h + 32, num);
    hv_sbuf_bytes(&w->b, h, 48);
}

static void add(Writer *w, uint32_t key, const char type[4], const void *data, uint32_t len) {
    uint8_t h[16];
    put32(h, 16 + len), put32(h + 4, FCC('p', 'a', 'r', 'a')), put32(h + 8, key), memcpy(h + 12, type, 4);
    hv_sbuf_bytes(&w->b, h, 16), hv_sbuf_bytes(&w->b, data, len);
}

static void add32(Writer *w, uint32_t key, const char type[4], uint32_t v) {
    uint8_t b[4];
    put32(b, v), add(w, key, type, b, 4);
}

static void add64(Writer *w, uint32_t key, int64_t v) {
    uint8_t b[8];
    put64(b, (uint64_t)v), add(w, key, "=s64", b, 8);
}

static void add_plist(Writer *w, uint32_t key, const char *body) {
    static const char head[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\">", tail[] = "</plist>";
    size_t n = strlen(body);
    char *s = malloc(sizeof head + n + sizeof tail);
    if (!s) { w->b.err = 1; return; }
    memcpy(s, head, sizeof head - 1), memcpy(s + sizeof head - 1, body, n), memcpy(s + sizeof head - 1 + n, tail, sizeof tail);
    add(w, key, "=pls", s, (uint32_t)strlen(s));
    free(s);
}

/* Its parameters, a line each (HV_VT_LOG=3). */
static void dump(const char *way, const uint8_t *p, uint32_t left) {
    while (left >= 16) {
        uint32_t n = be32(p);
        char k[5], t[5];
        if (n < 16 || n > left) break;
        fprintf(stderr, "  %s %s %s %s %u:", way, name(be32(p + 4), t), name(be32(p + 8), k), (char[5]){(char)p[12], (char)p[13], (char)p[14], (char)p[15], 0}, n - 16);
        for (uint32_t i = 16; i < n && i < 16 + 700; i++) fprintf(stderr, n > 32 && p[i] >= 32 && p[i] < 127 ? "%c" : "\\%02x", p[i]);
        fputc('\n', stderr);
        p += n, left -= n;
    }
}

static void put_out(HvVirtioVt *d, Msg *m) { /* d->mu held */
    push(&d->out, m);
    __atomic_store_n(&d->out_any, 1, __ATOMIC_RELEASE);
}

/* d->mu not held. */
static void finish(HvVirtioVt *d, Writer *w) {
    Msg *m = w->b.err ? NULL : malloc(sizeof *m + w->b.len);
    if (m) {
        memset(m, 0, sizeof *m);
        m->len = (uint32_t)w->b.len;
        memcpy(m->data, w->b.data, w->b.len);
        if (d->log > 1) {
            char s[5];
            fprintf(stderr, "virtio-vt: -> %s flags %x number %llu, %u bytes\n", name(be32(m->data + 8), s), be32(m->data + 12),
                    (unsigned long long)be64(m->data + 32), m->len);
            if (d->log > 2) dump("->", m->data + 48, m->len - 48);
        }
        pthread_mutex_lock(&d->mu);
        put_out(d, m);
        pthread_mutex_unlock(&d->mu);
        hv_machine_wake(d->vio.m);
    }
    hv_sbuf_free(&w->b);
}

/* Surfaces we are done with. In a message of its own: the driver takes 'rels' only if it is all there is, and
   passes on nothing of a message that begins with it. */
static void give_back(HvVirtioVt *d, const uint64_t *ids, int n) {
    Msg *m = calloc(1, sizeof *m + 8 + 8 * (size_t)n);
    if (!m) return;
    m->len = 8 + 8 * (uint32_t)n;
    put32(m->data, m->len), put32(m->data + 4, FCC('r', 'e', 'l', 's'));
    for (int i = 0; i < n; i++) put64(m->data + 8 + 8 * i, ids[i]);
    if (d->log > 1) fprintf(stderr, "virtio-vt: -> rels %llu%s\n", (unsigned long long)ids[0], n > 1 ? " and more" : "");
    pthread_mutex_lock(&d->mu);
    put_out(d, m);
    pthread_mutex_unlock(&d->mu);
    hv_machine_wake(d->vio.m);
}

static void answer(Writer *w, const Msg *q) { start(w, q->type, F_HOST_SAYS, q->who, q->number); }

static void answer_err(HvVirtioVt *d, const Msg *q, int32_t err) {
    if (!(q->flags & F_ASK_HOST)) return;
    Writer w;
    answer(&w, q), add32(&w, FCC(',', 'e', 'r', 'r'), "=s32", (uint32_t)err), finish(d, &w);
}

static void answer_dict(HvVirtioVt *d, const Msg *q, uint32_t key, const char *plist) {
    if (!(q->flags & F_ASK_HOST)) return;
    Writer w;
    answer(&w, q), add32(&w, FCC(',', 'e', 'r', 'r'), "=s32", 0), add_plist(&w, key, plist), finish(d, &w);
}

/* ---- Surfaces ---- */

static uint8_t *phys(HvVirtioVt *d, uint64_t pa, uint64_t len) { return hv_phys_ptr(d->vio.m, pa, len); }

/* The page of a surface that holds its byte `at`, from the descriptor's page list (one or two levels: hayate-pvg's flat_list). */
static uint64_t surface_page(HvVirtioVt *d, uint32_t list, uint64_t pages, uint64_t index) {
    if (index >= pages || !(list & 1)) return 0;
    if (pages > 0x1000) {
        const uint32_t *top = (const uint32_t *)phys(d, (uint64_t)(list & ~3u) << 12, 0x4000);
        if (!top || index >> 12 >= 0x1000 || (top[index >> 12] & 3) != 3) return 0;
        list = top[index >> 12], index &= 0xfff;
    }
    const uint32_t *e = (const uint32_t *)phys(d, ((uint64_t)(list & ~3u) << 12) + index * 4, 4);
    return e && (*e & 3) == 1 ? (uint64_t)(*e & ~3u) << 12 : 0;
}

typedef struct Plane {
    uint64_t offset, width, height, row;
} Plane;

/* Copies a picture's plane in, 2 bytes per pixel in the chroma plane. cr: the picture's Cr is apart. */
static int fill(HvVirtioVt *d, uint32_t list, uint64_t pages, const Plane *to, const uint8_t *from, const uint8_t *cr, uint32_t row, uint32_t bytes, uint32_t rows) {
    uint8_t line[16384];
    if (bytes > to->row) bytes = (uint32_t)to->row;
    if (rows > to->height) rows = (uint32_t)to->height;
    if (cr && bytes > sizeof line) return -1;
    uint64_t at_page = ~0ull, pa = 0;
    uint8_t *page = NULL;
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *s = from + (size_t)y * row;
        if (cr) {
            const uint8_t *r = cr + (size_t)y * row;
            for (uint32_t x = 0; x < bytes / 2; x++) line[2 * x] = s[x], line[2 * x + 1] = r[x];
            s = line;
        }
        uint64_t at = to->offset + y * to->row;
        for (uint32_t done = 0; done < bytes;) {
            uint32_t in = (uint32_t)(at & 0x3fff), n = 0x4000 - in < bytes - done ? 0x4000 - in : bytes - done;
            if (at >> 14 != at_page) {
                if (page) hv_dma_written(d->vio.m, pa, 0x4000);
                at_page = at >> 14;
                pa = surface_page(d, list, pages, at_page);
                page = pa ? phys(d, pa, 0x4000) : NULL;
                if (!page) return -1;
            }
            memcpy(page + in, s + done, n);
            done += n, at += n;
        }
    }
    if (page) hv_dma_written(d->vio.m, pa, 0x4000);
    return 0;
}

static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int show(HvVirtioVt *d, uint64_t mapping, const HvVtPicture *p) {
    const uint8_t *s = hv_pvg_lite_surface(d->pvg, (uint32_t)mapping);
    if (!s) return -1;
    uint8_t desc[0x400];
    memcpy(desc, s, sizeof desc);
    uint32_t list = le32(desc), first = le32(desc + 0x60);
    uint64_t pages = (le64(desc + 0x18) + first + 0x3fff) >> 14;
    if (d->log && d->frames < 3) {
        char f[5];
        fprintf(stderr, "virtio-vt: surface %llu %s %llux%llu row %llu size %llx first %x planes %u; picture %ux%u rows %u %u\n", (unsigned long long)mapping,
                name(le32(desc + 4), f), (unsigned long long)le64(desc + 0x20), (unsigned long long)le64(desc + 0x28), (unsigned long long)le64(desc + 0x30),
                (unsigned long long)le64(desc + 0x18), first, desc[0x3e], p->width, p->height, p->y_row, p->uv_row);
    }
    if (desc[0x3e] < 2) return -1;
    Plane pl[2];
    for (int i = 0; i < 2; i++) {
        const uint8_t *q = desc + 0x80 + 0x80 * i;
        pl[i] = (Plane){le64(q + 8), le64(q + 0x20), le64(q + 0x28), le64(q + 0x30)};
        if (!pl[i].row || pl[i].offset + pl[i].row * pl[i].height > pages << 14) return -1;
    }
    if (fill(d, list, pages, &pl[0], p->y, NULL, p->y_row, p->width, p->height) != 0) return -1;
    return fill(d, list, pages, &pl[1], p->uv, p->v, p->uv_row, (p->width + 1) & ~1u, (p->height + 1) / 2);
}

/* ---- A decoder ---- */

static void until(struct timespec *t, int ms) {
    clock_gettime(CLOCK_REALTIME, t);
    t->tv_sec += ms / 1000, t->tv_nsec += (long)(ms % 1000) * 1000000;
    if (t->tv_nsec >= 1000000000) t->tv_sec++, t->tv_nsec -= 1000000000;
}

static void forget(Session *s, Frame *f) { /* d->mu held */
    for (Frame **p = &s->frames; *p; p = &(*p)->next)
        if (*p == f) {
            *p = f->next;
            free(f);
            pthread_cond_broadcast(&s->cv);
            return;
        }
}

/* A frame is done, on the codec's thread (or the decoder's own, if the codec never took it). */
static void output(void *ctx, int64_t key, const HvVtPicture *pic) {
    Session *s = ctx;
    HvVirtioVt *d = s->d;
    struct timespec t;
    until(&t, 1000);
    pthread_mutex_lock(&d->mu);
    Frame *f = s->frames;
    while (f && f->key != key) f = f->next;
    if (!f || f->taken) {
        pthread_mutex_unlock(&d->mu);
        return;
    }
    f->taken = 1; /* this thread's from here on, until the guest has been told */
    while (!f->answered && !s->closing)
        if (pthread_cond_timedwait(&s->cv, &d->mu, &t) == ETIMEDOUT) break;
    int have = f->answered > 0;
    if (!f->answered) f->answered = -2;
    uint64_t surface = f->surface;
    pthread_mutex_unlock(&d->mu);
    int ok = pic && have && show(d, surface, pic) == 0;
    Writer w;
    uint64_t num = __atomic_add_fetch(&d->numbers, 1, __ATOMIC_RELAXED);
    start(&w, FCC('D', 'e', 'm', 't'), F_ASK_GUEST, s->who, num);
    add64(&w, FCC(',', 'f', 'r', 'm'), f->id);
    add32(&w, FCC(',', 'e', 'r', 'r'), "=s32", (uint32_t)(ok || !pic ? 0 : E_MALFUNCTION));
    add32(&w, FCC(',', 'i', 'n', 'f'), "=u32", ok ? 1 : 3); /* asynchronous; dropped */
    if (ok) add(&w, FCC(',', 'u', 'u', 'i'), "=uui", f->uuid, 16);
    if (!ok && have) { /* the buffer goes back unused */
        Writer g;
        start(&g, FCC('D', 'f', 'u', 'b'), 0, s->who, 0);
        add(&g, FCC(',', 'u', 'u', 'i'), "=+iu", f->uuid, 16);
        finish(d, &g);
    }
    pthread_mutex_lock(&d->mu);
    f->told = num, f->surface = 0;
    if (ok) s->decoded++, d->frames++;
    else s->dropped++;
    if (!ok && d->log) fprintf(stderr, "virtio-vt: frame %lld lost (picture %d, buffer %d)\n", (long long)f->id, pic != NULL, have);
    pthread_mutex_unlock(&d->mu);
    finish(d, &w);
    if (have) give_back(d, &surface, 1);
}

/* The codec will not give these any more: the first one before `key` that has not come out. */
static int64_t missing(Session *s, int64_t key) {
    int64_t k = 0;
    pthread_mutex_lock(&s->d->mu);
    for (Frame *f = s->frames; f && !k && f->key < key; f = f->next)
        if (!f->taken) k = f->key;
    pthread_mutex_unlock(&s->d->mu);
    return k;
}

/* What the codec calls. A decoder holds 16 pictures at most: a frame that far behind was swallowed (its reference
   was missing), and VideoToolbox would wait for it for ever. */
static void came_out(void *ctx, int64_t key, const HvVtPicture *pic) {
    output(ctx, key, pic);
    for (int64_t k; (k = missing(ctx, key - 17)) != 0;) output(ctx, k, NULL);
}

/* Until the guest has taken every frame, or this one. */
static void settle(Session *s, int64_t key, int ms) {
    struct timespec t;
    until(&t, ms);
    pthread_mutex_lock(&s->d->mu);
    for (;;) {
        Frame *f = s->frames;
        while (key && f && f->key != key) f = f->next;
        if (!f || s->closing || pthread_cond_timedwait(&s->cv, &s->d->mu, &t) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&s->d->mu);
}

/* An ImageDescription's size and the record of its codec: avcC, hvcC, vpcC or av1C. */
static const uint8_t *description(const uint8_t *p, uint32_t len, uint32_t *fourcc, uint32_t *w, uint32_t *h, uint32_t *n) {
    if (!p || len < 86) return NULL;
    *fourcc = be32(p + 4);
    *w = (uint32_t)p[32] << 8 | p[33], *h = (uint32_t)p[34] << 8 | p[35];
    for (uint32_t at = 86; at + 8 <= len;) {
        uint32_t size = be32(p + at), type = be32(p + at + 4);
        if (size < 8 || size > len - at) break;
        if (type == FCC('a', 'v', 'c', 'C') || type == FCC('h', 'v', 'c', 'C') || type == FCC('v', 'p', 'c', 'C') || type == FCC('a', 'v', '1', 'C')) {
            *n = size - 8;
            return p + at + 8;
        }
        at += size;
    }
    return NULL;
}

static int can_take(const uint8_t *fds, uint32_t len) {
    uint32_t f, w, h, n;
    const uint8_t *c = description(fds, len, &f, &w, &h, &n);
    /* 8 bits 4:2:0 only: the profile says so in the first bytes of an avcC (Baseline, Main, High), a vpcC and an av1C by themselves. */
    if (!c || n < 4 || !w || !h || w > 4096 || h > 4096) return 0;
    if (f == FCC('a', 'v', 'c', '1')) return n >= 7 && (c[1] == 66 || c[1] == 77 || c[1] == 100);
    if (f == FCC('v', 'p', '0', '9')) return n >= 8 && c[0] == 1 && c[4] == 0 && c[6] >> 4 == 8 && (c[6] >> 1 & 7) <= 1;
    if (f == FCC('a', 'v', '0', '1')) return c[0] == 0x81 && c[1] >> 5 == 0 && (c[2] & 0x7c) == 0x0c; /* Main, 8 bits, colour, both halved */
    return f == FCC('h', 'v', 'c', '1') && n > 22 && (c[1] & 0x1f) == 1;
}

static void start_session(Session *s, const Msg *m) {
    HvVirtioVt *d = s->d;
    uint32_t len, f = 0, w = 0, h = 0, n = 0;
    const uint8_t *fds = param(m, FCC(',', 'f', 'd', 's'), &len), *c = fds ? description(fds, len, &f, &w, &h, &n) : NULL;
    if (!c || !can_take(fds, len)) {
        if (d->log) fprintf(stderr, "virtio-vt: cannot take this video (%u bytes of description, %ux%u)\n", fds ? len : 0, w, h);
        for (uint32_t i = 0; d->log && fds && i < len && i < 512; i++) fprintf(stderr, i + 1 < len && i < 511 ? "%02x" : "%02x\n", fds[i]);
        answer_err(d, m, E_FORMAT);
        return;
    }
    if (s->codec) hv_vt_codec_close(s->codec), s->codec = NULL;
    free(s->config);
    s->config = malloc(n);
    if (s->config) memcpy(s->config, c, n);
    s->config_len = n, s->width = w, s->height = h;
    s->codec = s->config ? hv_vt_codec_open(f, c, n, w, h, came_out, s) : NULL;
    if (d->log) fprintf(stderr, "virtio-vt: decoder for %ux%u %s\n", w, h, s->codec ? "ready" : "failed");
    if (s->codec) {
        char dict[640];
        snprintf(dict, sizeof dict,
                 "<dict><key>PixelFormatType</key><array><integer>%u</integer></array><key>Width</key><integer>%u</integer>"
                 "<key>Height</key><integer>%u</integer><key>BytesPerRowAlignment</key><integer>64</integer>"
                 "<key>IOSurfaceProperties</key><dict/></dict>", hv_vt_codec_full_range(s->codec) ? FCC('4', '2', '0', 'f') : FCC('4', '2', '0', 'v'), w, h);
        Writer a;
        start(&a, FCC('D', 'p', 'b', 'a'), 0, s->who, 0);
        add_plist(&a, FCC(',', 'p', 'b', 'a'), dict);
        finish(d, &a);
    }
    answer_err(d, m, s->codec ? 0 : E_MALFUNCTION);
}

/* The frame's bytes in a serialized sample buffer: {u32 size, 'sbuf', atoms}, 'sdat' among them. */
static const uint8_t *sample_data(const uint8_t *p, uint32_t len, uint32_t *n) {
    if (len < 8) return NULL;
    uint32_t size = be32(p);
    if (be32(p + 4) != FCC('s', 'b', 'u', 'f') || size < 8 || size > len) return NULL;
    for (uint32_t at = 8; at + 8 <= size;) {
        uint32_t a = be32(p + at);
        if (a < 8 || a > size - at) return NULL;
        if (be32(p + at + 4) == FCC('s', 'd', 'a', 't')) {
            *n = a - 8;
            return p + at + 8;
        }
        at += a;
    }
    return NULL;
}

static void decode(Session *s, Msg *m) {
    HvVirtioVt *d = s->d;
    uint32_t n = 0, size = 0;
    const uint8_t *sbf = param(m, FCC(',', 's', 'b', 'f'), &n);
    if (s->part || m->flags & F_MORE) { /* the sample goes on in the next message: its bytes one after the other */
        uint32_t had = s->part ? s->part->len : 0;
        Msg *all = realloc(s->part, sizeof *all + had + n);
        if (!all) return;
        if (n) memcpy(all->data + had, sbf, n);
        all->len = had + n;
        s->part = all;
        if (m->flags & F_MORE) return;
        sbf = all->data, n = all->len;
    }
    const uint8_t *data = sbf ? sample_data(sbf, n, &size) : NULL;
    int64_t key = 0;
    uint32_t how = (uint32_t)number(m, FCC(',', 'd', 'f', 'l'), 1);
    int err = !s->codec ? E_MALFUNCTION : !data ? E_BAD_DATA : 0;
    if (!err) {
        Frame *f = calloc(1, sizeof *f), **at;
        if (!f) return;
        Writer w;
        f->id = number(m, FCC(',', 'f', 'r', 'm'), 0);
        f->ask = __atomic_add_fetch(&d->numbers, 1, __ATOMIC_RELAXED);
        start(&w, FCC('D', 'b', 'u', 'f'), F_ASK_GUEST, s->who, f->ask);
        add64(&w, FCC(',', 'f', 'r', 'm'), f->id);
        pthread_mutex_lock(&d->mu);
        key = f->key = ++s->keys;
        for (at = &s->frames; *at; at = &(*at)->next) {}
        *at = f;
        pthread_mutex_unlock(&d->mu);
        finish(d, &w);
        if (hv_vt_codec_decode(s->codec, key, data, size) != 0) output(s, key, NULL); /* told as dropped */
        if (!(how & 1)) settle(s, key, 1000); /* asked to be there when this returns */
    }
    free(s->part);
    s->part = NULL;
    if (m->flags & F_ASK_HOST) {
        Writer w;
        answer(&w, m);
        add32(&w, FCC(',', 'e', 'r', 'r'), "=s32", (uint32_t)err);
        add32(&w, FCC(',', 'i', 'n', 'f'), "=u32", err ? 0 : 1);
        finish(d, &w);
    }
}

static void session_message(Session *s, Msg *m) {
    HvVirtioVt *d = s->d;
    uint32_t n;
    const uint8_t *p;
    switch (m->type) {
    case FCC('d', 'c', 'a', 'n'): {
        p = param(m, FCC(',', 'f', 'd', 's'), &n);
        uint32_t f, w, h, cn = 0;
        const uint8_t *c = p ? description(p, n, &f, &w, &h, &cn) : NULL;
        int same = c && can_take(p, n) && (!s->codec || (cn == s->config_len && w == s->width && h == s->height && !memcmp(c, s->config, cn)));
        Writer a;
        answer(&a, m), add32(&a, FCC(',', 'c', 'a', 'n'), "=s32", (uint32_t)same), finish(d, &a);
        break;
    }
    case FCC('d', 's', 't', 'a'): start_session(s, m); break;
    case FCC('d', 'f', 'r', 'm'): decode(s, m); break;
    case FCC('d', 'f', 'i', 'n'):
        settle(s, 0, 500);
        for (int64_t k; (k = missing(s, s->keys + 1)) != 0;) output(s, k, NULL);
        answer_err(d, m, 0);
        break;
    case FCC('d', 's', 'u', 'p'): answer_dict(d, m, FCC(',', 's', 'u', 'p'), "<dict/>"); break;
    case FCC('d', 's', 'a', 'v'): answer_dict(d, m, FCC(',', 'p', 'r', 'o'), "<dict/>"); break;
    case FCC('d', 'm', 'u', 'l'): case FCC('d', 'i', 'n', 'v'): answer_err(d, m, 0); break;
    case FCC('d', 's', 't', 's'): answer_err(d, m, E_FORMAT); break; /* an image in tiles (HEIC): the Mac's own */
    default: answer_err(d, m, E_PROPERTY); break;
    }
}

static void *session_thread(void *arg) {
    Session *s = arg;
    HvVirtioVt *d = s->d;
    pthread_mutex_lock(&d->mu);
    for (;;) {
        while (!s->work.first && !s->closing) pthread_cond_wait(&s->cv, &d->mu);
        if (s->closing) break;
        Msg *m = shift(&s->work);
        pthread_mutex_unlock(&d->mu);
        session_message(s, m);
        free(m);
        pthread_mutex_lock(&d->mu);
    }
    pthread_mutex_unlock(&d->mu);
    return NULL;
}

static Session *find(HvVirtioVt *d, const uint8_t who[16]) { /* d->mu held */
    for (Session *s = d->sessions; s; s = s->next)
        if (!memcmp(s->who, who, 16)) return s;
    return NULL;
}

/* Takes a decoder off the list and ends it; the surfaces it had been given go back to the guest. */
static void end_session(HvVirtioVt *d, const uint8_t who[16], int tell) {
    pthread_mutex_lock(&d->mu);
    Session *s = find(d, who);
    if (!s) {
        pthread_mutex_unlock(&d->mu);
        return;
    }
    s->closing = 1;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&d->mu);
    pthread_join(s->thread, NULL);
    if (s->codec) hv_vt_codec_close(s->codec);
    pthread_mutex_lock(&d->mu);
    for (Session **p = &d->sessions; *p; p = &(*p)->next)
        if (*p == s) {
            *p = s->next;
            break;
        }
    pthread_mutex_unlock(&d->mu);
    if (d->log) fprintf(stderr, "virtio-vt: decoder ended: %llu frames, %llu dropped\n", (unsigned long long)s->decoded, (unsigned long long)s->dropped);
    for (Frame *f = s->frames; f && tell; f = f->next)
        if (f->answered > 0 && f->surface) give_back(d, &f->surface, 1);
    drop(&s->work);
    for (Frame *f = s->frames, *next; f; f = next) next = f->next, free(f);
    free(s->part), free(s->config);
    pthread_cond_destroy(&s->cv);
    free(s);
}

static int new_session(HvVirtioVt *d, const Msg *m) {
    uint32_t fourcc = (uint32_t)number(m, FCC(',', 'c', 'o', 'd'), 0);
    if (!hv_vt_codec_supported(fourcc)) return E_FORMAT;
    Session *s = calloc(1, sizeof *s);
    if (!s) return E_MALFUNCTION;
    s->d = d, s->fourcc = fourcc;
    memcpy(s->who, m->who, 16);
    pthread_cond_init(&s->cv, NULL);
    pthread_mutex_lock(&d->mu);
    int twice = find(d, m->who) != NULL;
    if (!twice && pthread_create(&s->thread, NULL, session_thread, s) == 0) s->next = d->sessions, d->sessions = s;
    else twice = 1;
    pthread_mutex_unlock(&d->mu);
    if (twice) {
        pthread_cond_destroy(&s->cv);
        free(s);
        return E_MALFUNCTION;
    }
    return 0;
}

/* ---- What the guest says ---- */

/* The guest's answer to a question of ours. */
static void guest_says(HvVirtioVt *d, const Msg *m) {
    uint64_t surface = m->type == FCC('D', 'b', 'u', 'f') ? m->ids[0] : 0;
    pthread_mutex_lock(&d->mu);
    Session *s = find(d, m->who);
    Frame *f = s ? s->frames : NULL;
    if (m->type == FCC('D', 'b', 'u', 'f')) {
        while (f && f->ask != m->number) f = f->next;
        uint32_t n;
        const uint8_t *u = param(m, FCC(',', 'u', 'u', 'i'), &n);
        if (f && f->answered) f = NULL; /* too late */
        if (f && !number(m, FCC(',', 'e', 'r', 'r'), -1) && u && n == 16 && surface) {
            memcpy(f->uuid, u, 16);
            f->surface = surface, f->answered = 1;
            surface = 0;
        } else if (f) {
            f->answered = -1;
            fprintf(stderr, "virtio-vt: no picture buffer (error %lld, surface %llu)\n", (long long)number(m, FCC(',', 'e', 'r', 'r'), -1), (unsigned long long)m->ids[0]);
        }
        if (s) pthread_cond_broadcast(&s->cv);
    } else if (m->type == FCC('D', 'e', 'm', 't')) {
        while (f && f->told != m->number) f = f->next;
        if (f) forget(s, f);
    }
    pthread_mutex_unlock(&d->mu);
    if (surface) give_back(d, &surface, 1);
}

static void list_decoders(HvVirtioVt *d, const Msg *m) {
    char list[2048] = "<array>";
    static const struct { uint32_t fourcc; const char *id, *type, *name; } KINDS[] = {
        {FCC('a', 'v', 'c', '1'), "hamachi.videodecoder.h264", "avc1", "Hamachi H.264"},
        {FCC('h', 'v', 'c', '1'), "hamachi.videodecoder.hevc", "hvc1", "Hamachi HEVC"},
        /* YouTube sends Safari VP9 also where the Mac has no decoder for it, and WebKit then decodes on the CPUs. */
        {FCC('v', 'p', '0', '9'), "hamachi.videodecoder.vp9", "vp09", "Hamachi VP9"},
        {FCC('a', 'v', '0', '1'), "hamachi.videodecoder.av1", "av01", "Hamachi AV1"},
    };
    for (size_t i = 0; i < sizeof KINDS / sizeof KINDS[0]; i++) {
        if (!hv_vt_codec_supported(KINDS[i].fourcc)) continue;
        size_t n = strlen(list);
        snprintf(list + n, sizeof list - n,
                 "<dict><key>CMClassImplementationID</key><string>%s</string><key>CMClassImplementationName</key><string>%s</string>"
                 "<key>VTCodecType</key><string>%s</string><key>VTRating</key><integer>300</integer><key>IsPreferredInternalPlugin</key><true/></dict>",
                 KINDS[i].id, KINDS[i].name, KINDS[i].type);
    }
    strcat(list, "</array>");
    Writer w;
    answer(&w, m);
    add_plist(&w, FCC(',', 'd', 'e', 'c'), list);
    add32(&w, FCC(',', 'v', 'e', 'r'), "=u32", PROTOCOL);
    finish(d, &w);
}

/* What VTCopyHEVCDecoderCapabilitiesDictionary and its like say: a page that asks whether this Mac plays HEVC gets its
   answer from here. Only what can_take() takes; levels up to 5.1, which is 4K at 60. */
static void capabilities(HvVirtioVt *d, const Msg *m) {
    uint32_t f = (uint32_t)number(m, FCC(',', 'c', 'o', 'd'), 0);
    int hevc = f == FCC('h', 'v', 'c', '1'), level = hevc ? 153 : f == FCC('a', 'v', '0', '1') ? 13 : 51;
    if ((!hevc && f != FCC('a', 'v', '0', '1') && f != FCC('v', 'p', '0', '9')) || !hv_vt_codec_supported(f)) {
        answer_err(d, m, E_FORMAT);
        return;
    }
    char dict[1024];
    snprintf(dict, sizeof dict,
             "<dict><key>VTSupportedProfiles</key><array><integer>%d</integer></array><key>VTPerProfileSupport</key><dict><key>%d</key>"
             "<dict><key>VTIsHardwareAccelerated</key><true/><key>VTMaxDecodeLevel</key><integer>%d</integer><key>VTMaxPlaybackLevel</key>"
             "<integer>%d</integer>%s</dict></dict></dict>", hevc, hevc, level, level,
             hevc ? "" : "<key>VTColorDepth</key><array><string>08</string></array><key>VTChromaSubsampling</key><array><string>110</string>"
                         "<string>111</string><string>112</string></array>");
    Writer w;
    answer(&w, m);
    add_plist(&w, FCC(',', 'd', 'c', 'a'), dict);
    add32(&w, FCC(',', 'v', 'e', 'r'), "=u32", PROTOCOL);
    finish(d, &w);
}

static void message(HvVirtioVt *d, Msg *m) {
    char s[5];
    if (d->log > 1 || (d->log && m->type != FCC('d', 'f', 'r', 'm') && !(m->flags & F_GUEST_SAYS)))
        fprintf(stderr, "virtio-vt: <- %s flags %x number %llu, %u bytes, surface %llu\n", name(m->type, s), m->flags, (unsigned long long)m->number, m->len, (unsigned long long)m->ids[0]);
    if (d->log > 2) dump("<-", m->data + m->box + 48, m->len - m->box - 48);
    if (m->flags & F_GUEST_SAYS) {
        guest_says(d, m);
        free(m);
        return;
    }
    switch (m->type) {
    case FCC('d', 'e', 'c', 's'):
        d->greeted = 1;
        list_decoders(d, m);
        break;
    case FCC('e', 'n', 'c', 's'): case FCC('m', 'e', 'p', 's'): { /* no encoders, no motion estimation */
        Writer w;
        answer(&w, m);
        add_plist(&w, m->type == FCC('e', 'n', 'c', 's') ? FCC(',', 'e', 'n', 'c') : FCC(',', 'm', 'e', 'p'), "<array/>");
        add32(&w, FCC(',', 'v', 'e', 'r'), "=u32", PROTOCOL);
        finish(d, &w);
        break;
    }
    case FCC('d', 'c', 'a', 'p'): capabilities(d, m); break;
    case FCC('+', 'd', 'e', 'c'): {
        int err = new_session(d, m);
        Writer w;
        answer(&w, m);
        add32(&w, FCC(',', 'e', 'r', 'r'), "=s32", (uint32_t)err);
        add32(&w, FCC(',', 'v', 'e', 'r'), "=u32", PROTOCOL);
        add_plist(&w, FCC(',', 'h', 'i', 'n'), "<dict/>");
        finish(d, &w);
        break;
    }
    case FCC('-', 'd', 'e', 'c'): case FCC('-', 'u', 'u', 'i'): end_session(d, m->who, 1); break;
    case FCC('-', 'a', 'l', 'l'): break;
    default: {
        pthread_mutex_lock(&d->mu);
        Session *t = find(d, m->who);
        if (t) {
            push(&t->work, m);
            pthread_cond_broadcast(&t->cv);
        }
        pthread_mutex_unlock(&d->mu);
        if (t) return; /* its own now */
        if (d->log) fprintf(stderr, "virtio-vt: %s for nobody\n", name(m->type, s));
        answer_err(d, m, E_PROPERTY);
    }
    }
    free(m);
}

static void *dispatcher(void *arg) {
    HvVirtioVt *d = arg;
    pthread_mutex_lock(&d->mu);
    for (;;) {
        Msg *m = shift(&d->in);
        if (!m) {
            d->busy = 0;
            pthread_cond_broadcast(&d->cv);
            pthread_cond_wait(&d->cv, &d->mu);
            continue;
        }
        d->busy = 1;
        pthread_mutex_unlock(&d->mu);
        message(d, m);
        pthread_mutex_lock(&d->mu);
    }
    return NULL;
}

/* ---- The queues ---- */

static void lend(HvVirtioVt *d, uint64_t id) { /* d->mu held, here and below */
    for (int i = 0; i < d->nlent; i++)
        if (d->lent[i] == id) return;
    if (d->nlent < LENT) d->lent[d->nlent++] = id;
}

static void returned(HvVirtioVt *d, const Msg *m) {
    if (m->len < 8 || be32(m->data + 4) != FCC('r', 'e', 'l', 's')) return;
    for (uint32_t at = 8; at + 8 <= be32(m->data) && at + 8 <= m->len; at += 8)
        for (int i = 0; i < d->nlent; i++)
            if (d->lent[i] == be64(m->data + at)) {
                d->lent[i] = d->lent[--d->nlent];
                break;
            }
}

/* Every decoder is gone, and we have no surface any more. */
static void say_bye(HvVirtioVt *d) {
    Writer w;
    if (d->nlent) give_back(d, d->lent, d->nlent);
    start(&w, FCC('B', 'y', 'e', '!'), 0, NULL, 0), finish(d, &w);
}

static int parse(Msg *m) {
    for (uint32_t at = 0; m->len - at >= 8;) {
        const uint8_t *p = m->data + at;
        uint32_t n = be32(p), type = be32(p + 4);
        if (n < 8 || n > m->len - at) return -1;
        if (type == FCC('s', 'u', 'b', 's'))
            for (uint32_t i = 0; i < MAX_IDS && 16 + 8 * i <= n; i++) m->ids[i] = be64(p + 8 + 8 * i);
        if (type == FCC('v', 't', 'p', 'v')) {
            if (n < 48) return -1;
            m->box = at;
            m->type = be32(p + 8), m->flags = be32(p + 12), m->number = be64(p + 32);
            memcpy(m->who, p + 16, 16);
            return 0;
        }
        at += n;
    }
    return -1;
}

static void notify(HvVirtio *v, int q) {
    HvVirtioVt *d = v->dev;
    if (q == TOGUEST) {
        hv_virtio_vt_poll(d);
        return;
    }
    static HvVirtqElem e; /* device lock held */
    int got, any = 0;
    while ((got = hv_virtq_pop(v, q, &e)) != 0) {
        uint32_t len = 0, status = 1;
        for (int i = 0; got > 0 && i < e.nseg; i++)
            if (!e.seg[i].write) len += e.seg[i].len;
        Msg *m = got > 0 && len >= 48 && len <= 16u << 20 ? malloc(sizeof *m + len) : NULL;
        if (m) {
            memset(m, 0, sizeof *m);
            m->len = hv_virtq_read(v, &e, 0, m->data, len);
            status = 0;
            if (parse(m) != 0) { /* the driver's status is for the way here, not for what it says */
                if (d->log) fprintf(stderr, "virtio-vt: a message of %u bytes makes no sense\n", len);
                free(m);
            } else {
                pthread_mutex_lock(&d->mu);
                for (int i = 0; i < MAX_IDS; i++)
                    if (m->ids[i]) lend(d, m->ids[i]);
                push(&d->in, m);
                d->busy = 1;
                pthread_cond_broadcast(&d->cv);
                pthread_mutex_unlock(&d->mu);
            }
        } else fprintf(stderr, "virtio-vt: message of %u bytes in %d pieces refused\n", len, e.nseg);
        hv_virtq_write(v, &e, 0, &status, 4);
        hv_virtq_push(v, q, &e, 4);
        any = 1;
    }
    if (any) hv_virtio_interrupt(v);
}

void hv_virtio_vt_poll(HvVirtioVt *d) {
    if (!d || !__atomic_load_n(&d->out_any, __ATOMIC_ACQUIRE)) return;
    HvVirtio *v = &d->vio;
    if (!(v->status & 4)) return;
    static HvVirtqElem e;
    int any = 0;
    pthread_mutex_lock(&d->mu);
    while (d->out.first && hv_virtq_pop(v, TOGUEST, &e) > 0) {
        Msg *m = shift(&d->out);
        uint32_t n = hv_virtq_write(v, &e, 0, m->data, m->len);
        if (n < m->len) fprintf(stderr, "virtio-vt: a message of %u bytes cut to %u\n", m->len, n);
        hv_virtq_push(v, TOGUEST, &e, n);
        returned(d, m);
        free(m);
        any = 1;
    }
    if (!d->out.first) __atomic_store_n(&d->out_any, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&d->mu);
    if (any) hv_virtio_interrupt(v);
}

HvVirtioVt *hv_virtio_vt_create(HvMachine *m, HvPcie *bus, HvPvgLite *pvg) {
    if (!hv_vt_codec_supported(FCC('a', 'v', 'c', '1'))) return NULL;
    HvVirtioVt *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    HvVirtio *v = &d->vio;
    hv_virtio_init(v, m, 3, 0x088000, 2, 0);
    uint16_t vendor = 0x106b, device = 0x1a03;
    memcpy(v->pci.config + 0, &vendor, 2);
    memcpy(v->pci.config + 2, &device, 2);
    v->dev = d;
    v->notify = notify;
    d->pvg = pvg;
    d->log = getenv("HV_VT_LOG") ? atoi(getenv("HV_VT_LOG")) : 0;
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->cv, NULL);
    if (pthread_create(&d->thread, NULL, dispatcher, d) != 0) {
        free(d);
        return NULL;
    }
    hv_pcie_attach(bus, &v->pci);
    return d;
}

uint64_t hv_virtio_vt_frames(HvVirtioVt *d) { return d ? d->frames : 0; }

/* ---- Suspending ---- */

void hv_virtio_vt_quiesce(HvVirtioVt *d) {
    if (!d) return;
    pthread_mutex_lock(&d->mu);
    drop(&d->in);
    while (d->busy) pthread_cond_wait(&d->cv, &d->mu);
    while (d->sessions) {
        uint8_t who[16];
        memcpy(who, d->sessions->who, 16);
        pthread_mutex_unlock(&d->mu);
        end_session(d, who, 0);
        pthread_mutex_lock(&d->mu);
    }
    drop(&d->out);
    __atomic_store_n(&d->out_any, 0, __ATOMIC_RELEASE);
    int tell = d->greeted;
    pthread_mutex_unlock(&d->mu);
    if (tell) say_bye(d); /* what the guest reads first when it goes on, here or after a resume */
}

int hv_virtio_vt_save(HvVirtioVt *d, HvStateBuf *b) {
    if (!d || !b || hv_virtio_save(&d->vio, b) != 0) return -1;
    hv_sbuf_u32(b, (uint32_t)d->greeted);
    hv_sbuf_u32(b, (uint32_t)d->nlent);
    for (int i = 0; i < d->nlent; i++) hv_sbuf_u64(b, d->lent[i]);
    return b->err ? -1 : 0;
}

int hv_virtio_vt_load(HvVirtioVt *d, HvStateReader *r, int dry_run) {
    if (!d || !r || hv_virtio_load(&d->vio, r, dry_run) != 0) return -1;
    uint32_t greeted = hv_sread_u32(r);
    uint32_t n = hv_sread_u32(r);
    uint64_t lent[LENT];
    if (r->err || greeted > 1 || n > LENT) return -1;
    for (uint32_t i = 0; i < n; i++) lent[i] = hv_sread_u64(r);
    if (r->err) return -1;
    if (dry_run) return 0;
    d->greeted = (int)greeted, d->nlent = (int)n;
    memcpy(d->lent, lent, n * sizeof lent[0]);
    if (greeted) say_bye(d);
    return 0;
}
