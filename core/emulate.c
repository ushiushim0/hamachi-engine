/* Instructions beyond ARMv8.2 that the guest runs as they are, done in C for a
   host CPU that lacks them (emulate.h). Floating point goes through the host's
   own FMADD, FADD and FRINT, under the guest's FPCR (live in the host's while
   it runs), so rounding, NaNs and FPSR's flags come out as the hardware's. */
#include <stdlib.h>
#include <string.h>

#include "emulate.h"

#if defined(__linux__)
#include <sys/auxv.h>
#endif
#if defined(__ANDROID__)
/* android/compat: HWCAP, or HV_HOST_HWCAP. Weak: the tests link emulate.o on its own. */
__attribute__((weak)) void hv_android_hwcaps(unsigned long *h1, unsigned long *h2);
#endif

/* ---- What the host lacks ---- */

uint32_t hv_host_lack = ~0u;

static uint32_t lack_named(const char *s) {
    static const struct {
        const char *name;
        uint32_t bit;
    } names[] = {{"flagm", HV_FEAT_FLAGM},   {"jscvt", HV_FEAT_JSCVT},   {"fcma", HV_FEAT_FCMA},
                 {"frintts", HV_FEAT_FRINTTS}, {"sha3", HV_FEAT_SHA3},     {"sha512", HV_FEAT_SHA512},
                 {"fhm", HV_FEAT_FHM},       {"lrcpc", HV_FEAT_LRCPC},   {"lrcpc2", HV_FEAT_LRCPC2},
                 {"all", 0x1ffu}};
    if (!s || !*s) return 0;
    if (*s >= '0' && *s <= '9') return (uint32_t)strtoul(s, NULL, 0) & 0x1ffu;
    uint32_t m = 0;
    while (*s) {
        size_t n = strcspn(s, ",; ");
        for (size_t k = 0; k < sizeof names / sizeof *names; k++)
            if (strlen(names[k].name) == n && !strncmp(s, names[k].name, n)) m |= names[k].bit;
        s += n;
        while (*s == ',' || *s == ';' || *s == ' ') s++;
    }
    return m;
}

uint32_t hv_host_lack_find(void) {
    uint32_t m = 0;
#if defined(__ANDROID__)
    unsigned long h1 = getauxval(AT_HWCAP), h2 = getauxval(AT_HWCAP2);
    if (hv_android_hwcaps) hv_android_hwcaps(&h1, &h2);
#elif defined(__linux__)
    unsigned long h1 = getauxval(AT_HWCAP), h2 = getauxval(AT_HWCAP2);
#endif
#if defined(__linux__)
    if (!(h1 & 1ul << 27)) m |= HV_FEAT_FLAGM;
    if (!(h1 & 1ul << 13)) m |= HV_FEAT_JSCVT;
    if (!(h1 & 1ul << 14)) m |= HV_FEAT_FCMA;
    if (!(h2 & 1ul << 8)) m |= HV_FEAT_FRINTTS;
    if (!(h1 & 1ul << 17)) m |= HV_FEAT_SHA3;
    if (!(h1 & 1ul << 21)) m |= HV_FEAT_SHA512;
    if (!(h1 & 1ul << 23)) m |= HV_FEAT_FHM;
    if (!(h1 & 1ul << 15)) m |= HV_FEAT_LRCPC;
    if (!(h1 & 1ul << 26)) m |= HV_FEAT_LRCPC2;
#endif
    m |= lack_named(getenv("HV_HOST_LACK"));
    __atomic_store_n(&hv_host_lack, m, __ATOMIC_RELAXED);
    return m;
}

