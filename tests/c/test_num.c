/* Numeric nodes against plain loops: every encoding on every kind of data, every way of reading.
 *
 *   test_num           the tests
 *   test_num bench     how fast nodes of 131,072 values are written and read
 */
#include "num.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- random numbers and checks ---- */

static uint64_t seed = 1;
static uint64_t rnd(void)
{
    uint64_t x = seed += UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ x >> 30) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ x >> 27) * UINT64_C(0x94D049BB133111EB);
    return x ^ x >> 31;
}
static size_t below(size_t n) { return (size_t)(rnd() % n); }

/* The long tests are lists of items, shared out among PARTS processes. An item starts from a seed of
 * its own, so its data does not depend on who runs it. */
#define PARTS 4
static uint64_t first_seed = 1;
static size_t part, item;
static bool mine(void)
{
    size_t i = item++;
    seed = first_seed + i * UINT64_C(0xD1B54A32D192ED03);
    return i % PARTS == part;
}

static char context[256];
static size_t checks;
#define CHECK(ok, ...) do { \
        checks++; \
        if (!(ok)) { printf("FAILED %s:%d (%s): ", __FILE__, __LINE__, context); printf(__VA_ARGS__); printf("\n"); exit(1); } \
    } while (0)

static void *get(size_t bytes)
{
    void *p = malloc(bytes ? bytes : 1);
    if (!p) { printf("out of memory\n"); exit(1); }
    return p;
}

static uint64_t f64(double x) { return brw_f64_bits(x); }
static uint64_t f32(float x) { uint32_t b; memcpy(&b, &x, 4); return b; }

/* ---- data ---- */

static const uint64_t I64_EDGES[] = { 0, 1, UINT64_MAX, (uint64_t)INT64_MAX, (uint64_t)INT64_MIN, (uint64_t)INT64_MIN + 1, UINT64_C(1) << 32, 255 };

enum {
    I_CONST, I_ZERO, I_COUNT, I_RISING, I_DIGITS, I_NARROW, I_WIDE, I_ID, I_ANY, I_EDGES, I_OUTLIERS, I_RUNS2, I_RUNS50,
    I_MOSTLY, I_SPARSE_WIDE, I_CLUSTERS, I_FEW_WIDE, I_SKEWED, I_MANY, I_STEPS, I_STEPS_SORTED, I_STEPS_WIDE, I_STEPS_OUTLIERS, I_STEPS_EDGE,
    I_SEGMENTS, I_FLOAT, I_FLOAT_EDGES, I_KINDS
};
static const char *const I_NAME[I_KINDS] = {
    "const", "zero", "count", "rising", "digits", "narrow", "wide", "id", "any", "edges", "outliers", "runs2", "runs50",
    "mostly", "sparse_wide", "clusters", "few_wide", "skewed", "many", "steps", "steps_sorted", "steps_wide", "steps_outliers", "steps_edge",
    "segments", "float", "float_edges",
};

static uint64_t float_edge(void)
{
    static const uint32_t E[] = { 0, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00001, 0x7F800001, 1, 0x80000001, 0x7F7FFFFF, 0xFF7FFFFF };
    return below(3) ? f32((float)((int)below(2000) - 1000) / 8) : E[below(sizeof E / 4)];
}

/* Lengths of the parts of a column that has data of another kind in each. */
static size_t segment(size_t left)
{
    static const size_t LEN[] = { 1024, 1024, 256, 2048, 100, 1000, 4096 };
    return brw_min(left, LEN[below(sizeof LEN / 8)]);
}

static void make_i64(int kind, uint64_t *v, size_t n)
{
    for (size_t at = 0, len; kind == I_SEGMENTS && at < n; at += len) make_i64((int)below(I_SEGMENTS), v + at, len = segment(n - at));
    if (kind == I_SEGMENTS) return;
    uint64_t at = rnd() >> 20, few[7], cur = 0;
    for (int i = 0; i < 7; i++) few[i] = rnd();
    for (size_t i = 0; i < n; i++) {
        switch (kind) {
        case I_CONST: v[i] = few[0]; break;
        case I_ZERO: v[i] = 0; break;
        case I_COUNT: v[i] = at + i * 3; break;
        case I_RISING: v[i] = at += below(100); break;
        case I_DIGITS: v[i] = below(10); break;
        case I_NARROW: v[i] = below(3000) - 1500; break;
        case I_WIDE: v[i] = 1000000 + (rnd() & 0xFFFFF); break;
        case I_ID: v[i] = few[1] + (rnd() >> 24); break;
        case I_ANY: v[i] = rnd(); break;
        case I_EDGES: v[i] = I64_EDGES[below(8)]; break;
        case I_OUTLIERS: v[i] = below(50) ? 500 + below(60) : rnd(); break;
        case I_RUNS2: if (!below(2)) cur = below(5000); v[i] = cur; break;
        case I_RUNS50: if (!below(50)) cur = few[below(7)]; v[i] = cur; break;
        case I_MOSTLY: v[i] = below(100) ? 7 : below(1000); break;
        case I_SPARSE_WIDE: v[i] = below(30) ? few[2] : rnd(); break;
        case I_CLUSTERS: v[i] = (i / 700 % 5) * 1000000 + below(200); break;
        case I_FEW_WIDE: v[i] = few[below(7)]; break;
        case I_SKEWED: v[i] = few[rnd() % 7 * (rnd() % 8 == 0)]; break;
        case I_MANY: v[i] = below(20000) * UINT64_C(0x123456789AB); break;
        case I_STEPS: v[i] = few[3] + below(90000) * 1000; break;
        case I_STEPS_SORTED: v[i] = at += below(100) * 60; break;
        case I_STEPS_WIDE: v[i] = (uint64_t)INT64_MIN + 5 + (rnd() >> 44) * ((UINT64_C(1) << 43) + 1); break;
        case I_STEPS_OUTLIERS: v[i] = (below(50) ? 500 + below(60) : rnd() >> 10) * 7; break;
        case I_STEPS_EDGE: v[i] = ((uint64_t)below(2) * UINT32_MAX + below(4)) * 9; break;      /* quotients around 2^32 */
        case I_FLOAT: v[i] = f32((float)((int)below(200000) - 100000) / 100); break;
        default: v[i] = float_edge(); break;
        }
    }
}

