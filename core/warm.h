// What a Mac ran, in the order it first ran it, kept from one start to the next: a miss makes what came after it, too (HV_WARM).
#ifndef HV_WARM_H
#define HV_WARM_H

#include <pthread.h>
#include <stdint.h>

#include "machine.h"

/* A page of code in one state (HV_BLOCK_* flags), where it was when the list was written. It is known again by what it
   holds, wherever it is now: another start has it elsewhere, a macOS update has another one. */
typedef struct HvWarmPage {
    uint64_t va;  /* the (canonical) VA */
    uint64_t sum; /* hv_page_sum */
    uint32_t pg;  /* its index in its RAM */
    uint8_t ram, flags, pad[2];
} HvWarmPage;
_Static_assert(sizeof(HvWarmPage) == 24, "HvWarmPage is written to files");

/* A block's start: its page's index in HvWarm.page, and its word in the page. */
#define HV_WARM_WORD_BITS 12
#define HV_WARM_PAGES_MAX (1u << 17)
#define HV_WARM_STARTS_MAX 3000000u /* some 40 bytes of file and memory each */

typedef struct HvWarm {
    uint32_t npages, nstarts, ncertain;
    const HvWarmPage *page;
    /* First the starts that ran for certain, then those that may have. Each part in the order the translations lay in,
       which is the order they first ran in (a page at a time instead, the same code ran 40 % slower). */
    const uint32_t *start;
    /* Where each page is now: its VA page, RAM and index in it (at() in warm.c), 0: not known; and that RAM page's
       page_gen then. Written under mu. */
    uint64_t *at;
    uint32_t *gen;
    uint32_t *first[HV_MAX_RAM], *more; /* a RAM page's entries in page[], + 1 (some may have moved on) */
    uint32_t *none[HV_MAX_RAM];         /* a RAM page that is not in the list: its page_gen and state then */
    uint32_t *tab, tab_mask;            /* a start's (hashed) place in start[], + 1 */
    uint32_t *sums, sums_mask;          /* a page's, by its sum */
    pthread_mutex_t mu;
    /* How far the kernel and the shared region are from where they were, and, per CPU, the code it last missed in. */
    int64_t slide_k, slide_sr;
    int have_k, have_sr;
    struct { int64_t slide; uint32_t next, n; int have; } cpu[HV_MAX_CPUS]; /* next, n: where its last stretch ended, how long it was */
} HvWarm;

/* Write what m has translated, and what its list had besides, to path (all of it or nothing). CPUs may run; a flush waits.
   0, or -1. */
int hv_warm_save(HvMachine *m, const char *path);
/* Before the CPUs run: read it. 0, or -1. Any list is safe: what a start is translated from is the page as it is then, and
   a page that is written later drops it like any other. */
int hv_warm_load(HvMachine *m, const char *path);
void hv_warm_drop(HvMachine *m);

/* A miss at va (canonical: kva; page pg of ram, in the state flags) on cpu's thread: if the list has it, make it and the
   next ones, more of them the longer the misses follow the list. How many were made. */
int hv_warm_stream(HvCpu *cpu, int ram, uint32_t pg, uint64_t va, uint64_t kva, uint32_t flags);
/* Where page i is now, as cpu sees it: 0, or -1 (not there, or not known). */
int hv_warm_where(HvCpu *cpu, HvWarm *w, uint32_t i, uint64_t *va, int *ram, uint32_t *pg);

/* dispatch.c: translate up to n starts in one batch, next to each other. How many were dealt with; 0: a flush is due first. */
#define HV_WARM_BATCH 48
int hv_warm_batch(HvCpu *cpu, HvWarm *w, const uint32_t *start, int n, int *made);

#endif
