/* After every start the translations are gone, and the first launch of an app takes about 1.6 times as long as the second.
   So the list of what ran is kept (the block starts: a few MB; the translations themselves hold host addresses), in the
   order it ran in, and a miss makes the next ones in the list with it, up to HV_WARM of them, next to each other: about
   60 % of them run, of HV_AHEAD's guesses 10 %. All of the list at once, before the guest runs, was slower than nothing:
   most of it is not wanted this time, and lies between what is. */
#include "warm.h"

#include <fcntl.h>
#include <mach/mach_time.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mmu.h"
#include "translate.h"

#define PAGE_WORDS (1u << (HV_TLB_PAGE_BITS - 2))
#define PAGE_MASK64 ((1ull << HV_TLB_PAGE_BITS) - 1)
#define MAGIC 0x33306d7261775648ull /* "HVwarm03" */
#define WORD(s) ((s) & (PAGE_WORDS - 1))
_Static_assert(PAGE_WORDS == 1u << HV_WARM_WORD_BITS, "a start holds a word's index in its page");

typedef struct {
    uint64_t magic;
    uint32_t npages, ncertain, nstarts, pad;
    uint64_t sum;
} WarmHeader;

static uint64_t sum64(uint64_t h, const void *p, size_t len) {
    const uint8_t *b = p;
    for (; len >= 8; b += 8, len -= 8) {
        uint64_t v;
        memcpy(&v, b, 8);
        h = (h ^ v) * 0x9e3779b97f4a7c15ull;
        h ^= h >> 32;
    }
    for (; len; b++, len--) h = (h ^ *b) * 0x9e3779b97f4a7c15ull;
    return h;
}

static int write_all(int fd, const void *p, size_t len) {
    const uint8_t *b = p;
    while (len) {
        ssize_t n = write(fd, b, len);
        if (n <= 0) return -1;
        b += n, len -= (size_t)n;
    }
    return 0;
}

/* Where a block goes on inside its page: how many of to[] (VAs less its own) are filled; *sure: it always goes there
   (after a call: when that returns), else to one of them. */
static int goes_on(const HvMachine *m, const HvBlock *b, int64_t to[2], int *sure) {
    const HvRam *ram = &m->ram[b->ram - 1];
    int64_t last = 4 * ((int64_t)b->ninsns - 1);
    if (!b->ninsns || b->pa + (uint64_t)last - ram->pa >= ram->size) return 0;
    uint32_t insn;
    memcpy(&insn, ram->host + (b->pa - ram->pa) + last, 4);
    *sure = 1;
    if ((insn & 0x7c000000) == 0x14000000) { /* B, BL */
        to[0] = last + ((int64_t)(int32_t)(insn << 6) >> 4);
        if (!(insn >> 31)) return 1;
        to[1] = last + 4;
        return 2;
    }
    if ((insn & 0xff000000) == 0x54000000 || (insn & 0x7e000000) == 0x34000000 || (insn & 0x7e000000) == 0x36000000) {
        to[0] = last + ((insn & 0x7e000000) == 0x36000000 ? (int64_t)(int32_t)(insn << 13) >> 18 << 2 : (int64_t)(int32_t)(insn << 8) >> 13 << 2);
        to[1] = last + 4;
        *sure = (insn & 0xff00000e) == 0x5400000e; /* B.AL */
        return *sure ? 1 : 2;
    }
    if ((insn & 0xfe000000) == 0xd6000000 && ((insn >> 21) & 7) != 1) return 0; /* BR, RET, ERET; not BLR */
    to[0] = last + 4;
    return 1;
}

enum { NOT_SEEN, MAYBE, RAN, PLACED = 4 };

/* The CPUs wait for whoever reads the blocks: give up, there is another time. */
static int wanted(HvMachine *m) { return __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED) == 1; }

/* What ran, of m's first nb blocks. A block made ahead says so when the dispatcher or a chain gets to it, but not when it
   was chained to its neighbour as both were made: so on from the others to where they go. NULL: no memory, or no time. */