enum {
    F_CONST, F_MINUS_ZERO, F_PRICE, F_INTS, F_ANY_BITS, F_EDGES, F_FEW, F_RUNS, F_MOSTLY, F_OUTLIERS, F_RANDOM, F_MIXED, F_SORTED, F_SEGMENTS, F_KINDS
};
static const char *const F_NAME[F_KINDS] = {
    "const", "minus_zero", "price", "ints", "any_bits", "edges", "few", "runs", "mostly", "outliers", "random", "mixed", "sorted", "segments",
};

static uint64_t double_edge(void)
{
    static const uint64_t E[] = {
        0, UINT64_C(1) << 63, UINT64_C(0x7FF0000000000000), UINT64_C(0xFFF0000000000000), UINT64_C(0x7FF8000000000000),
        UINT64_C(0xFFF8000000000001), UINT64_C(0x7FF0000000000001), UINT64_C(0x7FF4DEADBEEF0001), 1, UINT64_C(0x8000000000000001),
        UINT64_C(0x000FFFFFFFFFFFFF), UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x3FF0000000000000),
    };
    return E[below(sizeof E / 8)];
}

static void make_f64(int kind, uint64_t *v, size_t n)
{
    for (size_t at = 0, len; kind == F_SEGMENTS && at < n; at += len) make_f64((int)below(F_SEGMENTS), v + at, len = segment(n - at));
    if (kind == F_SEGMENTS) return;
    double few[9], cur = 1.5;
    for (int i = 0; i < 9; i++) few[i] = (double)(int64_t)rnd() / 1e7;
    for (size_t i = 0; i < n; i++) {
        double price = (double)(int64_t)below(1000000) / 100;
        switch (kind) {
        case F_CONST: v[i] = f64(few[0]); break;
        case F_MINUS_ZERO: v[i] = UINT64_C(1) << 63; break;
        case F_PRICE: v[i] = f64(price); break;
        case F_INTS: v[i] = f64((double)below(4000) - 2000); break;
        case F_ANY_BITS: v[i] = rnd(); break;
        case F_EDGES: v[i] = double_edge(); break;
        case F_FEW: v[i] = f64(few[below(9)]); break;
        case F_RUNS: if (!below(20)) cur = few[below(9)] + (double)below(1000); v[i] = f64(cur); break;
        case F_MOSTLY: v[i] = below(60) ? 0 : rnd(); break;
        case F_OUTLIERS: v[i] = below(40) ? f64(price) : double_edge(); break;
        case F_RANDOM: v[i] = f64((double)(rnd() >> 11) / 9007199254740992.0); break;
        case F_MIXED: v[i] = i / 1500 % 2 ? f64(price) : f64((double)(rnd() >> 11) / 9007199254740992.0); break;
        default: v[i] = f64((double)i / 8); break;
        }
    }
}

/* ---- predicates ---- */

static bool compare(int op, double x, double c)
{
    switch (op) {
    case BRW_OP_GT: return x > c;
    case BRW_OP_GE: return x >= c;
    case BRW_OP_LT: return x < c;
    case BRW_OP_LE: return x <= c;
    case BRW_OP_EQ: return x == c;
    default: return x != c;
    }
}

static bool matches(const brw_cpred *p, uint64_t v)
{
    double x = p->dom == BRW_DOM_F32 ? brw_bits_f32(v) : brw_bits_f64(v);
    bool in = false;
    switch (p->kind) {
    case BRW_P_ALL: in = true; break;
    case BRW_P_RANGE: in = p->lo <= (int64_t)v && (int64_t)v <= p->hi; break;
    case BRW_P_CMP: in = compare(p->op1, x, p->c1); break;
    case BRW_P_CMP2: in = compare(p->op1, x, p->c1) && compare(p->op2, x, p->c2); break;
    default:
        for (uint32_t i = 0; i < p->nset && !in; i++)
            in = p->dom == BRW_DOM_I64 ? p->set[i] == v : brw_bits_f64(p->set[i]) == x;
    }
    return in != p->invert;
}