uint32_t hv_emul_feature(uint32_t i) {
    if ((i & 0xffe07c10u) == 0xba000400u) return HV_FEAT_FLAGM;  /* RMIF */
    if ((i & 0xffffbc1fu) == 0x3a00080du) return HV_FEAT_FLAGM;  /* SETF8, SETF16 */
    if ((i & 0xfffffc00u) == 0x1e7e0000u) return HV_FEAT_JSCVT;  /* FJCVTZS */
    if ((i & 0xbf20e400u) == 0x2e00c400u) return HV_FEAT_FCMA;   /* FCMLA (vector) */
    if ((i & 0xbf20ec00u) == 0x2e00e400u) return HV_FEAT_FCMA;   /* FCADD */
    if ((i & 0xbf009400u) == 0x2f001000u) return HV_FEAT_FCMA;   /* FCMLA (by element) */
    if ((i & 0xffbe7c00u) == 0x1e284000u) return HV_FEAT_FRINTTS; /* FRINT32Z/X, FRINT64Z/X (scalar) */
    if ((i & 0x9fbfec00u) == 0x0e21e800u) return HV_FEAT_FRINTTS; /* (vector) */
    if ((i & 0xffe0fc00u) == 0xce608c00u) return HV_FEAT_SHA3;   /* RAX1 */
    if ((i & 0xffc08000u) == 0xce000000u) return HV_FEAT_SHA3;   /* EOR3, BCAX */
    if ((i & 0xffe00000u) == 0xce800000u) return HV_FEAT_SHA3;   /* XAR */
    if ((i & 0xffe0f000u) == 0xce608000u) return HV_FEAT_SHA512; /* SHA512H, SHA512H2, SHA512SU1 */
    if ((i & 0xfffffc00u) == 0xcec08000u) return HV_FEAT_SHA512; /* SHA512SU0 */
    if ((i & 0xbf60fc00u) == 0x0e20ec00u) return HV_FEAT_FHM;    /* FMLAL, FMLSL (vector) */
    if ((i & 0xbf60fc00u) == 0x2e20cc00u) return HV_FEAT_FHM;    /* FMLAL2, FMLSL2 (vector) */
    if ((i & 0xbfc0b400u) == 0x0f800000u) return HV_FEAT_FHM;    /* FMLAL, FMLSL (by element) */
    if ((i & 0xbfc0b400u) == 0x2f808000u) return HV_FEAT_FHM;    /* FMLAL2, FMLSL2 (by element) */
    return 0;
}

/* ---- Registers ---- */

typedef union {
    uint64_t d[2];
    uint32_t s[4];
    uint16_t h[8];
} V;

static V vget(HvCpu *c, int r) {
    V v;
    memcpy(&v, &c->v[r], 16);
    return v;
}

static void vput(HvCpu *c, int r, V v, int q) { /* a 64-bit result clears the top half */
    if (!q) v.d[1] = 0;
    memcpy(&c->v[r], &v, 16);
}

static uint64_t xget(HvCpu *c, int r) { return r == 31 ? 0 : c->x[r]; }

/* Element i of size sz (1: 16 bits, 2: 32, 3: 64). */
static uint64_t el(const V *v, int sz, int i) { return sz == 1 ? v->h[i] : sz == 2 ? v->s[i] : v->d[i]; }

static void el_set(V *v, int sz, int i, uint64_t x) {
    if (sz == 1) v->h[i] = (uint16_t)x;
    else if (sz == 2) v->s[i] = (uint32_t)x;
    else v->d[i] = x;
}

static uint64_t ror64(uint64_t x, unsigned n) { return n & 63 ? x >> (n & 63) | x << (64 - (n & 63)) : x; }

/* ---- The host's floating point, on raw bits ---- */

#define FPSR_IOC 0x01u
#define FPSR_IXC 0x10u
#define FPSR_IDC 0x80u

static void fpsr_or(uint32_t bits) {
    uint64_t f;
    __asm__ volatile("mrs %0, fpsr" : "=r"(f));
    f |= bits;
    __asm__ volatile("msr fpsr, %0" ::"r"(f));
}

