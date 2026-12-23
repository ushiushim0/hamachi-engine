/* The phone's hardware video decoder (MediaCodec) for devices/virtio_vt.c. */
#include "vt_codec.h"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define YUV420_PLANAR 19
#define YUV420_SEMIPLANAR 21

struct HvVtCodec {
    AMediaCodec *mc;
    pthread_t thread;
    int closing, failed;  /* atomic */
    uint32_t prefix;      /* bytes of a NAL's length; 0: a frame goes in as it is */
    HvVtOutput out;
    void *ctx;
    int log;
    int full;             /* levels 0-255 */
    int32_t color, row, slice, left, top, right, bottom;
};

/* ---- The sequence's parameters, made to say that frames come out in the order they go in ----
   VideoToolbox takes each frame as it is decoded and puts them in order itself, and it may wait for one
   before it gives the next. A decoder that holds frames back to order them would then wait for ever. */

typedef struct Bits {
    const uint8_t *p;
    uint32_t n, at; /* bits */
} Bits;

static uint32_t bit(Bits *b) {
    uint32_t v = b->at < b->n ? b->p[b->at >> 3] >> (7 - (b->at & 7)) & 1 : 0;
    b->at++;
    return v;
}
static uint32_t bits(Bits *b, int n) {
    uint32_t v = 0;
    while (n--) v = v << 1 | bit(b);
    return v;
}
static uint32_t ue(Bits *b) {
    int z = 0;
    while (!bit(b) && z < 32 && b->at < b->n) z++;
    return z ? (uint32_t)((1ull << z) - 1 + bits(b, z)) : 0;
}
static int32_t se(Bits *b) {
    uint32_t v = ue(b);
    return v & 1 ? (int32_t)(v / 2 + 1) : -(int32_t)(v / 2);
}

typedef struct Out {
    uint8_t p[1024];
    uint32_t at;
} Out;

static void put(Out *o, uint32_t v, int n) {
    while (n--) {
        if (o->at < sizeof o->p * 8) {
            if (!(o->at & 7)) o->p[o->at >> 3] = 0;
            o->p[o->at >> 3] |= (uint8_t)((v >> n & 1) << (7 - (o->at & 7)));
        }
        o->at++;
    }
}
static void put_ue(Out *o, uint32_t v) {
    int n = 32 - __builtin_clz(v + 1);
    put(o, 0, n - 1), put(o, v + 1, n);
}

static void scaling_list(Bits *b, int size) {
    int last = 8, next = 8;
    for (int i = 0; i < size; i++) {
        if (next) next = (last + se(b) + 256) & 255;
        last = next ? next : last;
    }
}
static void hrd(Bits *b) {
    uint32_t n = ue(b);
    bits(b, 8);
    for (uint32_t i = 0; i <= n && i < 32; i++) ue(b), ue(b), bit(b);
    bits(b, 20);
}