static int by_int(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

#define SET_MOST 600

/* A predicate whose constants are in or near the data. */
static void make_pred(brw_cpred *p, int dom, const uint64_t *v, size_t n, uint64_t *set)
{
    memset(p, 0, sizeof *p);
    p->dom = (uint8_t)dom;
    p->invert = (uint8_t)below(2);
    int what = (int)below(12);
    if (what == 0) { p->kind = BRW_P_ALL; return; }
    if (what < 4) {
        size_t k = what == 1 ? below(4) : what == 2 ? below(30) : below(SET_MOST);
        p->kind = BRW_P_SET;
        p->set = set;
        for (size_t i = 0; i < k; i++) {
            uint64_t x = v[below(n)];
            if (dom == BRW_DOM_I64) set[i] = below(3) ? x : below(2) ? x + 1 : rnd();
            else if (!below(8)) set[i] = double_edge();
            else set[i] = dom == BRW_DOM_F32 ? f64((double)brw_bits_f32(x) + (below(9) ? 0 : 1e-12)) : x;
        }
        if (dom == BRW_DOM_I64) {
            qsort(set, k, 8, by_int);
            size_t d = 0;
            for (size_t i = 0; i < k; i++) if (i == 0 || set[i] != set[d - 1]) set[d++] = set[i];
            k = d;
        }
        p->nset = (uint32_t)k;
        return;
    }
    uint64_t a = v[below(n)], b = v[below(n)];
    if (dom == BRW_DOM_I64) {
        int64_t lo = (int64_t)(a + below(3) - 1), hi = (int64_t)(b + below(3) - 1);
        if (!below(4)) lo = INT64_MIN; else if (!below(4)) hi = INT64_MAX; else if (!below(4)) hi = lo;
        p->kind = BRW_P_RANGE;
        p->lo = lo < hi ? lo : hi;
        p->hi = lo < hi ? hi : lo;
        return;
    }
    p->kind = below(2) ? BRW_P_CMP : BRW_P_CMP2;
    p->op1 = (uint8_t)below(6);
    p->op2 = (uint8_t)below(6);
    p->c1 = dom == BRW_DOM_F32 ? brw_bits_f32(a) : brw_bits_f64(a);
    p->c2 = dom == BRW_DOM_F32 ? brw_bits_f32(b) : brw_bits_f64(b);
    if (!below(6)) p->c1 = brw_bits_f64(double_edge());
    if (!below(6)) p->c1 *= 1.0000000001;
}

/* ---- reading a node ---- */

static void check_mask(const brw_node *nd, const brw_cpred *p, const uint64_t *v, size_t b0, size_t nb, bool with_sel)
{
    size_t from = b0 * BRW_BLOCK, rows = brw_min(nd->n, from + nb * BRW_BLOCK) - from, nw = brw_words(rows);
    uint64_t *words = get(nw * 8), *sel = NULL;
    memset(words, 0xA5, nw * 8);
    if (with_sel) {
        sel = get(nw * 8);
        memset(sel, 0, nw * 8);
        for (size_t b = 0; b < nb; b++) {
            if (!below(3)) continue;
            size_t at = b * BRW_BLOCK + below(brw_min(rows - b * BRW_BLOCK, BRW_BLOCK));
            sel[at / 64] |= UINT64_C(1) << at % 64;
        }
    }
    brw_num_mask(nd, p, b0, nb, sel, words);
    for (size_t b = 0; b < nb; b++) {
        size_t w0 = b * BRW_BLOCK_WORDS, w1 = brw_min(nw, w0 + BRW_BLOCK_WORDS);
        uint64_t any = !sel;
        for (size_t i = w0; sel && i < w1; i++) any |= sel[i];
        for (size_t i = w0; i < w1; i++) {
            uint64_t want = 0;
            size_t k = brw_min(rows - i * 64, 64);
            if (any) for (size_t j = 0; j < k; j++) want |= (uint64_t)matches(p, v[from + i * 64 + j]) << j;
            CHECK(words[i] == want, "mask word %zu of blocks %zu+%zu: %llx, not %llx (kind %d, op %d, invert %d, nset %u, dom %d, sel %d)", i, b0, nb,
                  (unsigned long long)words[i], (unsigned long long)want, p->kind, p->op1, p->invert, p->nset, p->dom, with_sel);
        }
    }
    free(words);
    free(sel);
}

static void check_codes(const brw_node *nd, const uint64_t *v, size_t b0, size_t nb)
{
    if (nd->enc == BRW_ENC_SCALE) {      /* codes of a dictionary have no common factor */
        CHECK(brw_codes_check(nd, BRW_MAX_DICT) == -1, "scaled codes");
        return;
    }
    size_t from = b0 * BRW_BLOCK, rows = brw_min(nd->n, from + nb * BRW_BLOCK) - from, size = 0;
    for (size_t i = 0; i < nd->n; i++) size = brw_max(size, (size_t)brw_min(v[i], BRW_MAX_DICT) + 1);
    if (size > BRW_MAX_DICT) return;
    CHECK(brw_codes_check(nd, size) == 0, "codes below %zu refused", size);
    CHECK(brw_codes_check(nd, size - 1) != 0, "code %zu accepted", size - 1);
    uint16_t *codes = get(rows * 2);
    brw_codes_decode(nd, b0, nb, codes);
    for (size_t i = 0; i < rows; i++) CHECK(codes[i] == v[from + i], "code %zu", i);
    uint8_t *hit = get(size);
    uint64_t *words = get(brw_words(rows) * 8);
    for (int how = 0; how < 4; how++) {
        size_t a = below(size), z = below(size);
        for (size_t i = 0; i < size; i++) hit[i] = (uint8_t)(how == 0 ? below(2) : how == 1 ? (i >= a && i <= z) * 7 : how == 2 ? i < a || i > z : 0);
        brw_codes_mask(nd, hit, size, b0, nb, NULL, words);
        for (size_t i = 0; i < rows; i++) CHECK((words[i / 64] >> i % 64 & 1) == (hit[v[from + i]] != 0), "hit %zu, way %d", i, how);
        CHECK(rows % 64 == 0 || words[rows / 64] >> rows % 64 == 0, "bits above the last row");
    }
    free(words);
    free(hit);
    free(codes);
}

static void check_gather(const brw_node *nd, const uint64_t *v)
{
    static const size_t EVERY[] = { 1, 2, 7, 40, 300, 5000, 1000000 };
    for (size_t k = 0; k < 7; k++) {
        size_t m = 0, cap = nd->n / EVERY[k] * 3 + 100;
        uint32_t *idx = get(cap * 4);
        for (size_t at = below(brw_min(EVERY[k], nd->n)); at < nd->n && m < cap; at += below(EVERY[k] * 2)) idx[m++] = (uint32_t)at;
        uint32_t *exact = get(m * 4);
        uint64_t *out = get(m * 8);
        memcpy(exact, idx, m * 4);
        brw_num_gather(nd, exact, m, out);
        for (size_t i = 0; i < m; i++) CHECK(out[i] == v[idx[i]], "gather row %u", idx[i]);
        free(idx);
        free(exact);
        free(out);
    }
    for (int k = 0; k < 20; k++) {
        uint32_t at = (uint32_t)below(nd->n);
        uint64_t x;
        brw_num_gather(nd, &at, 1, &x);
        CHECK(x == v[at], "gather row %u alone", at);
    }
}

static void check_integers(const brw_node *nd, const uint64_t *v, size_t b0, size_t nb)
{
    size_t from = b0 * BRW_BLOCK, rows = brw_min(nd->n, from + nb * BRW_BLOCK) - from;
    brw_i128 sum = 0;
    int64_t mn = INT64_MAX, mx = INT64_MIN, got_mn, got_mx;
    for (size_t i = from; i < from + rows; i++) {
        int64_t x = (int64_t)v[i];
        sum += x;
        mn = x < mn ? x : mn;
        mx = x > mx ? x : mx;
    }
    CHECK(brw_num_sum(nd, b0, nb) == sum, "sum of blocks %zu+%zu", b0, nb);
    brw_num_bounds(nd, b0, nb, &got_mn, &got_mx);
    CHECK(got_mn == mn && got_mx == mx, "bounds of blocks %zu+%zu: %lld..%lld, not %lld..%lld", b0, nb, (long long)got_mn, (long long)got_mx,
          (long long)mn, (long long)mx);
    for (unsigned width = 1; width <= 4; width *= 2) {
        uint8_t *out = get(rows * width);
        brw_num_decode_narrow(nd, b0, nb, width, out);
        for (size_t i = 0; i < rows; i++) CHECK(memcmp(out + i * width, &v[from + i], width) == 0, "narrow %u, row %zu", width, i);
        free(out);
    }
}

static void check_node(const brw_node *nd, const uint64_t *v, bool floats)
{
    size_t n = nd->n, blocks = brw_blocks(n);
    uint64_t *out = get(n * 8), set[SET_MOST];
    brw_num_decode(nd, 0, blocks, out);
    for (size_t i = 0; i < n; i++) CHECK(out[i] == v[i], "row %zu: %llx, not %llx", i, (unsigned long long)out[i], (unsigned long long)v[i]);
    free(out);
    check_gather(nd, v);
    for (int k = 0; k < (blocks == 1 ? 1 : 4); k++) {
        size_t b0 = k ? below(blocks) : 0, nb = k ? 1 + below(blocks - b0) : blocks;
        size_t from = b0 * BRW_BLOCK, rows = brw_min(n, from + nb * BRW_BLOCK) - from;
        out = get(rows * 8);
        brw_num_decode(nd, b0, nb, out);
        CHECK(memcmp(out, v + from, rows * 8) == 0, "blocks %zu+%zu", b0, nb);
        free(out);
        if (nd->cls == BRW_CLS_I64) { check_integers(nd, v, b0, nb); check_codes(nd, v, b0, nb); }
        for (int i = 0; i < (n > 10000 ? 8 : 16); i++) {
            brw_cpred p;
            make_pred(&p, nd->cls == BRW_CLS_F64 ? BRW_DOM_F64 : floats ? BRW_DOM_F32 : BRW_DOM_I64, v, n, set);
            check_mask(nd, &p, v, b0, nb, i % 2);
        }
    }
}

/* ---- writing nodes ---- */

static void encode(int cls, const uint64_t *v, size_t n, int depth, uint32_t disable, brw_buf *out)
{
    brw_enc_opts o = { .depth = depth, .disable = disable };
    uint64_t *copy = get(n * 8);       /* of the exact size, so that a read behind it is seen */
    memcpy(copy, v, n * 8);
    CHECK(brw_enc_num(cls, copy, n, &o, out) == 0, "encode: %s", brw_last_error());
    free(copy);
}

static void check_bytes(const brw_buf *b, const uint64_t *v, bool floats)
{
    brw_arena a = { 0 };
    uint8_t *copy = get(b->len);
    char text[200];
    memcpy(copy, b->p, b->len);
    const brw_node *nd = brw_node_open(copy, b->len, &a);
    CHECK(nd, "open: %s", brw_last_error());
    CHECK(nd->bytes == b->len, "length %llu, not %zu", (unsigned long long)nd->bytes, b->len);
    size_t at = strlen(context);
    brw_node_describe(nd, text, sizeof text);
    snprintf(context + at, sizeof context - at, " as %s", text);
    check_node(nd, v, floats);
    context[at] = 0;
    brw_arena_free(&a);
    free(copy);
}

#define ALL_BUT(enc) (0x7FFFFFFFu & ~(1u << (enc)))
static const int ENC[] = { BRW_ENC_CONST, BRW_ENC_RAW, BRW_ENC_BITPACK, BRW_ENC_DECIMAL, BRW_ENC_DICT, BRW_ENC_RLE, BRW_ENC_SPARSE, BRW_ENC_SCALE, BRW_ENC_BITPLANE };
#define NENC (sizeof ENC / sizeof *ENC)

static void check_data(int cls, const uint64_t *v, size_t n, bool floats)
{
    size_t name = strlen(context);
    brw_buf b = { 0 }, raw = { 0 };
    encode(cls, v, n, 2, ALL_BUT(BRW_ENC_RAW), &raw);
    CHECK(raw.p[0] == BRW_ENC_RAW, "asked for RAW");
    for (size_t k = 0; k < NENC; k++) {
        /* Alone and forced, then alone, then forced with every other one for the kids. */
        for (int way = 0; way < 3; way++) {
            uint32_t disable = way == 2 ? ((1u << ENC[k]) - 1) | BRW_FORCE : ALL_BUT(ENC[k]) | (way == 0 ? BRW_FORCE : 0);
            snprintf(context + name, sizeof context - name, " enc %d way %d", ENC[k], way);
            b.len = 0;
            encode(cls, v, n, 2, disable, &b);
            if (way == 1) CHECK(b.len <= raw.len, "larger than RAW: %zu, %zu", b.len, raw.len);
            check_bytes(&b, v, floats);
        }
    }
    for (int depth = 0; depth < 4; depth++) {
        snprintf(context + name, sizeof context - name, " free at depth %d", depth);
        b.len = 0;
        encode(cls, v, n, depth, 0, &b);
        CHECK(b.len <= raw.len, "larger than RAW: %zu, %zu", b.len, raw.len);
        CHECK(depth > 0 || b.p[0] <= BRW_ENC_DECIMAL || b.p[0] == BRW_ENC_SCALE || b.p[0] == BRW_ENC_BITPLANE, "encoding %d at depth 0", b.p[0]);
        check_bytes(&b, v, floats);
    }
    context[name] = 0;
    brw_buf_free(&b);
    brw_buf_free(&raw);
}

static void test_data(void)
{
    static const size_t N[] = { 1, 2, 63, 64, 65, 255, 256, 257, 1023, 1024, 1025, 5000, 131072 };
    for (size_t s = 0; s < sizeof N / sizeof *N; s++) {
        size_t n = N[s];
        uint64_t *v = get(n * 8);
        for (int k = 0; k < I_KINDS; k++) {
            if (!mine()) continue;
            snprintf(context, sizeof context, "i64 %s n=%zu", I_NAME[k], n);
            make_i64(k, v, n);
            check_data(BRW_CLS_I64, v, n, k >= I_FLOAT);
        }
        for (int k = 0; k < F_KINDS; k++) {
            if (!mine()) continue;
            snprintf(context, sizeof context, "f64 %s n=%zu", F_NAME[k], n);
            make_f64(k, v, n);
            check_data(BRW_CLS_F64, v, n, false);
        }
        /* Segments are never the same twice. */
        for (int k = 0; n >= 1023 && n <= 5000 && k < 24; k++) {
            if (!mine()) continue;
            size_t some = 1 + below(3 * n);
            uint64_t *w = get(some * 8);
            snprintf(context, sizeof context, "segments %d n=%zu", k, some);
            if (k % 2) make_f64(F_SEGMENTS, w, some); else make_i64(I_SEGMENTS, w, some);
            check_data(k % 2 ? BRW_CLS_F64 : BRW_CLS_I64, w, some, false);
            free(w);
        }
        free(v);
    }
}

/* Dictionaries, runs and exceptions whose kids have every encoding, also ones the encoder would
 * not pick: a file may hold them. */
static void test_kids(void)
{
    static const int KID[] = { BRW_ENC_RAW, BRW_ENC_BITPACK, BRW_ENC_DICT, BRW_ENC_RLE, BRW_ENC_SPARSE, BRW_ENC_BITPLANE };
    static const uint32_t SIZES[] = { 2, 5, 200, 256, 257, 1500, 60000 };
    size_t n = 20000;
    uint64_t *v = get(n * 8), *codes = get(n * 8), *dict = get(BRW_MAX_DICT * 8);
    for (int k = 0; k < 6; k++) {
        for (int z = 0; z < 7; z++) {
            uint64_t size = SIZES[z], cur = 0;
            for (int shape = 0; shape < 3; shape++) {
                brw_buf b = { 0 };
                uint64_t top = below(size);
                for (size_t i = 0; i < size; i++) dict[i] = i * 1000 - 5000;
                for (size_t i = 0; i < n; i++) {
                    if (shape == 0 || !below(30)) cur = below(size);
                    codes[i] = shape == 2 ? (below(40) ? top : below(size)) : cur;
                    v[i] = dict[codes[i]];
                }
                snprintf(context, sizeof context, "dict of %llu, codes as %d, shape %d", (unsigned long long)size, KID[k], shape);
                size_t at = brw_node_begin(&b, BRW_ENC_DICT, BRW_CLS_I64, 0, n);
                brw_buf_put(&b, &size, 8);
                encode(BRW_CLS_I64, codes, n, 2, ALL_BUT(KID[k]) | BRW_FORCE, &b);
                encode(BRW_CLS_I64, dict, size, 0, 0, &b);
                brw_node_end(&b, at);
                check_bytes(&b, v, false);
                brw_buf_free(&b);
            }
        }
    }
    free(v);
    free(codes);
    free(dict);
}

/* A DELTA block and a FOR block decide a comparison from their bounds, so set the constants next
 * to the bounds of each block. */
static void test_bounds_of_blocks(void)
{
    size_t n = 5000;
    uint64_t *v = get(n * 8);
    for (int kind = 0; kind < 4; kind++) {
        brw_arena a = { 0 };
        brw_buf b = { 0 };
        make_i64(kind == 0 ? I_RISING : kind == 1 ? I_OUTLIERS : kind == 2 ? I_NARROW : I_STEPS, v, n);
        snprintf(context, sizeof context, "bounds of blocks, kind %d", kind);
        encode(BRW_CLS_I64, v, n, 0, 0, &b);
        const brw_node *nd = brw_node_open(b.p, b.len, &a);
        CHECK(nd && (nd->enc == (kind == 3 ? BRW_ENC_SCALE : BRW_ENC_BITPACK) || nd->enc == BRW_ENC_BITPLANE), "a packed node");
        for (size_t k = 0; k < 5; k++) {
            for (int i = 0; i < 25; i++) {
                int64_t lo, hi;
                brw_num_bounds(nd, k, 1, &lo, &hi);
                brw_cpred p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .invert = (uint8_t)below(2) };
                p.lo = (i % 5 == 4 ? hi : lo) + i % 5 % 3 - 1;
                p.hi = (i / 5 == 4 ? lo : hi) + i / 5 % 3 - 1;
                if (p.lo <= p.hi) check_mask(nd, &p, v, 0, 5, false);
            }
        }
        brw_arena_free(&a);
        brw_buf_free(&b);
    }
    free(v);
}

