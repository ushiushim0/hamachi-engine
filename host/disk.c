#include <fcntl.h>
#include <errno.h>
#include "../core/machine.h"
#include "disk.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define DISK_IO_CHUNK (128u << 20)

#include <pthread.h>
#include <string.h>

/* HV_DISK_OVERLAY=1: a test run of a machine whose image another one may be using. The image opens
   read-only and unlocked; written 4 KB blocks live beside it (found by an open-addressing table), and
   reads see them. Nothing reaches the file. The blocks come from slabs of a deleted temporary file, so
   the system can write them out (one malloc per block ran out of mappings after some 300 MB). */
#define OV_BLOCK 4096u
#define OV_SLAB (64u << 20)
typedef struct HvDiskOverlay {
    pthread_mutex_t lock;
    uint64_t *keys; /* block + 1; 0: empty */
    uint8_t **data;
    size_t cap, used;
    int fd; /* the temporary file; -1: memory */
    uint64_t slabs;
    uint8_t *slab;
    size_t left; /* bytes of the slab not given out */
} HvDiskOverlay;

static uint8_t *ov_block(HvDiskOverlay *o) {
    if (!o->left) {
        void *m = MAP_FAILED;
        if (o->fd >= 0 && ftruncate(o->fd, (off_t)((o->slabs + 1) * OV_SLAB)) == 0)
            m = mmap(NULL, OV_SLAB, PROT_READ | PROT_WRITE, MAP_SHARED, o->fd, (off_t)(o->slabs * OV_SLAB));
        if (m == MAP_FAILED) m = mmap(NULL, OV_SLAB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) return NULL;
        o->slabs++;
        o->slab = m;
        o->left = OV_SLAB;
    }
    o->left -= OV_BLOCK;
    return o->slab + o->left;
}

static size_t ov_slot(HvDiskOverlay *o, uint64_t blk) {
    size_t i = (size_t)((blk + 1) * 0x9E3779B97F4A7C15ull) & (o->cap - 1);
    while (o->keys[i] && o->keys[i] != blk + 1) i = (i + 1) & (o->cap - 1);
    return i;
}

static int ov_grow(HvDiskOverlay *o) {
    size_t oc = o->cap, nc = oc ? oc * 2 : 1u << 16;
    uint64_t *ok = o->keys;
    uint8_t **od = o->data;
    o->keys = calloc(nc, sizeof *o->keys);
    o->data = calloc(nc, sizeof *o->data);
    if (!o->keys || !o->data) return -1;
    o->cap = nc;
    for (size_t i = 0; i < oc; i++) {
        if (!ok[i]) continue;
        size_t j = ov_slot(o, ok[i] - 1);
        o->keys[j] = ok[i];
        o->data[j] = od[i];
    }
    free(ok);
    free(od);
    return 0;
}

static uint8_t *ov_find(HvDiskOverlay *o, uint64_t blk) {
    if (!o->cap) return NULL;
    size_t i = ov_slot(o, blk);
    return o->keys[i] ? o->data[i] : NULL;
}

