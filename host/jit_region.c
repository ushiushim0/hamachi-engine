#include "jit_region.h"
#ifndef __APPLE__
#include "codekeep.h"
#endif

#include <TargetConditionals.h>
#include <libkern/OSCacheControl.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#ifdef __linux__
#include <fcntl.h>
#include <linux/falloc.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifdef __APPLE__
/* The split shape on a host that can make it itself: plain RW memory, an
   alias, and the original turned R-X. Works for macOS binaries without the
   hardened runtime; on iOS the executable half has to come from a debugger. */
static int open_split(HvJitRegion *region, size_t bytes) {
    void *rx = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) return -1;
    vm_address_t rw = 0;
    vm_prot_t cur, max;
    if (vm_remap(mach_task_self(), &rw, bytes, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)rx, FALSE, &cur, &max,
                 VM_INHERIT_NONE) != KERN_SUCCESS ||
        mprotect(rx, bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(rx, bytes);
        return -1;
    }
    if (hv_jit_region_attach(region, rx, (void *)rw, bytes) != 0) return -1;
    region->owned = 1;
    return 0;
}
#else
/* Linux (Android): the iOS shape from a memfd mapped twice, R-X and RW-. Nothing
   has to grant it; SELinux decides whether a shared mapping may be executable. */
static int open_split_at(HvJitRegion *region, size_t bytes, uint64_t at) {
    int fd = memfd_create("henge-jit", MFD_CLOEXEC);
    if (fd < 0) return -1;
    void *rx = MAP_FAILED, *rw = MAP_FAILED;
    if (ftruncate(fd, (off_t)bytes) == 0) {
        rx = at ? hv_fix_map(at, bytes, PROT_READ | PROT_EXEC, MAP_SHARED, fd) : mmap(NULL, bytes, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        rw = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (rx == MAP_FAILED || rw == MAP_FAILED) {
        close(fd);
        if (rx != MAP_FAILED) munmap(rx, bytes);
        if (rw != MAP_FAILED) munmap(rw, bytes);
        return -1;
    }
    if (hv_jit_region_attach(region, rx, rw, bytes) != 0) {
        close(fd);
        munmap(rx, bytes);
        munmap(rw, bytes);
        return -1;
    }
    region->fd = fd;
    region->owned = 1;
    return 0;
}

/* Linux's other shape: one anonymous RWX mapping (rw_diff 0), where SELinux allows execmem. */
static int open_rwx_at(HvJitRegion *region, size_t bytes, uint64_t at) {
    void *p = at ? hv_fix_map(at, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1)
                 : mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return -1;
    region->base = p;
    region->capacity = bytes / sizeof(uint32_t);
    region->owned = 1;
    return 0;
}
#endif

static int open_at(HvJitRegion *region, size_t bytes, uint64_t at);

int hv_jit_region_open(HvJitRegion *region, size_t bytes) { return open_at(region, bytes, 0); }

int hv_jit_region_open_at(HvJitRegion *region, size_t bytes, uint64_t at) {
#ifdef __APPLE__
    (void)region, (void)bytes, (void)at;
    return -1;
#else
    return open_at(region, bytes, at);
#endif
}

static int open_at(HvJitRegion *region, size_t bytes, uint64_t at) {
    memset(region, 0, sizeof *region);
    region->fd = -1;
#ifdef __APPLE__
    (void)at;
#else
    /* HV_JIT_RWX=1: the single RWX mapping; otherwise the split one, and RWX if that is refused. */
    if (getenv("HV_JIT_RWX") && !getenv("HV_JIT_SPLIT")) return open_rwx_at(region, bytes, at);
    if (open_split_at(region, bytes, at) == 0) return 0;
    if (getenv("HV_JIT_SPLIT")) return -1;
    if (!at) fprintf(stderr, "hengevm: no split JIT mapping (memfd RX + RW, %zu bytes); the JIT region is one RWX mapping\n", bytes);
    return open_rwx_at(region, bytes, at);
#endif
#ifdef __APPLE__
    if (getenv("HV_JIT_SPLIT")) return open_split(region, bytes);
#if TARGET_OS_OSX
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return -1;
    region->base = p;
    region->capacity = bytes / sizeof(uint32_t);
    region->owned = 1;
    return 0;
#else
    return open_split(region, bytes); /* works only where nothing enforces code signing (tests on a jailbroken device) */
#endif
#endif
}

int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes) {
    memset(region, 0, sizeof *region);
    region->fd = -1;
    long pg = sysconf(_SC_PAGESIZE);
    size_t min_bytes = pg > 0 ? (size_t)pg : 4096;
    if (!rx || !rw || bytes < min_bytes) return -1;
    region->base = rx;
    region->rw_diff = (intptr_t)((uint8_t *)rw - (uint8_t *)rx);
    region->capacity = bytes / sizeof(uint32_t);
    return 0;
}

void hv_jit_region_close(HvJitRegion *region) {
    if (region->owned && region->base) {
        size_t bytes = region->capacity * sizeof(uint32_t);
        if (region->rw_diff) munmap((uint8_t *)region->base + region->rw_diff, bytes);
        munmap(region->base, bytes);
    }
    if (region->fd >= 0) close(region->fd);
    memset(region, 0, sizeof *region);
    region->fd = -1;
}

void hv_jit_region_discard(HvJitRegion *region, size_t word_off, size_t words) {
#ifdef __linux__
    if (!region->owned || !region->base || !words) return;
    long pg_l = sysconf(_SC_PAGESIZE);
    size_t pg = pg_l > 0 ? (size_t)pg_l : 4096;
    size_t start = ((word_off * sizeof(uint32_t)) + pg - 1) & ~(pg - 1);
    size_t end = ((word_off + words) * sizeof(uint32_t)) & ~(pg - 1);
    if (end <= start) return;
    if (region->fd >= 0) {
        if (fallocate(region->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)start, (off_t)(end - start)) == 0)
            return;
    }
    if (!region->rw_diff) madvise((uint8_t *)region->base + start, end - start, MADV_DONTNEED);
#else
    (void)region, (void)word_off, (void)words;
#endif
}

