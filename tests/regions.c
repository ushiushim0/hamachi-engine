/* What translating longer paths could gain, counted before building it: a scene replayed with every block through the
   dispatcher (nothing chained), so the exact order of blocks is known. One round for who follows whom, then one in which
   several ways of joining blocks are played through at once: host words, TLB checks, taken branches run, and a model of
   the instruction cache (192 KB, 6 ways) and instruction TLB (256 pages of 4 KB). Only sums come out.

     regions <scene>        (build with -DHV_STUDY; docs/NEXT-ENGINE.md, "Longer paths") */
#define main scene_main
#include "scene.c"
#undef main

typedef struct Node {
    uint64_t va, pa, n_run;
    uint32_t flags, n, nhot, checks;
    uint64_t host;
    uint32_t *code;
    struct Node *next, *succ[3]; /* 0: fall-through or the only way, 1: taken, 2: not used */
    uint64_t nsucc[3], target[2];
    uint8_t kind; /* its end: 0 anything else, 1 B, 2 conditional, 3 BL, 4 runs on */
} Node;
uint32_t hv_study_checks(const HvBlock *like, const uint32_t *code, uint32_t n, int whole, uint8_t *check);

#define NH (1 << 20)
static Node *tab[NH];
static Node *prev[8];
static uint32_t nnodes;
static int pass;

typedef struct Path { /* a joined path, by its first block */
    uint32_t nb, ni;
    uint64_t host;
    Node *b[24];
    uint32_t words[25], checks[25]; /* up to and with block i */
    uint8_t via[24];                /* how block i leads to i + 1 */
} Path;
typedef struct {
    const char *name;
    int dup, how; /* how: 0 none, 1 likely side by the profile, 2 always the fall-through, 3 as 1 without merging checks */
    double likely;
    uint32_t maxb;
    uint64_t words, checks, taken, l1i, itlb, entries, blocks, at, static_words;
    Path **by; uint8_t *covered;
    struct { Path *p; uint32_t i; } cur[8];
    uint64_t line[512][6], page[32][8];
} Policy;
static Policy pol[] = {
    {"as now (its own places)", 0, 0, 0, 1},
    {"as now, dense", 0, 0, 0, 1},
    {"likely 0.6, no copies", 0, 1, 0.6, 24},
    {"likely 0.6, copies, 4", 1, 1, 0.6, 4},
    {"likely 0.6, copies, 8", 1, 1, 0.6, 8},
    {"likely 0.6, copies, 24", 1, 1, 0.6, 24},
    {"likely 0.8, copies, 8", 1, 1, 0.8, 8},
    {"same, checks not merged", 1, 3, 0.6, 8},
    {"fall-through, copies, 4", 1, 2, 0, 4},
    {"fall-through, copies, 8", 1, 2, 0, 8},
};
#define NPOL (sizeof pol / sizeof pol[0])

static int64_t sx(uint64_t v, int bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }

static Node *node(HvCpu *c, const HvBlock *b) {
    uint64_t va = c->pc;
    uint32_t k = (uint32_t)(((va >> 2) ^ (b->pa >> 7)) * 0x9e3779b97f4a7c15ull >> 44) ^ b->flags;
    Node *x = tab[k & (NH - 1)];
    for (; x; x = x->next)
        if (x->va == va && x->pa == b->pa && x->flags == b->flags && x->n == b->ninsns) return x;
    x = calloc(1, sizeof *x);
    x->va = va, x->pa = b->pa, x->flags = b->flags, x->n = b->ninsns;
    x->code = malloc(4 * x->n + 4);
    memcpy(x->code, ram + (b->pa - VMAPPLE_MEM), 4 * x->n);
    x->nhot = b->study_words;
    x->host = (uint64_t)(uintptr_t)b->code;
    x->checks = hv_study_checks(b, x->code, x->n, 0, NULL);
    uint32_t last = x->code[x->n - 1];
    uint64_t pc = va + 4ull * (x->n - 1);
    x->target[0] = pc + 4;
    if ((last & 0x7c000000) == 0x14000000) x->kind = last >> 31 ? 3 : 1, x->target[0] = pc + (uint64_t)(sx(last & 0x3ffffff, 26) << 2);
    else if ((last & 0xff000000) == 0x54000000 || (last & 0x7e000000) == 0x34000000) x->kind = 2, x->target[1] = pc + (uint64_t)(sx((last >> 5) & 0x7ffff, 19) << 2);
    else if ((last & 0x7e000000) == 0x36000000) x->kind = 2, x->target[1] = pc + (uint64_t)(sx((last >> 5) & 0x3fff, 14) << 2);
    else if ((last & 0xfe000000) == 0xd6000000 || (last & 0xffc00000) == 0xd5000000 || (last & 0xffc00000) == 0xd5400000 || (last & 0xff000000) == 0xd4000000) x->kind = 0;
    else x->kind = 4;
    x->next = tab[k & (NH - 1)], tab[k & (NH - 1)] = x;
    nnodes++;
    return x;
}