static uint8_t *what_ran(HvMachine *m, uint32_t nb) {
    uint8_t *cls = calloc((size_t)nb + 1, 1);
    uint32_t *q = malloc(((size_t)nb + 1) * sizeof *q), qn = 0;
    if (!cls || !q) {
        free(cls), free(q);
        return NULL;
    }
    for (int level = RAN; level >= MAYBE; level--) {
        qn = 0;
        for (uint32_t i = 0; i < nb; i++) {
            const HvBlock *b = &m->blocks[i];
            if (level == RAN) {
                if (!b->ram || b->ram > m->nram || b->pg >= m->ram[b->ram - 1].npages || m->ram[b->ram - 1].page_gen[b->pg] != b->gen) continue; /* its page was written since */
                cls[i] = b->ahead ? NOT_SEEN : RAN; /* the list knows better about those made from it (HvBlock.ahead 2) */
            }
            if (cls[i] == level) q[qn++] = i;
            if (!(i & 16383) && wanted(m)) goto no;
        }
        for (uint32_t at = 0; at < qn; at++) {
            if (!(at & 4095) && wanted(m)) goto no;
            const HvBlock *b = &m->blocks[q[at]];
            int64_t to[2];
            int sure = 0, n = goes_on(m, b, to, &sure);
            for (int k = 0; k < n; k++) {
                uint64_t va = b->va + (uint64_t)to[k], pa = b->pa + (uint64_t)to[k];
                if ((va ^ b->va) >> HV_TLB_PAGE_BITS) continue;
                const HvBlock *t = hv_block_find(m, hv_block_hash(va, pa, b->flags), va, pa, b->flags, b->gen);
                if (!t || t < m->blocks || t >= m->blocks + nb) continue;
                uint8_t *c = &cls[t - m->blocks];
                if (sure && *c < level) *c = (uint8_t)level, q[qn++] = (uint32_t)(t - m->blocks);
                else if (!sure && level == RAN && !*c) *c = MAYBE;
            }
        }
    }
    free(q);
    return cls;
no:
    free(cls), free(q);
    return NULL;
}

/* The block that would best lie right behind block i (~0u: none): the one its last hot word goes to, a B's or BL's
   target, else what follows. (A conditional branch taken goes straight to its target from inside the block.) */
static uint32_t lies_next(HvMachine *m, uint32_t nb, uint32_t i) {
    const HvBlock *b = &m->blocks[i];
    int64_t to[2];
    int sure = 0, n = goes_on(m, b, to, &sure);
    if (!n) return ~0u;
    int64_t d = n == 2 && !sure ? to[1] : to[0];
    uint64_t va = b->va + (uint64_t)d, pa = b->pa + (uint64_t)d;
    if ((va ^ b->va) >> HV_TLB_PAGE_BITS) return ~0u;
    const HvBlock *t = hv_block_find(m, hv_block_hash(va, pa, b->flags), va, pa, b->flags, b->gen);
    return !t || t < m->blocks || t >= m->blocks + nb || t->keep != b->keep ? ~0u : (uint32_t)(t - m->blocks);
}

typedef struct { uint32_t key, i; } Order;

/* Least significant digit first; b is as large as a. The result is in the returned one. */
static Order *sort_keys(HvMachine *m, Order *a, Order *b, size_t n) { /* NULL: no time */
    for (int shift = 0; shift < 32; shift += 11) {
        if (wanted(m)) return NULL;
        size_t at[2048] = {0}, sum = 0;
        for (size_t i = 0; i < n; i++) at[a[i].key >> shift & 2047]++;
        for (int d = 0; d < 2048; d++) sum += at[d], at[d] = sum - at[d];
        for (size_t i = 0; i < n; i++) b[at[a[i].key >> shift & 2047]++] = a[i];
        Order *t = a;
        a = b, b = t;
    }
    return a;
}

/* The kernel's first, as every process needs them; then the segment filled last before older ones; within it as they lie. */
static uint32_t place_key(const HvMachine *m, const HvBlock *b) {
    size_t off = (size_t)(b->code - m->jit.base), keep_words = m->nkseg * m->kseg_words;
    if (m->keep_end > m->keep_base && off >= m->keep_base && m->kseg_words) {
        size_t s = (off - m->keep_base) / m->kseg_words, in = (off - m->keep_base) % m->kseg_words;
        return (uint32_t)((b->flags & HV_BLOCK_EL1 ? 0 : keep_words) + (m->kseg_cur + m->nkseg - s) % m->nkseg * m->kseg_words + in);
    }
    size_t s = m->seg_words ? off / m->seg_words : 0, in = m->seg_words ? off % m->seg_words : off;
    return (uint32_t)(keep_words * 2 + (m->nseg ? (m->seg_cur + m->nseg - s) % m->nseg : 0) * m->seg_words + in);
}