/* ---- corrupt bytes ---- */

/* Every read function on a node whose content is not known. Only the sanitizers judge this. */
static void read_all(const brw_node *nd)
{
    size_t blocks = brw_blocks(nd->n), b0 = below(blocks), nb = brw_min(1 + below(6), blocks - b0);
    size_t rows = brw_min(nd->n, (b0 + nb) * BRW_BLOCK) - b0 * BRW_BLOCK;
    uint64_t *out = get(rows * 8), *words = get(brw_words(rows) * 8), set[SET_MOST];
    uint32_t idx[64];
    int64_t mn, mx;
    brw_num_decode(nd, b0, nb, out);
    for (size_t k = 0; k < 64; k++) idx[k] = (uint32_t)(b0 * BRW_BLOCK + k * (rows - 1) / 63);
    uint64_t got[64];
    brw_num_gather(nd, idx, 64, got);
    brw_num_gather(nd, idx + below(64), 1, got);
    for (int k = 0; k < 6; k++) {
        brw_cpred p;
        make_pred(&p, nd->cls == BRW_CLS_F64 ? BRW_DOM_F64 : k % 2 ? BRW_DOM_F32 : BRW_DOM_I64, out, rows, set);
        brw_num_mask(nd, &p, b0, nb, NULL, words);
    }
    if (nd->cls == BRW_CLS_I64) {
        brw_num_sum(nd, b0, nb);
        brw_num_bounds(nd, b0, nb, &mn, &mx);
        for (unsigned w = 1; w <= 4; w *= 2) brw_num_decode_narrow(nd, b0, nb, w, out);
        for (size_t size = 3; size <= BRW_MAX_DICT; size = size * 7 + 1) {
            if (brw_codes_check(nd, size)) continue;
            uint8_t *hit = get(size);
            for (size_t i = 0; i < size; i++) hit[i] = (uint8_t)below(2);
            brw_codes_mask(nd, hit, size, b0, nb, NULL, words);
            brw_codes_decode(nd, b0, nb, (uint16_t *)out);
            for (size_t i = 0; i < rows; i++) CHECK(((uint16_t *)out)[i] < size, "a code outside its dictionary");
            brw_num_bounds(nd, b0, nb, &mn, &mx);
            CHECK(mn >= 0 && (uint64_t)mx < size, "a bound outside its dictionary");
            free(hit);
            break;
        }
    }
    free(out);
    free(words);
}

