/* codekeep.c - the translations of a suspended machine, kept with its state and put back as they were.

   A Mac that is resumed has nothing translated, and its first launches of apps take half as long again. Its memory is
   just what it was, though, so every translation would still be right: the file holds the code, the blocks' table, the
   chain slots and what says which pages hold code, byte for byte (codekeep.h says why the addresses in them still hold).
   What belongs to a running CPU (TLBs, branch caches, return predictions) starts empty, as after any load. */
#include "codekeep.h"

#include "dispatch.h"
#include "emulate.h"
#include "machine.h"
#include "translate.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

int hv_fix_wanted;

void *hv_fix_map(uint64_t at, size_t bytes, int prot, int flags, int fd) {
#ifdef __linux__
    void *p = mmap((void *)(uintptr_t)at, bytes, prot, flags | MAP_FIXED_NOREPLACE, fd, 0);
    if (p == MAP_FAILED || (uintptr_t)p == at) return p;
    munmap(p, bytes); /* a kernel that does not know the flag takes the address as a hint */
#else
    (void)at, (void)bytes, (void)prot, (void)flags, (void)fd;
#endif
    return MAP_FAILED;
}

#define TAB_ALIGN 65536ull

void *hv_tab_alloc(HvMachine *m, size_t n, size_t size, int keep) {
    size_t bytes = (n * size + TAB_ALIGN - 1) & ~(TAB_ALIGN - 1);
    void *p = MAP_FAILED;
    int mapped = 0;
    if (m->ntab == HV_MAX_TABS) return NULL;
    if (m->fix) {
        p = hv_fix_map(HV_FIX_TAB + m->fix_used, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1);
        if (p == MAP_FAILED) m->fix = 0;
        else m->fix_used += bytes + TAB_ALIGN, mapped = 1;
    }
    if (p == MAP_FAILED && !(p = calloc(n, size))) return NULL;
    m->tab[m->ntab++] = (HvTab){.p = p, .bytes = mapped ? bytes : n * size, .keep = (uint8_t)keep, .mapped = (uint8_t)mapped};
    return p;
}

void hv_tab_free_all(HvMachine *m) {
    for (int i = 0; i < m->ntab; i++) {
        if (m->tab[i].mapped) munmap(m->tab[i].p, m->tab[i].bytes);
        else free(m->tab[i].p);
    }
    m->ntab = 0;
}

/* ---- the file: a header, the records, then their bytes, each at a multiple of 4 KB ---- */

#define MAGIC "HVcode01"
#define ALIGN 4096u
#define UNIT (1u << 20) /* a record holds at most this */
#define GRAIN 65536u
#define NTHREADS 4

typedef struct {
    uint32_t tab;  /* m->tab's index, or one of these */
    uint32_t len;
    uint64_t off, at, sum; /* where in the table, where in the file, what its bytes add up to */
} Rec;
enum { T_CODE = 0x100, T_HASH };

/* What the machine's own fields say about the translations. */
typedef struct {
    int32_t nblocks;
    uint32_t jit_gen, code_seq, nxchained, nslots, ngrp_patches, nseg, seg_cur, seg_slots, seg_csites, kseg_csites;
    uint32_t keep_gen, nkseg, kseg_cur, kseg_slots, pad;
    uint64_t seg_words, seg_used, seg_filled, keep_base, keep_end, keep_used, kseg_words, kseg_filled, jit_used, jit_limit;
    uint32_t seg_nslots[HV_MAX_SEGS], seg_ncsites[HV_MAX_SEGS], kseg_nslots[HV_MAX_KSEGS], kseg_ncsites[HV_MAX_KSEGS];
} Meta;
#define META(X) \
    X(nblocks) X(jit_gen) X(code_seq) X(nxchained) X(nslots) X(ngrp_patches) X(nseg) X(seg_cur) X(seg_slots) X(seg_csites) X(kseg_csites) \
    X(keep_gen) X(nkseg) X(kseg_cur) X(kseg_slots) X(seg_words) X(seg_used) X(seg_filled) X(keep_base) X(keep_end) X(keep_used) \
    X(kseg_words) X(kseg_filled)
