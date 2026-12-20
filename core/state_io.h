#ifndef HENGEVM_STATE_IO_H
#define HENGEVM_STATE_IO_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Growable little-endian byte buffer used by device/core save functions. */
typedef struct HvStateBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
    int err;
} HvStateBuf;

static inline void hv_sbuf_init(HvStateBuf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->err = 0;
}

static inline void hv_sbuf_free(HvStateBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->err = 0;
}

static inline int hv_sbuf_reserve(HvStateBuf *b, size_t extra) {
    if (b->err) return -1;
    if (extra > SIZE_MAX - b->len) {
        b->err = 1;
        return -1;
    }
    size_t need = b->len + extra;
    if (need <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 256;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    uint8_t *nd = realloc(b->data, ncap);
    if (!nd) {
        b->err = 1;
        return -1;
    }
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static inline int hv_sbuf_bytes(HvStateBuf *b, const void *src, size_t n) {
    if (hv_sbuf_reserve(b, n) != 0) return -1;
    if (n) memcpy(b->data + b->len, src, n);
    b->len += n;
    return 0;
}

static inline int hv_sbuf_u8(HvStateBuf *b, uint8_t v) {
    return hv_sbuf_bytes(b, &v, 1);
}

static inline int hv_sbuf_u16(HvStateBuf *b, uint16_t v) {
    uint8_t buf[2];
    buf[0] = (uint8_t)(v & 0xffu);
    buf[1] = (uint8_t)((v >> 8) & 0xffu);
    return hv_sbuf_bytes(b, buf, sizeof buf);
}

static inline int hv_sbuf_u32(HvStateBuf *b, uint32_t v) {
    uint8_t buf[4];
    for (int i = 0; i < 4; i++) buf[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
    return hv_sbuf_bytes(b, buf, sizeof buf);
}

static inline int hv_sbuf_u64(HvStateBuf *b, uint64_t v) {
    uint8_t buf[8];
    for (int i = 0; i < 8; i++) buf[i] = (uint8_t)((v >> (i * 8)) & 0xffu);
    return hv_sbuf_bytes(b, buf, sizeof buf);
}

static inline int hv_sbuf_i32(HvStateBuf *b, int32_t v) {
    return hv_sbuf_u32(b, (uint32_t)v);
}

static inline int hv_sbuf_i64(HvStateBuf *b, int64_t v) {
    return hv_sbuf_u64(b, (uint64_t)v);
}

/* Bounds-checked little-endian reader used by device/core load functions. */
typedef struct HvStateReader {
    const uint8_t *data;
    size_t len;
    size_t pos;
    int err;
} HvStateReader;

static inline void hv_sread_init(HvStateReader *r, const uint8_t *data, size_t len) {
    r->data = data;
    r->len = len;
    r->pos = 0;
    r->err = 0;
}

static inline int hv_sread_bytes(HvStateReader *r, void *dst, size_t n) {
    if (r->err || n > r->len - r->pos) {
        r->err = 1;
        return -1;
    }
    if (dst && n) memcpy(dst, r->data + r->pos, n);
    r->pos += n;
    return 0;
}

static inline uint8_t hv_sread_u8(HvStateReader *r) {
    uint8_t v = 0;
    if (hv_sread_bytes(r, &v, 1) != 0) return 0;
    return v;
}

static inline uint16_t hv_sread_u16(HvStateReader *r) {
    uint8_t buf[2];
    if (hv_sread_bytes(r, buf, sizeof buf) != 0) return 0;
    return (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
}

static inline uint32_t hv_sread_u32(HvStateReader *r) {
    uint8_t buf[4];
    if (hv_sread_bytes(r, buf, sizeof buf) != 0) return 0;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)buf[i] << (i * 8);
    return v;
}

static inline uint64_t hv_sread_u64(HvStateReader *r) {
    uint8_t buf[8];
    if (hv_sread_bytes(r, buf, sizeof buf) != 0) return 0;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)buf[i] << (i * 8);
    return v;
}

static inline int32_t hv_sread_i32(HvStateReader *r) {
    return (int32_t)hv_sread_u32(r);
}

static inline int64_t hv_sread_i64(HvStateReader *r) {
    return (int64_t)hv_sread_u64(r);
}

static inline int hv_sread_eof(const HvStateReader *r) {
    return !r->err && r->pos == r->len;
}

#endif
