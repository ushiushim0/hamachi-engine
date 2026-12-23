#include "codekeep.h"
#include "state.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <elf.h>
#include <link.h>
#endif
#ifdef __linux__
#include <linux/falloc.h>
#include <sys/auxv.h>
#ifdef __aarch64__
#include <asm/hwcap.h>
#endif
#endif
#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include "dispatch.h"
#include "net_slirp.h"
#include "pvg_lite.h"
#include "state_io.h"
#include "sysreg.h"
#include "timer.h"

/* ---- Constants & format layout ---- */

#define HV_STATE_MAGIC       "HVSTATE\0"
#define HV_STATE_VERSION     1u
#define HV_STATE_ALIGN       4096u
#define HV_STATE_PAGE        16384u
#define HV_STATE_CHUNK_BYTES (4u << 20)
#define HV_STATE_CHUNK_PAGES (HV_STATE_CHUNK_BYTES / HV_STATE_PAGE)
#define HV_STATE_IO_THREADS  4
#define HV_STATE_ROM_SIZE    0x00100000ull
#define HV_STATE_ROM_PAGES   (HV_STATE_ROM_SIZE / HV_STATE_PAGE)
#define HV_STATE_SEC_NAME    16
#define HV_STATE_DISK_BLOCKS 16u
#define HV_STATE_DISK_BSIZE  4096u
#define HV_STATE_MAX_SEC     (1088ull << 20) /* the GPU's part and 64 MB */
#define HV_STATE_MAX_TABLE   (64u << 20)
#define HV_STATE_MAX_METAL   (1024ull << 20)

#ifndef HV_ENGINE_BUILD_ID
#define HV_ENGINE_BUILD_ID "hengevm-arm64-state-v2"
#endif

#define HV_STATE_HDR_OFF_SHA256 (HV_STATE_ALIGN - 32u)

#ifdef O_DIRECT
#define HV_O_DIRECT O_DIRECT
#else
#define HV_O_DIRECT 0
#endif

/* ---- Self-contained SHA-256 (FIPS 180-4) ---- */

typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint8_t buf[64];
    size_t used;
} Sha256Ctx;

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

#if defined(__aarch64__)
/* With the CPU's SHA-256 instructions (every phone this runs on has them): gigabytes of guest memory are checked. */
__attribute__((target("sha2"))) static void sha256_blocks_hw(Sha256Ctx *c, const uint8_t *p, size_t n) {
    uint32x4_t s0 = vld1q_u32(c->h), s1 = vld1q_u32(c->h + 4);
    for (; n; n--, p += 64) {
        uint32x4_t m[4], a = s0, e = s1;
        for (int i = 0; i < 4; i++) m[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + i * 16)));
        for (int i = 0; i < 16; i++) {
            uint32x4_t wk = vaddq_u32(m[i & 3], vld1q_u32(sha256_k + i * 4));
            if (i < 12) m[i & 3] = vsha256su1q_u32(vsha256su0q_u32(m[i & 3], m[(i + 1) & 3]), m[(i + 2) & 3], m[(i + 3) & 3]);
            uint32x4_t t = a;
            a = vsha256hq_u32(a, e, wk);
            e = vsha256h2q_u32(e, t, wk);
        }
        s0 = vaddq_u32(s0, a);
        s1 = vaddq_u32(s1, e);
    }
    vst1q_u32(c->h, s0);
    vst1q_u32(c->h + 4, s1);
}

static int sha256_hw(void) {
#if defined(__linux__)
    return (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
#else
    return 1;
#endif
}
#endif

static void sha256_block_soft(Sha256Ctx *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b0 = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + sha256_k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b0) ^ (a & cc) ^ (b0 & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b0; b0 = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b0; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_blocks(Sha256Ctx *c, const uint8_t *p, size_t n) {
#if defined(__aarch64__)
    if (sha256_hw()) {
        sha256_blocks_hw(c, p, n);
        return;
    }
#endif
    for (; n; n--, p += 64) sha256_block_soft(c, p);
}

static void sha256_init(Sha256Ctx *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total = 0;
    c->used = 0;
}

static void sha256_update(Sha256Ctx *c, const void *data, size_t len) {
    const uint8_t *p = data;
    c->total += len;
    while (len) {
        if (!c->used && len >= 64) {
            size_t n = len / 64;
            sha256_blocks(c, p, n);
            p += n * 64;
            len -= n * 64;
            continue;
        }
        size_t take = 64 - c->used;
        if (take > len) take = len;
        memcpy(c->buf + c->used, p, take);
        c->used += take;
        p += take;
        len -= take;
        if (c->used == 64) {
            sha256_blocks(c, c->buf, 1);
            c->used = 0;
        }
    }
}

static void sha256_final(Sha256Ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total * 8u;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->used != 56) sha256_update(c, &z, 1);
    uint8_t len_be[8];
    for (int i = 0; i < 8; i++) len_be[7 - i] = (uint8_t)((bits >> (i * 8)) & 0xffu);
    /* sha256_update adds to total, so write directly into buf and process. */
    memcpy(c->buf + 56, len_be, 8);
    sha256_blocks(c, c->buf, 1);
    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (uint8_t)((c->h[i] >> 24) & 0xffu);
        out[i * 4 + 1] = (uint8_t)((c->h[i] >> 16) & 0xffu);
        out[i * 4 + 2] = (uint8_t)((c->h[i] >> 8) & 0xffu);
        out[i * 4 + 3] = (uint8_t)(c->h[i] & 0xffu);
    }
}

static void sha256_buf(const void *data, size_t len, uint8_t out[32]) {
    Sha256Ctx c;
    sha256_init(&c);
    sha256_update(&c, data, len);
    sha256_final(&c, out);
}

/* The build that wrote a state is the only one that reads it: what a device keeps may change meaning
   between builds without its section's version following. The linker's build id (--build-id, a hash
   of the library's contents) stands for the build; the same sources give the same one. */
#ifdef __ANDROID__
static int find_build_id(struct dl_phdr_info *info, size_t size, void *out) {
    (void)size;
    Sha256Ctx *c = out;
    uintptr_t here = (uintptr_t)&find_build_id;
    int mine = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        uintptr_t at = (uintptr_t)info->dlpi_addr + p->p_vaddr;
        if (p->p_type == PT_LOAD && here >= at && here < at + p->p_memsz) mine = 1;
    }
    if (!mine) return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_NOTE) continue;
        const uint8_t *n = (const uint8_t *)((uintptr_t)info->dlpi_addr + p->p_vaddr), *end = n + p->p_memsz;
        while (n + sizeof(ElfW(Nhdr)) <= end) {
            const ElfW(Nhdr) *h = (const ElfW(Nhdr) *)n;
            const uint8_t *name = n + sizeof *h, *desc = name + ((h->n_namesz + 3u) & ~3u);
            if (desc + h->n_descsz > end) break;
            if (h->n_type == NT_GNU_BUILD_ID && h->n_namesz == 4 && !memcmp(name, "GNU", 4)) {
                sha256_update(c, desc, h->n_descsz);
                return 1;
            }
            n = desc + ((h->n_descsz + 3u) & ~3u);
        }
    }
    return 2;
}
#endif

static void compute_build_id(uint8_t out[32]) {
    Sha256Ctx c;
    sha256_init(&c);
    sha256_update(&c, HV_ENGINE_BUILD_ID, strlen(HV_ENGINE_BUILD_ID));
#ifdef __ANDROID__
    if (dl_iterate_phdr(find_build_id, &c) != 1) fprintf(stderr, "hengevm: state: this build has no build id\n");
#endif
    sha256_final(&c, out);
}

/* ---- The guest's calendar ----
   The counter goes on where it stood, so that no timer or watchdog of the guest sees the time away; but then
   macOS's calendar is behind by as much, and nothing in it notices (its RTC is right, timed reads it and does not
   act; seen on 27.2). So what settimeofday does in XNU is done here: the time away is added to the kernel's
   clock_calend (osfmk/kern/clock.c: boottime and bintime) and to the copy programs read on the comm page
   (new_commpage_timeofday_data_t). Both are looked for while memory is put back and must be right in every
   field and agree with each other; else nothing is touched and the guest's calendar stays behind. */
#define CAL_MAX 8
#define TICK_SCALE 768614336404ull /* 2^64 / 24 MHz; NTP's corrections are some ppm of it */

typedef struct {
    pthread_mutex_t mu;
    uint64_t *cal[CAL_MAX], *page[CAL_MAX];
    int ncal, npage;
} GuestCalendar;

static int plausible_time(uint64_t sec) {
    return sec > 1500000000ull && sec < 5000000000ull;
}

static void calendar_scan(GuestCalendar *g, uint8_t *mem, size_t len) {
    const uint64_t lo = TICK_SCALE - TICK_SCALE / 1000, span = TICK_SCALE / 500;
    uint64_t *w = (uint64_t *)(void *)mem;
    size_t n = len / 8;
    for (size_t at = 0; at < n; at += 512) {
        size_t end = at + 512 < n ? at + 512 : n;
        unsigned any = 0;
        for (size_t i = at; i < end; i++) any |= w[i] - lo <= span;
        if (!any) continue;
        for (size_t i = at; i < end; i++) {
            if (w[i] - lo > span) continue;
            /* clock_calend: s_scale_ns, s_adj_nsx, [tick_scale_x], offset_count, then offset, bintime and
               boottime as seconds and 2^-64 seconds; bintime is the sum of the two others */
            if (i >= 2 && i + 8 <= n) {
                uint64_t *c = w + i - 2, frac = c[5] + c[9];
                if (c[0] > 999000000ull && c[0] < 1001000000ull && plausible_time(c[8]) && c[7] == frac && c[6] == c[4] + c[8] + (frac < c[5])) {
                    pthread_mutex_lock(&g->mu);
                    if (g->ncal < CAL_MAX) g->cal[g->ncal] = c;
                    g->ncal++;
                    pthread_mutex_unlock(&g->mu);
                }
            }
            /* the comm page: TimeStamp_tick, _sec, _frac, [Ticks_scale], Ticks_per_sec */
            if (i >= 3 && i + 2 <= n && w[i + 1] == 24000000ull && plausible_time(w[i - 2])) {
                pthread_mutex_lock(&g->mu);
                if (g->npage < CAL_MAX) g->page[g->npage] = w + i - 3;
                g->npage++;
                pthread_mutex_unlock(&g->mu);
            }
        }
    }
}