#define META_ARRAYS(X) X(seg_nslots) X(seg_ncsites) X(kseg_nslots) X(kseg_ncsites)

/* What must be the same for the bytes to mean the same. */
typedef struct {
    uint64_t code, words, cnt_mult, ram[HV_MAX_RAM], ram_size[HV_MAX_RAM], tab[HV_MAX_TABS], tab_bytes[HV_MAX_TABS];
    uint32_t block_bytes, nram, ntab, max_blocks, max_slots, max_cold_sites, slow_mem, chain, layout, nknob, lacks, env;
    int32_t knob[HV_K_COUNT];
} Same;

typedef struct {
    char magic[8];
    uint8_t key[32];
    Same same;
    Meta meta;
    uint64_t recs_at, end;
    uint32_t nrec, pad;
    uint64_t recs_sum, sum; /* sum: of all before it */
} Header;

/* Four lanes, so memory is the limit and not this. For bytes a disk lost or changed, not for an enemy: the file is as much
   the app's own as its library is. */
static uint64_t sum_of(const void *p, size_t bytes) {
    const uint8_t *b = p;
    uint64_t h[4] = {0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull};
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32)
        for (int k = 0; k < 4; k++) {
            uint64_t w;
            memcpy(&w, b + i + 8 * k, 8);
            h[k] = ((h[k] ^ w) * 0x9fb21c651e98df25ull);
            h[k] ^= h[k] >> 29;
        }
    uint64_t t = bytes;
    for (; i < bytes; i++) t = (t ^ b[i]) * 0x100000001b3ull;
    for (int k = 0; k < 4; k++) t = (t ^ h[k]) * 0xff51afd7ed558ccdull, t ^= t >> 32;
    return t;
}

static int all_zero(const uint8_t *p, size_t bytes) {
    const uint64_t *w = (const uint64_t *)(const void *)p;
    for (size_t i = 0; i < bytes / 8; i += 8)
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return 0;
    return 1;
}

static void same_of(const HvMachine *m, Same *s) {
    memset(s, 0, sizeof *s);
    s->code = (uint64_t)(uintptr_t)m->jit.base, s->words = m->jit.capacity;
    for (int i = 0; i < m->nram; i++) s->ram[i] = (uint64_t)(uintptr_t)m->ram[i].host, s->ram_size[i] = m->ram[i].size;
    for (int i = 0; i < m->ntab; i++) s->tab[i] = (uint64_t)(uintptr_t)m->tab[i].p, s->tab_bytes[i] = m->tab[i].bytes;
    s->block_bytes = sizeof(HvBlock), s->nram = (uint32_t)m->nram, s->ntab = (uint32_t)m->ntab;
    s->max_blocks = m->max_blocks, s->max_slots = m->max_slots, s->max_cold_sites = m->max_cold_sites;
    s->slow_mem = (uint32_t)m->slow_mem, s->chain = (uint32_t)m->chain, s->nknob = HV_K_COUNT;
    s->layout = (uint32_t)(hv_tlb_tmajor | hv_cold_small << 1 | hv_far_adrp << 2 | hv_memfast << 3);
    s->lacks = hv_host_missing();
#ifdef __ANDROID__
    s->cnt_mult = hv_android_cnt_mult;
#endif
    static const char *const env[] = {"HV_EXIT_CHECKS", "HV_NO_XCHAIN", "HV_INLINE_XJUMP", "HV_C_EXCL", "HV_TLBI_LEAVES"}; /* translate.c's own */
    for (size_t i = 0; i < sizeof env / sizeof *env; i++) s->env |= (uint32_t)(getenv(env[i]) != NULL) << i;
    for (int i = 0; i < HV_K_COUNT; i++) s->knob[i] = hv_knob[i];
    /* These say when code is made, not what it is. */
    s->knob[HV_K_WARM] = s->knob[HV_K_WARMTRACE] = s->knob[HV_K_FLUSH] = s->knob[HV_K_WFI_SPIN] = 0;
}