static uint64_t fpcr_get(void) {
    uint64_t f;
    __asm__ volatile("mrs %0, fpcr" : "=r"(f));
    return f;
}

static double as_d(uint64_t b) {
    double d;
    memcpy(&d, &b, 8);
    return d;
}

static uint64_t bits_of(double d, int sz) {
    uint64_t b;
    memcpy(&b, &d, 8);
    return sz == 1 ? b & 0xffff : sz == 2 ? b & 0xffffffffu : b;
}

static uint64_t fneg(int sz, uint64_t x) { return x ^ 1ull << ((8 << sz) - 1); }

/* a + n * m, fused: FPMulAdd(a, n, m), as FMADD does it. */
static uint64_t f_madd(int sz, uint64_t a, uint64_t n, uint64_t m) {
    double r, ra = as_d(a), rn = as_d(n), rm = as_d(m);
    if (sz == 1) __asm__ volatile(".arch_extension fp16\n\tfmadd %h0, %h1, %h2, %h3" : "=w"(r) : "w"(rn), "w"(rm), "w"(ra));
    else if (sz == 2) __asm__ volatile("fmadd %s0, %s1, %s2, %s3" : "=w"(r) : "w"(rn), "w"(rm), "w"(ra));
    else __asm__ volatile("fmadd %d0, %d1, %d2, %d3" : "=w"(r) : "w"(rn), "w"(rm), "w"(ra));
    return bits_of(r, sz);
}

static uint64_t f_add(int sz, uint64_t n, uint64_t m) {
    double r, rn = as_d(n), rm = as_d(m);
    if (sz == 1) __asm__ volatile(".arch_extension fp16\n\tfadd %h0, %h1, %h2" : "=w"(r) : "w"(rn), "w"(rm));
    else if (sz == 2) __asm__ volatile("fadd %s0, %s1, %s2" : "=w"(r) : "w"(rn), "w"(rm));
    else __asm__ volatile("fadd %d0, %d1, %d2" : "=w"(r) : "w"(rn), "w"(rm));
    return bits_of(r, sz);
}

/* Half to single, exactly, as FMLAL unpacks its operands: FZ16 flushes a subnormal to zero (without
   IDC), and a NaN keeps its bits, so a signaling NaN still wins over a quiet addend in FMADD. FCVT
   would quiet it (and set IOC) and ignore FZ16. */
static uint64_t f_widen(uint64_t h, uint64_t fpcr) {
    uint32_t sign = (uint32_t)(h & 0x8000) << 16, exp = h >> 10 & 31, frac = h & 0x3ff;
    if (exp == 31) return sign | 0x7f800000u | frac << 13;
    if (exp) return sign | (exp + 112) << 23 | frac << 13;
    if (!frac || (fpcr >> 19 & 1)) return sign;
    int e = 113; /* a subnormal: normalize */
    while (!(frac & 0x400)) frac <<= 1, e--;
    return sign | (uint32_t)e << 23 | (frac & 0x3ff) << 13;
}

/* ---- FlagM ---- */

static int flagm(HvCpu *c, uint32_t i) {
    uint64_t n = xget(c, i >> 5 & 31), f = c->nzcv;
    if ((i & 0xffe07c10u) == 0xba000400u) { /* RMIF Xn, #shift, #mask: NZCV from bits 3..0 of Xn ROR shift */
        uint64_t t = ror64(n, i >> 15 & 63);
        uint32_t mask = i & 15;
        f = (f & ~((uint64_t)mask << 28)) | ((t & mask) << 28);
    } else { /* SETF8, SETF16 Wn: N and Z of the low byte or half, V where it overflows */
        int b = i >> 14 & 1 ? 15 : 7;
        uint64_t nf = n >> b & 1, zf = (n & ((2ull << b) - 1)) == 0, vf = (n >> (b + 1) ^ n >> b) & 1;
        f = (f & 0x20000000u) | nf << 31 | zf << 30 | vf << 28;
    }
    c->nzcv = f;
    return 0;
}