static void corrupt(uint8_t *p, size_t n)
{
    uint64_t x;
    for (size_t k = 1 + below(4); k > 0; k--) {
        size_t at = below(3) ? below(brw_min(n, 400)) : below(n);      /* most of the checks are at the front */
        switch (below(6)) {
        case 0: p[at] = (uint8_t)rnd(); break;
        case 1: p[at] ^= (uint8_t)(1 << below(8)); break;
        case 2: p[at] = below(2) ? 0xFF : 0; break;
        case 3: p[at] = (uint8_t)(p[at] + below(3) - 1); break;
        case 4:                                                          /* a number of 8 bytes */
            at &= ~(size_t)7;
            x = below(2) ? I64_EDGES[below(8)] : below(300);
            if (at + 8 <= n) memcpy(p + at, &x, 8);
            break;
        default:                                                         /* a node that ends early */
            memcpy(&x, p + 8, 8);
            x -= 8 * below(4);
            memcpy(p + 8, &x, 8);
        }
    }
}

static void test_corrupt(size_t rounds)
{
    size_t opened = 0, tried = 0;
    for (size_t r = 0; r < rounds; r++) {
        if (!mine()) continue;
        size_t n = 1 + below(below(2) ? 5000 : 300);
        uint64_t *v = get(n * 8);
        bool ints = below(2);
        int kind = (int)below(ints ? I_KINDS : F_KINDS);
        brw_buf b = { 0 };
        if (ints) make_i64(kind, v, n); else make_f64(kind, v, n);
        snprintf(context, sizeof context, "corrupt, round %zu", r);
        encode(ints ? BRW_CLS_I64 : BRW_CLS_F64, v, n, 2, below(4) ? ((1u << ENC[below(NENC)]) - 1) | BRW_FORCE : 0, &b);
        for (int k = 0; k < 40; k++, tried++) {
            size_t len = below(12) ? b.len : below(b.len + 1);
            uint8_t *copy = get(len);
            brw_arena a = { 0 };
            memcpy(copy, b.p, len);
            if (len >= 24) corrupt(copy, len);
            const brw_node *nd = brw_node_open(copy, len, &a);
            if (nd) { read_all(nd); opened++; }
            brw_arena_free(&a);
            free(copy);
        }
        brw_buf_free(&b);
        free(v);
    }
    printf("corrupt nodes: %zu tried, %zu opened and were read\n", tried, opened);
}