/* nal: an H.264 SPS as it is in the file. Writes the changed one and returns its length, or 0. */
static uint32_t no_reordering(const uint8_t *nal, uint32_t len, uint8_t *to, uint32_t room, int *full) {
    uint8_t raw[512];
    uint32_t n = 0, zeros = 0;
    if (len < 5 || len > sizeof raw) return 0;
    for (uint32_t i = 0; i < len; i++) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        zeros = nal[i] ? 0 : zeros + 1;
        raw[n++] = nal[i];
    }
    while (n && !raw[n - 1]) n--;
    if (n < 5) return 0;
    Bits b = {raw, n * 8, 8};
    uint32_t profile = bits(&b, 8);
    bits(&b, 16), ue(&b);
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 || profile == 118 || profile == 128) {
        uint32_t chroma = ue(&b);
        if (chroma == 3) bit(&b);
        ue(&b), ue(&b), bit(&b);
        if (bit(&b))
            for (int i = 0; i < (chroma != 3 ? 8 : 12); i++)
                if (bit(&b)) scaling_list(&b, i < 6 ? 16 : 64);
    }
    ue(&b);
    uint32_t poc = ue(&b);
    if (poc == 0) ue(&b);
    else if (poc == 1) {
        bit(&b), se(&b), se(&b);
        uint32_t c = ue(&b);
        for (uint32_t i = 0; i < c && i < 256; i++) se(&b);
    }
    uint32_t refs = ue(&b), hold = 0;
    bit(&b), ue(&b), ue(&b);
    if (!bit(&b)) bit(&b);
    bit(&b);
    if (bit(&b)) ue(&b), ue(&b), ue(&b), ue(&b);
    uint32_t keep = b.at, had = 0; /* up to here nothing changes */
    if (bit(&b)) {
        if (bit(&b) && bits(&b, 8) == 255) bits(&b, 32);
        if (bit(&b)) bit(&b);
        if (bit(&b)) {
            bits(&b, 3), *full = (int)bit(&b);
            if (bit(&b)) bits(&b, 24);
        }
        if (bit(&b)) ue(&b), ue(&b);
        if (bit(&b)) bits(&b, 32), bits(&b, 32), bit(&b);
        uint32_t nal_hrd = bit(&b);
        if (nal_hrd) hrd(&b);
        uint32_t vcl_hrd = bit(&b);
        if (vcl_hrd) hrd(&b);
        if (nal_hrd || vcl_hrd) bit(&b);
        bit(&b);
        keep = b.at, had = 1;
        if (bit(&b)) bit(&b), ue(&b), ue(&b), ue(&b), ue(&b), ue(&b), hold = ue(&b);
    }
    if (b.at > b.n || refs > 16 || hold > 16) return 0;
    Out o = {.at = 0};
    b.at = 0;
    while (b.at < keep) put(&o, bit(&b), 1);
    if (!had) put(&o, 1, 1), put(&o, 0, 8); /* VUI with nothing in it: the eight flags before the restriction's */
    put(&o, 1, 1), put(&o, 1, 1);
    put_ue(&o, 2), put_ue(&o, 1), put_ue(&o, 16), put_ue(&o, 16), put_ue(&o, 0), put_ue(&o, hold > refs ? hold : refs ? refs : 1);
    put(&o, 1, 1);
    while (o.at & 7) put(&o, 0, 1);
    if (o.at > sizeof o.p * 8) return 0;
    uint32_t w = 0;
    zeros = 0;
    for (uint32_t i = 0; i < o.at / 8; i++) {
        if (zeros >= 2 && o.p[i] <= 3) {
            if (w == room) return 0;
            to[w++] = 3, zeros = 0;
        }
        if (w == room) return 0;
        zeros = o.p[i] ? 0 : zeros + 1;
        to[w++] = o.p[i];
    }
    return w;
}

/* ---- Decoding ---- */

static void *outputs(void *arg) {
    HvVtCodec *c = arg;
    int failures = 0;
    while (!__atomic_load_n(&c->closing, __ATOMIC_ACQUIRE)) {
        AMediaCodecBufferInfo info;
        ssize_t i = AMediaCodec_dequeueOutputBuffer(c->mc, &info, 20000);
        if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *f = AMediaCodec_getOutputFormat(c->mc);
            c->color = YUV420_SEMIPLANAR, c->row = c->slice = 0;
            int32_t w = 0, h = 0;
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &w), AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &h);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, &c->color);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &c->row);
            AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &c->slice);
            if (c->row < w) c->row = w;
            if (c->slice < h) c->slice = h;
            if (!AMediaFormat_getRect(f, AMEDIAFORMAT_KEY_DISPLAY_CROP, &c->left, &c->top, &c->right, &c->bottom) &&
                !AMediaFormat_getRect(f, "crop", &c->left, &c->top, &c->right, &c->bottom)) c->left = c->top = 0, c->right = w - 1, c->bottom = h - 1;
            if (c->log) fprintf(stderr, "vt-codec: output %s\n", AMediaFormat_toString(f));
            AMediaFormat_delete(f);
            continue;
        }
        if (i < 0) {
            if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER || i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
            if (!failures++) fprintf(stderr, "vt-codec: the decoder failed (%zd)\n", i);
            __atomic_store_n(&c->failed, 1, __ATOMIC_RELEASE);
            break;
        }
        size_t room = 0;
        const uint8_t *p = AMediaCodec_getOutputBuffer(c->mc, (size_t)i, &room);
        size_t row = (size_t)c->row, luma = row * (size_t)c->slice;
        uint32_t w = (uint32_t)(c->right - c->left + 1), h = (uint32_t)(c->bottom - c->top + 1);
        int planar = c->color == YUV420_PLANAR;
        size_t chroma_row = planar ? row / 2 : row, need = luma + chroma_row * ((size_t)(c->top + (int32_t)h) / 2);
        if (!p || !info.size || !w || (!planar && c->color != YUV420_SEMIPLANAR) || info.offset + need > room) {
            if (info.size && c->log) fprintf(stderr, "vt-codec: a frame of kind %d, %d bytes of %zu, cannot be used\n", c->color, info.size, room);
            c->out(c->ctx, info.presentationTimeUs, NULL);
        } else {
            p += info.offset;
            HvVtPicture pic = {.y = p + (size_t)c->top * row + (size_t)c->left, .width = w, .height = h, .y_row = (uint32_t)row, .uv_row = (uint32_t)chroma_row};
            const uint8_t *q = p + luma + (size_t)(c->top / 2) * chroma_row;
            pic.uv = q + (planar ? c->left / 2 : c->left & ~1);
            if (planar) pic.v = pic.uv + chroma_row * (size_t)(c->slice / 2);
            c->out(c->ctx, info.presentationTimeUs, &pic);
        }
        AMediaCodec_releaseOutputBuffer(c->mc, (size_t)i, false);
    }
    return NULL;
}