/* ---- FJCVTZS: JavaScript's ToInt32, with Z set when the conversion was exact ---- */

static int fjcvtzs(HvCpu *c, uint32_t i) {
    uint64_t b = vget(c, i >> 5 & 31).d[0];
    int rd = i & 31, sign = b >> 63;
    uint32_t exp = b >> 52 & 0x7ff, z = 0, result = 0;
    uint64_t frac = b & ((1ull << 52) - 1);
    if (exp == 0x7ff) { /* NaN, infinity */
        fpsr_or(FPSR_IOC);
    } else if (exp == 0) { /* zero, subnormal */
        if (!frac) z = !sign;
        else if (fpcr_get() >> 24 & 1) fpsr_or(FPSR_IDC); /* FZ: flushed to zero, but not exact (Z clear) */
        else fpsr_or(FPSR_IXC);
    } else {
        uint64_t mant = frac | 1ull << 52, low;
        int e = (int)exp - 1075, inexact = 0, ue = (int)exp - 1023;
        if (e >= 0) low = e < 32 ? (uint32_t)(mant << e) : 0;
        else if (-e >= 64) low = 0, inexact = 1;
        else low = (uint32_t)(mant >> -e), inexact = (mant & ((1ull << -e) - 1)) != 0;
        /* Toward zero, it must be in -2^31 .. 2^31-1. */
        int over = ue > 31 || (ue == 31 && !(sign && (frac >> 21) == 0));
        if (over) fpsr_or(FPSR_IOC);
        else if (inexact) fpsr_or(FPSR_IXC);
        else z = 1;
        result = sign ? (uint32_t)-(uint32_t)low : (uint32_t)low;
    }
    if (rd != 31) c->x[rd] = result;
    c->nzcv = (uint64_t)z << 30;
    return 0;
}

/* ---- FCMA ---- */

static int fcmla(HvCpu *c, uint32_t i, int by_elem) {
    int q = i >> 30 & 1, sz = i >> 22 & 3, rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, rot, idx = 0;
    if (by_elem) {
        int h = i >> 11 & 1, l = i >> 21 & 1;
        rot = i >> 13 & 3;
        if (sz == 1) {
            if (h && !q) return -1;
            idx = h << 1 | l;
        } else if (sz == 2) {
            if (l || !q) return -1;
            idx = h;
        } else {
            return -1;
        }
    } else {
        rot = i >> 11 & 3;
        if (sz == 0 || (sz == 3 && !q)) return -1;
    }
    int pairs = ((q ? 16 : 8) >> sz) / 2;
    V n = vget(c, rn), m = vget(c, rm), d = vget(c, rd), r = d;
    for (int e = 0; e < pairs; e++) {
        int j = by_elem ? idx : e;
        uint64_t m0 = el(&m, sz, 2 * j), m1 = el(&m, sz, 2 * j + 1), n0 = el(&n, sz, 2 * e), n1 = el(&n, sz, 2 * e + 1);
        uint64_t e1, e2, e3, e4;
        switch (rot) {
        case 0: e1 = m0, e2 = n0, e3 = m1, e4 = n0; break;
        case 1: e1 = fneg(sz, m1), e2 = n1, e3 = m0, e4 = n1; break;
        case 2: e1 = fneg(sz, m0), e2 = n0, e3 = fneg(sz, m1), e4 = n0; break;
        default: e1 = m1, e2 = n1, e3 = fneg(sz, m0), e4 = n1; break;
        }
        el_set(&r, sz, 2 * e, f_madd(sz, el(&d, sz, 2 * e), e2, e1));
        el_set(&r, sz, 2 * e + 1, f_madd(sz, el(&d, sz, 2 * e + 1), e4, e3));
    }
    vput(c, rd, r, q);
    return 0;
}

