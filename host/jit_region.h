#ifndef HENGEVM_JIT_REGION_H
#define HENGEVM_JIT_REGION_H

#include <stddef.h>
#include <stdint.h>

/* One executable region for translated blocks. Blocks are appended and never
   freed one by one; the whole region is reset when it fills.

   Two shapes. macOS: one MAP_JIT mapping, made writable per thread while code
   is copied in (rw_diff is 0). iOS: an executable mapping a debugger granted
   (StikDebug or the built-in helper) plus a writable alias of the same pages
   made with vm_remap; code is written through base + rw_diff and runs at base.
   Everything outside this file and the final copy in the translator sees only
   the executable addresses. HV_JIT_SPLIT=1 makes the macOS build use the iOS
   shape, to test it. */
typedef struct HvJitRegion {
    uint32_t *base;     /* executable addresses */
    intptr_t rw_diff;   /* writable alias = base + rw_diff (bytes), or 0 */
    size_t capacity;    /* in instructions */
    size_t used;        /* in instructions */
    size_t limit;       /* in instructions; 0: all of it (HV_JIT_CAP: a smaller cache in the same region, to compare) */
    int owned;          /* mapped here (closed here) rather than handed in */
    int fd;             /* memfd on Linux/Android when split-mapped; -1 otherwise */
} HvJitRegion;

int hv_jit_region_open(HvJitRegion *region, size_t bytes);
/* The same with the executable addresses starting at `at`, or -1 (codekeep.h). */
int hv_jit_region_open_at(HvJitRegion *region, size_t bytes, uint64_t at);
/* Use memory the host already has: rx executable, rw a writable alias of it (or rx itself on macOS MAP_JIT). */
int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes);
void hv_jit_region_close(HvJitRegion *region);
void hv_jit_region_discard(HvJitRegion *region, size_t word_off, size_t words);

/* Copy `words` instructions to start (an executable address) and make them runnable. */
void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *src, size_t bytes);
void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words);
void hv_jit_finish_ranges(HvJitRegion *region, uint32_t *const *starts, const size_t *words, int count);
/* After writing a branch over a branch (or NOP) in code that may be running, where both old and new are right to take: a CPU
   whose caches keep themselves coherent (CTR_EL0.IDC, DIC) needs no wait, the new one is seen soon. What the new one leads
   to must have been finished before. */
int hv_jit_patch_free(void);

/* Space for `words` instructions, or NULL when the region is full. */
uint32_t *hv_jit_reserve(HvJitRegion *region, size_t words);
void hv_jit_reset(HvJitRegion *region);

#endif