typedef struct {
    HvMachine *m;
    int fd, direct, save, failed; /* direct: the file past the page cache (-1: not to be had) */
    Rec *rec;
    uint32_t nrec, next, done; /* saving: nrec places to look at, done of them have a record's bytes in the file */
    uint64_t end;              /* saving: where the next bytes go */
} Job;

static uint8_t *place(HvMachine *m, uint32_t tab, uint64_t off) {
    if (tab == T_CODE) return (uint8_t *)m->jit.base + m->jit.rw_diff + off;
    if (tab == T_HASH) return (uint8_t *)m->hash + off;
    return (uint8_t *)m->tab[tab].p + off;
}

static int io(int fd, int save, void *buf, size_t len, uint64_t at) {
    for (size_t n = 0; n < len;) {
        ssize_t r = save ? pwrite(fd, (uint8_t *)buf + n, len - n, (off_t)(at + n)) : pread(fd, (uint8_t *)buf + n, len - n, (off_t)(at + n));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        n += (size_t)r;
    }
    return 0;
}

/* Straight into place where it can be: half the copying, and no second gigabyte in the page cache. What lies between a
   record's end and the next 4 KB is zero in the file and nobody's in memory. */
static int load_bytes(Job *j, const Rec *r, uint8_t *p) {
    size_t len = ((size_t)r->len + ALIGN - 1) & ~(size_t)(ALIGN - 1);
    if (j->direct >= 0 && !((uintptr_t)p & (ALIGN - 1)) && !(r->off & (ALIGN - 1)) && pread(j->direct, p, len, (off_t)r->at) == (ssize_t)len) return 0;
    if (io(j->fd, 0, p, r->len, r->at) != 0) return -1;
#ifdef __linux__
    posix_fadvise(j->fd, (off_t)r->at, r->len, POSIX_FADV_DONTNEED); /* it is in place: another copy only crowds the phone */
#endif
    return 0;
}

/* Past the page cache too, where it can be: what is saved is memory the phone is short of. */
static int save_bytes(Job *j, const Rec *r, uint8_t *p) {
    if (j->direct >= 0 && !(((uintptr_t)p | r->len) & (ALIGN - 1)) && pwrite(j->direct, p, r->len, (off_t)r->at) == (ssize_t)r->len) return 0;
    return io(j->fd, 1, p, r->len, r->at);
}

static void *worker(void *arg) {
    Job *j = arg;
    HvMachine *m = j->m;
    while (!__atomic_load_n(&j->failed, __ATOMIC_RELAXED)) {
        uint32_t i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED);
        if (i >= j->nrec) break;
        Rec *r = &j->rec[i];
        uint8_t *p = place(m, r->tab, r->off);
        if (j->save) {
            while (r->len >= GRAIN && all_zero(p + r->len - GRAIN, GRAIN)) r->len -= GRAIN;
            while (r->len >= GRAIN && all_zero(p, GRAIN)) p += GRAIN, r->off += GRAIN, r->len -= GRAIN;
            if (!r->len) continue;
            r->at = __atomic_fetch_add(&j->end, ((uint64_t)r->len + ALIGN - 1) & ~(uint64_t)(ALIGN - 1), __ATOMIC_RELAXED);
            r->sum = sum_of(p, r->len);
            if (save_bytes(j, r, p) != 0) __atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED);
        } else {
            if (load_bytes(j, r, p) != 0 || sum_of(p, r->len) != r->sum) __atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED);
            else if (r->tab == T_CODE) hv_jit_finish(&m->jit, m->jit.base + r->off / 4, (r->len + 3) / 4);
        }
    }
    return NULL;
}

static int run(Job *j) {
    pthread_t t[NTHREADS - 1];
    int n = 0;
    while (n < NTHREADS - 1 && pthread_create(&t[n], NULL, worker, j) == 0) n++;
    worker(j);
    for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
    return j->failed ? -1 : 0;
}