static void touch(Policy *p, uint64_t host, uint32_t from, uint32_t to) { /* words */
    if (to <= from) return;
    for (uint64_t l = (host + 4ull * from) >> 6; l <= (host + 4ull * to - 1) >> 6; l++) {
        uint64_t *s = p->line[l % 512];
        int w = 0;
        while (w < 5 && s[w] != l) w++;
        if (s[w] != l) {
            p->l1i++;
            uint64_t *t = p->page[(l >> 6) % 32], pg = l >> 6;
            int y = 0;
            while (y < 7 && t[y] != pg) y++;
            if (t[y] != pg) p->itlb++;
            memmove(t + 1, t, (size_t)y * 8), t[0] = pg;
        }
        memmove(s + 1, s, (size_t)w * 8), s[0] = l;
    }
}

static Path *path(Policy *p, Node *x) {
    uint32_t k = (uint32_t)((uintptr_t)x >> 4) * 0x9e3779b1u >> 11;
    while (p->by[k] && p->by[k]->b[0] != x) k = (k + 1) & ((1 << 21) - 1);
    if (p->by[k]) return p->by[k];
    Path *q = p->by[k] = calloc(1, sizeof *q);
    uint32_t code[128], ni = 0, at[25];
    uint8_t chk[128];
    Node *b = x;
    for (;;) {
        q->b[q->nb++] = b, at[q->nb - 1] = ni;
        for (uint32_t i = 0; i < b->n && ni < 128; i++) code[ni++] = b->code[i];
        if (p->how && b->kind) code[ni - 1] = b->kind == 4 ? code[ni - 1] : b->kind == 3 ? 0xd280001eu : 0xd503201fu; /* BL writes x30 */
        if (!p->how || q->nb >= p->maxb || !b->kind) break;
        int side = p->how != 2 && b->kind == 2 && b->nsucc[1] > b->nsucc[0];
        Node *t = b->succ[side];
        if (!t || t->flags != b->flags || (t->va ^ b->va) >> 14 || ni + t->n > 128) break;
        if (p->how != 2 && (double)b->nsucc[side] < p->likely * (double)b->n_run) break;
        int seen = 0;
        for (uint32_t i = 0; i < q->nb; i++) seen |= q->b[i] == t;
        if (seen) break;
        if (!p->dup) { /* no copies: a block that has a path of its own is not taken in */
            uint32_t j = (uint32_t)((uintptr_t)t >> 4) * 0x9e3779b1u >> 11;
            while (p->by[j] && p->by[j]->b[0] != t) j = (j + 1) & ((1 << 21) - 1);
            if (p->by[j]) break;
        }
        q->via[q->nb - 1] = (uint8_t)side;
        b = t;
    }
    q->ni = at[q->nb] = ni;
    HvBlock like = {.flags = x->flags, .va = x->va};
    if (p->how && p->how != 3 && q->nb > 1) hv_study_checks(&like, code, ni, 1, chk);
    uint32_t w = 0, c = 0;
    for (uint32_t i = 0; i < q->nb; i++) {
        uint32_t own = q->b[i]->checks, now = own;
        if (p->how && p->how != 3 && q->nb > 1) {
            now = 0;
            for (uint32_t j = at[i]; j < at[i + 1]; j++) now += chk[j];
        }
        int32_t words = (int32_t)q->b[i]->nhot - 5 * ((int32_t)own - (int32_t)now);
        if (i + 1 < q->nb) {
            words -= 1; /* the B */
            Node *y = q->b[i];
            if (y->target[q->via[i]] <= y->va + 4ull * (y->n - 1)) words -= 2; /* the exit request */
        }
        if (words < 1) words = 1;
        w += (uint32_t)words, c += now;
        q->words[i] = w, q->checks[i] = c;
    }
    q->host = p->at, p->at += 4ull * ((w + 1) & ~1u), p->static_words += w;
    return q;
}

