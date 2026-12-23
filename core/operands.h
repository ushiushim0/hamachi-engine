#ifndef HENGEVM_OPERANDS_H
#define HENGEVM_OPERANDS_H

#include <stdint.h>

/* Which register fields of a copied instruction name general-purpose registers.
   Rd is bits 4..0, Rn 9..5, Rm 20..16, Ra 14..10. */
enum {
    HV_FIELD_RD = 1u << 0,
    HV_FIELD_RN = 1u << 1,
    HV_FIELD_RM = 1u << 2,
    HV_FIELD_RA = 1u << 3,
    /* Register 31 in this field is SP rather than the zero register. */
    HV_FIELD_RD_SP = 1u << 4,
    HV_FIELD_RN_SP = 1u << 5,
};

/* For instructions hv_classify calls HV_INSN_COPY. */
uint32_t hv_gpr_fields(uint32_t insn);
/* The same from a table by bits 31..21, but for the few groups they do not settle (HV_FIELDS_ASK). */
#define HV_FIELDS_ASK 0xff
extern uint8_t hv_fields_top[2048];
static inline uint32_t hv_fields(uint32_t insn) {
    uint8_t f = hv_fields_top[insn >> 21];
    return __builtin_expect(f != HV_FIELDS_ASK, 1) ? f : hv_gpr_fields(insn);
}
/* The registers in those fields, one bit each. */
static inline uint32_t hv_field_mask(uint32_t insn, uint32_t f) {
    return (f & 1) << (insn & 31) | (f >> 1 & 1) << (insn >> 5 & 31) | (f >> 2 & 1) << (insn >> 16 & 31) | (f >> 3 & 1) << (insn >> 10 & 31);
}

static inline uint32_t hv_field_reg(uint32_t insn, int field) {
    switch (field) {
    case 0: return insn & 0x1f;
    case 1: return (insn >> 5) & 0x1f;
    case 2: return (insn >> 16) & 0x1f;
    default: return (insn >> 10) & 0x1f;
    }
}

static inline uint32_t hv_field_set(uint32_t insn, int field, uint32_t reg) {
    static const int shift[4] = {0, 5, 16, 10};
    return (insn & ~(0x1fu << shift[field])) | ((reg & 0x1f) << shift[field]);
}

#endif