static const struct { uint32_t fourcc; const char *mime; } TYPES[] = {
    {FCC('a', 'v', 'c', '1'), "video/avc"}, {FCC('h', 'v', 'c', '1'), "video/hevc"},
    {FCC('v', 'p', '0', '9'), "video/x-vnd.on2.vp9"}, {FCC('a', 'v', '0', '1'), "video/av01"},
};
enum { NTYPES = sizeof TYPES / sizeof TYPES[0] };

static int kind(uint32_t fourcc) {
    for (int i = 0; i < NTYPES; i++)
        if (TYPES[i].fourcc == fourcc) return i;
    return -1;
}
static const char *mime(uint32_t fourcc) {
    int k = kind(fourcc);
    return k < 0 ? NULL : TYPES[k].mime;
}

int hv_vt_codec_supported(uint32_t fourcc) {
    static int known[NTYPES]; /* 1 no, 2 yes */
    const char *type = mime(fourcc);
    const char *no = getenv("HV_NO_VT"), name4[5] = {(char)(fourcc >> 24), (char)(fourcc >> 16), (char)(fourcc >> 8), (char)fourcc};
    if (!type || (no && (*no != 'a' && *no != 'h' && *no != 'v' ? 1 : strstr(no, name4) != NULL))) return 0; /* 1: none; or some: "vp09 av01" */
    int k = kind(fourcc);
    if (!known[k]) {
        AMediaCodec *mc = AMediaCodec_createDecoderByType(type);
        char *name = NULL;
        int ok = mc && AMediaCodec_getName(mc, &name) == AMEDIA_OK && name;
        /* Android's software decoders: no faster than the Mac's own. */
        if (ok && (!strncmp(name, "OMX.google.", 11) || !strncmp(name, "c2.android.", 11))) ok = 0;
        fprintf(stderr, "vt-codec: %s: %s%s\n", type, name ? name : "none", ok ? "" : " (not used)");
        if (name) AMediaCodec_releaseName(mc, name);
        if (mc) AMediaCodec_delete(mc);
        known[k] = ok ? 2 : 1;
    }
    return known[k] == 2;
}

typedef struct Csd {
    uint8_t p[4096];
    uint32_t n;
} Csd;

static int add_nal(Csd *c, const uint8_t *nal, uint32_t n) {
    static const uint8_t start[4] = {0, 0, 0, 1};
    if (c->n + 4 + n > sizeof c->p) return -1;
    memcpy(c->p + c->n, start, 4), memcpy(c->p + c->n + 4, nal, n);
    c->n += 4 + n;
    return 0;
}

/* What the decoder has to know before the first frame: the parameter sets of an avcC (first, second) or an hvcC (all in
   first), an av1C as it is; VP9 says all of it in its frames. */
static int parameter_sets(uint32_t fourcc, const uint8_t *p, uint32_t len, Csd *first, Csd *second, uint32_t *prefix, int *full) {
    uint32_t at;
    if (fourcc == FCC('v', 'p', '0', '9')) {
        *prefix = 0, *full = len > 6 && (p[6] & 1);
        return 0;
    }
    if (fourcc == FCC('a', 'v', '0', '1')) {
        *prefix = 0;
        if (len < 4 || len > sizeof first->p) return -1;
        memcpy(first->p, p, len), first->n = len;
        return 0;
    }
    if (fourcc == FCC('a', 'v', 'c', '1')) {
        if (len < 7) return -1;
        *prefix = (p[4] & 3) + 1u;
        at = 5;
        for (int pps = 0; pps < 2; pps++) {
            if (at >= len) return -1;
            for (int n = pps ? p[at++] : p[at++] & 0x1f; n > 0; n--) {
                uint32_t size = at + 2 <= len ? (uint32_t)p[at] << 8 | p[at + 1] : ~0u;
                at += 2;
                if (at > len || size > len - at) return -1;
                uint8_t changed[600];
                uint32_t m = pps || getenv("HV_VT_REORDER") ? 0 : no_reordering(p + at, size, changed, sizeof changed, full);
                if (add_nal(pps ? second : first, m ? changed : p + at, m ? m : size) != 0) return -1;
                at += size;
            }
        }
        return first->n && second->n ? 0 : -1;
    }
    if (len < 23) return -1;
    *prefix = (p[21] & 3) + 1u;
    at = 23;
    for (int a = p[22]; a > 0; a--) {
        if (at + 3 > len) return -1;
        int n = p[at + 1] << 8 | p[at + 2];
        for (at += 3; n > 0; n--) {
            uint32_t size = at + 2 <= len ? (uint32_t)p[at] << 8 | p[at + 1] : ~0u;
            at += 2;
            if (at > len || size > len - at || add_nal(first, p + at, size) != 0) return -1;
            at += size;
        }
    }
    return first->n ? 0 : -1;
}