static void calendar_add(uint64_t *sec_frac, uint64_t ns) {
    uint64_t frac = (uint64_t)(((__uint128_t)(ns % 1000000000ull) << 64) / 1000000000ull);
    uint64_t was = sec_frac[1];
    sec_frac[1] += frac;
    sec_frac[0] += ns / 1000000000ull + (sec_frac[1] < was);
}

static void calendar_advance(GuestCalendar *g, uint64_t ns) {
    uint64_t *c = NULL, *page = NULL;
    int agree = 0;
    for (int i = 0; i < g->ncal && i < CAL_MAX; i++)
        for (int j = 0; j < g->npage && j < CAL_MAX; j++) {
            uint64_t *q = g->cal[i], *p = g->page[j];
            /* The kernel keeps older calendars too (two beside the real one on 27.2): only the real one has the
               very scale the page has. Both say what time it was at a count of their own: the same clock? */
            if (q[2] != p[3]) continue;
            double cal = (double)(int64_t)(q[6] - p[1]) + ((double)q[7] - (double)p[2]) / 18446744073709551616.0;
            double off = cal - (double)(int64_t)(q[3] - p[0]) / 24e6;
            if (off > -0.005 && off < 0.005) c = q, page = p, agree++;
        }
    if (agree != 1) {
        fprintf(stderr, "hengevm: state: the guest's calendar was not found (%d, %d, %d): it is %.0f s behind\n", g->ncal, g->npage, agree, (double)ns / 1e9);
        return;
    }
    calendar_add(c + 6, ns);
    calendar_add(c + 8, ns);
    calendar_add(page + 1, ns);
    fprintf(stderr, "hengevm: state: the guest's calendar moved on by %.3f s\n", (double)ns / 1e9);
}

/* ---- Structs for file header, disk identity, and RAM index ---- */

typedef struct {
    uint32_t present;
    uint64_t offset;
    uint64_t size;
    int64_t mtime_sec;
    int64_t mtime_nsec;
    uint8_t block_hash[32];
} DiskId;

typedef struct {
    uint8_t magic[8];
    uint32_t format_version;
    uint32_t header_size;
    uint8_t engine_build_id[32];
    uint32_t ncpus;
    uint32_t screen_w;
    uint32_t screen_h;
    uint64_t ram_size;
    DiskId root_disk;
    DiskId aux_disk;
    uint64_t sections_off;
    uint64_t sections_len;
    uint8_t sections_sha256[32];
    uint64_t ram_table_off;
    uint64_t ram_table_len;
    uint8_t ram_table_sha256[32];
    uint64_t ram_data_off;
    uint64_t ram_data_len;
    uint32_t ram_chunk_count;
    uint32_t ram_run_count;
    uint8_t header_sha256[32];
} StateHeader;

typedef struct {
    uint32_t start_page;
    uint32_t page_count;
} RamRunDesc;

typedef struct {
    uint32_t first_run;
    uint32_t run_count;
    uint64_t data_off;
    uint64_t data_len;
    uint8_t sha256[32];
} RamChunkDesc;

typedef struct {
    char name[HV_STATE_SEC_NAME];
    uint32_t version;
    uint32_t flags;
    uint64_t length;
    const uint8_t *payload;
} SectionRef;

/* ---- Low-level aligned I/O & directory sync helpers ---- */

static inline uint64_t align_up(uint64_t v, uint64_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

static void *alloc_aligned(size_t size) {
    void *p = NULL;
    if (size == 0) size = HV_STATE_ALIGN;
    if (posix_memalign(&p, HV_STATE_ALIGN, align_up(size, HV_STATE_ALIGN)) != 0) return NULL;
    return p;
}

static int open_direct_or_fallback(const char *path, int flags, mode_t mode, int *direct_used) {
    int fd = -1;
    *direct_used = 0;
#ifdef O_DIRECT
    fd = open(path, flags | O_DIRECT, mode);
    if (fd >= 0) {
        *direct_used = 1;
        return fd;
    }
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOSYS) return -1;
#endif
    fd = open(path, flags, mode);
    return fd;
}

static int clear_direct_flag(int fd) {
#ifdef O_DIRECT
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0) return -1;
    if (fl & O_DIRECT) return fcntl(fd, F_SETFL, fl & ~O_DIRECT);
#else
    (void)fd;
#endif
    return 0;
}

static int pwrite_all(int fd, const void *buf, size_t len, uint64_t off, int *direct_used, pthread_mutex_t *mu) {
    const uint8_t *p = buf;
    int retried = 0;
    while (len) {
        ssize_t n = pwrite(fd, p, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EINVAL && direct_used && !retried) {
                retried = 1;
                int cleared = 0;
                if (mu) pthread_mutex_lock(mu);
                if (*direct_used) {
                    if (clear_direct_flag(fd) == 0) {
                        *direct_used = 0;
                        cleared = 1;
                    }
                } else {
                    cleared = 1; /* another worker already cleared O_DIRECT */
                }
                if (mu) pthread_mutex_unlock(mu);
                if (cleared) continue;
            }
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        off += (uint64_t)n;
        len -= (size_t)n;
        retried = 0;
    }
    return 0;
}

static int pread_all(int fd, void *buf, size_t len, uint64_t off, int *direct_used, pthread_mutex_t *mu) {
    uint8_t *p = buf;
    int retried = 0;
    while (len) {
        ssize_t n = pread(fd, p, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EINVAL && direct_used && !retried) {
                retried = 1;
                int cleared = 0;
                if (mu) pthread_mutex_lock(mu);
                if (*direct_used) {
                    if (clear_direct_flag(fd) == 0) {
                        *direct_used = 0;
                        cleared = 1;
                    }
                } else {
                    cleared = 1; /* another worker already cleared O_DIRECT */
                }
                if (mu) pthread_mutex_unlock(mu);
                if (cleared) continue;
            }
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        off += (uint64_t)n;
        len -= (size_t)n;
        retried = 0;
    }
    return 0;
}

static int fsync_dir_of(const char *path) {
    char *dir = NULL;
    const char *slash = strrchr(path, '/');
    if (!slash) {
        dir = strdup(".");
    } else if (slash == path) {
        dir = strdup("/");
    } else {
        size_t n = (size_t)(slash - path);
        dir = malloc(n + 1);
        if (dir) {
            memcpy(dir, path, n);
            dir[n] = '\0';
        }
    }
    if (!dir) return -1;
    int dfd = open(dir, O_RDONLY);
    free(dir);
    if (dfd < 0) return -1;
    int rc = fsync(dfd);
    int saved = errno;
    close(dfd);
    errno = saved;
    return rc;
}

/* ---- Disk identity ---- */

static int compute_disk_id(HvDisk *d, DiskId *out) {
    memset(out, 0, sizeof *out);
    if (!d || d->fd < 0) return 0;
    struct stat st;
    if (fstat(d->fd, &st) != 0) return -1;
    out->present = 1;
    out->offset = d->offset;
    out->size = d->size;
#ifdef __APPLE__
    out->mtime_sec = (int64_t)st.st_mtimespec.tv_sec;
    out->mtime_nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
    out->mtime_sec = (int64_t)st.st_mtim.tv_sec;
    out->mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
    Sha256Ctx ctx;
    sha256_init(&ctx);
    if (d->ov) sha256_update(&ctx, "overlay", 7); /* a throw-away disk is never the same as the image itself */
    if (d->size <= (1u << 20)) {
        uint8_t *buf = malloc(65536);
        if (!buf) return -1;
        for (uint64_t off = 0; off < d->size;) {
            uint64_t n = d->size - off;
            if (n > 65536) n = 65536;
            if (hv_disk_read(d, off, buf, n) != 0) {
                free(buf);
                return -1;
            }
            sha256_update(&ctx, buf, (size_t)n);
            off += n;
        }
        free(buf);
    } else {
        uint8_t buf[HV_STATE_DISK_BSIZE];
        uint64_t span = d->size - HV_STATE_DISK_BSIZE;
        for (uint32_t i = 0; i < HV_STATE_DISK_BLOCKS; i++) {
            uint64_t off = (i == HV_STATE_DISK_BLOCKS - 1u)
                ? span
                : (span * i) / (HV_STATE_DISK_BLOCKS - 1u);
            if (hv_disk_read(d, off, buf, sizeof buf) != 0) return -1;
            sha256_update(&ctx, &off, sizeof off);
            sha256_update(&ctx, buf, sizeof buf);
        }
    }
    sha256_final(&ctx, out->block_hash);
    return 0;
}

static int disk_id_equal(const DiskId *a, const DiskId *b) {
    return a->present == b->present &&
           a->offset == b->offset &&
           a->size == b->size &&
           a->mtime_sec == b->mtime_sec &&
           a->mtime_nsec == b->mtime_nsec &&
           memcmp(a->block_hash, b->block_hash, 32) == 0;
}

static void sbuf_disk_id(HvStateBuf *b, const DiskId *d) {
    hv_sbuf_u32(b, d->present);
    hv_sbuf_u64(b, d->offset);
    hv_sbuf_u64(b, d->size);
    hv_sbuf_i64(b, d->mtime_sec);
    hv_sbuf_i64(b, d->mtime_nsec);
    hv_sbuf_bytes(b, d->block_hash, 32);
}

static void sread_disk_id(HvStateReader *r, DiskId *d) {
    d->present = hv_sread_u32(r);
    d->offset = hv_sread_u64(r);
    d->size = hv_sread_u64(r);
    d->mtime_sec = hv_sread_i64(r);
    d->mtime_nsec = hv_sread_i64(r);
    hv_sread_bytes(r, d->block_hash, 32);
}

static HvDisk *board_root_disk(const HvVmapple *b) {
    if (b->root_blk && b->root_blk->disk) return b->root_blk->disk;
    if (b->bdif && b->bdif->root) return b->bdif->root;
    return NULL;
}

static HvDisk *board_aux_disk(const HvVmapple *b) {
    if (b->aux_blk && b->aux_blk->disk) return b->aux_blk->disk;
    if (b->bdif && b->bdif->aux) return b->bdif->aux;
    return NULL;
}

/* ---- Header encode / decode ---- */