/* The number that brw_mix turns into h. */
static uint64_t unmix(uint64_t h)
{
    const uint64_t k = UINT64_C(0xd6e8feb86659fd93);
    uint64_t inverse = k;
    for (int i = 0; i < 6; i++) inverse *= 2 - k * inverse;
    for (int i = 0; i < 2; i++) h = (h ^ h >> 32) * inverse;
    return h ^ h >> 32;
}

/* Values that all fall into the same few slots of a hash table must not make the writer slow. */
static void test_collisions(void)
{
    enum { N = 120000 };
    snprintf(context, sizeof context, "collisions");
    uint64_t *v = get(N * 8), *back = get(brw_blocks(N) * BRW_BLOCK * 8);
    for (size_t i = 0; i < N; i++) v[i] = unmix(i % (N / 2));
    CHECK(brw_mix(v[777]) == 777, "unmix does not undo brw_mix");
    brw_buf out = { 0 };
    brw_enc_opts o = { .depth = 2 };
    struct timespec a, b;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
    CHECK(brw_enc_num(BRW_CLS_I64, v, N, &o, &out) == 0, "%s", brw_last_error());
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
    double took = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) * 1e-9;
    CHECK(took < 0.5, "%.2f s", took);
    brw_arena arena = { NULL };
    const brw_node *nd = brw_node_open(out.p, out.len, &arena);
    CHECK(nd, "%s", brw_last_error());
    brw_num_decode(nd, 0, brw_blocks(N), back);
    CHECK(memcmp(v, back, N * 8) == 0, "the values changed");
    brw_arena_free(&arena);
    brw_buf_free(&out);
    free(v);
    free(back);
}