static uint32_t add_range(Rec *rec, uint32_t n, uint32_t tab, uint64_t from, uint64_t to) {
    for (uint64_t o = from; o < to; o += UNIT) {
        if (rec) rec[n] = (Rec){.tab = tab, .off = o, .len = (uint32_t)(to - o < UNIT ? to - o : UNIT)};
        n++;
    }
    return n;
}

/* All that could hold something; of the code only what is in use, as a look at the rest would bring pages of it to life. */
static uint32_t all_ranges(HvMachine *m, Rec *rec) {
    uint32_t n = 0;
    for (uint32_t s = 0; s < m->nseg; s++) {
        size_t used = s == m->seg_cur ? m->seg_used : m->seg_filled >> s & 1 ? m->seg_words : 0;
        if (used > m->seg_words) used = m->seg_words; /* a reservation that did not fit counted too */
        n = add_range(rec, n, T_CODE, (uint64_t)s * m->seg_words * 4, ((uint64_t)s * m->seg_words + used) * 4);
    }
    for (uint32_t s = 0; s < m->nkseg; s++) {
        size_t used = s == m->kseg_cur ? m->keep_used : m->kseg_filled >> s & 1 ? m->kseg_words : 0;
        if (used > m->kseg_words) used = m->kseg_words;
        if (m->keep_end <= m->keep_base) used = 0;
        n = add_range(rec, n, T_CODE, (uint64_t)(m->keep_base + s * m->kseg_words) * 4, (uint64_t)(m->keep_base + s * m->kseg_words + used) * 4);
    }
    n = add_range(rec, n, T_HASH, 0, sizeof m->hash);
    for (int i = 0; i < m->ntab; i++)
        if (m->tab[i].keep) n = add_range(rec, n, (uint32_t)i, 0, m->tab[i].p == (void *)m->blocks ? (uint64_t)m->nblocks * sizeof(HvBlock) : m->tab[i].bytes);
    return n;
}

struct HvCodeSave {
    char path[1200], tmp[1200];
    int fd;
    Header h;
};

HvCodeSave *hv_code_save_begin(HvMachine *m, const char *path) {
    unlink(path);
    if (!m->fix || m->nblocks <= 0 || m->gen_checks) return NULL;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && m->cpus[i]->pc_state) hv_code_checks(m->cpus[i]); /* stores that were under way: they have landed */
    if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST)) return NULL;
    HvCodeSave *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    snprintf(s->path, sizeof s->path, "%s", path);
    snprintf(s->tmp, sizeof s->tmp, "%s.tmp", path);
    Header *h = &s->h;
    Job j = {.m = m, .direct = -1, .save = 1, .nrec = all_ranges(m, NULL)};
    j.rec = calloc(j.nrec, sizeof *j.rec);
    j.fd = s->fd = open(s->tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
#ifdef O_DIRECT
    if (j.fd >= 0) j.direct = open(s->tmp, O_WRONLY | O_CLOEXEC | O_DIRECT);
#endif
    int rc = -1;
    if (!j.rec || j.fd < 0) goto out;
    all_ranges(m, j.rec);
    j.end = (sizeof *h + (uint64_t)j.nrec * sizeof *j.rec + ALIGN - 1) & ~(uint64_t)(ALIGN - 1);
    if (run(&j) != 0) goto out;
    uint32_t n = 0;
    for (uint32_t i = 0; i < j.nrec; i++)
        if (j.rec[i].len) j.rec[n++] = j.rec[i];
    memcpy(h->magic, MAGIC, 8);
    same_of(m, &h->same);
#define X(f) h->meta.f = m->f;
    META(X)
#undef X
#define X(f) memcpy(h->meta.f, m->f, sizeof m->f);
    META_ARRAYS(X)
#undef X
    h->meta.jit_used = m->jit.used, h->meta.jit_limit = m->jit.limit;
    h->recs_at = sizeof *h, h->end = j.end, h->nrec = n;
    h->recs_sum = sum_of(j.rec, (size_t)n * sizeof *j.rec);
    if (io(j.fd, 1, j.rec, (size_t)n * sizeof *j.rec, sizeof *h) == 0 && ftruncate(j.fd, (off_t)j.end) == 0) rc = 0;
out:
    if (j.direct >= 0) close(j.direct);
    free(j.rec);
    if (rc == 0) return s;
    hv_code_save_end(s, NULL);
    return NULL;
}