static int fcadd(HvCpu *c, uint32_t i) {
    int q = i >> 30 & 1, sz = i >> 22 & 3, rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, rot = i >> 12 & 1;
    if (sz == 0 || (sz == 3 && !q)) return -1;
    int pairs = ((q ? 16 : 8) >> sz) / 2;
    V n = vget(c, rn), m = vget(c, rm), r = {{0, 0}};
    for (int e = 0; e < pairs; e++) {
        uint64_t m0 = el(&m, sz, 2 * e), m1 = el(&m, sz, 2 * e + 1);
        uint64_t e1 = rot ? m1 : fneg(sz, m1), e3 = rot ? fneg(sz, m0) : m0;
        el_set(&r, sz, 2 * e, f_add(sz, el(&n, sz, 2 * e), e1));
        el_set(&r, sz, 2 * e + 1, f_add(sz, el(&n, sz, 2 * e + 1), e3));
    }
    vput(c, rd, r, q);
    return 0;
}

/* ---- FRINTTS: round to an integral value that fits in 32 or 64 bits, else -2^(n-1) ---- */

static uint64_t frint_n(int dbl, uint64_t x, int current, int n64) {
    int sz = dbl ? 3 : 2, mbits = dbl ? 52 : 23;
    uint32_t emax = dbl ? 0x7ff : 0xff, bias = dbl ? 1023 : 127;
    double r, in = as_d(x);
    if (dbl) {
        if (current) __asm__ volatile("frinti %d0, %d1" : "=w"(r) : "w"(in));
        else __asm__ volatile("frintz %d0, %d1" : "=w"(r) : "w"(in));
    } else {
        if (current) __asm__ volatile("frinti %s0, %s1" : "=w"(r) : "w"(in));
        else __asm__ volatile("frintz %s0, %s1" : "=w"(r) : "w"(in));
    }
    uint64_t rb = bits_of(r, sz), xb = bits_of(in, sz);
    uint32_t exp = (uint32_t)(rb >> mbits) & emax;
    int sign = (int)(rb >> (dbl ? 63 : 31)) & 1, n = n64 ? 64 : 32, over;
    uint64_t frac = rb & ((1ull << mbits) - 1);
    if (exp == emax) over = 1; /* NaN, infinity */
    else if (exp == 0) over = 0;
    else {
        int ue = (int)exp - (int)bias;
        over = ue > n - 1 || (ue == n - 1 && !(sign && frac == 0));
    }
    if (over) {
        fpsr_or(FPSR_IOC);
        return dbl ? (n64 ? 0xc3e0000000000000ull : 0xc1e0000000000000ull) : (n64 ? 0xdf000000u : 0xcf000000u);
    }
    if (rb != xb) { /* inexact, unless it was a subnormal FPCR.FZ flushed */
        int sub = ((uint32_t)(xb >> mbits) & emax) == 0;
        if (!(sub && (fpcr_get() >> 24 & 1))) fpsr_or(FPSR_IXC);
    }
    return rb;
}

static int frintts(HvCpu *c, uint32_t i) {
    int rd = i & 31, rn = i >> 5 & 31;
    V n = vget(c, rn), r = {{0, 0}};
    if ((i & 0xffbe7c00u) == 0x1e284000u) { /* scalar */
        int dbl = i >> 22 & 1, op = i >> 15 & 3;
        r.d[0] = frint_n(dbl, dbl ? n.d[0] : n.s[0], op & 1, op >> 1);
        vput(c, rd, r, 0);
        return 0;
    }
    int q = i >> 30 & 1, x = i >> 29 & 1, dbl = i >> 22 & 1, n64 = i >> 12 & 1;
    if (dbl && !q) return -1;
    int lanes = (q ? 4 : 2) >> dbl;
    for (int k = 0; k < lanes; k++) el_set(&r, dbl ? 3 : 2, k, frint_n(dbl, el(&n, dbl ? 3 : 2, k), x, n64));
    vput(c, rd, r, q);
    return 0;
}