/* No node has a flag 8. */
static void test_flags(void)
{
    enum { N = 3000 };
    uint64_t v[N];
    make_i64(I_STEPS, v, N);
    for (size_t e = 0; e < NENC; e++) {
        brw_buf b = { 0 };
        snprintf(context, sizeof context, "flags, enc %d", ENC[e]);
        encode(BRW_CLS_I64, v, N, 2, ALL_BUT(ENC[e]) | BRW_FORCE, &b);
        for (int bad = 0; bad < 2; bad++) {
            brw_arena a = { 0 };
            b.p[offsetof(brw_node_hdr, flags)] |= bad ? 8 : 0;
            CHECK((brw_node_open(b.p, b.len, &a) == NULL) == bad, "a flag that is%s known", bad ? " not" : "");
            brw_arena_free(&a);
        }
        brw_buf_free(&b);
    }
}

/* ---- speed ---- */

static double now(void)
{
    struct timespec t;
#if defined(CLOCK_UPTIME_RAW)
    clock_gettime(CLOCK_UPTIME_RAW, &t);     /* the other clocks of macOS count microseconds */
#else
    clock_gettime(CLOCK_MONOTONIC, &t);
#endif
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

/* The best time of one run, in ns. */
#define TIME(ns, ...) do { \
        double best_ = 1e300, end_ = now() + 1.5e7; \
        for (int r_ = 0; r_ < 5 || now() < end_; r_++) { \
            double t_ = now(); \
            __VA_ARGS__; \
            t_ = now() - t_; \
            best_ = t_ < best_ ? t_ : best_; \
        } \
        (ns) = best_; \
    } while (0)

static volatile uint64_t sink;

static void bench_one(const char *name, int cls, const uint64_t *v, size_t n, uint32_t disable)
{
    brw_buf b = { 0 };
    brw_arena a = { 0 };
    brw_enc_opts o = { .depth = 2, .disable = disable };
    double enc, open, dec, narrow = 0, range, sum = 0, one, few, many;
    TIME(enc, b.len = 0; brw_enc_num(cls, v, n, &o, &b));
    TIME(open, brw_arena_free(&a); brw_node_open(b.p, b.len, &a));
    brw_arena_free(&a);
    const brw_node *nd = brw_node_open(b.p, b.len, &a);
    char text[200];
    size_t nb = brw_blocks(n);
    uint64_t *out = get(n * 8), *words = get(brw_words(n) * 8), *sorted = get(n * 8);
    uint32_t *idx = get(n * 4);
    brw_node_describe(nd, text, sizeof text);
    TIME(dec, brw_num_decode(nd, 0, nb, out));
    memcpy(sorted, v, n * 8);
    qsort(sorted, n, 8, by_int);
    /* A range that holds about a tenth of the rows. */
    brw_cpred p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = (int64_t)sorted[n * 45 / 100], .hi = (int64_t)sorted[n * 55 / 100] };
    if (cls == BRW_CLS_F64) {
        p = (brw_cpred){ .dom = BRW_DOM_F64, .kind = BRW_P_CMP2, .op1 = BRW_OP_GE, .op2 = BRW_OP_LE,
                         .c1 = brw_bits_f64(sorted[n * 45 / 100]), .c2 = brw_bits_f64(sorted[n * 55 / 100]) };
    }
    TIME(range, brw_num_mask(nd, &p, 0, nb, NULL, words));
    if (cls == BRW_CLS_I64) {
        TIME(sum, sink = (uint64_t)brw_num_sum(nd, 0, nb));
        TIME(narrow, brw_num_decode_narrow(nd, 0, nb, 4, out));
    }
    uint32_t at[256];
    for (int i = 0; i < 256; i++) at[i] = (uint32_t)below(n);
    TIME(one, for (int i = 0; i < 256; i++) brw_num_gather(nd, &at[i], 1, out));
    size_t m = 0;
    for (size_t i = 0; i < n; i += 100) idx[m++] = (uint32_t)i;
    TIME(few, brw_num_gather(nd, idx, m, out));
    few /= (double)m;
    m = 0;
    for (size_t i = 0; i < n; i += 5) idx[m++] = (uint32_t)i;
    TIME(many, brw_num_gather(nd, idx, m, out));
    many /= (double)m;
    double mb = (double)n * 8;
    printf("%-12s %-46s %6.2f %7.0f %6.1f %6.1f %6.1f %7.1f %7.1f %6.0f %5.1f %5.1f\n", name, text, (double)b.len * 8 / (double)n, mb / enc * 1e3,
           open / 1e3, mb / dec, narrow ? (double)n * 4 / narrow : 0, range / 1e3, sum / 1e3, one / 256, few, many);
    free(out);
    free(words);
    free(sorted);
    free(idx);
    brw_arena_free(&a);
    brw_buf_free(&b);
}