void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *src, size_t bytes) {
    /* One instruction may be rewritten while other CPUs run it (chaining a branch).
       memcpy may copy a word in pieces, and a CPU fetching in between takes half of
       the old branch and half of the new one: a jump to nowhere. */
    if (bytes == 4) {
        uint32_t word;
        memcpy(&word, src, 4);
#if TARGET_OS_OSX
        if (!region->rw_diff) pthread_jit_write_protect_np(0);
#endif
        __atomic_store_n((uint32_t *)((uint8_t *)start + region->rw_diff), word, __ATOMIC_RELEASE);
        return;
    }
    if (region->rw_diff) {
        memcpy((uint8_t *)start + region->rw_diff, src, bytes);
        return;
    }
#if TARGET_OS_OSX
    pthread_jit_write_protect_np(0); /* MAP_JIT: writable on this thread only, until hv_jit_finish */
#endif
    memcpy(start, src, bytes);
}

#if defined(__linux__) && defined(__aarch64__)
static uint64_t cache_type(void) { /* CTR_EL0; bit 63: read */
    static uint64_t cached_ctr;
    uint64_t ctr = __atomic_load_n(&cached_ctr, __ATOMIC_RELAXED);
    if (!ctr) {
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        ctr |= (1ull << 63);
        __atomic_store_n(&cached_ctr, ctr, __ATOMIC_RELAXED);
    }
    return ctr;
}
int hv_jit_patch_free(void) { return (cache_type() >> 28 & 3) == 3; }
#else
int hv_jit_patch_free(void) { return 0; }
#endif

void hv_jit_finish_ranges(HvJitRegion *region, uint32_t *const *starts, const size_t *words, int count) {
#if defined(__linux__) && defined(__aarch64__)
    (void)region;
    int any = 0;
    for (int i = 0; i < count; i++) {
        if (starts[i] && words[i]) {
            any = 1;
            break;
        }
    }
    if (!any) return;
    uint64_t ctr = cache_type();
    size_t iline = (size_t)4u << (ctr & 0xfu);         /* CTR_EL0.IminLine [3:0] */
    size_t dline = (size_t)4u << ((ctr >> 16) & 0xfu); /* CTR_EL0.DminLine [19:16] */
    int idc = (int)((ctr >> 28) & 1u);
    int dic = (int)((ctr >> 29) & 1u);
    if (!idc) {
        for (int i = 0; i < count; i++) {
            if (!starts[i] || !words[i]) continue;
            uintptr_t s = (uintptr_t)starts[i] & ~(dline - 1u);
            uintptr_t e = (uintptr_t)(starts[i] + words[i]);
            for (uintptr_t p = s; p < e; p += dline)
                __asm__ volatile("dc cvau, %0" :: "r"(p) : "memory");
        }
    }
    if (!idc || !dic) __asm__ volatile("dsb ish" ::: "memory");
    if (!dic) {
        for (int i = 0; i < count; i++) {
            if (!starts[i] || !words[i]) continue;
            uintptr_t s = (uintptr_t)starts[i] & ~(iline - 1u);
            uintptr_t e = (uintptr_t)(starts[i] + words[i]);
            for (uintptr_t p = s; p < e; p += iline)
                __asm__ volatile("ic ivau, %0" :: "r"(p) : "memory");
        }
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
#else
    (void)region;
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
    for (int i = 0; i < count; i++)
        if (starts[i] && words[i]) sys_icache_invalidate(starts[i], words[i] * sizeof(uint32_t));
#endif
}

void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words) {
    hv_jit_finish_ranges(region, &start, &words, 1);
}

/* Any thread: an even number of words (blocks stay 8-byte aligned), taken atomically. */
uint32_t *hv_jit_reserve(HvJitRegion *region, size_t words) {
    words = (words + 1) & ~(size_t)1;
    size_t at = __atomic_fetch_add(&region->used, words, __ATOMIC_RELAXED);
    size_t cap = region->limit && region->limit < region->capacity ? region->limit : region->capacity;
    if (at + words > cap) return NULL; /* full: the flush resets used */
    return region->base + at;
}

void hv_jit_reset(HvJitRegion *region) {
    region->used = 0;
}