static int encode_header(const StateHeader *h, uint8_t out[HV_STATE_ALIGN]) {
    memset(out, 0, HV_STATE_ALIGN);
    HvStateBuf b;
    hv_sbuf_init(&b);
    hv_sbuf_bytes(&b, h->magic, 8);
    hv_sbuf_u32(&b, h->format_version);
    hv_sbuf_u32(&b, h->header_size);
    hv_sbuf_bytes(&b, h->engine_build_id, 32);
    hv_sbuf_u32(&b, h->ncpus);
    hv_sbuf_u32(&b, h->screen_w);
    hv_sbuf_u32(&b, h->screen_h);
    hv_sbuf_u64(&b, h->ram_size);
    sbuf_disk_id(&b, &h->root_disk);
    sbuf_disk_id(&b, &h->aux_disk);
    hv_sbuf_u64(&b, h->sections_off);
    hv_sbuf_u64(&b, h->sections_len);
    hv_sbuf_bytes(&b, h->sections_sha256, 32);
    hv_sbuf_u64(&b, h->ram_table_off);
    hv_sbuf_u64(&b, h->ram_table_len);
    hv_sbuf_bytes(&b, h->ram_table_sha256, 32);
    hv_sbuf_u64(&b, h->ram_data_off);
    hv_sbuf_u64(&b, h->ram_data_len);
    hv_sbuf_u32(&b, h->ram_chunk_count);
    hv_sbuf_u32(&b, h->ram_run_count);
    if (b.err || b.len > HV_STATE_HDR_OFF_SHA256) {
        hv_sbuf_free(&b);
        return -1;
    }
    memcpy(out, b.data, b.len);
    hv_sbuf_free(&b);
    uint8_t digest[32];
    sha256_buf(out, HV_STATE_ALIGN, digest);
    memcpy(out + HV_STATE_HDR_OFF_SHA256, digest, 32);
    return 0;
}

static int decode_header(const uint8_t in[HV_STATE_ALIGN], StateHeader *h) {
    uint8_t tmp[HV_STATE_ALIGN];
    memcpy(tmp, in, HV_STATE_ALIGN);
    uint8_t want[32], got[32];
    memcpy(want, tmp + HV_STATE_HDR_OFF_SHA256, 32);
    memset(tmp + HV_STATE_HDR_OFF_SHA256, 0, 32);
    sha256_buf(tmp, HV_STATE_ALIGN, got);
    if (memcmp(want, got, 32) != 0) return -1;

    memset(h, 0, sizeof *h);
    HvStateReader r;
    hv_sread_init(&r, tmp, HV_STATE_HDR_OFF_SHA256);
    hv_sread_bytes(&r, h->magic, 8);
    h->format_version = hv_sread_u32(&r);
    h->header_size = hv_sread_u32(&r);
    hv_sread_bytes(&r, h->engine_build_id, 32);
    h->ncpus = hv_sread_u32(&r);
    h->screen_w = hv_sread_u32(&r);
    h->screen_h = hv_sread_u32(&r);
    h->ram_size = hv_sread_u64(&r);
    sread_disk_id(&r, &h->root_disk);
    sread_disk_id(&r, &h->aux_disk);
    h->sections_off = hv_sread_u64(&r);
    h->sections_len = hv_sread_u64(&r);
    hv_sread_bytes(&r, h->sections_sha256, 32);
    h->ram_table_off = hv_sread_u64(&r);
    h->ram_table_len = hv_sread_u64(&r);
    hv_sread_bytes(&r, h->ram_table_sha256, 32);
    h->ram_data_off = hv_sread_u64(&r);
    h->ram_data_len = hv_sread_u64(&r);
    h->ram_chunk_count = hv_sread_u32(&r);
    h->ram_run_count = hv_sread_u32(&r);
    memcpy(h->header_sha256, want, 32);
    return r.err ? -1 : 0;
}

/* ---- Sparse page helpers (ROM & RAM) ---- */

static int page_is_nonzero(const uint8_t *p, size_t len) {
    const uint64_t *q = (const uint64_t *)p;
    size_t n = len / 8;
    uint64_t acc = 0;
    for (size_t i = 0; i < n; i++) acc |= q[i];
    if (acc) return 1;
    for (size_t i = n * 8; i < len; i++)
        if (p[i]) return 1;
    return 0;
}

static int rom_save(const uint8_t *rom, HvStateBuf *b) {
    if (!rom) return -1;
    uint32_t count = 0;
    for (uint32_t i = 0; i < HV_STATE_ROM_PAGES; i++)
        if (page_is_nonzero(rom + (size_t)i * HV_STATE_PAGE, HV_STATE_PAGE)) count++;
    hv_sbuf_u32(b, count);
    for (uint32_t i = 0; i < HV_STATE_ROM_PAGES; i++) {
        const uint8_t *pg = rom + (size_t)i * HV_STATE_PAGE;
        if (!page_is_nonzero(pg, HV_STATE_PAGE)) continue;
        hv_sbuf_u32(b, i);
        hv_sbuf_bytes(b, pg, HV_STATE_PAGE);
    }
    return b->err ? -1 : 0;
}

static int rom_load(uint8_t *rom, HvStateReader *r, int dry_run) {
    if (!dry_run && !rom) return -1;
    size_t start = r->pos;
    uint32_t count = hv_sread_u32(r);
    if (r->err || count > HV_STATE_ROM_PAGES) return -1;
    int have_prev = 0;
    uint32_t prev = 0;
    for (uint32_t k = 0; k < count; k++) {
        uint32_t pg = hv_sread_u32(r);
        if (r->err || pg >= HV_STATE_ROM_PAGES || (have_prev && pg <= prev)) return -1;
        if (hv_sread_bytes(r, NULL, HV_STATE_PAGE) != 0) return -1;
        prev = pg;
        have_prev = 1;
    }
    if (r->err) return -1;
    if (dry_run) return 0;

    r->pos = start;
    count = hv_sread_u32(r);
    memset(rom, 0, HV_STATE_ROM_SIZE);
    for (uint32_t k = 0; k < count; k++) {
        uint32_t pg = hv_sread_u32(r);
        if (hv_sread_bytes(r, rom + (size_t)pg * HV_STATE_PAGE, HV_STATE_PAGE) != 0) return -1;
    }
    return r->err ? -1 : 0;
}

/* ---- Section framing ---- */

static int append_section(HvStateBuf *out, const char *name, uint32_t version, const uint8_t *payload, uint64_t len) {
    char nb[HV_STATE_SEC_NAME];
    memset(nb, 0, sizeof nb);
    size_t nlen = strlen(name);
    if (nlen >= sizeof nb) nlen = sizeof nb - 1;
    memcpy(nb, name, nlen);
    hv_sbuf_bytes(out, nb, sizeof nb);
    hv_sbuf_u32(out, version);
    hv_sbuf_u32(out, 0u);
    hv_sbuf_u64(out, len);
    if (len) hv_sbuf_bytes(out, payload, (size_t)len);
    return out->err ? -1 : 0;
}

static int save_cpus_section(HvVmapple *b, HvStateBuf *buf) {
    hv_sbuf_u32(buf, (uint32_t)b->ncpus);
    for (int i = 0; i < b->ncpus; i++) {
        if (hv_cpu_save(&b->cpu[i], buf) != 0) return -1;
    }
    return buf->err ? -1 : 0;
}

static int load_cpus_section(HvVmapple *b, HvStateReader *r, int dry_run) {
    uint32_t nc = hv_sread_u32(r);
    if (r->err || nc != (uint32_t)b->ncpus) return -1;
    for (uint32_t i = 0; i < nc; i++) {
        if (hv_cpu_load(&b->cpu[i], r, dry_run) != 0) return -1;
    }
    return r->err ? -1 : 0;
}

static int build_sections(HvVmapple *b, HvStateBuf *out) {
    HvStateBuf tmp;
    int rc = -1;
    hv_sbuf_init(&tmp);

#define SAVE_SEC(sec_name, fn_call) do { \
    tmp.len = 0; tmp.err = 0; \
    if ((fn_call) != 0) goto done; \
    if (append_section(out, (sec_name), 1u, tmp.data, (uint64_t)tmp.len) != 0) goto done; \
} while (0)

    SAVE_SEC("clock", hv_clock_save(&tmp));
    SAVE_SEC("cpus", save_cpus_section(b, &tmp));
    SAVE_SEC("gicv3", hv_gicv3_save(b->gic, &tmp));
    SAVE_SEC("pl011", hv_pl011_save(b->uart, &tmp));
    SAVE_SEC("pl031", hv_pl031_save(b->rtc, &tmp));
    SAVE_SEC("pl061", hv_pl061_save(b->gpio, &tmp));
    SAVE_SEC("vmapple", hv_vmapple_board_save(b, &tmp));
    SAVE_SEC("cfg", hv_cfg_save(b->cfg, &tmp));
    SAVE_SEC("rom", rom_save(b->rom, &tmp));
    SAVE_SEC("bdif", hv_bdif_save(b->bdif, &tmp));
    SAVE_SEC("aes", hv_aes_save(b->aes, &tmp));
    SAVE_SEC("pcie", hv_pcie_save(b->pcie, &tmp));
    if (b->aux_blk) SAVE_SEC("virtio_blk_aux", hv_virtio_blk_save(b->aux_blk, &tmp));
    if (b->root_blk) SAVE_SEC("virtio_blk_root", hv_virtio_blk_save(b->root_blk, &tmp));
    if (b->net) SAVE_SEC("virtio_net", hv_virtio_net_save(b->net, &tmp));
    if (b->snd) SAVE_SEC("virtio_snd", hv_virtio_snd_save(b->snd, &tmp));
    if (b->snd_in) SAVE_SEC("virtio_snd_in", hv_virtio_snd_save(b->snd_in, &tmp));
    if (b->keyboard) SAVE_SEC("virtio_kbd", hv_virtio_input_save(b->keyboard, &tmp));
    if (b->mouse) SAVE_SEC("virtio_mouse", hv_virtio_input_save(b->mouse, &tmp));
    if (b->balloon) SAVE_SEC("virtio_balloon", hv_virtio_balloon_save(b->balloon, &tmp));
    if (b->vusb) SAVE_SEC("virtio_usb", hv_virtio_usb_save(b->vusb, &tmp));
    if (b->vt) SAVE_SEC("virtio_vt", hv_virtio_vt_save(b->vt, &tmp));
    if (b->usb) SAVE_SEC("xhci", hv_xhci_save(b->usb, &tmp));
    if (b->pvg) SAVE_SEC("pvg_lite", hv_pvg_lite_save(b->pvg, &tmp));

    /* Optional Part 2 opaque GPU blob. */
    uint8_t *metal_buf = NULL;
    size_t metal_len = 0;
    HvPvgMetal *metal = b->pvg ? hv_pvg_lite_get_metal(b->pvg) : NULL;
    if (metal) {
        if (hv_pvg_metal_save(metal, &metal_buf, &metal_len) != 0) {
            free(metal_buf);
            goto done;
        }
    }
    if (append_section(out, "pvg_metal", 1u, metal_buf, (uint64_t)metal_len) != 0) {
        free(metal_buf);
        goto done;
    }
    free(metal_buf);