/* This encoding, with every one behind it for its kids. */
static uint32_t rival(int enc) { return enc == BRW_ENC_RAW ? ALL_BUT(enc) : ((1u << enc) - 1) | BRW_FORCE; }

static void bench(void)
{
    size_t n = 131072;
    uint64_t *v = get(n * 8);
    printf("%-12s %-46s %6s %7s %6s %6s %6s %7s %7s %6s %5s %5s\n", "data", "encoding", "bits", "enc", "open", "dec", "dec32", "range", "sum",
           "get 1", "1%", "20%");
    printf("%-12s %-46s %6s %7s %6s %6s %6s %7s %7s %6s %5s %5s\n", "", "", "/value", "MB/s", "us", "GB/s", "GB/s", "us", "us", "ns", "ns", "ns");
    static const int INTS[] = { I_COUNT, I_RISING, I_DIGITS, I_NARROW, I_WIDE, I_ID, I_ANY, I_OUTLIERS, I_RUNS2, I_RUNS50, I_MOSTLY, I_SPARSE_WIDE, I_CLUSTERS, I_FEW_WIDE, I_MANY, I_STEPS, I_STEPS_SORTED };
    for (size_t k = 0; k < sizeof INTS / sizeof *INTS; k++) {
        make_i64(INTS[k], v, n);
        bench_one(I_NAME[INTS[k]], BRW_CLS_I64, v, n, 0);
    }
    static const int FLOATS[] = { F_PRICE, F_INTS, F_FEW, F_RUNS, F_MOSTLY, F_OUTLIERS, F_RANDOM, F_MIXED };
    for (size_t k = 0; k < sizeof FLOATS / sizeof *FLOATS; k++) {
        make_f64(FLOATS[k], v, n);
        bench_one(F_NAME[FLOATS[k]], BRW_CLS_F64, v, n, 0);
    }
    /* The same column in the encodings that compete for it. */
    static const int RIVALS[] = { BRW_ENC_RAW, BRW_ENC_BITPACK, BRW_ENC_BITPLANE, BRW_ENC_DICT, BRW_ENC_RLE, BRW_ENC_SPARSE };
    for (int every = 2; every <= 128; every *= 4) {
        uint64_t cur = 0;
        for (size_t i = 0; i < n; i++) v[i] = below((size_t)every) ? 500 : below(200) * 1000;
        printf("one value in %d is another\n", every);
        bench_one("the choice", BRW_CLS_I64, v, n, 0);
        for (int k = 0; k < 5; k++) bench_one("", BRW_CLS_I64, v, n, rival(RIVALS[k]));
        for (size_t i = 0; i < n; i++) { if (!below((size_t)every)) cur = below(200) * 1000; v[i] = cur; }
        printf("runs of %d on average\n", every);
        bench_one("the choice", BRW_CLS_I64, v, n, 0);
        for (int k = 0; k < 4; k++) bench_one("", BRW_CLS_I64, v, n, rival(RIVALS[k]));
    }
    free(v);
}

static void run_part(size_t rounds)
{
    if (part == 0) {
        test_kids();
        test_bounds_of_blocks();
        test_flags();
        test_collisions();
    }
    test_corrupt(rounds);
    test_data();
    printf("part %zu: %zu checks passed\n", part, checks);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "bench") == 0) { bench(); return 0; }
    if (argc > 1) seed = first_seed = strtoull(argv[1], NULL, 10);
    size_t rounds = argc > 2 ? strtoull(argv[2], NULL, 10) : 1500;
    pid_t child[PARTS];
    for (part = 0; part < PARTS; part++) {
        child[part] = fork();
        if (child[part] == 0) { run_part(rounds); fflush(stdout); _exit(0); }
        if (child[part] < 0) { perror("fork"); return 1; }
    }
    int failed = 0;
    for (size_t k = 0; k < PARTS; k++) {
        int status = 1;
        if (waitpid(child[k], &status, 0) != child[k] || status != 0) { printf("part %zu FAILED\n", k); failed = 1; }
    }
    return failed;
}