HvVtCodec *hv_vt_codec_open(uint32_t fourcc, const uint8_t *config, uint32_t len, uint32_t width, uint32_t height, HvVtOutput out, void *ctx) {
    Csd *csd = calloc(2, sizeof *csd);
    HvVtCodec *c = calloc(1, sizeof *c);
    AMediaFormat *f = NULL;
    if (!csd || !c || !mime(fourcc) || parameter_sets(fourcc, config, len, &csd[0], &csd[1], &c->prefix, &c->full) != 0) goto fail;
    c->out = out, c->ctx = ctx, c->log = getenv("HV_VT_LOG") != NULL;
    c->mc = AMediaCodec_createDecoderByType(mime(fourcc));
    if (!c->mc) goto fail;
    f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime(fourcc));
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, (int32_t)width);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)height);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_COLOR_FORMAT, YUV420_SEMIPLANAR);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, (int32_t)(width * height * 3 / 4 + 65536));
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PRIORITY, 0);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_OPERATING_RATE, 120);
    if (!getenv("HV_VT_REORDER")) {
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);
        AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1);
        AMediaFormat_setInt32(f, "vendor.qti-ext-dec-picture-order.enable", 1);
    }
    if (csd[0].n) AMediaFormat_setBuffer(f, "csd-0", csd[0].p, csd[0].n);
    if (csd[1].n) AMediaFormat_setBuffer(f, "csd-1", csd[1].p, csd[1].n);
    media_status_t st = AMediaCodec_configure(c->mc, f, NULL, NULL, 0);
    if (st == AMEDIA_OK) st = AMediaCodec_start(c->mc);
    if (st != AMEDIA_OK) {
        fprintf(stderr, "vt-codec: %s %ux%u refused (%d)\n", mime(fourcc), width, height, st);
        goto fail;
    }
    if (pthread_create(&c->thread, NULL, outputs, c) != 0) {
        AMediaCodec_stop(c->mc);
        goto fail;
    }
    AMediaFormat_delete(f);
    free(csd);
    return c;
fail:
    if (f) AMediaFormat_delete(f);
    if (c && c->mc) AMediaCodec_delete(c->mc);
    free(c), free(csd);
    return NULL;
}

int hv_vt_codec_full_range(const HvVtCodec *c) { return c->full; }

int hv_vt_codec_decode(HvVtCodec *c, int64_t key, const uint8_t *data, uint32_t len) {
    ssize_t i = -1;
    for (int tries = 0; tries < 100 && i < 0; tries++) { /* up to 2 s */
        if (__atomic_load_n(&c->failed, __ATOMIC_ACQUIRE)) return -1;
        i = AMediaCodec_dequeueInputBuffer(c->mc, 20000);
        if (i < 0 && i != AMEDIACODEC_INFO_TRY_AGAIN_LATER) return -1;
    }
    if (i < 0) return -1;
    size_t room = 0, n = 0;
    uint8_t *to = AMediaCodec_getInputBuffer(c->mc, (size_t)i, &room);
    if (!c->prefix && to && len && len <= room) memcpy(to, data, len), n = len;
    for (uint32_t at = 0; c->prefix && to && at + c->prefix <= len;) {
        uint32_t size = 0;
        for (uint32_t k = 0; k < c->prefix; k++) size = size << 8 | data[at++];
        if (size > len - at || n + 4 + size > room) {
            n = 0;
            break;
        }
        memcpy(to + n, "\0\0\0\1", 4), memcpy(to + n + 4, data + at, size);
        n += 4 + size, at += size;
    }
    media_status_t st = AMediaCodec_queueInputBuffer(c->mc, (size_t)i, 0, n, (uint64_t)key, 0);
    return n && st == AMEDIA_OK ? 0 : -1;
}

void hv_vt_codec_close(HvVtCodec *c) {
    if (!c) return;
    __atomic_store_n(&c->closing, 1, __ATOMIC_RELEASE);
    pthread_join(c->thread, NULL);
    AMediaCodec_stop(c->mc);
    AMediaCodec_delete(c->mc);
    free(c);
}