#undef SAVE_SEC
    rc = 0;
done:
    hv_sbuf_free(&tmp);
    return rc;
}

typedef struct {
    const char *name;
    int required;
    int seen;
    int (*apply)(HvVmapple *b, HvStateReader *r, int dry_run);
} SectionSlot;

static int load_sec_clock(HvVmapple *b, HvStateReader *r, int dry) { (void)b; return hv_clock_load(r, dry); }
static int load_sec_cpus(HvVmapple *b, HvStateReader *r, int dry) { return load_cpus_section(b, r, dry); }
static int load_sec_gic(HvVmapple *b, HvStateReader *r, int dry) { return hv_gicv3_load(b->gic, r, dry); }
static int load_sec_pl011(HvVmapple *b, HvStateReader *r, int dry) { return hv_pl011_load(b->uart, r, dry); }
static int load_sec_pl031(HvVmapple *b, HvStateReader *r, int dry) { return hv_pl031_load(b->rtc, r, dry); }
static int load_sec_pl061(HvVmapple *b, HvStateReader *r, int dry) { return hv_pl061_load(b->gpio, r, dry); }
static int load_sec_vmapple(HvVmapple *b, HvStateReader *r, int dry) { return hv_vmapple_board_load(b, r, dry); }
static int load_sec_cfg(HvVmapple *b, HvStateReader *r, int dry) { return hv_cfg_load(b->cfg, r, dry); }
static int load_sec_rom(HvVmapple *b, HvStateReader *r, int dry) { return rom_load(b->rom, r, dry); }
static int load_sec_bdif(HvVmapple *b, HvStateReader *r, int dry) { return hv_bdif_load(b->bdif, r, dry); }
static int load_sec_aes(HvVmapple *b, HvStateReader *r, int dry) { return hv_aes_load(b->aes, r, dry); }
static int load_sec_pcie(HvVmapple *b, HvStateReader *r, int dry) { return hv_pcie_load(b->pcie, r, dry); }
static int load_sec_aux_blk(HvVmapple *b, HvStateReader *r, int dry) { return b->aux_blk ? hv_virtio_blk_load(b->aux_blk, r, dry) : -1; }
static int load_sec_root_blk(HvVmapple *b, HvStateReader *r, int dry) { return b->root_blk ? hv_virtio_blk_load(b->root_blk, r, dry) : -1; }
static int load_sec_net(HvVmapple *b, HvStateReader *r, int dry) { return b->net ? hv_virtio_net_load(b->net, r, dry) : -1; }
static int load_sec_snd(HvVmapple *b, HvStateReader *r, int dry) { return b->snd ? hv_virtio_snd_load(b->snd, r, dry) : -1; }
static int load_sec_snd_in(HvVmapple *b, HvStateReader *r, int dry) { return b->snd_in ? hv_virtio_snd_load(b->snd_in, r, dry) : -1; }
static int load_sec_kbd(HvVmapple *b, HvStateReader *r, int dry) { return b->keyboard ? hv_virtio_input_load(b->keyboard, r, dry) : -1; }
static int load_sec_mouse(HvVmapple *b, HvStateReader *r, int dry) { return b->mouse ? hv_virtio_input_load(b->mouse, r, dry) : -1; }
static int load_sec_balloon(HvVmapple *b, HvStateReader *r, int dry) { return b->balloon ? hv_virtio_balloon_load(b->balloon, r, dry) : -1; }
static int load_sec_vusb(HvVmapple *b, HvStateReader *r, int dry) { return b->vusb ? hv_virtio_usb_load(b->vusb, r, dry) : -1; }
static int load_sec_vt(HvVmapple *b, HvStateReader *r, int dry) { return b->vt ? hv_virtio_vt_load(b->vt, r, dry) : -1; }
static int load_sec_xhci(HvVmapple *b, HvStateReader *r, int dry) { return b->usb ? hv_xhci_load(b->usb, r, dry) : -1; }
static int load_sec_pvg(HvVmapple *b, HvStateReader *r, int dry) {
    if (!b->pvg) return -1;
    if (dry && r->len - r->pos >= 16) {
        uint32_t cur_w = 0, cur_h = 0;
        hv_pvg_lite_get_mode(&cur_w, &cur_h);
        size_t tail = r->len - 16;
        uint32_t dw = (uint32_t)r->data[tail] | ((uint32_t)r->data[tail + 1] << 8) |
                      ((uint32_t)r->data[tail + 2] << 16) | ((uint32_t)r->data[tail + 3] << 24);
        uint32_t dh = (uint32_t)r->data[tail + 4] | ((uint32_t)r->data[tail + 5] << 8) |
                      ((uint32_t)r->data[tail + 6] << 16) | ((uint32_t)r->data[tail + 7] << 24);
        if (dw != cur_w || dh != cur_h) return -1;
    }
    return hv_pvg_lite_load(b->pvg, r, dry);
}
static int load_sec_metal(HvVmapple *b, HvStateReader *r, int dry) {
    size_t len = r->len - r->pos;
    if (len > HV_STATE_MAX_METAL) return -1;
    const uint8_t *ptr = r->data + r->pos;
    if (hv_sread_bytes(r, NULL, len) != 0) return -1;
    /* Without a GPU here the guest goes on as one whose screen is not drawn. */
    if (!dry && len > 0) return hv_pvg_metal_load(b->pvg ? hv_pvg_lite_start_metal(b->pvg) : NULL, ptr, len);
    return 0;
}

static int parse_and_process_sections(HvVmapple *b, const uint8_t *data, size_t len, int dry_run) {
    SectionSlot slots[] = {
        {"clock",           1, 0, load_sec_clock},
        {"cpus",            1, 0, load_sec_cpus},
        {"gicv3",           1, 0, load_sec_gic},
        {"pl011",           1, 0, load_sec_pl011},
        {"pl031",           1, 0, load_sec_pl031},
        {"pl061",           1, 0, load_sec_pl061},
        {"vmapple",         1, 0, load_sec_vmapple},
        {"cfg",             1, 0, load_sec_cfg},
        {"rom",             1, 0, load_sec_rom},
        {"bdif",            1, 0, load_sec_bdif},
        {"aes",             1, 0, load_sec_aes},
        {"pcie",            1, 0, load_sec_pcie},
        {"virtio_blk_aux",  b->aux_blk != NULL,  0, load_sec_aux_blk},
        {"virtio_blk_root", b->root_blk != NULL, 0, load_sec_root_blk},
        {"virtio_net",      b->net != NULL,      0, load_sec_net},
        {"virtio_snd",      b->snd != NULL,      0, load_sec_snd},
        {"virtio_snd_in",   0,                   0, load_sec_snd_in}, /* older states: one device was both */
        {"virtio_kbd",      b->keyboard != NULL, 0, load_sec_kbd},
        {"virtio_mouse",    b->mouse != NULL,    0, load_sec_mouse},
        {"virtio_balloon",  b->balloon != NULL,  0, load_sec_balloon},
        {"virtio_usb",      b->vusb != NULL,     0, load_sec_vusb},
        {"virtio_vt",       b->vt != NULL,       0, load_sec_vt},
        {"xhci",            b->usb != NULL,      0, load_sec_xhci},
        {"pvg_lite",        b->pvg != NULL,      0, load_sec_pvg},
        {"pvg_metal",       0,                   0, load_sec_metal},
    };
    const size_t nslots = sizeof slots / sizeof slots[0];
    HvStateReader sr;
    hv_sread_init(&sr, data, len);
    while (sr.pos < sr.len) {
        char name[HV_STATE_SEC_NAME];
        hv_sread_bytes(&sr, name, sizeof name);
        uint32_t ver = hv_sread_u32(&sr);
        uint32_t flags = hv_sread_u32(&sr);
        uint64_t slen = hv_sread_u64(&sr);
        if (sr.err || name[HV_STATE_SEC_NAME - 1] != '\0' || ver != 1u || flags != 0u ||
            slen > sr.len - sr.pos) {
            return -1;
        }
        const uint8_t *payload = sr.data + sr.pos;
        sr.pos += (size_t)slen;
        size_t idx = nslots;
        for (size_t i = 0; i < nslots; i++) {
            if (strcmp(slots[i].name, name) == 0) {
                idx = i;
                break;
            }
        }
        if (idx == nslots || slots[idx].seen) return -1;
        slots[idx].seen = 1;
        HvStateReader sub;
        hv_sread_init(&sub, payload, (size_t)slen);
        if (slots[idx].apply(b, &sub, dry_run) != 0) return -1;
        if (!hv_sread_eof(&sub)) return -1;
    }
    if (!hv_sread_eof(&sr)) return -1;
    for (size_t i = 0; i < nslots; i++) {
        if (slots[i].required && !slots[i].seen) return -1;
    }
    return 0;
}

/* ---- RAM table encode / decode ---- */

static int encode_ram_table(const RamChunkDesc *chunks, uint32_t nchunks,
                            const RamRunDesc *runs, uint32_t nruns, HvStateBuf *out) {
    for (uint32_t i = 0; i < nchunks; i++) {
        hv_sbuf_u32(out, chunks[i].first_run);
        hv_sbuf_u32(out, chunks[i].run_count);
        hv_sbuf_u64(out, chunks[i].data_off);
        hv_sbuf_u64(out, chunks[i].data_len);
        hv_sbuf_bytes(out, chunks[i].sha256, 32);
    }
    for (uint32_t i = 0; i < nruns; i++) {
        hv_sbuf_u32(out, runs[i].start_page);
        hv_sbuf_u32(out, runs[i].page_count);
    }
    return out->err ? -1 : 0;
}

#define RAM_CHUNK_SER_SIZE (4u + 4u + 8u + 8u + 32u)
#define RAM_RUN_SER_SIZE   (4u + 4u)