/* ---- SHA3, SHA512 ---- */

static int sha3(HvCpu *c, uint32_t i) {
    int rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31, ra = i >> 10 & 31;
    V n = vget(c, rn), m = vget(c, rm), r;
    if ((i & 0xffe0fc00u) == 0xce608c00u) { /* RAX1 */
        for (int k = 0; k < 2; k++) r.d[k] = n.d[k] ^ ror64(m.d[k], 63);
    } else if ((i & 0xffe00000u) == 0xce800000u) { /* XAR */
        for (int k = 0; k < 2; k++) r.d[k] = ror64(n.d[k] ^ m.d[k], i >> 10 & 63);
    } else {
        V a = vget(c, ra);
        int bcax = i >> 21 & 1;
        for (int k = 0; k < 2; k++) r.d[k] = bcax ? n.d[k] ^ (m.d[k] & ~a.d[k]) : n.d[k] ^ m.d[k] ^ a.d[k];
    }
    vput(c, rd, r, 1);
    return 0;
}

static int sha512(HvCpu *c, uint32_t i) {
    int rd = i & 31, rn = i >> 5 & 31, rm = i >> 16 & 31;
    V w = vget(c, rd), x = vget(c, rn), y = vget(c, rm), r;
    if ((i & 0xfffffc00u) == 0xcec08000u) { /* SHA512SU0 */
        uint64_t s0 = ror64(w.d[1], 1) ^ ror64(w.d[1], 8) ^ w.d[1] >> 7;
        r.d[0] = w.d[0] + s0;
        s0 = ror64(x.d[0], 1) ^ ror64(x.d[0], 8) ^ x.d[0] >> 7;
        r.d[1] = w.d[1] + s0;
    } else {
        switch (i >> 10 & 3) {
        case 0: { /* SHA512H */
            uint64_t s1 = ror64(y.d[1], 14) ^ ror64(y.d[1], 18) ^ ror64(y.d[1], 41);
            r.d[1] = (y.d[1] & x.d[0]) ^ (~y.d[1] & x.d[1]);
            r.d[1] = r.d[1] + s1 + w.d[1];
            uint64_t t = r.d[1] + y.d[0];
            s1 = ror64(t, 14) ^ ror64(t, 18) ^ ror64(t, 41);
            r.d[0] = (t & y.d[1]) ^ (~t & x.d[0]);
            r.d[0] = r.d[0] + s1 + w.d[0];
            break;
        }
        case 1: { /* SHA512H2 */
            uint64_t s0 = ror64(y.d[0], 28) ^ ror64(y.d[0], 34) ^ ror64(y.d[0], 39);
            r.d[1] = (x.d[0] & y.d[1]) ^ (x.d[0] & y.d[0]) ^ (y.d[1] & y.d[0]);
            r.d[1] = r.d[1] + s0 + w.d[1];
            s0 = ror64(r.d[1], 28) ^ ror64(r.d[1], 34) ^ ror64(r.d[1], 39);
            r.d[0] = (r.d[1] & y.d[0]) ^ (r.d[1] & y.d[1]) ^ (y.d[1] & y.d[0]);
            r.d[0] = r.d[0] + s0 + w.d[0];
            break;
        }
        case 2: { /* SHA512SU1 */
            uint64_t s1 = ror64(x.d[1], 19) ^ ror64(x.d[1], 61) ^ x.d[1] >> 6;
            r.d[1] = w.d[1] + s1 + y.d[1];
            s1 = ror64(x.d[0], 19) ^ ror64(x.d[0], 61) ^ x.d[0] >> 6;
            r.d[0] = w.d[0] + s1 + y.d[0];
            break;
        }
        default: return -1;
        }
    }
    vput(c, rd, r, 1);
    return 0;
}

/* ---- FHM: half-precision products added to single-precision lanes ---- */