static int in_region(uint64_t va, uint32_t flags) { return !(flags & HV_BLOCK_EL1) && va >= 0x180000000ull && va < 0x400000000ull; }

/* A list being put together. Two pages that hold the same, in the same state, are one in it. */
typedef struct { uint64_t va; uint32_t flags, page, next; } Ref; /* where a RAM page's blocks go; next: + 1 */
typedef struct {
    HvWarmPage *page;
    uint64_t (*have)[PAGE_WORDS / 64]; /* the starts it has */
    Ref *ref;
    uint32_t *start, *head[HV_MAX_RAM], *sums, npages, maxpages, nrefs, maxrefs, nstarts;
} List;
#define SUMS (HV_WARM_PAGES_MAX * 2)

static int add_page(List *l, const HvWarmPage *p) { /* its index, or -1: no room */
    uint32_t s = (uint32_t)p->sum & (SUMS - 1);
    for (; l->sums[s]; s = (s + 1) & (SUMS - 1)) {
        const HvWarmPage *q = &l->page[l->sums[s] - 1];
        if (q->sum == p->sum && q->flags == p->flags && in_region(q->va, q->flags) == in_region(p->va, p->flags)) return (int)l->sums[s] - 1;
    }
    if (l->npages == HV_WARM_PAGES_MAX) return -1;
    if (l->npages == l->maxpages) {
        uint32_t max = l->maxpages ? l->maxpages * 2 : 16384;
        void *np = realloc(l->page, max * sizeof *l->page);
        if (np) l->page = np;
        void *nh = realloc(l->have, max * sizeof *l->have);
        if (nh) l->have = nh;
        if (!np || !nh) return -1;
        l->maxpages = max;
    }
    l->page[l->npages] = *p;
    memset(l->have[l->npages], 0, sizeof l->have[0]);
    l->sums[s] = ++l->npages;
    return (int)l->npages - 1;
}

/* The page b is in. */
static int page_of_block(HvMachine *m, List *l, const HvBlock *b) {
    uint64_t va = b->va & ~PAGE_MASK64;
    uint32_t *first = &l->head[b->ram - 1][b->pg];
    for (uint32_t r = *first; r; r = l->ref[r - 1].next)
        if (l->ref[r - 1].va == va && l->ref[r - 1].flags == b->flags) return (int)l->ref[r - 1].page;
    if (l->nrefs == l->maxrefs) {
        uint32_t max = l->maxrefs ? l->maxrefs * 2 : 16384;
        void *nr = realloc(l->ref, max * sizeof *l->ref);
        if (!nr) return -1;
        l->ref = nr, l->maxrefs = max;
    }
    HvWarmPage np = {.va = va, .pg = b->pg, .ram = (uint8_t)(b->ram - 1), .flags = (uint8_t)b->flags};
    np.sum = *first ? l->page[l->ref[*first - 1].page].sum : hv_page_sum(m->ram[b->ram - 1].host + ((uint64_t)b->pg << HV_TLB_PAGE_BITS));
    int i = add_page(l, &np);
    if (i < 0) return -1;
    l->ref[l->nrefs++] = (Ref){va, b->flags, (uint32_t)i, *first};
    *first = l->nrefs;
    return i;
}

static int add_start(List *l, uint32_t page, uint32_t word) { /* 0, or -1: full */
    if (l->have[page][word / 64] >> (word % 64) & 1) return 0;
    if (l->nstarts == HV_WARM_STARTS_MAX) return -1;
    l->have[page][word / 64] |= 1ull << (word % 64);
    l->start[l->nstarts++] = page << HV_WARM_WORD_BITS | word;
    return 0;
}