int hv_code_save_end(HvCodeSave *s, const uint8_t key[32]) {
    if (!s) return -1;
    int rc = -1;
    if (key) {
        memcpy(s->h.key, key, 32);
        s->h.sum = sum_of(&s->h, offsetof(Header, sum));
        if (io(s->fd, 1, &s->h, sizeof s->h, 0) == 0 && rename(s->tmp, s->path) == 0) rc = 0;
    }
    if (s->fd >= 0) close(s->fd);
    if (rc != 0) unlink(s->tmp);
    free(s);
    return rc;
}

int hv_code_load(HvMachine *m, const char *path, const uint8_t key[32]) {
    int rc = -1;
    Same now;
    Job j = {.m = m, .direct = -1};
    Header *h = malloc(sizeof *h);
    if ((j.fd = open(path, O_RDONLY | O_CLOEXEC)) < 0) {
        free(h);
        return -1;
    }
    const char *why = "it is damaged";
    if (!h || io(j.fd, 0, h, sizeof *h, 0) != 0 || memcmp(h->magic, MAGIC, 8) || h->sum != sum_of(h, offsetof(Header, sum))) goto out;
    why = "it is of another state or build";
    if (memcmp(h->key, key, 32)) goto out;
    why = "the settings or addresses differ";
    same_of(m, &now);
    if (!m->fix) goto out;
    if (memcmp(&now, &h->same, sizeof now)) {
        for (size_t i = 0; i < sizeof now / 4; i++) /* which: Same's words */
            if (((uint32_t *)(void *)&now)[i] != ((uint32_t *)(void *)&h->same)[i]) {
                fprintf(stderr, "hengevm: kept translations: word %zu is %x, was %x\n", i, ((uint32_t *)(void *)&now)[i], ((uint32_t *)(void *)&h->same)[i]);
                break;
            }
        goto out;
    }
    why = "it is damaged";
    if (h->recs_at != sizeof *h || h->nrec > (1u << 20) || lseek(j.fd, 0, SEEK_END) != (off_t)h->end) goto out;
    j.nrec = h->nrec;
    if (!(j.rec = malloc(((size_t)j.nrec + 1) * sizeof *j.rec)) || io(j.fd, 0, j.rec, (size_t)j.nrec * sizeof *j.rec, h->recs_at) != 0 ||
        h->recs_sum != sum_of(j.rec, (size_t)j.nrec * sizeof *j.rec)) goto out;
    for (uint32_t i = 0; i < j.nrec; i++) {
        const Rec *r = &j.rec[i];
        uint64_t size = r->tab == T_CODE ? (uint64_t)m->jit.capacity * 4 : r->tab == T_HASH ? sizeof m->hash
                      : r->tab < (uint32_t)m->ntab && m->tab[r->tab].keep ? m->tab[r->tab].bytes : 0;
        if (!r->len || r->len > UNIT || r->off > size || r->len > size - r->off) goto out;
    }
#ifdef O_DIRECT
    j.direct = open(path, O_RDONLY | O_CLOEXEC | O_DIRECT);
#endif
    if (run(&j) != 0) {
        hv_machine_reset_after_load(m); /* part of it is in place */
        goto out;
    }
#define X(f) m->f = h->meta.f;
    META(X)
#undef X
#define X(f) memcpy(m->f, h->meta.f, sizeof m->f);
    META_ARRAYS(X)
#undef X
    m->jit.used = (size_t)h->meta.jit_used, m->jit.limit = (size_t)h->meta.jit_limit;
    hv_machine_new_id(m); /* threads that translated before start chunks of their own */
    rc = 0;
out:
    if (rc != 0) fprintf(stderr, "hengevm: kept translations not used: %s\n", why);
    close(j.fd);
    if (j.direct >= 0) close(j.direct);
    free(j.rec);
    free(h);
    return rc;
}