static int decode_and_validate_ram_table(const uint8_t *data, size_t len, const StateHeader *h,
                                         uint64_t file_size, RamChunkDesc **out_chunks,
                                         RamRunDesc **out_runs) {
    *out_chunks = NULL;
    *out_runs = NULL;
    uint64_t total_pages = h->ram_size / HV_STATE_PAGE;
    uint64_t expected_chunks = (h->ram_size + HV_STATE_CHUNK_BYTES - 1u) / HV_STATE_CHUNK_BYTES;
    if ((h->ram_size % HV_STATE_PAGE) != 0 || expected_chunks != h->ram_chunk_count) return -1;
    uint64_t expected_len = (uint64_t)h->ram_chunk_count * RAM_CHUNK_SER_SIZE +
                            (uint64_t)h->ram_run_count * RAM_RUN_SER_SIZE;
    if (expected_len != len || len > HV_STATE_MAX_TABLE) return -1;

    RamChunkDesc *chunks = h->ram_chunk_count ? calloc(h->ram_chunk_count, sizeof *chunks) : NULL;
    RamRunDesc *runs = h->ram_run_count ? calloc(h->ram_run_count, sizeof *runs) : NULL;
    if ((h->ram_chunk_count && !chunks) || (h->ram_run_count && !runs)) {
        free(chunks);
        free(runs);
        return -1;
    }

    HvStateReader r;
    hv_sread_init(&r, data, len);
    for (uint32_t i = 0; i < h->ram_chunk_count; i++) {
        chunks[i].first_run = hv_sread_u32(&r);
        chunks[i].run_count = hv_sread_u32(&r);
        chunks[i].data_off = hv_sread_u64(&r);
        chunks[i].data_len = hv_sread_u64(&r);
        hv_sread_bytes(&r, chunks[i].sha256, 32);
    }
    for (uint32_t i = 0; i < h->ram_run_count; i++) {
        runs[i].start_page = hv_sread_u32(&r);
        runs[i].page_count = hv_sread_u32(&r);
    }
    if (!hv_sread_eof(&r)) {
        free(chunks);
        free(runs);
        return -1;
    }

    uint64_t expected_off = h->ram_data_off;
    uint32_t expected_run = 0;
    for (uint32_t c = 0; c < h->ram_chunk_count; c++) {
        uint64_t chunk_first_pg = (uint64_t)c * HV_STATE_CHUNK_PAGES;
        uint64_t chunk_end_pg = chunk_first_pg + HV_STATE_CHUNK_PAGES;
        if (chunk_end_pg > total_pages) chunk_end_pg = total_pages;
        if (chunks[c].first_run != expected_run || chunks[c].run_count > h->ram_run_count - expected_run) {
            goto bad;
        }
        if (chunks[c].data_off != expected_off || (chunks[c].data_len % HV_STATE_PAGE) != 0 ||
            chunks[c].data_len > HV_STATE_CHUNK_BYTES) {
            goto bad;
        }
        if (chunks[c].data_off > file_size || chunks[c].data_len > file_size - chunks[c].data_off) {
            goto bad;
        }
        uint64_t prev_end = chunk_first_pg;
        uint64_t chunk_pages = 0;
        for (uint32_t j = 0; j < chunks[c].run_count; j++) {
            const RamRunDesc *rn = &runs[chunks[c].first_run + j];
            if (rn->page_count == 0 || rn->start_page < prev_end) goto bad;
            uint64_t rn_end = (uint64_t)rn->start_page + rn->page_count;
            if (rn_end > chunk_end_pg) goto bad;
            prev_end = rn_end;
            chunk_pages += rn->page_count;
        }
        if (chunk_pages * HV_STATE_PAGE != chunks[c].data_len) goto bad;
        expected_run += chunks[c].run_count;
        expected_off += chunks[c].data_len;
    }
    if (expected_run != h->ram_run_count || expected_off - h->ram_data_off != h->ram_data_len) goto bad;
    *out_chunks = chunks;
    *out_runs = runs;
    return 0;

bad:
    free(chunks);
    free(runs);
    return -1;
}

/* ---- 4-thread O_DIRECT RAM scan, save, verify and restore ---- */

typedef struct {
    HvVmapple *b;
    uint32_t nchunks;
    uint32_t next_chunk;
    int fd;
    int direct_used;
    pthread_mutex_t mu;
    int err;
    /* Pass 1 save output: per-chunk run arrays */
    RamRunDesc **chunk_runs;
    uint32_t *chunk_nruns;
    /* Pass 2 save / load */
    RamChunkDesc *chunks;
    RamRunDesc *runs;
    int use_seek_data;
    GuestCalendar calendar; /* found while loading */
} RamIoCtx;

static int scan_chunk_runs(RamIoCtx *ctx, uint32_t c, RamRunDesc **out_runs, uint32_t *out_nruns) {
    uint64_t start_pg = (uint64_t)c * HV_STATE_CHUNK_PAGES;
    uint64_t total_pages = ctx->b->ram_size / HV_STATE_PAGE;
    uint64_t end_pg = start_pg + HV_STATE_CHUNK_PAGES;
    if (end_pg > total_pages) end_pg = total_pages;
    uint32_t npg = (uint32_t)(end_pg - start_pg);

    uint8_t is_nz[HV_STATE_CHUNK_PAGES];
    memset(is_nz, 0, npg);

    for (uint32_t i = 0; i < npg; i++) {
        uint64_t off = (start_pg + i) * HV_STATE_PAGE;
        is_nz[i] = (uint8_t)page_is_nonzero(ctx->b->ram + off, HV_STATE_PAGE);
    }

    uint32_t max_runs = npg / 2u + 1u;
    RamRunDesc *rr = malloc((size_t)max_runs * sizeof *rr);
    if (!rr) return -1;
    uint32_t nr = 0;
    uint32_t i = 0;
    while (i < npg) {
        if (!is_nz[i]) {
            i++;
            continue;
        }
        uint32_t j = i + 1;
        while (j < npg && is_nz[j]) j++;
        rr[nr].start_page = (uint32_t)(start_pg + i);
        rr[nr].page_count = j - i;
        nr++;
        i = j;
    }
    *out_runs = rr;
    *out_nruns = nr;
    return 0;
}

/* Pre-scan balloon holes with SEEK_DATA/SEEK_HOLE on one thread (lseek moves fd offset). */
static int build_data_bitmap(HvVmapple *b, uint8_t **out_bitmap) {
    *out_bitmap = NULL;
#ifdef SEEK_DATA
    if (b->ram_fd < 0) return 0;
    uint64_t total_pages = b->ram_size / HV_STATE_PAGE;
    uint8_t *bm = calloc((size_t)total_pages, 1);
    if (!bm) return -1;
    off_t saved_off = lseek(b->ram_fd, 0, SEEK_CUR);
    off_t cur = 0;
    off_t end = (off_t)b->ram_size;
    while (cur < end) {
        off_t d = lseek(b->ram_fd, cur, SEEK_DATA);
        if (d < 0) {
            if (errno == ENXIO) break; /* rest of file is holes */
            if (saved_off >= 0) (void)lseek(b->ram_fd, saved_off, SEEK_SET);
            free(bm);
            return 0; /* unsupported filesystem: fall back to full scan */
        }
        if (d >= end) break;
        off_t h = lseek(b->ram_fd, d, SEEK_HOLE);
        if (h < 0) {
            if (saved_off >= 0) (void)lseek(b->ram_fd, saved_off, SEEK_SET);
            free(bm);
            return 0;
        }
        if (h > end) h = end;
        uint64_t p0 = (uint64_t)d / HV_STATE_PAGE;
        uint64_t p1 = ((uint64_t)h + HV_STATE_PAGE - 1u) / HV_STATE_PAGE;
        if (p1 > total_pages) p1 = total_pages;
        for (uint64_t p = p0; p < p1; p++) bm[p] = 1;
        cur = h;
    }
    if (saved_off >= 0) (void)lseek(b->ram_fd, saved_off, SEEK_SET);
    *out_bitmap = bm;
#else
    (void)b;
#endif
    return 0;
}

typedef struct {
    RamIoCtx *ctx;
    const uint8_t *data_bitmap;
    int mode; /* 0 = scan, 1 = write, 2 = verify, 3 = restore */
} RamWorkerArg;

static void punch_ram_gap(HvVmapple *b, uint64_t start_pg, uint64_t end_pg) {
    if (end_pg <= start_pg) return;
    uint64_t off = start_pg * HV_STATE_PAGE;
    uint64_t len = (end_pg - start_pg) * HV_STATE_PAGE;
#ifdef __APPLE__
    if (b->ram_fd >= 0) {
        struct fpunchhole ph = {.fp_flags = 0, .reserved = 0, .fp_offset = (off_t)off, .fp_length = (off_t)len};
        if (fcntl(b->ram_fd, F_PUNCHHOLE, &ph) == 0) {
            msync(b->ram + off, len, MS_INVALIDATE);
            return;
        }
    }
    memset(b->ram + off, 0, len);
#elif defined(__linux__)
    if (b->ram_fd >= 0) {
        if (fallocate(b->ram_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)len) == 0) {
            return;
        }
    } else if (madvise(b->ram + off, len, MADV_DONTNEED) == 0) {
        return;
    }
    memset(b->ram + off, 0, len);
#else
    memset(b->ram + off, 0, len);
#endif
}