int hv_disk_open(HvDisk *d, const char *path, uint64_t offset, int readonly) {
    d->wfd = -1;
    d->ov = NULL;
    const char *ovenv = getenv("HV_DISK_OVERLAY");
    if (ovenv && atoi(ovenv) && !readonly) {
        d->ov = calloc(1, sizeof *d->ov);
        if (!d->ov) return -1;
        pthread_mutex_init(&d->ov->lock, NULL);
        char tmp[1024];
        snprintf(tmp, sizeof tmp, "%s.overlay-XXXXXX", path);
        d->ov->fd = mkstemp(tmp);
        if (d->ov->fd >= 0) unlink(tmp);
        readonly = 1;
    }
    d->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (d->fd < 0) return -1;
    /* One machine per disk: a second one writing the same disk or auxiliary storage (the app and the
       command-line tool, say) corrupts both. Held while the fd is open, across processes and users. */
    if (!readonly && flock(d->fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(d->fd);
        d->fd = -1;
        errno = e == EWOULDBLOCK ? EBUSY : e;
        return -1;
    }
    struct stat st;
    if (fstat(d->fd, &st) != 0 || (uint64_t)st.st_size < offset) {
        close(d->fd);
        return -1;
    }
    d->offset = offset;
    d->size = (uint64_t)st.st_size - offset;
    d->readonly = d->ov ? 0 : readonly;
    /* HV_WRITE_CACHE=0: writes skip the host's cache (F_NOCACHE), so a long run of them cannot pile up
       gigabytes of dirty pages; reads stay cached, and the kernel keeps the two coherent. Off by default:
       on the Mac bench big writes took 2-3x as long that way (2 GB + sync 4-6 s -> 9-17 s) and everyday
       work was no faster. The phone's installer turns it on for the restore, which writes ~15 GB at once. */
    const char *wc = getenv("HV_WRITE_CACHE");
#ifdef __APPLE__
    if (!readonly && wc && !atoi(wc)) {
        d->wfd = open(path, O_RDWR);
        if (d->wfd >= 0 && fcntl(d->wfd, F_NOCACHE, 1) == -1) {
            close(d->wfd);
            d->wfd = -1;
        }
    }
#else
    /* Linux has no F_NOCACHE (O_DIRECT wants aligned buffers, which the guest's are not always):
       writes go through the page cache, and the kernel's own writeback bounds the dirty pages. */
    (void)wc;
#endif
    return 0;
}

/* A throw-away disk's written blocks to a file and back (tests of saving the machine, HV_STATE: the image itself stays as it
   was, so without them a machine loaded in another process would miss what it wrote). {count, then block number + 1 and 4 KB
   each}. The disk is at rest. */
int hv_disk_overlay_write(HvDisk *d, const char *path) {
    HvDiskOverlay *o = d ? d->ov : NULL;
    if (!o) return 0;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    uint64_t n = 0;
    int ok = fwrite(&n, 8, 1, f) == 1;
    for (size_t i = 0; i < o->cap && ok; i++)
        if (o->keys[i]) ok = fwrite(&o->keys[i], 8, 1, f) == 1 && fwrite(o->data[i], OV_BLOCK, 1, f) == 1, n++;
    ok = ok && fseek(f, 0, SEEK_SET) == 0 && fwrite(&n, 8, 1, f) == 1;
    ok = fclose(f) == 0 && ok;
    fprintf(stderr, "hengevm: state: %llu blocks of the throw-away disk %s\n", (unsigned long long)n, ok ? "kept" : "NOT written");
    return ok ? 0 : -1;
}

int hv_disk_overlay_read(HvDisk *d, const char *path) {
    if (!d || !d->ov) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    uint64_t n = 0, key = 0;
    uint8_t *buf = malloc(OV_BLOCK);
    int ok = buf && fread(&n, 8, 1, f) == 1;
    for (uint64_t i = 0; i < n && ok; i++)
        ok = fread(&key, 8, 1, f) == 1 && key && fread(buf, OV_BLOCK, 1, f) == 1 && hv_disk_write(d, (key - 1) * OV_BLOCK, buf, OV_BLOCK) == 0;
    free(buf);
    fclose(f);
    return ok ? 0 : -1;
}

void hv_disk_close(HvDisk *d) {
    if (d->fd >= 0) close(d->fd);
    if (d->wfd >= 0) close(d->wfd);
    d->fd = d->wfd = -1;
}

static int raw_read(HvDisk *d, uint64_t off, void *buf, uint64_t len);

int hv_disk_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    if (off > d->size || len > d->size - off) return -1;
    if (!d->ov) return raw_read(d, off, buf, len);
    if (raw_read(d, off, buf, len) != 0) return -1;
    HvDiskOverlay *o = d->ov;
    pthread_mutex_lock(&o->lock);
    if (o->used) {
        uint8_t *p = buf;
        for (uint64_t b = off / OV_BLOCK; b * OV_BLOCK < off + len; b++) {
            uint8_t *s = ov_find(o, b);
            if (!s) continue;
            uint64_t lo = b * OV_BLOCK > off ? b * OV_BLOCK : off;
            uint64_t hi = (b + 1) * OV_BLOCK < off + len ? (b + 1) * OV_BLOCK : off + len;
            memcpy(p + (lo - off), s + (lo - b * OV_BLOCK), hi - lo);
        }
    }
    pthread_mutex_unlock(&o->lock);
    return 0;
}