static int save(HvMachine *m, const char *path) {
    int rc = -1, fd = -1;
    char tmp[1300];
    HvWarm *w = m->warm;
    pthread_mutex_lock(&m->tr_mu);
    uint32_t nb = (uint32_t)m->nblocks, n = 0, behind = 0; /* these stay as they are; more may come */
    pthread_mutex_unlock(&m->tr_mu);
    List l = {.start = malloc(HV_WARM_STARTS_MAX * sizeof *l.start), .sums = calloc(SUMS, sizeof *l.sums)};
    uint8_t *cls = what_ran(m, nb);
    Order *o = malloc(((size_t)nb + 1) * sizeof *o), *o2 = malloc(((size_t)nb + 1) * sizeof *o2);
    uint32_t *renamed = calloc(w ? w->npages : 1, sizeof *renamed);
    if ((size_t)snprintf(tmp, sizeof tmp, "%s.tmp", path) >= sizeof tmp || !l.start || !l.sums || !cls || !o || !o2 || !renamed) goto out;
    for (int r = 0; r < m->nram; r++)
        if (!(l.head[r] = calloc(m->ram[r].npages + 1, sizeof **l.head))) goto out;
    for (uint32_t i = 0; i < nb; i++)
        if (cls[i]) o[n++] = (Order){place_key(m, &m->blocks[i]) | (cls[i] == RAN ? 0 : 1u << 31), i};
    const Order *in = sort_keys(m, o, o2, n);
    if (!in) goto out;
    uint32_t k = 0, ncertain = 0, ran = 0;
    for (int part = RAN, full = 0; part >= MAYBE; part--) {
        for (uint32_t i = ~0u; !full;) {
            i = i == ~0u || !hv_knob[HV_K_WARMTRACE] ? ~0u : lies_next(m, nb, i);
            if (i != ~0u && cls[i] == part) behind++;
            else {
                while (k < n && cls[in[k].i] & PLACED) k++;
                if (k == n || cls[in[k].i] != part) break;
                i = in[k].i;
            }
            cls[i] |= PLACED;
            const HvBlock *b = &m->blocks[i];
            int p = page_of_block(m, &l, b);
            full = p < 0 || add_start(&l, (uint32_t)p, WORD((uint32_t)(b->va >> 2))) != 0;
            if (!(l.nstarts & 1023) && __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED) == 1) goto out; /* the CPUs wait for this: another time */
        }
        if (part == RAN) ran = l.nstarts;
        /* What was in the list before and did not run this time comes after what did. */
        for (uint32_t j = !w || part == RAN ? 0 : w->ncertain, to = !w ? 0 : part == RAN ? w->ncertain : w->nstarts; j < to && !full; j++) {
            uint32_t i = w->start[j] >> HV_WARM_WORD_BITS;
            if (!renamed[i]) renamed[i] = (uint32_t)(add_page(&l, &w->page[i]) + 1);
            full = !renamed[i] || add_start(&l, renamed[i] - 1, WORD(w->start[j])) != 0;
            if (!(j & 65535) && __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED) == 1) goto out;
        }
        if (part == RAN) ncertain = l.nstarts;
    }
    if (!l.nstarts) goto out;
    WarmHeader h = {.magic = MAGIC, .npages = l.npages, .ncertain = ncertain, .nstarts = l.nstarts};
    h.sum = sum64(sum64(sum64(MAGIC, &h.npages, 12), l.page, l.npages * sizeof *l.page), l.start, l.nstarts * sizeof *l.start);
    __atomic_store_n(&m->list_reader, 0, __ATOMIC_SEQ_CST); /* done with the blocks */
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write_all(fd, &h, sizeof h) || write_all(fd, l.page, l.npages * sizeof *l.page) || write_all(fd, l.start, l.nstarts * sizeof *l.start)) goto out;
    rc = 0;
    fprintf(stderr, "hengevm: list of what ran: %u blocks of %u, %u from before, %u that may have run, in %u pages (%u behind what goes on to them)\n",
            ran, nb, ncertain - ran, l.nstarts - ncertain, l.npages, behind);
out:
    if (fd >= 0 && close(fd) != 0) rc = -1;
    if (fd >= 0 && (rc != 0 || rename(tmp, path) != 0)) rc = -1, unlink(tmp);
    for (int r = 0; r < m->nram; r++) free(l.head[r]);
    free(l.page), free(l.have), free(l.ref), free(l.start), free(l.sums), free(cls), free(o), free(o2), free(renamed);
    return rc;
}