static void *ram_worker(void *opaque) {
    RamWorkerArg *arg = opaque;
    RamIoCtx *ctx = arg->ctx;
    uint8_t *stage = NULL;
    if (arg->mode != 0) {
        stage = alloc_aligned(HV_STATE_CHUNK_BYTES);
        if (!stage) {
            pthread_mutex_lock(&ctx->mu);
            ctx->err = 1;
            pthread_mutex_unlock(&ctx->mu);
            return NULL;
        }
    }
    for (;;) {
        pthread_mutex_lock(&ctx->mu);
        if (ctx->err || ctx->next_chunk >= ctx->nchunks) {
            pthread_mutex_unlock(&ctx->mu);
            break;
        }
        uint32_t c = ctx->next_chunk++;
        pthread_mutex_unlock(&ctx->mu);

        if (arg->mode == 0) {
            RamRunDesc *rr = NULL;
            uint32_t nr = 0;
            uint64_t start_pg = (uint64_t)c * HV_STATE_CHUNK_PAGES;
            uint64_t total_pages = ctx->b->ram_size / HV_STATE_PAGE;
            uint64_t end_pg = start_pg + HV_STATE_CHUNK_PAGES;
            if (end_pg > total_pages) end_pg = total_pages;
            uint32_t npg = (uint32_t)(end_pg - start_pg);
            if (arg->data_bitmap) {
                uint8_t is_nz[HV_STATE_CHUNK_PAGES];
                memset(is_nz, 0, npg);
                for (uint32_t i = 0; i < npg; i++) {
                    uint64_t pg = start_pg + i;
                    if (!arg->data_bitmap[pg]) continue;
                    is_nz[i] = (uint8_t)page_is_nonzero(ctx->b->ram + pg * HV_STATE_PAGE, HV_STATE_PAGE);
                }
                rr = malloc((size_t)(npg / 2u + 1u) * sizeof *rr);
                if (!rr) {
                    pthread_mutex_lock(&ctx->mu);
                    ctx->err = 1;
                    pthread_mutex_unlock(&ctx->mu);
                    break;
                }
                for (uint32_t i = 0; i < npg;) {
                    if (!is_nz[i]) { i++; continue; }
                    uint32_t j = i + 1;
                    while (j < npg && is_nz[j]) j++;
                    rr[nr].start_page = (uint32_t)(start_pg + i);
                    rr[nr].page_count = j - i;
                    nr++;
                    i = j;
                }
            } else if (scan_chunk_runs(ctx, c, &rr, &nr) != 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
            ctx->chunk_runs[c] = rr;
            ctx->chunk_nruns[c] = nr;
        } else if (arg->mode == 1) {
            RamChunkDesc *cd = &ctx->chunks[c];
            size_t pos = 0;
            for (uint32_t j = 0; j < cd->run_count; j++) {
                const RamRunDesc *rn = &ctx->runs[cd->first_run + j];
                size_t bytes = (size_t)rn->page_count * HV_STATE_PAGE;
                memcpy(stage + pos, ctx->b->ram + (uint64_t)rn->start_page * HV_STATE_PAGE, bytes);
                pos += bytes;
            }
            if (pos != cd->data_len) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
            sha256_buf(stage, pos, cd->sha256);
            if (pos && pwrite_all(ctx->fd, stage, pos, cd->data_off, &ctx->direct_used, &ctx->mu) != 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
        } else if (arg->mode == 2) {
            const RamChunkDesc *cd = &ctx->chunks[c];
            if (cd->data_len == 0) {
                uint8_t digest[32];
                sha256_buf(stage, 0, digest);
                if (memcmp(digest, cd->sha256, 32) != 0) {
                    pthread_mutex_lock(&ctx->mu);
                    ctx->err = 1;
                    pthread_mutex_unlock(&ctx->mu);
                    break;
                }
                continue;
            }
            if (pread_all(ctx->fd, stage, (size_t)cd->data_len, cd->data_off, &ctx->direct_used, &ctx->mu) != 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
            uint8_t digest[32];
            sha256_buf(stage, (size_t)cd->data_len, digest);
            if (memcmp(digest, cd->sha256, 32) != 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
        } else if (arg->mode >= 3) { /* 4: checked on the way, into memory that is still blank */
            const RamChunkDesc *cd = &ctx->chunks[c];
            uint64_t chunk_first_pg = (uint64_t)c * HV_STATE_CHUNK_PAGES;
            uint64_t total_pages = ctx->b->ram_size / HV_STATE_PAGE;
            uint64_t chunk_end_pg = chunk_first_pg + HV_STATE_CHUNK_PAGES;
            if (chunk_end_pg > total_pages) chunk_end_pg = total_pages;

            if (cd->data_len && pread_all(ctx->fd, stage, (size_t)cd->data_len, cd->data_off, &ctx->direct_used, &ctx->mu) != 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
            uint8_t digest[32];
            if (arg->mode == 4) sha256_buf(stage, (size_t)cd->data_len, digest);
            if (arg->mode == 4 && memcmp(digest, cd->sha256, 32) != 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->err = 1;
                pthread_mutex_unlock(&ctx->mu);
                break;
            }
            uint64_t cur = chunk_first_pg;
            size_t pos = 0;
            for (uint32_t j = 0; j < cd->run_count; j++) {
                const RamRunDesc *rn = &ctx->runs[cd->first_run + j];
                if (rn->start_page > cur) punch_ram_gap(ctx->b, cur, rn->start_page);
                size_t bytes = (size_t)rn->page_count * HV_STATE_PAGE;
                uint8_t *to = ctx->b->ram + (uint64_t)rn->start_page * HV_STATE_PAGE;
                memcpy(to, stage + pos, bytes);
                calendar_scan(&ctx->calendar, to, bytes);
                pos += bytes;
                cur = (uint64_t)rn->start_page + rn->page_count;
            }
            if (cur < chunk_end_pg) punch_ram_gap(ctx->b, cur, chunk_end_pg);
        }
    }
    free(stage);
    return NULL;
}

static int run_ram_workers(RamIoCtx *ctx, const uint8_t *data_bitmap, int mode) {
    ctx->next_chunk = 0;
    ctx->err = 0;
    int nthreads = HV_STATE_IO_THREADS;
    if ((uint32_t)nthreads > ctx->nchunks) nthreads = ctx->nchunks ? (int)ctx->nchunks : 1;
    pthread_t th[HV_STATE_IO_THREADS];
    RamWorkerArg arg = {.ctx = ctx, .data_bitmap = data_bitmap, .mode = mode};
    int started = 0;
    for (int i = 0; i < nthreads; i++) {
        if (pthread_create(&th[i], NULL, ram_worker, &arg) != 0) {
            pthread_mutex_lock(&ctx->mu);
            ctx->err = 1;
            pthread_mutex_unlock(&ctx->mu);
            break;
        }
        started++;
    }
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
    return ctx->err ? -1 : 0;
}

/* ---- Quiesce / Resume helpers ---- */

static void quiesce_machine(HvVmapple *b) {
    hv_machine_pause(b->m);
    for (int i = 0; i < b->ncpus; i++) {
        b->cpu[i].excl_addr = ~0ull;
        b->cpu[i].excl_size = 0;
        b->cpu[i].excl_val[0] = 0;
        b->cpu[i].excl_val[1] = 0;
    }
    hv_virtio_blk_quiesce(b->root_blk);
    hv_virtio_blk_quiesce(b->aux_blk);
    hv_net_quiesce();
    hv_virtio_snd_quiesce(b->snd);
    hv_virtio_snd_quiesce(b->snd_in);
    hv_virtio_vt_quiesce(b->vt);
    hv_dev_lock(b->m);
    hv_pl031_tick(b->rtc);
    if (b->usb) hv_xhci_poll(b->usb);
    if (b->keyboard) hv_virtio_input_poll(b->keyboard);
    if (b->mouse) hv_virtio_input_poll(b->mouse);
    if (b->vusb) hv_virtio_usb_poll(b->vusb);
    if (b->balloon) hv_virtio_balloon_poll(b->balloon);
    if (b->bdif) hv_bdif_poll(b->bdif);
    hv_dev_unlock(b->m);
    hv_pvg_lite_quiesce(b->pvg);
    if (b->bdif) {
        if (b->bdif->root && (!b->root_blk || b->root_blk->disk != b->bdif->root)) hv_disk_flush(b->bdif->root);
        if (b->bdif->aux && (!b->aux_blk || b->aux_blk->disk != b->bdif->aux)) hv_disk_flush(b->bdif->aux);
    }
}

static void resume_machine(HvVmapple *b) {
    hv_virtio_snd_resume(b->snd);
    hv_virtio_snd_resume(b->snd_in);
    hv_net_resume();
    hv_machine_resume(b->m);
}

/* ---- Aligned metadata write / read ---- */

static int write_aligned_blob(int fd, const uint8_t *data, size_t len, uint64_t off, int *direct_used) {
    size_t padded = (size_t)align_up(len, HV_STATE_ALIGN);
    uint8_t *buf = alloc_aligned(padded);
    if (!buf) return -1;
    memset(buf, 0, padded);
    if (len) memcpy(buf, data, len);
    int rc = pwrite_all(fd, buf, padded, off, direct_used, NULL);
    free(buf);
    return rc;
}

static int read_aligned_blob(int fd, uint8_t **out_data, size_t len, uint64_t off, int *direct_used) {
    *out_data = NULL;
    size_t padded = (size_t)align_up(len, HV_STATE_ALIGN);
    uint8_t *buf = alloc_aligned(padded);
    if (!buf) return -1;
    if (padded && pread_all(fd, buf, padded, off, direct_used, NULL) != 0) {
        free(buf);
        return -1;
    }
    *out_data = buf;
    return 0;
}

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* ---- Public API ---- */

/* What was written to the disk is on the phone's storage, whatever HV_FLUSH says: the state is of no
   use beside an older disk. */
static int sync_disk(HvDisk *d) {
    if (!d || d->fd < 0 || d->ov || d->readonly) return 0;
    if (d->wfd >= 0 && fsync(d->wfd) != 0) return -1;
    return fsync(d->fd);
}

static int state_save(HvVmapple *b, const char *path, int stop);

int hv_state_save(HvVmapple *b, const char *path) {
    return state_save(b, path, 0);
}

int hv_state_save_stop(HvVmapple *b, const char *path) {
    return state_save(b, path, 1);
}

/* The translations kept with a state (codekeep.h) are for its memory and this build. */
static void code_name(const char *path, char *out, size_t len) { snprintf(out, len, "%s.code", path); }
static void code_key(const StateHeader *h, uint8_t out[32]) {
    Sha256Ctx c;
    uint8_t build[32];
    compute_build_id(build);
    sha256_init(&c);
    sha256_update(&c, build, 32);
    sha256_update(&c, h->sections_sha256, 32);
    sha256_update(&c, h->ram_table_sha256, 32);
    sha256_final(&c, out);
}

void hv_state_discard(const char *path) {
    char p[1200], dir[1100];
    static const char *const ends[] = {"", ".root", ".aux", ".code"};
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof p, "%s%s", path, ends[i]);
        unlink(p);
    }
    hv_state_sweep(path);
    snprintf(dir, sizeof dir, "%s", path);
    (void)fsync_dir_of(dir);
}

void hv_state_sweep(const char *path) {
    char dir[1100];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (!slash) return;
    *slash = 0;
    const char *base = slash + 1;
    size_t n = strlen(base);
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (strncmp(e->d_name, base, n)) continue;
        const char *rest = e->d_name + n;
        if (strncmp(rest, ".tmp.", 5) && strncmp(rest, ".consumed.", 10) && strcmp(rest, ".code.tmp") &&
            (strcmp(rest, ".code") || access(path, F_OK) == 0)) continue; /* the translations go with their state */
        char p[1400];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        unlink(p);
    }
    closedir(d);
}

static int state_save(HvVmapple *b, const char *path, int stop) {
    if (!b || !path || !*path || !b->m || !b->ram || !b->rom || !b->cfg) return -1;
    if ((b->ram_size % HV_STATE_PAGE) != 0) return -1;
    if (hv_self != NULL) return -1; /* must not be called from a vCPU thread */

    int rc = -1;
    int fd = -1;
    int direct_used = 0;
    int placed = 0; /* the state is under its own name */
    HvCodeSave *code = NULL;
    char code_path[1200];
    uint64_t code_ms = 0;
    size_t tmp_len = strlen(path) + 64;
    char *tmp_path = malloc(tmp_len);
    if (!tmp_path) return -1;
    snprintf(tmp_path, tmp_len, "%s.tmp.%ld", path, (long)getpid());

    HvStateBuf sec_buf, tbl_buf;
    hv_sbuf_init(&sec_buf);
    hv_sbuf_init(&tbl_buf);

    uint8_t *data_bitmap = NULL;
    RamIoCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    pthread_mutex_init(&ctx.mu, NULL);
    pthread_mutex_init(&ctx.calendar.mu, NULL);

    uint64_t t0 = now_ms();
    quiesce_machine(b);
    uint64_t t1 = now_ms();

    StateHeader hdr;
    memset(&hdr, 0, sizeof hdr);
    memcpy(hdr.magic, HV_STATE_MAGIC, 8);
    hdr.format_version = HV_STATE_VERSION;
    hdr.header_size = HV_STATE_ALIGN;
    compute_build_id(hdr.engine_build_id);
    hdr.ncpus = (uint32_t)b->ncpus;
    hv_pvg_lite_get_mode(&hdr.screen_w, &hdr.screen_h);
    hdr.ram_size = b->ram_size;

    if (sync_disk(board_root_disk(b)) != 0 || sync_disk(board_aux_disk(b)) != 0) goto out;
    if (compute_disk_id(board_root_disk(b), &hdr.root_disk) != 0) goto out;
    if (compute_disk_id(board_aux_disk(b), &hdr.aux_disk) != 0) goto out;

    if (build_sections(b, &sec_buf) != 0) goto out;
    sha256_buf(sec_buf.data, sec_buf.len, hdr.sections_sha256);
    hdr.sections_off = HV_STATE_ALIGN;
    hdr.sections_len = (uint64_t)sec_buf.len;

    uint64_t t2 = now_ms();
    if (build_data_bitmap(b, &data_bitmap) != 0) goto out;
    if (stop) {
        /* The translations first, and out of memory with them: 1 to 2 GB. Android ended a machine in the middle of this
           (2026-12-23), as looking at all of the guest's memory brings back what the phone had compressed. */
        uint64_t used = 0;
        for (uint64_t p = 0; p < b->ram_size / HV_STATE_PAGE; p++) used += data_bitmap ? data_bitmap[p] : 1;
        char dir[1200];
        snprintf(dir, sizeof dir, "%s", path);
        char *slash = strrchr(dir, '/');
        if (slash) slash[1] = 0;
        /* Up to about 1 GB, and only to save time: never the last of the storage. */
        struct statvfs vfs;
        int room = statvfs(slash ? dir : ".", &vfs) != 0 || (uint64_t)vfs.f_bavail * vfs.f_frsize > (3ull << 30) + used * HV_STATE_PAGE;
        code_name(path, code_path, sizeof code_path);
        /* The oldest code is from the start and the login: 230 MB a segment with its tables, to write now and to hold after the
           resume. What does not fit beside the guest's memory costs more than it saves: on the Fold7 (11.4 GB, guest 4) three
           segments put 1 GB of the machine into zram at the resume, and a film opened after it came back at 6-14,000 pages a
           second (2026-12-23). So there only the segment being filled and the keep area go along. */
        const char *segs = getenv("HV_CODE_KEEP_SEGS");
        uint64_t phone = (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE);
        hv_code_drop_old(b->m, segs && *segs ? atoi(segs) : phone > b->ram_size + (10ull << 30) ? 3 : 0);
        if (room) code = hv_code_save_begin(b->m, code_path);
        else unlink(code_path);
        hv_machine_drop_code(b->m);
        code_ms = now_ms() - t2;
    }

    ctx.b = b;
    ctx.nchunks = (uint32_t)((b->ram_size + HV_STATE_CHUNK_BYTES - 1u) / HV_STATE_CHUNK_BYTES);
    ctx.chunk_runs = calloc(ctx.nchunks, sizeof *ctx.chunk_runs);
    ctx.chunk_nruns = calloc(ctx.nchunks, sizeof *ctx.chunk_nruns);
    ctx.chunks = calloc(ctx.nchunks, sizeof *ctx.chunks);
    if (!ctx.chunk_runs || !ctx.chunk_nruns || !ctx.chunks) goto out;

    if (run_ram_workers(&ctx, data_bitmap, 0) != 0) goto out;

    uint32_t total_runs = 0;
    for (uint32_t c = 0; c < ctx.nchunks; c++) {
        if (ctx.chunk_nruns[c] > UINT32_MAX - total_runs) goto out;
        total_runs += ctx.chunk_nruns[c];
    }
    ctx.runs = total_runs ? calloc(total_runs, sizeof *ctx.runs) : NULL;
    if (total_runs && !ctx.runs) goto out;

    uint64_t table_len = (uint64_t)ctx.nchunks * RAM_CHUNK_SER_SIZE +
                         (uint64_t)total_runs * RAM_RUN_SER_SIZE;
    hdr.ram_table_off = align_up(hdr.sections_off + hdr.sections_len, HV_STATE_ALIGN);
    hdr.ram_table_len = table_len;
    hdr.ram_data_off = align_up(hdr.ram_table_off + hdr.ram_table_len, HV_STATE_ALIGN);
    hdr.ram_chunk_count = ctx.nchunks;
    hdr.ram_run_count = total_runs;

    uint64_t data_cursor = hdr.ram_data_off;
    uint32_t run_cursor = 0;
    for (uint32_t c = 0; c < ctx.nchunks; c++) {
        uint64_t cpages = 0;
        for (uint32_t j = 0; j < ctx.chunk_nruns[c]; j++) {
            ctx.runs[run_cursor + j] = ctx.chunk_runs[c][j];
            cpages += ctx.chunk_runs[c][j].page_count;
        }
        ctx.chunks[c].first_run = run_cursor;
        ctx.chunks[c].run_count = ctx.chunk_nruns[c];
        ctx.chunks[c].data_off = data_cursor;
        ctx.chunks[c].data_len = cpages * HV_STATE_PAGE;
        run_cursor += ctx.chunk_nruns[c];
        data_cursor += ctx.chunks[c].data_len;
    }
    hdr.ram_data_len = data_cursor - hdr.ram_data_off;

    fd = open_direct_or_fallback(tmp_path, O_RDWR | O_CREAT | O_TRUNC, 0600, &direct_used);
    if (fd < 0) goto out;
    ctx.fd = fd;
    ctx.direct_used = direct_used;

    uint64_t t3 = now_ms();
    if (run_ram_workers(&ctx, NULL, 1) != 0) goto out;
    uint64_t t4 = now_ms();
    direct_used = ctx.direct_used;

    if (encode_ram_table(ctx.chunks, ctx.nchunks, ctx.runs, total_runs, &tbl_buf) != 0) goto out;
    sha256_buf(tbl_buf.data, tbl_buf.len, hdr.ram_table_sha256);

    if (write_aligned_blob(fd, sec_buf.data, sec_buf.len, hdr.sections_off, &direct_used) != 0) goto out;
    if (write_aligned_blob(fd, tbl_buf.data, tbl_buf.len, hdr.ram_table_off, &direct_used) != 0) goto out;

    uint8_t *hdr_block = alloc_aligned(HV_STATE_ALIGN);
    if (!hdr_block) goto out;
    int hrc = encode_header(&hdr, hdr_block);
    if (hrc == 0) hrc = pwrite_all(fd, hdr_block, HV_STATE_ALIGN, 0, &direct_used, NULL);
    free(hdr_block);
    if (hrc != 0) goto out;

    if (fsync(fd) != 0) goto out;
    if (close(fd) != 0) {
        fd = -1;
        goto out;
    }
    fd = -1;

    /* A test on a throw-away disk: what it wrote goes beside the state, while the machine still stands. */
    if (board_root_disk(b) && board_root_disk(b)->ov) {
        char ov[1200];
        snprintf(ov, sizeof ov, "%s.root", path);
        if (hv_disk_overlay_write(board_root_disk(b), ov) != 0) goto out;
        snprintf(ov, sizeof ov, "%s.aux", path);
        if (hv_disk_overlay_write(board_aux_disk(b), ov) != 0) goto out;
    }

    if (rename(tmp_path, path) != 0) goto out;
    placed = 1;
    if (fsync_dir_of(path) != 0) goto out;

    rc = 0;
    fprintf(stderr, "hengevm: state: stopped in %llu ms, devices and GPU %llu, translations and a look for pages in use %llu, %llu MB of memory written in %llu, the rest %llu\n",
            (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1), (unsigned long long)(t3 - t2), (unsigned long long)(hdr.ram_data_len >> 20),
            (unsigned long long)(t4 - t3), (unsigned long long)(now_ms() - t4));
    if (stop) {
        uint8_t key[32];
        code_key(&hdr, key);
        struct stat st = {0};
        int kept = hv_code_save_end(code, key) == 0 && stat(code_path, &st) == 0;
        code = NULL;
        fprintf(stderr, "hengevm: state: translations %s, %llu MB, %llu ms\n", kept ? "kept" : "not kept", (unsigned long long)st.st_size >> 20, (unsigned long long)code_ms);
    }

out:
    hv_code_save_end(code, NULL);
    if (fd >= 0) close(fd);
    if (rc != 0) unlink(placed ? path : tmp_path); /* the machine runs on: no state of it may stay */
    if (ctx.chunk_runs) {
        for (uint32_t c = 0; c < ctx.nchunks; c++) free(ctx.chunk_runs[c]);
        free(ctx.chunk_runs);
    }
    free(ctx.chunk_nruns);
    free(ctx.chunks);
    free(ctx.runs);
    free(data_bitmap);
    pthread_mutex_destroy(&ctx.mu);
    hv_sbuf_free(&sec_buf);
    hv_sbuf_free(&tbl_buf);
    free(tmp_path);
    if (rc != 0 || !stop) resume_machine(b);
    return rc;
}

#define REFUSE(why) do { fprintf(stderr, "hengevm: state: refused: " why "\n"); goto out; } while (0)

int hv_state_load(HvVmapple *b, const char *path) {
    if (!b || !path || !*path || !b->m || !b->ram || !b->rom || !b->cfg) return -1;
    if ((b->ram_size % HV_STATE_PAGE) != 0) return -1;
    if (hv_self != NULL) return -1;
    /* Refuse to load while any vCPU or virtio-blk worker is still active. */
    for (int i = 0; i < b->ncpus; i++) {
        if (__atomic_load_n(&b->m->percpu[i].active, __ATOMIC_SEQ_CST) != 0) return -1;
    }
    if (b->root_blk) {
        pthread_mutex_lock(&b->root_blk->mu);
        int idle = (b->root_blk->completed == b->root_blk->submitted && b->root_blk->inflight == 0);
        pthread_mutex_unlock(&b->root_blk->mu);
        if (!idle) return -1;
    }
    if (b->aux_blk) {
        pthread_mutex_lock(&b->aux_blk->mu);
        int idle = (b->aux_blk->completed == b->aux_blk->submitted && b->aux_blk->inflight == 0);
        pthread_mutex_unlock(&b->aux_blk->mu);
        if (!idle) return -1;
    }

    int rc = -1;
    int fd = -1;
    int direct_used = 0;
    int renamed = 0;
    uint8_t *hdr_block = NULL;
    uint8_t *sec_data = NULL;
    uint8_t *tbl_data = NULL;
    RamChunkDesc *chunks = NULL;
    RamRunDesc *runs = NULL;
    RamIoCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    pthread_mutex_init(&ctx.mu, NULL);
    pthread_mutex_init(&ctx.calendar.mu, NULL);

    size_t consumed_len = strlen(path) + 64;
    char *consumed_path = malloc(consumed_len);
    if (!consumed_path) {
        pthread_mutex_destroy(&ctx.mu);
        return -1;
    }
    snprintf(consumed_path, consumed_len, "%s.consumed.%ld", path, (long)getpid());

    fd = open_direct_or_fallback(path, O_RDONLY, 0, &direct_used);
    if (fd < 0) goto out;

    struct stat st;
    if (fstat(fd, &st) != 0 || (uint64_t)st.st_size < HV_STATE_ALIGN) goto out;
    uint64_t file_size = (uint64_t)st.st_size;

    hdr_block = alloc_aligned(HV_STATE_ALIGN);
    if (!hdr_block) goto out;
    if (pread_all(fd, hdr_block, HV_STATE_ALIGN, 0, &direct_used, NULL) != 0) goto out;

    StateHeader hdr;
    if (decode_header(hdr_block, &hdr) != 0) goto out;
    if (memcmp(hdr.magic, HV_STATE_MAGIC, 8) != 0) goto out;
    if (hdr.format_version != HV_STATE_VERSION) goto out;
    if (hdr.header_size != HV_STATE_ALIGN) goto out;

    uint8_t build_id[32];
    compute_build_id(build_id);
    /* HV_STATE_ANY_BUILD (measuring): engines are compared from one state, which is right only while no saved struct changed. */
    if (memcmp(hdr.engine_build_id, build_id, 32) != 0 && !getenv("HV_STATE_ANY_BUILD")) REFUSE("another build of the engine wrote it");

    uint32_t cur_w = 0, cur_h = 0;
    hv_pvg_lite_get_mode(&cur_w, &cur_h);
    if (hdr.ncpus != (uint32_t)b->ncpus) REFUSE("the number of CPUs is another");
    if (hdr.ram_size != b->ram_size) REFUSE("the memory size is another");
    if (hdr.screen_w != cur_w || hdr.screen_h != cur_h) REFUSE("the screen size is another");

    if (board_root_disk(b) && board_root_disk(b)->ov) {
        char ov[1100];
        snprintf(ov, sizeof ov, "%s.root", path);
        if (hv_disk_overlay_read(board_root_disk(b), ov) != 0) goto out;
        snprintf(ov, sizeof ov, "%s.aux", path);
        if (hv_disk_overlay_read(board_aux_disk(b), ov) != 0) goto out;
    }
    DiskId root_id, aux_id;
    if (compute_disk_id(board_root_disk(b), &root_id) != 0) goto out;
    if (compute_disk_id(board_aux_disk(b), &aux_id) != 0) goto out;
    if (!disk_id_equal(&hdr.root_disk, &root_id)) REFUSE("the disk has changed since");
    if (!disk_id_equal(&hdr.aux_disk, &aux_id)) REFUSE("the auxiliary storage has changed since");

    /* Validate section and RAM table offsets/alignments/bounds. */
    if (hdr.sections_off != HV_STATE_ALIGN) goto out;
    if (hdr.sections_len > HV_STATE_MAX_SEC) goto out;
    if (hdr.sections_off > file_size || hdr.sections_len > file_size - hdr.sections_off) goto out;
    uint64_t expected_tbl_off = align_up(hdr.sections_off + hdr.sections_len, HV_STATE_ALIGN);
    if (hdr.ram_table_off != expected_tbl_off) goto out;
    if (hdr.ram_table_len > HV_STATE_MAX_TABLE) goto out;
    if (hdr.ram_table_off > file_size || hdr.ram_table_len > file_size - hdr.ram_table_off) goto out;
    uint64_t expected_data_off = align_up(hdr.ram_table_off + hdr.ram_table_len, HV_STATE_ALIGN);
    if (hdr.ram_data_off != expected_data_off) goto out;
    if (hdr.ram_data_off > file_size || hdr.ram_data_len > file_size - hdr.ram_data_off) goto out;
    if ((hdr.ram_data_len % HV_STATE_PAGE) != 0) goto out;
    if (align_up(hdr.ram_data_off + hdr.ram_data_len, HV_STATE_ALIGN) > file_size) goto out;

    /* Read and verify sections + dry-run every section. */
    if (read_aligned_blob(fd, &sec_data, (size_t)hdr.sections_len, hdr.sections_off, &direct_used) != 0) goto out;
    uint8_t sec_sha[32];
    sha256_buf(sec_data, (size_t)hdr.sections_len, sec_sha);
    if (memcmp(sec_sha, hdr.sections_sha256, 32) != 0) REFUSE("the devices' part is damaged");
    if (parse_and_process_sections(b, sec_data, (size_t)hdr.sections_len, 1) != 0) REFUSE("the devices do not fit");

    /* Read and verify RAM index table. */
    if (read_aligned_blob(fd, &tbl_data, (size_t)hdr.ram_table_len, hdr.ram_table_off, &direct_used) != 0) goto out;
    uint8_t tbl_sha[32];
    sha256_buf(tbl_data, (size_t)hdr.ram_table_len, tbl_sha);
    if (memcmp(tbl_sha, hdr.ram_table_sha256, 32) != 0) goto out;
    if (decode_and_validate_ram_table(tbl_data, (size_t)hdr.ram_table_len, &hdr, file_size, &chunks, &runs) != 0) {
        goto out;
    }

    /* Pass 1: verify SHA-256 of every RAM chunk before touching b or renaming path. */
    ctx.b = b;
    ctx.fd = fd;
    ctx.direct_used = direct_used;
    ctx.nchunks = hdr.ram_chunk_count;
    ctx.chunks = chunks;
    ctx.runs = runs;
    uint64_t t0 = now_ms();
    if (!b->ram_blank && run_ram_workers(&ctx, NULL, 2) != 0) REFUSE("the memory is damaged or unreadable");
    /* A machine that never ran has nothing to lose: one pass checks each piece and puts it in place, half the reading.
       The state counts as used only after it, so a damaged one still ends as refused, with blank memory again. */
    if (b->ram_blank && run_ram_workers(&ctx, NULL, 4) != 0) {
        punch_ram_gap(b, 0, b->ram_size / HV_STATE_PAGE);
        REFUSE("the memory is damaged or unreadable");
    }
    uint64_t t1 = now_ms();

    /* One-use-only commit point: rename away and fsync directory before mutating guest state. */
    /* HV_STATE_FROM (measuring): a throw-away disk's state that is read again and again, so it stays. */
    int keep = getenv("HV_STATE_FROM") && board_root_disk(b) && board_root_disk(b)->ov;
    if (!keep && rename(path, consumed_path) != 0) goto out;
    if (!keep && fsync_dir_of(path) != 0) {
        (void)rename(consumed_path, path);
        goto out;
    }
    renamed = !keep;

    /* Pass 2: restore RAM chunks and keep zero/ballooned gaps as holes. */
    hv_virtio_snd_quiesce(b->snd);
    hv_virtio_snd_quiesce(b->snd_in);
    if (!b->ram_blank && run_ram_workers(&ctx, NULL, 3) != 0) goto out;
    b->ram_blank = 0;
    uint64_t t2 = now_ms();

    /* Apply all device, CPU, ROM, clock, and optional GPU sections. */
    if (parse_and_process_sections(b, sec_data, (size_t)hdr.sections_len, 0) != 0) goto out;

    if (!getenv("HV_STATE_FROM")) calendar_advance(&ctx.calendar, hv_clock_away_ns); /* measuring: always the same time, or the jobs that came due meanwhile run too */
    hv_pcie_rebuild_lines(b->pcie);
    hv_machine_reset_after_load(b->m);
    uint64_t t3 = now_ms();
    char code[1200];
    uint8_t key[32];
    code_name(path, code, sizeof code), code_key(&hdr, key);
    if (hv_code_load(b->m, code, key) == 0) fprintf(stderr, "hengevm: state: %d translations put back in %llu ms\n", b->m->nblocks, (unsigned long long)(now_ms() - t3));
    if (!keep) unlink(code);
    hv_gicv3_update(b->gic);
    for (int i = 0; i < b->ncpus; i++) {
        b->cpu[i].timer_due = hv_timer_update(b->gic, &b->cpu[i]);
    }
    hv_virtio_net_post_load(b->net);
    hv_net_reset();
    hv_virtio_snd_resume(b->snd);
    hv_virtio_snd_resume(b->snd_in);

    close(fd);
    fd = -1;
    if (renamed) {
        unlink(consumed_path);
        (void)fsync_dir_of(path);
    }
    rc = 0;
    fprintf(stderr, "hengevm: state: %llu MB: checked in %llu ms, put back in %llu, devices and GPU %llu\n", (unsigned long long)(file_size >> 20),
            (unsigned long long)(t1 - t0), (unsigned long long)(t2 - t1), (unsigned long long)(now_ms() - t2));

out:
    if (fd >= 0) close(fd);
    if (renamed && rc != 0) {
        unlink(consumed_path);
        (void)fsync_dir_of(path);
    }
    free(hdr_block);
    free(sec_data);
    free(tbl_data);
    free(chunks);
    free(runs);
    free(consumed_path);
    pthread_mutex_destroy(&ctx.mu);
    return rc;
}