static int raw_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pread(d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

int hv_disk_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len) {
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    if (d->ov) {
        HvDiskOverlay *o = d->ov;
        const uint8_t *src = buf;
        int r = 0;
        pthread_mutex_lock(&o->lock);
        for (uint64_t b = off / OV_BLOCK; b * OV_BLOCK < off + len; b++) {
            uint8_t *s = ov_find(o, b);
            if (!s) {
                if ((o->used + 1) * 4 > o->cap * 3 && ov_grow(o) != 0) { r = -1; break; }
                s = ov_block(o);
                if (!s) { r = -1; break; }
                /* A partly written block starts as the image's. */
                if ((b * OV_BLOCK < off || (b + 1) * OV_BLOCK > off + len) &&
                    raw_read(d, b * OV_BLOCK, s, (b + 1) * OV_BLOCK <= d->size ? OV_BLOCK : d->size - b * OV_BLOCK) != 0)
                    memset(s, 0, OV_BLOCK);
                size_t i = ov_slot(o, b);
                o->keys[i] = b + 1;
                o->data[i] = s;
                o->used++;
            }
            uint64_t lo = b * OV_BLOCK > off ? b * OV_BLOCK : off;
            uint64_t hi = (b + 1) * OV_BLOCK < off + len ? (b + 1) * OV_BLOCK : off + len;
            memcpy(s + (lo - b * OV_BLOCK), src + (lo - off), hi - lo);
        }
        pthread_mutex_unlock(&o->lock);
        return r;
    }
    const uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pwrite(d->wfd >= 0 ? d->wfd : d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

static int raw_iov(int fd, uint64_t file_off, const struct iovec *iov, int iovcnt, uint64_t total, int is_write) {
    struct iovec local[128];
    if (iovcnt <= 0 || iovcnt > 128) return -1;
    memcpy(local, iov, (size_t)iovcnt * sizeof *local);
    int idx = 0;
    while (total) {
        int nvec = iovcnt - idx;
        if (nvec > 64) nvec = 64;
        ssize_t n = is_write ? pwritev(fd, local + idx, nvec, (off_t)file_off)
                             : preadv(fd, local + idx, nvec, (off_t)file_off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        uint64_t done = (uint64_t)n;
        file_off += done;
        total -= done;
        while (done && idx < iovcnt) {
            if (done >= local[idx].iov_len) {
                done -= local[idx].iov_len;
                idx++;
            } else {
                local[idx].iov_base = (uint8_t *)local[idx].iov_base + done;
                local[idx].iov_len -= (size_t)done;
                done = 0;
            }
        }
    }
    return 0;
}

int hv_disk_readv(HvDisk *d, uint64_t off, const struct iovec *iov, int iovcnt, uint64_t total_len) {
    if (off > d->size || total_len > d->size - off) return -1;
    if (!d->ov && total_len <= DISK_IO_CHUNK) return raw_iov(d->fd, d->offset + off, iov, iovcnt, total_len, 0);
    for (int i = 0; i < iovcnt; i++) {
        if (hv_disk_read(d, off, iov[i].iov_base, iov[i].iov_len) != 0) return -1;
        off += iov[i].iov_len;
    }
    return 0;
}

int hv_disk_writev(HvDisk *d, uint64_t off, const struct iovec *iov, int iovcnt, uint64_t total_len) {
    if (d->readonly || off > d->size || total_len > d->size - off) return -1;
    if (!d->ov && total_len <= DISK_IO_CHUNK) return raw_iov(d->wfd >= 0 ? d->wfd : d->fd, d->offset + off, iov, iovcnt, total_len, 1);
    for (int i = 0; i < iovcnt; i++) {
        if (hv_disk_write(d, off, iov[i].iov_base, iov[i].iov_len) != 0) return -1;
        off += iov[i].iov_len;
    }
    return 0;
}

/* HV_FLUSH: 0 fsync; 1 nothing here, what was written is safe in the host's cache as long as the
   host runs; 2 fcntl(F_BARRIERFSYNC). */
int hv_disk_flush(HvDisk *d) {
    if (d->readonly || d->ov) return 0;
    switch (hv_knob[HV_K_FLUSH]) {
    case 1: return 0;
#ifdef __APPLE__
    case 2: return fcntl(d->fd, F_BARRIERFSYNC) == -1 ? -1 : 0;
#else
    case 2: return fdatasync(d->fd);
#endif
    default: return fsync(d->fd);
    }
}
