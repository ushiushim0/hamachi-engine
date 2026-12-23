#ifndef HENGEVM_TRANSLATE_H
#define HENGEVM_TRANSLATE_H

#include <stdint.h>

#include "machine.h"

/* What a block passes to hv_helper. Lives in the block's literal pool. */
typedef struct HvHelperInfo {
    uint64_t pc;
    uint32_t insn;
    uint32_t op;
} HvHelperInfo;

enum {
    HV_OP_MEM = 1,     /* a load or store the fast path did not handle: emulate it whole */
    HV_OP_MRS,
    HV_OP_MSR,         /* MSR (register) or MSR (immediate); always leaves the block */
    HV_OP_SYS,         /* DC, IC, TLBI, AT */
    HV_OP_EXCEPTION,   /* SVC, HVC, SMC, BRK, HLT */
    HV_OP_ERET,
    HV_OP_UNDEF,
    HV_OP_FPTRAP,      /* FP/SIMD while CPACR_EL1.FPEN traps it */
    HV_OP_CLREX,
    HV_OP_WFI,
    HV_OP_WFE,         /* waits for the exclusive monitor's word to change (or a request); the block carries on */
    HV_OP_EMUL,        /* an instruction this host CPU lacks (core/emulate.h), done in C */
    HV_OP_GROUP_MEM,   /* HV_COLD_SMALL: failed group TLB check emulated directly, then resumes at pc + 4 */
};
_Static_assert(HV_OP_GROUP_MEM == 13, "host/enter.S OP_GROUP_MEM must match");

/* HV_COLD_SMALL: 32-byte non-executable side-table entry indexed per chunk (lsl #5).
   For xjump sites, x7 = &site + 16 matches _hv_xjump_thunk's {flags|check, 0, target}. */
typedef struct HvColdSite {
    HvHelperInfo info;    /* +0: pc (8B), +8: insn (4B), +12: op (4B) */
    uint32_t join_off;    /* +16: hv_jit_off of resume point; for xjump: flags | (check<<31) */
    uint32_t retry_off;   /* +20: hv_jit_off of retry point (TLB refill), or 0 (xjump pad=0) */
    uint32_t recheck_off; /* +24: hv_jit_off of o->at+1 (recheck), or low 32 of xjump target */
    uint32_t meta;        /* +28: recheck meta (table|store|adj_neg|tmajor), or high 32 of xjump target */
} HvColdSite;
_Static_assert(sizeof(HvColdSite) == 32, "HvColdSite must be 32 bytes");

#define HV_MAX_BLOCK_INSNS 128

/* Translates guest code starting at b->va (b->pa, b->flags filled in) into the
   machine's JIT region. `code` is the host copy of the guest instructions and
   `avail` how many may be read before the end of the guest page.
   Returns -1 if the JIT region is full. */
int hv_translate_block(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
/* The same in two steps, so CPUs translate in parallel: emit into this
   thread's buffer (no lock needed), then place it in the JIT region (under the
   translation lock). place returns -1 if the region is full. */
int hv_translate_emit(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
int hv_translate_emit_nogroup(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
int hv_translate_place(HvMachine *m, HvBlock *b);

#define HV_AHEAD_MAX 64
#define HV_AHEAD_MAX_SITES 256

typedef struct HvAheadSite {
    uint64_t target;    /* canonical VA (b->va space) */
    uint32_t slot;      /* slot index in m->slots */
    uint32_t *site_rx;  /* rx addr of B instruction */
    uint32_t *stub_rx;  /* rx addr of stub */
    uint32_t *cond_rx;  /* rx addr of conditional branch, or NULL */
    uint8_t last;       /* the hot part's last word, but for a pad: the next block can take its place (HV_JOIN) */
    uint8_t sure;       /* and a B, or the code runs on: what comes there always does */
    uint8_t likely;     /* the block's only exit, or where it falls through to: HV_AHEAD follows these, not a taken B.cond */
    uint8_t same_page;  /* 1 if same-page (slot_xa == 0) and flags == b->flags */
    const HvBlock *from; /* the block it leaves: the target is in its page and state */
} HvAheadSite;

typedef struct HvAheadBatch {
    uint32_t *hot_lo, *hot_hi;
    uint32_t *cold_lo, *cold_hi;
    uint32_t cs_start;
    int keep;
    int active;
    uint32_t nsites;
    HvAheadSite sites[HV_AHEAD_MAX_SITES];
    uint32_t nall_slots;
    uint32_t all_slots[HV_AHEAD_MAX_SITES * 2];
} HvAheadBatch;

int hv_translate_place_deferred(HvMachine *m, HvBlock *b, HvAheadBatch *batch, int is_first);
int hv_translate_batch_has_room(HvMachine *m, const HvAheadBatch *batch);
void hv_translate_batch_chain_and_finish(HvMachine *m, HvAheadBatch *batch, HvBlock *blocks, int nbatch, uint32_t maker);
void hv_translate_batch_rollback(HvMachine *m, HvAheadBatch *batch);
void hv_translate_perfmap_note(HvMachine *m, const HvBlock *b, const uint32_t *hot, uint32_t nhot, const uint32_t *cold, uint32_t ncold);
uint32_t hv_translate_last_words(void);
#define HV_CHAIN_FAR_WORDS 4 /* a chainable exit's far jump, just before its stub */
#define HV_CHAIN_FAR_ADRP_WORDS 3 /* HV_FAR_ADRP: adrp+add+br far jump, just before its stub */
extern int hv_far_adrp; /* latched from hv_knob[HV_K_FAR_ADRP] in init_rest and hv_flush_blocks (STW) */
extern int hv_cold_small; /* latched from hv_knob[HV_K_COLD_SMALL] in init_rest and hv_flush_blocks (STW) */
int hv_encode_far_adrp(uint32_t out[3], const uint32_t *rx_far, const uint32_t *target);
uint32_t hv_translate_last_read(const HvBlock *b);
uint32_t hv_translate_last_hot_words(void);
uint32_t hv_translate_last_cold_words(void);

int hv_branch_retarget(uint32_t *w, int64_t off);
/* The word that takes a chained exit off words on (|off| < 2^25). HV_FALLTHRU: to the very next word, or past the pad
   that fills up a hot part, nothing to do: a NOP (which, like a B, may be swapped while other CPUs run it). The pad is a
   hint of its own, not a NOP: a NOP there can be another exit's, which becomes a B again when it is unchained.
   next: the word after the exit's, NULL if there is none. */
#define HV_JIT_PAD 0xd5032fffu /* hint #127 */
extern uint64_t hv_exits_fell, hv_exits_jumped; /* how many became which, roughly (no lock) */
static inline uint32_t hv_exit_word(int64_t off, const uint32_t *next) {
    if (off == 1 || (off == 2 && next && *next == HV_JIT_PAD)) {
        hv_exits_fell++;
        if (hv_knob[HV_K_FALLTHRU]) return 0xd503201fu;
    } else {
        hv_exits_jumped++;
    }
    return 0x14000000u | (uint32_t)(off & 0x3ffffff);
}

#endif