static void leave(Policy *p, int c) { /* what of the path ran */
    Path *q = p->cur[c].p;
    if (!q) return;
    uint32_t i = p->cur[c].i;
    p->words += q->words[i], p->checks += q->checks[i], p->taken++, p->entries++;
    touch(p, p == pol ? q->b[0]->host : q->host, 0, q->words[i]);
    p->cur[c].p = NULL;
}

static uint64_t nblk, npagecross, nkindrun[5], insns;
void hv_study_block(HvCpu *c, const HvBlock *b) {
    if (pass < 1) return;
    int i = (int)c->index;
    Node *x = node(c, b), *y = prev[i];
    if (pass == 1) {
        x->n_run++;
        if (y && y->flags == x->flags && y->kind)
            for (int s = 0; s < (y->kind == 2 ? 2 : 1); s++)
                if (y->target[s] == x->va) { y->succ[s] = x, y->nsucc[s]++; break; }
    } else {
        nblk++, insns += x->n, nkindrun[x->kind]++;
        if (y && y->kind && (y->target[0] == x->va || y->target[1] == x->va) && (x->va ^ y->va) >> 14) npagecross++;
        for (size_t k = 0; k < NPOL; k++) {
            Policy *p = &pol[k];
            Path *q = p->cur[i].p;
            if (q && p->cur[i].i + 1 < q->nb && q->b[p->cur[i].i + 1] == x) { p->cur[i].i++; continue; }
            leave(p, i);
            p->cur[i].p = path(p, x), p->cur[i].i = 0;
        }
    }
    prev[i] = x;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    setenv("HV_AHEAD", "0", 1), setenv("HV_SCENE_NOCHAIN", "1", 1);
    for (size_t k = 0; k < NPOL; k++) pol[k].by = calloc(1 << 21, sizeof(Path *)), pol[k].at = 1ull << 32;
    int r = run_scene(argv[1], 2, 1);
    for (size_t k = 0; k < NPOL; k++)
        for (int c = 0; c < 8; c++) leave(&pol[k], c);
    printf("%u blocks, %.1f M run, %.2f instructions each; ends: other %.1f %%, B %.1f, conditional %.1f, BL %.1f, runs on %.1f; direct to another page %.1f %%\n", nnodes, (double)nblk / 1e6,
           (double)insns / (double)nblk, 100. * (double)nkindrun[0] / (double)nblk, 100. * (double)nkindrun[1] / (double)nblk, 100. * (double)nkindrun[2] / (double)nblk, 100. * (double)nkindrun[3] / (double)nblk,
           100. * (double)nkindrun[4] / (double)nblk, 100. * (double)npagecross / (double)nblk);
    printf("%-26s %8s %7s %7s %7s %9s %8s %9s\n", "", "M words", "checks", "taken", "L1I K", "iTLB K", "blocks", "static MB");
    for (size_t k = 0; k < NPOL; k++) {
        Policy *p = &pol[k], *o = &pol[k == 1 ? 0 : 1];
        if (k < 2) o = &pol[0];
        printf("%-26s %8.1f %7.1f %7.1f %7.0f %9.0f %8.2f %9.2f  | %+.1f %% words %+.1f %% checks %+.1f %% taken %+.1f %% L1I %+.1f %% iTLB\n", p->name, (double)p->words / 1e6, (double)p->checks / 1e6,
               (double)p->taken / 1e6, (double)p->l1i / 1e3, (double)p->itlb / 1e3, (double)nblk / (double)p->entries, (double)p->static_words * 4 / 1e6, 100 * ((double)p->words / (double)o->words - 1),
               100 * ((double)p->checks / (double)o->checks - 1), 100 * ((double)p->taken / (double)o->taken - 1), 100 * ((double)p->l1i / (double)o->l1i - 1), 100 * ((double)p->itlb / (double)o->itlb - 1));
    }
    return r;
}