static int fhm(HvCpu *c, uint32_t i) {
    int q = i >> 30 & 1, upper = i >> 29 & 1, rd = i & 31, rn = i >> 5 & 31, rm, sub, idx = -1;
    if ((i & 0x1f000000u) == 0x0f000000u) { /* by element: Vm is V0-V15, the index H:L:M */
        rm = i >> 16 & 15;
        sub = i >> 14 & 1;
        idx = (int)((i >> 11 & 1) << 2 | (i >> 21 & 1) << 1 | (i >> 20 & 1));
    } else {
        rm = i >> 16 & 31;
        sub = i >> 23 & 1;
    }
    int lanes = q ? 4 : 2, off = upper ? lanes : 0;
    V n = vget(c, rn), m = vget(c, rm), d = vget(c, rd), r = d;
    uint64_t fpcr = fpcr_get();
    for (int k = 0; k < lanes; k++) {
        uint64_t a = n.h[k + off], b = idx >= 0 ? m.h[idx] : m.h[k + off];
        if (sub) a = fneg(1, a);
        r.s[k] = (uint32_t)f_madd(2, d.s[k], f_widen(a, fpcr), f_widen(b, fpcr));
    }
    vput(c, rd, r, q);
    return 0;
}

/* How many of each were done, and the last few, for the log when the machine stops. */
static uint64_t counts[9];
static struct {
    uint64_t pc;
    uint32_t insn;
} recent[16];
static uint32_t recent_at;
uint64_t hv_emul_rewrites;
__thread uint64_t hv_emul_at;

void hv_emul_report(FILE *f) {
    static const char *names[] = {"flagm", "jscvt", "fcma", "frintts", "sha3", "sha512", "fhm", "lrcpc", "lrcpc2"};
    uint32_t lack = hv_host_missing();
    if (!lack) return;
    fprintf(f, "hayate: done in software so far:");
    for (int k = 0; k < 7; k++)
        if (lack & 1u << k) fprintf(f, " %s %llu", names[k], (unsigned long long)__atomic_load_n(&counts[k], __ATOMIC_RELAXED));
    fprintf(f, "; %llu LDAPUR/STLUR rewritten\n", (unsigned long long)__atomic_load_n(&hv_emul_rewrites, __ATOMIC_RELAXED));
    uint32_t at = __atomic_load_n(&recent_at, __ATOMIC_RELAXED);
    if (!at) return;
    fprintf(f, "  the last ones (guest pc: instruction):");
    for (uint32_t k = at > 16 ? at - 16 : 0; k < at; k++) fprintf(f, " %llx:%08x", (unsigned long long)recent[k % 16].pc, recent[k % 16].insn);
    fprintf(f, "\n");
}

int hv_emulate(HvCpu *cpu, uint32_t insn) {
    uint32_t feat = hv_emul_feature(insn);
    if (feat) {
        __atomic_fetch_add(&counts[__builtin_ctz(feat)], 1, __ATOMIC_RELAXED);
        uint32_t k = __atomic_fetch_add(&recent_at, 1, __ATOMIC_RELAXED) % 16;
        recent[k].pc = hv_emul_at, recent[k].insn = insn;
    }
    switch (feat) {
    case HV_FEAT_FLAGM: return flagm(cpu, insn);
    case HV_FEAT_JSCVT: return fjcvtzs(cpu, insn);
    case HV_FEAT_FCMA:
        if ((insn & 0xbf20ec00u) == 0x2e00e400u) return fcadd(cpu, insn);
        return fcmla(cpu, insn, (insn & 0xbf009400u) == 0x2f001000u);
    case HV_FEAT_FRINTTS: return frintts(cpu, insn);
    case HV_FEAT_SHA3: return sha3(cpu, insn);
    case HV_FEAT_SHA512: return sha512(cpu, insn);
    case HV_FEAT_FHM: return fhm(cpu, insn);
    default: return -1;
    }
}