int hv_warm_save(HvMachine *m, const char *path) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&one);
    for (;;) { /* a flush moves the blocks: it waits for this, or this for it */
        __atomic_store_n(&m->list_reader, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST) != 1) break; /* 2: the machine stands still, and nothing moves */
        __atomic_store_n(&m->list_reader, 0, __ATOMIC_SEQ_CST);
        usleep(200);
    }
    int rc = save(m, path);
    __atomic_store_n(&m->list_reader, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&one);
    return rc;
}

static void release(HvWarm *w) {
    if (!w) return;
    for (int r = 0; r < HV_MAX_RAM; r++) free(w->first[r]), free(w->none[r]);
    free((void *)w->page), free((void *)w->start), free(w->at), free(w->gen), free(w->more), free(w->tab), free(w->sums);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

void hv_warm_drop(HvMachine *m) {
    HvWarm *w = m->warm;
    m->warm = NULL;
    release(w);
}

static uint32_t start_slot(uint32_t start) { return (uint32_t)((start * 0x9e3779b97f4a7c15ull) >> 32); }

int hv_warm_load(HvMachine *m, const char *path) {
    hv_warm_drop(m);
    if (hv_knob[HV_K_WARM] <= 0 || !m->chain || m->trace) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    HvWarm *w = calloc(1, sizeof *w);
    HvWarmPage *page = NULL;
    uint32_t *start = NULL;
    WarmHeader h;
    struct stat st;
    if (w) pthread_mutex_init(&w->mu, NULL);
    if (!w || fstat(fd, &st) != 0 || read(fd, &h, sizeof h) != (ssize_t)sizeof h || h.magic != MAGIC || !h.npages || h.npages > HV_WARM_PAGES_MAX ||
        !h.nstarts || h.nstarts > HV_WARM_STARTS_MAX || h.ncertain > h.nstarts ||
        (uint64_t)st.st_size != sizeof h + (uint64_t)h.npages * sizeof *page + (uint64_t)h.nstarts * sizeof *start) goto bad;
    size_t lp = h.npages * sizeof *page, ls = h.nstarts * sizeof *start;
    w->page = page = malloc(lp), w->start = start = malloc(ls);
    if (!page || !start || read(fd, page, lp) != (ssize_t)lp || read(fd, start, ls) != (ssize_t)ls ||
        sum64(sum64(sum64(MAGIC, &h.npages, 12), page, lp), start, ls) != h.sum) goto bad;
    for (uint32_t i = 0; i < h.npages; i++) if ((page[i].va & PAGE_MASK64) || page[i].flags > 15) goto bad;
    for (uint32_t i = 0; i < h.nstarts; i++) if (start[i] >> HV_WARM_WORD_BITS >= h.npages) goto bad;
    for (w->tab_mask = 1024; w->tab_mask < h.nstarts + h.nstarts / 2; w->tab_mask *= 2) ;
    for (w->sums_mask = 1024; w->sums_mask < h.npages * 2; w->sums_mask *= 2) ;
    w->tab = calloc(w->tab_mask--, sizeof *w->tab), w->sums = calloc(w->sums_mask--, sizeof *w->sums);
    w->at = calloc(h.npages, sizeof *w->at), w->gen = calloc(h.npages, sizeof *w->gen), w->more = calloc(h.npages, sizeof *w->more);
    if (!w->tab || !w->sums || !w->at || !w->gen || !w->more) goto bad;
    for (int r = 0; r < m->nram; r++)
        if (!(w->first[r] = calloc(m->ram[r].npages + 1, sizeof **w->first)) || !(w->none[r] = calloc(m->ram[r].npages + 1, sizeof **w->none))) goto bad;
    for (uint32_t i = 0; i < h.nstarts; i++) {
        uint32_t s = start_slot(start[i]);
        while (w->tab[s & w->tab_mask] && start[w->tab[s & w->tab_mask] - 1] != start[i]) s++;
        if (!w->tab[s & w->tab_mask]) w->tab[s & w->tab_mask] = i + 1;
    }
    for (uint32_t i = 0; i < h.npages; i++) {
        uint32_t s = (uint32_t)page[i].sum;
        while (w->sums[s & w->sums_mask]) s++;
        w->sums[s & w->sums_mask] = i + 1;
    }
    close(fd);
    w->npages = h.npages, w->ncertain = h.ncertain, w->nstarts = h.nstarts;
    m->warm = w;
    return 0;
bad:
    close(fd);
    release(w);
    return -1;
}

/* A page's place in one word: VA page (bit 47 is its sign), RAM, index, and a 1. */
static uint64_t at(uint64_t va, int ram, uint32_t pg) {
    return (va >> HV_TLB_PAGE_BITS & ((1ull << 34) - 1)) << 26 | (uint64_t)pg << 4 | (uint64_t)ram << 1 | 1;
}
_Static_assert(HV_MAX_RAM <= 8, "three bits");

/* Page i was found at va, as page pg of ram, whose page_gen was gen before its sum was taken. */
static void found(HvWarm *w, uint32_t i, uint64_t va, int ram, uint32_t pg, uint32_t gen) {
    pthread_mutex_lock(&w->mu);
    w->gen[i] = gen;
    __atomic_store_n(&w->at[i], at(va, ram, pg), __ATOMIC_RELEASE);
    uint32_t p = w->first[ram][pg];
    for (int k = 0; p && p != i + 1 && k < 16; k++) p = w->more[p - 1];
    if (p != i + 1) {
        __atomic_store_n(&w->more[i], w->first[ram][pg], __ATOMIC_RELEASE);
        __atomic_store_n(&w->first[ram][pg], i + 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&w->mu);
}

static int still_there(HvMachine *m, HvWarm *w, uint32_t i, uint64_t *va, int *ram, uint32_t *pg) {
    uint64_t v = __atomic_load_n(&w->at[i], __ATOMIC_ACQUIRE);
    if (!v) return 0;
    *va = (uint64_t)((int64_t)(v >> 26 << 30) >> 30) << HV_TLB_PAGE_BITS, *ram = (int)(v >> 1 & 7), *pg = (uint32_t)(v >> 4 & 0x3fffff);
    return __atomic_load_n(&m->ram[*ram].page_gen[*pg], __ATOMIC_ACQUIRE) == __atomic_load_n(&w->gen[i], __ATOMIC_RELAXED);
}

int hv_warm_where(HvCpu *cpu, HvWarm *w, uint32_t i, uint64_t *va, int *ram, uint32_t *pg) {
    HvMachine *m = cpu->m;
    if (still_there(m, w, i, va, ram, pg)) return 0;
    const HvWarmPage *p = &w->page[i];
    int el1 = (p->flags & HV_BLOCK_EL1) != 0, sr = in_region(p->va, p->flags);
    /* The kernel, the shared region and what the process has mapped each moved as a whole. */
    if (el1 ? !w->have_k : sr ? !w->have_sr : !w->cpu[cpu->index].have || cpu->el) return -1;
    uint64_t now = p->va + (uint64_t)(el1 ? w->slide_k : sr ? w->slide_sr : w->cpu[cpu->index].slide);
    HvWalk k;
    hv_mmu_walk(cpu, now, HV_ACC_EXEC, el1 ? 1 : 0, &k);
    uint64_t pa = k.pa & ~PAGE_MASK64;
    HvRam *r = NULL;
    if (!k.fsc && k.block_size >= (1ull << HV_TLB_PAGE_BITS)) r = hv_ram_lookup(m, pa);
    else if (!el1 && (!sr || !w->slide_sr) && p->ram < m->nram && p->pg < m->ram[p->ram].npages) { /* not mapped here yet: a resumed Mac still has it where it was */
        r = &m->ram[p->ram];
        pa = r->pa + ((uint64_t)p->pg << HV_TLB_PAGE_BITS);
        if (!sr) now = p->va;
    }
    if (!r || pa + PAGE_MASK64 - r->pa >= r->size) return -1;
    *pg = (uint32_t)((pa - r->pa) >> HV_TLB_PAGE_BITS), *ram = (int)(r - m->ram);
    uint32_t gen = __atomic_load_n(&r->page_gen[*pg], __ATOMIC_ACQUIRE);
    if (hv_page_sum(r->host + (pa - r->pa)) != p->sum) return -1;
    *va = hv_share_va(r, *pg, now, pa, p->flags);
    found(w, i, *va, *ram, *pg, gen);
    return 0;
}

/* The list's page for page pg of ram at va (canonical: kva), + 1. */
static uint32_t page_at(HvMachine *m, HvWarm *w, int cpu, int ram, uint32_t pg, uint64_t va, uint64_t kva, uint32_t flags) {
    uint64_t want = at(kva, ram, pg);
    HvRam *r = &m->ram[ram];
    uint32_t gen = __atomic_load_n(&r->page_gen[pg], __ATOMIC_ACQUIRE), p = __atomic_load_n(&w->first[ram][pg], __ATOMIC_ACQUIRE);
    for (int k = 0; p && k < 16; k++, p = __atomic_load_n(&w->more[p - 1], __ATOMIC_ACQUIRE))
        if (__atomic_load_n(&w->at[p - 1], __ATOMIC_ACQUIRE) == want && w->page[p - 1].flags == flags && __atomic_load_n(&w->gen[p - 1], __ATOMIC_RELAXED) == gen) break;
    if (!p || w->page[p - 1].flags != flags || __atomic_load_n(&w->at[p - 1], __ATOMIC_RELAXED) != want) {
        uint32_t none = (gen << 4 | flags) + 1;
        if (__atomic_load_n(&w->none[ram][pg], __ATOMIC_RELAXED) == none) return 0;
        uint64_t sum = hv_page_sum(r->host + ((uint64_t)pg << HV_TLB_PAGE_BITS));
        p = 0;
        for (uint32_t s = (uint32_t)sum, i; (i = w->sums[s & w->sums_mask]); s++) {
            if (w->page[i - 1].sum != sum || w->page[i - 1].flags != flags || in_region(w->page[i - 1].va, flags) != in_region(kva, flags)) continue;
            if (!p || !__atomic_load_n(&w->at[i - 1], __ATOMIC_RELAXED)) p = i;
            if (!__atomic_load_n(&w->at[i - 1], __ATOMIC_RELAXED)) break; /* rather one that has not turned up yet */
        }
        if (!p) {
            __atomic_store_n(&w->none[ram][pg], none, __ATOMIC_RELAXED);
            return 0;
        }
        found(w, p - 1, kva, ram, pg, gen);
    }
    int64_t slide = (int64_t)((va & ~PAGE_MASK64) - w->page[p - 1].va);
    if (flags & HV_BLOCK_EL1) w->slide_k = slide, w->have_k = 1;
    else if (in_region(kva, flags)) w->slide_sr = slide, w->have_sr = 1;
    else w->cpu[cpu].slide = slide, w->cpu[cpu].have = 1;
    return p;
}

int hv_warm_stream(HvCpu *cpu, int ram, uint32_t pg, uint64_t va, uint64_t kva, uint32_t flags) {
    HvMachine *m = cpu->m;
    HvWarm *w = m->warm;
    uint32_t p = page_at(m, w, (int)cpu->index, ram, pg, va, kva & ~PAGE_MASK64, flags);
    if (!p) return 0;
    uint32_t start = (p - 1) << HV_WARM_WORD_BITS | WORD((uint32_t)(kva >> 2)), k;
    for (uint32_t s = start_slot(start);; s++) {
        if (!(k = w->tab[s & w->tab_mask])) return 0;
        if (w->start[--k] == start) break;
    }
    __typeof__(w->cpu[0]) *c = &w->cpu[cpu->index];
    uint32_t most = (uint32_t)hv_knob[HV_K_WARM], n = k - c->next < 16 && c->n ? c->n * 2 : 8, end = k < w->ncertain ? w->ncertain : w->nstarts;
    if (most > HV_WARM_BATCH) most = HV_WARM_BATCH;
    if (n > most) n = most;
    if (n > end - k) n = end - k;
    int made = 0, did = hv_warm_batch(cpu, w, &w->start[k], (int)n, &made);
    c->next = k + (uint32_t)did, c->n = n;
    if (m->stats_interval) {
        __atomic_fetch_add(&m->stats.streams, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&m->stats.streamed, (uint64_t)made, __ATOMIC_RELAXED);
    }
    return made;
}
