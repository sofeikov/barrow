/* Tests for BRW_ENC_FP_SPLIT (docs/FP_SPLIT.md). */
#include "exec.h"
#include "format.h"
#include "open_writer.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks;
static char context[256];

#define CHECK(ok, ...) do { \
        checks++; \
        if (!(ok)) { \
            printf("FAILED %s:%d (%s): ", __FILE__, __LINE__, context); \
            printf(__VA_ARGS__); \
            printf("\n"); \
            exit(1); \
        } \
    } while (0)

static uint64_t rng = UINT64_C(0x123456789ABCDEF0);
static uint64_t rnd(void)
{
    uint64_t x = rng += UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ x >> 30) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ x >> 27) * UINT64_C(0x94D049BB133111EB);
    return x ^ x >> 31;
}

static bool ref_cmp(int op, double x, double c)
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

static bool ref_match(const brw_cpred *p, uint64_t bits)
{
    double x = brw_bits_f64(bits);
    bool ok = false;
    switch (p->kind) {
    case BRW_P_ALL: ok = true; break;
    case BRW_P_CMP: ok = ref_cmp(p->op1, x, p->c1); break;
    case BRW_P_CMP2: ok = ref_cmp(p->op1, x, p->c1) && ref_cmp(p->op2, x, p->c2); break;
    case BRW_P_SET:
        for (uint32_t i = 0; i < p->nset && !ok; i++) ok = x == brw_bits_f64(p->set[i]);
        break;
    default: break;
    }
    return ok != (p->invert != 0);
}

static void encode_fp_split(const uint64_t *v, size_t n, int depth, bool force, brw_buf *out)
{
    uint32_t disable = (0x7FFFFFFFu & ~(1u << BRW_ENC_FP_SPLIT)) | (force ? BRW_FORCE : 0);
    brw_enc_opts o = { .depth = depth, .disable = disable };
    out->len = 0;
    CHECK(brw_enc_num(BRW_CLS_F64, v, n, &o, out) == 0, "%s", brw_last_error());
}

static const uint64_t SPECIAL[] = {
    UINT64_C(0x0000000000000000), /* +0.0 */
    UINT64_C(0x8000000000000000), /* -0.0 */
    UINT64_C(0x0000000000000001), /* smallest +subnormal */
    UINT64_C(0x8000000000000001), /* smallest -subnormal */
    UINT64_C(0x000FFFFFFFFFFFFF), /* largest +subnormal */
    UINT64_C(0x800FFFFFFFFFFFFF), /* largest -subnormal */
    UINT64_C(0x0010000000000000), /* smallest +normal */
    UINT64_C(0x8010000000000000), /* smallest -normal */
    UINT64_C(0x7FEFFFFFFFFFFFFE), /* DBL_MAX - 1 ULP */
    UINT64_C(0x7FEFFFFFFFFFFFFF), /* DBL_MAX */
    UINT64_C(0xFFEFFFFFFFFFFFFF), /* -DBL_MAX */
    UINT64_C(0x7FF0000000000000), /* +Inf */
    UINT64_C(0xFFF0000000000000), /* -Inf */
    UINT64_C(0x7FF8000000000000), /* +qNaN canonical */
    UINT64_C(0xFFF8000000000000), /* -qNaN canonical */
    UINT64_C(0x7FF8000000000001), /* +qNaN payload 1 */
    UINT64_C(0xFFF8000000000001), /* -qNaN payload 1 */
    UINT64_C(0x7FF0000000000001), /* +sNaN in 0xfff0 bucket */
    UINT64_C(0xFFF0000000000001), /* -sNaN in 0x000f bucket */
    UINT64_C(0x7FF4DEADBEEF0001), /* +sNaN payload */
    UINT64_C(0xFFF4DEADBEEF0001), /* -sNaN payload */
    UINT64_C(0x7FFFFFFFFFFFFFFF), /* +qNaN all-ones */
    UINT64_C(0xFFFFFFFFFFFFFFFF), /* -qNaN all-ones */
    UINT64_C(0x3FF0000000000000), /* 1.0 */
    UINT64_C(0x3FF0000000000001), /* nextafter(1.0, +Inf): bit 0 differs */
    UINT64_C(0x3FF0000100000000), /* differs in s1 only */
    UINT64_C(0x3FF0FFFF00000000), /* same s0=0x3ff0 -> 0xbff0 */
    UINT64_C(0xBFF0000000000000), /* -1.0 */
    UINT64_C(0xBFF0000000000001), /* nextafter(-1.0, -Inf) */
    UINT64_C(0xBFF0000100000000), /* same s0, differs in s1 */
};
#define NSPECIAL (sizeof SPECIAL / sizeof *SPECIAL)

/* ---- 1. Bijection & order ---- */

static void test_bijection(void)
{
    snprintf(context, sizeof context, "bijection");
    for (size_t i = 0; i < NSPECIAL; i++) {
        uint64_t b = SPECIAL[i], u = brw_fp_key(b);
        CHECK(brw_fp_unkey(u) == b, "unkey(key(0x%016llx)) != b", (unsigned long long)b);
    }
    for (size_t i = 0; i < 50000; i++) {
        uint64_t b = rnd(), u = brw_fp_key(b);
        CHECK(brw_fp_unkey(u) == b, "random round-trip failed for 0x%016llx", (unsigned long long)b);
    }
    /* Strict order of finite values + signed zeros + infinities */
    static const uint64_t ORDERED[] = {
        UINT64_C(0xFFF0000000000001), /* -sNaN */
        UINT64_C(0xFFF0000000000000), /* -Inf */
        UINT64_C(0xFFEFFFFFFFFFFFFF), /* -DBL_MAX */
        UINT64_C(0xBFF0000000000001), /* -1.0 - ULP */
        UINT64_C(0xBFF0000000000000), /* -1.0 */
        UINT64_C(0x8000000000000001), /* -min subnormal */
        UINT64_C(0x8000000000000000), /* -0.0 */
        UINT64_C(0x0000000000000000), /* +0.0 */
        UINT64_C(0x0000000000000001), /* +min subnormal */
        UINT64_C(0x3FF0000000000000), /* +1.0 */
        UINT64_C(0x3FF0000000000001), /* +1.0 + ULP */
        UINT64_C(0x7FEFFFFFFFFFFFFF), /* +DBL_MAX */
        UINT64_C(0x7FF0000000000000), /* +Inf */
        UINT64_C(0x7FF0000000000001), /* +sNaN */
    };
    for (size_t i = 1; i < sizeof ORDERED / sizeof *ORDERED; i++) {
        CHECK(brw_fp_key(ORDERED[i - 1]) < brw_fp_key(ORDERED[i]),
              "order violated at %zu", i);
    }
}

/* ---- 2. Round-trip, decode, gather, and all predicates ---- */

static void check_mask_all(const brw_node *nd, const uint64_t *v, size_t n, const brw_cpred *p)
{
    size_t nb = brw_blocks(n), nw = nb * BRW_BLOCK_WORDS;
    uint64_t *got = calloc(nw, 8), *want = calloc(nw, 8), *sel = calloc(nw, 8);
    CHECK(got && want && sel, "oom");
    for (size_t i = 0; i < n; i++) want[i / 64] |= (uint64_t)ref_match(p, v[i]) << (i % 64);

    /* Without sel */
    brw_num_mask(nd, p, 0, nb, NULL, got);
    for (size_t w = 0; w < brw_words(n); w++) {
        CHECK(got[w] == want[w], "mask mismatch word %zu: got 0x%016llx want 0x%016llx",
              w, (unsigned long long)got[w], (unsigned long long)want[w]);
    }
    /* With sparse sel (skip alternating blocks, mask odd bits) */
    for (size_t b = 0; b < nb; b++) {
        if (b % 2 == 1) continue;
        size_t len = brw_block_len(n, b);
        for (size_t i = 0; i < len; i += 3) sel[b * BRW_BLOCK_WORDS + i / 64] |= UINT64_C(1) << (i % 64);
    }
    memset(got, 0xAA, nw * 8);
    brw_num_mask(nd, p, 0, nb, sel, got);
    for (size_t b = 0; b < nb; b++) {
        size_t len = brw_block_len(n, b);
        for (size_t w = 0; w < brw_words(len); w++) {
            size_t idx = b * BRW_BLOCK_WORDS + w;
            if (b % 2 == 1) {
                CHECK(got[idx] == 0, "skipped block %zu word %zu not zero", b, w);
            } else {
                CHECK((got[idx] & sel[idx]) == (want[idx] & sel[idx]),
                      "sel mask mismatch block %zu word %zu", b, w);
            }
        }
    }
    free(got);
    free(want);
    free(sel);
}

static void check_node_predicates(const brw_node *nd, const uint64_t *v, size_t n)
{
    static const int OPS[] = { BRW_OP_GT, BRW_OP_GE, BRW_OP_LT, BRW_OP_LE, BRW_OP_EQ, BRW_OP_NE };
    static const uint64_t CONSTS[] = {
        UINT64_C(0x0000000000000000), /* +0.0 */
        UINT64_C(0x8000000000000000), /* -0.0 */
        UINT64_C(0x7FF0000000000000), /* +Inf */
        UINT64_C(0xFFF0000000000000), /* -Inf */
        UINT64_C(0x3FF0000000000000), /* 1.0 */
        UINT64_C(0x3FF0000000000001), /* 1.0 + ULP */
        UINT64_C(0x3FF0000100000000), /* 1.0 s1 tie */
        UINT64_C(0xBFF0000000000000), /* -1.0 */
        UINT64_C(0x0000000000000001), /* +min subnormal */
        UINT64_C(0x8000000000000001), /* -min subnormal */
        UINT64_C(0x7FEFFFFFFFFFFFFF), /* DBL_MAX */
        UINT64_C(0xFFEFFFFFFFFFFFFF), /* -DBL_MAX */
    };
    const size_t nc = sizeof CONSTS / sizeof *CONSTS;

    for (size_t i = 0; i < sizeof OPS / sizeof *OPS; i++) {
        for (size_t j = 0; j < nc; j++) {
            for (int inv = 0; inv < 2; inv++) {
                brw_cpred p = {
                    .dom = BRW_DOM_F64, .kind = BRW_P_CMP, .invert = (uint8_t)inv,
                    .op1 = (uint8_t)OPS[i], .c1 = brw_bits_f64(CONSTS[j]),
                };
                check_mask_all(nd, v, n, &p);
            }
        }
    }
    /* BETWEEN including same-bucket, cross-zero, and boundary ties */
    static const uint64_t PAIRS[][2] = {
        { UINT64_C(0x8000000000000000), UINT64_C(0x0000000000000000) }, /* [-0.0, +0.0] */
        { UINT64_C(0x0000000000000000), UINT64_C(0x8000000000000000) }, /* [+0.0, -0.0] */
        { UINT64_C(0x3FF0000000000000), UINT64_C(0x3FF0000000000001) }, /* same s0 & s1 */
        { UINT64_C(0x3FF0000000000000), UINT64_C(0x3FF0000100000000) }, /* same s0, diff s1 */
        { UINT64_C(0x3FF0000000000001), UINT64_C(0x3FF0FFFF00000000) }, /* same s0 wide */
        { UINT64_C(0xBFF0000000000000), UINT64_C(0x3FF0000000000000) }, /* [-1.0, 1.0] */
        { UINT64_C(0xFFF0000000000000), UINT64_C(0x7FF0000000000000) }, /* [-Inf, +Inf] */
    };
    for (size_t i = 0; i < sizeof PAIRS / sizeof *PAIRS; i++) {
        for (int inv = 0; inv < 2; inv++) {
            brw_cpred p = {
                .dom = BRW_DOM_F64, .kind = BRW_P_CMP2, .invert = (uint8_t)inv,
                .op1 = BRW_OP_GE, .c1 = brw_bits_f64(PAIRS[i][0]),
                .op2 = BRW_OP_LE, .c2 = brw_bits_f64(PAIRS[i][1]),
            };
            check_mask_all(nd, v, n, &p);
        }
    }
    /* IN sets (small and > 64 entries to hit heap allocation path) */
    uint64_t set1[] = { brw_f64_bits(0.0), brw_f64_bits(1.0), UINT64_C(0x3FF0000000000001), UINT64_C(0x7FF0000000000000), UINT64_C(0xFFF0000000000000) };
    for (int inv = 0; inv < 2; inv++) {
        brw_cpred p = { .dom = BRW_DOM_F64, .kind = BRW_P_SET, .invert = (uint8_t)inv, .nset = 5, .set = set1 };
        check_mask_all(nd, v, n, &p);
    }
    uint64_t set2[80];
    for (size_t i = 0; i < 80; i++) set2[i] = i < NSPECIAL ? SPECIAL[i] : brw_f64_bits((double)i * 0.5 - 10.0);
    for (int inv = 0; inv < 2; inv++) {
        brw_cpred p = { .dom = BRW_DOM_F64, .kind = BRW_P_SET, .invert = (uint8_t)inv, .nset = 80, .set = set2 };
        check_mask_all(nd, v, n, &p);
    }
}

static void check_node_roundtrip(const brw_node *nd, const uint64_t *v, size_t n)
{
    size_t nb = brw_blocks(n);
    uint64_t *dec = malloc(n * 8);
    CHECK(dec, "oom");
    brw_num_decode(nd, 0, nb, dec);
    for (size_t i = 0; i < n; i++) {
        CHECK(dec[i] == v[i], "decode[%zu]: got 0x%016llx want 0x%016llx",
              i, (unsigned long long)dec[i], (unsigned long long)v[i]);
    }
    /* Gather rising subset */
    size_t m = 0;
    uint32_t *idx = malloc(n * 4);
    uint64_t *gat = malloc(n * 8);
    CHECK(idx && gat, "oom");
    for (size_t i = 0; i < n; i += (i % 7 == 0 ? 1 : 5)) idx[m++] = (uint32_t)i;
    brw_num_gather(nd, idx, m, gat);
    for (size_t i = 0; i < m; i++) {
        CHECK(gat[i] == v[idx[i]], "gather[%zu] row %u mismatch", i, idx[i]);
    }
    /* brw_num_ends conservative bounds */
    for (size_t b = 0; b < nb; b++) {
        uint64_t end[4];
        int ne = brw_num_ends(nd, b, end);
        CHECK(ne >= 1 && ne <= 3, "brw_num_ends returned %d", ne);
        double lo = INFINITY, hi = -INFINITY;
        bool has_nan = false;
        for (int i = 0; i < ne; i++) {
            double e = brw_bits_f64(end[i]);
            if (isnan(e)) has_nan = true;
            else { if (e < lo) lo = e; if (e > hi) hi = e; }
        }
        size_t len = brw_block_len(n, b), row0 = b * BRW_BLOCK;
        for (size_t i = 0; i < len; i++) {
            double x = brw_bits_f64(v[row0 + i]);
            if (isnan(x)) CHECK(has_nan, "block %zu has NaN but brw_num_ends omitted NaN", b);
            else CHECK(x >= lo && x <= hi, "block %zu row %zu value %g outside [%g, %g]", b, i, x, lo, hi);
        }
    }
    free(dec);
    free(idx);
    free(gat);
}

static void test_nodes_and_ties(void)
{
    static const size_t N = 3075; /* crosses block boundaries + short tail block */
    uint64_t *v = malloc(N * 8);
    CHECK(v, "oom");
    brw_buf buf = { 0 };
    brw_arena a = { NULL };

    /* Case A: all special values + varied floats (sparse ties + NaNs + -0.0) */
    snprintf(context, sizeof context, "special+varied");
    for (size_t i = 0; i < N; i++) {
        if (i < NSPECIAL) v[i] = SPECIAL[i];
        else if (i % 13 == 0) v[i] = SPECIAL[i % NSPECIAL];
        else v[i] = brw_f64_bits((double)(int64_t)(rnd() % 1000000) / 1000.0 - 500.0);
    }
    encode_fp_split(v, N, 2, true, &buf);
    CHECK(brw_node_version(buf.p) == 4, "expected version 4, got %u", brw_node_version(buf.p));
    brw_node *nd = brw_node_open(buf.p, buf.len, &a);
    CHECK(nd && nd->enc == BRW_ENC_FP_SPLIT, "open failed: %s", brw_last_error());
    CHECK(nd->flags & BRW_FP_SPLIT_HAS_NAN, "HAS_NAN should be set");
    char desc[128];
    brw_node_describe(nd, desc, sizeof desc);
    CHECK(strncmp(desc, "fp_split(", 9) == 0, "unexpected describe: %s", desc);
    check_node_roundtrip(nd, v, N);
    check_node_predicates(nd, v, N);
    brw_arena_free(&a);

    /* Case B: high-tie block fallback (all rows share top 16 bits of 1.0, differing in s1/s2) */
    snprintf(context, sizeof context, "high-tie");
    for (size_t i = 0; i < N; i++) {
        uint64_t b = UINT64_C(0x3FF0000000000000);
        if (i % 3 == 0) b |= (uint64_t)(i & 1);
        else if (i % 3 == 1) b |= (uint64_t)((i % 5) << 32) | (i & 3);
        else b |= (rnd() & UINT64_C(0x0000FFFFFFFFFFFF));
        v[i] = b;
    }
    encode_fp_split(v, N, 2, true, &buf);
    nd = brw_node_open(buf.p, buf.len, &a);
    CHECK(nd && nd->enc == BRW_ENC_FP_SPLIT, "open failed: %s", brw_last_error());
    CHECK(!(nd->flags & BRW_FP_SPLIT_HAS_NAN), "HAS_NAN should be clear");
    check_node_roundtrip(nd, v, N);
    check_node_predicates(nd, v, N);
    brw_arena_free(&a);

    /* Case C: forged HAS_NAN = 0 while NaNs sit in 0x000f and 0xfff0 buckets */
    snprintf(context, sizeof context, "forged-has-nan");
    for (size_t i = 0; i < N; i++) v[i] = SPECIAL[i % NSPECIAL];
    encode_fp_split(v, N, 2, true, &buf);
    uint16_t zero_flags = 0;
    memcpy(buf.p + offsetof(brw_node_hdr, flags), &zero_flags, 2);
    nd = brw_node_open(buf.p, buf.len, &a);
    CHECK(nd && nd->enc == BRW_ENC_FP_SPLIT, "advisory HAS_NAN=0 must still open: %s", brw_last_error());
    check_node_roundtrip(nd, v, N);
    check_node_predicates(nd, v, N);
    brw_arena_free(&a);

    /* Case D: all-NaN block for brw_num_ends */
    snprintf(context, sizeof context, "all-nan");
    for (size_t i = 0; i < 64; i++) v[i] = (i & 1) ? UINT64_C(0xFFF8000000000001) : UINT64_C(0x7FF8000000000001);
    encode_fp_split(v, 64, 0, true, &buf);
    nd = brw_node_open(buf.p, buf.len, &a);
    CHECK(nd && nd->enc == BRW_ENC_FP_SPLIT, "open failed: %s", brw_last_error());
    check_node_roundtrip(nd, v, 64);
    check_node_predicates(nd, v, 64);
    brw_arena_free(&a);

    free(v);
    brw_buf_free(&buf);
}

/* ---- 3. Encoder selection & nested brw_node_version ---- */

static void test_encoder_and_version(void)
{
    size_t n = 4096;
    uint64_t *v = malloc(n * 8);
    CHECK(v, "oom");
    brw_buf buf = { 0 };

    /* Clustered floats: all share top 16 bits -> must NOT pick FP_SPLIT automatically */
    snprintf(context, sizeof context, "clustered-guard");
    for (size_t i = 0; i < n; i++) v[i] = brw_f64_bits(1000.0 + (double)(rnd() % 10000) * 1e-8);
    brw_enc_opts o = { .depth = 2, .disable = 0 };
    buf.len = 0;
    CHECK(brw_enc_num(BRW_CLS_F64, v, n, &o, &buf) == 0, "%s", brw_last_error());
    CHECK(buf.p[0] != BRW_ENC_FP_SPLIT, "clustered floats should reject FP_SPLIT automatically");

    /* Disable excludes FP_SPLIT */
    snprintf(context, sizeof context, "disable");
    for (size_t i = 0; i < n; i++) v[i] = brw_f64_bits((double)(int64_t)(rnd() % 1000) / 7.0 - 70.0 + (double)(rnd() % 1000) * 1e-9);
    o.disable = 1u << BRW_ENC_FP_SPLIT;
    buf.len = 0;
    CHECK(brw_enc_num(BRW_CLS_F64, v, n, &o, &buf) == 0, "%s", brw_last_error());
    CHECK(buf.p[0] != BRW_ENC_FP_SPLIT, "disable must exclude FP_SPLIT");

    /* Build synthetic DICT/RLE/SPARSE nodes whose kid[1] is FP_SPLIT and verify brw_node_version == 4 */
    brw_buf fp = { 0 };
    uint64_t dv[8];
    for (size_t i = 0; i < 8; i++) dv[i] = brw_f64_bits((double)(i + 1) * 1.1);
    encode_fp_split(dv, 8, 0, true, &fp);
    CHECK(brw_node_version(fp.p) == 4, "fp root version");

    for (int outer = BRW_ENC_DICT; outer <= BRW_ENC_SPARSE; outer++) {
        snprintf(context, sizeof context, "version-nested-%d", outer);
        buf.len = 0;
        size_t at = brw_node_begin(&buf, outer, BRW_CLS_F64, 0, 8);
        uint64_t head[2] = { 8, 0 };
        brw_buf_put(&buf, head, outer == BRW_ENC_SPARSE ? 16 : 8);
        uint64_t k0[8];
        for (size_t i = 0; i < 8; i++) k0[i] = outer == BRW_ENC_RLE ? i + 1 : i;
        brw_enc_opts ko = { .depth = 0, .disable = 0x7FFFFFFFu & ~(1u << BRW_ENC_RAW) };
        CHECK(brw_enc_num(BRW_CLS_I64, k0, 8, &ko, &buf) == 0, "%s", brw_last_error());
        brw_buf_put(&buf, fp.p, fp.len);
        brw_node_end(&buf, at);
        CHECK(brw_node_version(buf.p) == 4, "nested outer %d version %u != 4", outer, brw_node_version(buf.p));
    }

    free(v);
    brw_buf_free(&buf);
    brw_buf_free(&fp);
}

/* ---- 4. Malformed/corrupt node rejection ---- */

static void test_corrupt_rejection(void)
{
    uint64_t v[16];
    for (size_t i = 0; i < 16; i++) v[i] = brw_f64_bits((double)i * 1.3 - 5.0);
    brw_buf good = { 0 };
    encode_fp_split(v, 16, 0, true, &good);
    brw_arena a = { NULL };

    /* Helper: copy good buffer, mutate, expect brw_node_open == NULL */
    brw_buf bad = { 0 };

    /* 1. wrong class */
    snprintf(context, sizeof context, "corrupt-cls");
    bad.len = 0; brw_buf_put(&bad, good.p, good.len);
    bad.p[offsetof(brw_node_hdr, cls)] = BRW_CLS_I64;
    CHECK(!brw_node_open(bad.p, bad.len, &a), "wrong cls accepted");

    /* 2. unknown flags */
    snprintf(context, sizeof context, "corrupt-flags");
    bad.len = 0; brw_buf_put(&bad, good.p, good.len);
    uint16_t fl = 2;
    memcpy(bad.p + offsetof(brw_node_hdr, flags), &fl, 2);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "unknown flags accepted");

    /* 3. truncated Stream 2 */
    snprintf(context, sizeof context, "corrupt-trunc-s2");
    bad.len = 0; brw_buf_put(&bad, good.p, good.len - 8);
    uint64_t bytes = bad.len;
    memcpy(bad.p + offsetof(brw_node_hdr, bytes), &bytes, 8);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "truncated s2 accepted");

    /* 3b. truncated Stream 1 (cut into s1) */
    snprintf(context, sizeof context, "corrupt-trunc-s1");
    bad.len = 0; brw_buf_put(&bad, good.p, good.len - 16 * 4 - 8);
    bytes = bad.len;
    memcpy(bad.p + offsetof(brw_node_hdr, bytes), &bytes, 8);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "truncated s1 accepted");

    /* 3c. truncated Stream 0 (cut inside kid[0]) */
    snprintf(context, sizeof context, "corrupt-trunc-s0");
    bad.len = 0; brw_buf_put(&bad, good.p, sizeof(brw_node_hdr) + 8);
    bytes = bad.len;
    memcpy(bad.p + offsetof(brw_node_hdr, bytes), &bytes, 8);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "truncated s0 accepted");

    /* 4. trailing bytes */
    snprintf(context, sizeof context, "corrupt-trailing");
    bad.len = 0; brw_buf_put(&bad, good.p, good.len);
    uint64_t z = 0;
    brw_buf_put(&bad, &z, 8);
    bytes = bad.len;
    memcpy(bad.p + offsetof(brw_node_hdr, bytes), &bytes, 8);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "trailing bytes accepted");

    /* 5. kid[0] value >= 65536 */
    snprintf(context, sizeof context, "corrupt-kid-range");
    bad.len = 0;
    size_t at = brw_node_begin(&bad, BRW_ENC_FP_SPLIT, BRW_CLS_F64, 0, 16);
    uint64_t k0[16];
    for (size_t i = 0; i < 16; i++) k0[i] = i == 7 ? 65536 : 1000;
    brw_enc_opts ko = { .depth = 0, .disable = 0x7FFFFFFFu & ~(1u << BRW_ENC_RAW) };
    CHECK(brw_enc_num(BRW_CLS_I64, k0, 16, &ko, &bad) == 0, "kid0");
    uint8_t zeros[16 * 6] = { 0 };
    brw_buf_put(&bad, zeros, sizeof zeros);
    brw_node_end(&bad, at);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "kid0 value >= 65536 accepted");

    /* 6. kid[0] wrong class */
    snprintf(context, sizeof context, "corrupt-kid-cls");
    bad.len = 0; brw_buf_put(&bad, good.p, good.len);
    bad.p[sizeof(brw_node_hdr) + offsetof(brw_node_hdr, cls)] = BRW_CLS_F64;
    CHECK(!brw_node_open(bad.p, bad.len, &a), "kid0 wrong cls accepted");

    /* 7. kid[0] wrong length */
    snprintf(context, sizeof context, "corrupt-kid-len");
    bad.len = 0;
    at = brw_node_begin(&bad, BRW_ENC_FP_SPLIT, BRW_CLS_F64, 0, 16);
    CHECK(brw_enc_num(BRW_CLS_I64, k0, 15, &ko, &bad) == 0, "kid0");
    brw_buf_put(&bad, zeros, sizeof zeros);
    brw_node_end(&bad, at);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "kid0 wrong len accepted");

    /* 8. kid[0] SCALE encoding rejected */
    snprintf(context, sizeof context, "corrupt-kid-scale");
    bad.len = 0;
    at = brw_node_begin(&bad, BRW_ENC_FP_SPLIT, BRW_CLS_F64, 0, 16);
    uint64_t sc[16];
    for (size_t i = 0; i < 16; i++) sc[i] = 100 + i * 10;
    brw_enc_opts so = { .depth = 0, .disable = (0x7FFFFFFFu & ~(1u << BRW_ENC_SCALE)) | BRW_FORCE };
    CHECK(brw_enc_num(BRW_CLS_I64, sc, 16, &so, &bad) == 0, "scale kid0");
    CHECK(bad.p[sizeof(brw_node_hdr)] == BRW_ENC_SCALE, "expected scale kid0");
    brw_buf_put(&bad, zeros, sizeof zeros);
    brw_node_end(&bad, at);
    CHECK(!brw_node_open(bad.p, bad.len, &a), "SCALE kid0 accepted");

    brw_arena_free(&a);
    brw_buf_free(&good);
    brw_buf_free(&bad);
}

/* ---- 5. File integration: writer, verify, append, top, multi-thread ---- */

static void test_file_integration(void)
{
    char path[256];
    snprintf(path, sizeof path, "/tmp/brw_test_fp_split_%ld.brw", (long)getpid());
    unlink(path);

    const size_t n = 4096;
    uint64_t *vals = malloc(n * 8);
    uint8_t *valid = malloc((n + 7) / 8);
    CHECK(vals && valid, "oom");
    memset(valid, 0xFF, (n + 7) / 8);
    for (size_t i = 0; i < n; i++) {
        if (i < NSPECIAL) vals[i] = SPECIAL[i];
        else if (i % 19 == 0) valid[i / 8] &= (uint8_t)~(1u << (i % 8));
        else vals[i] = brw_f64_bits((double)(int64_t)(rnd() % 500000) / 1000.0 - 250.0);
    }

    struct ArrowSchema col_s = { .format = "g", .name = "x", .flags = ARROW_FLAG_NULLABLE };
    struct ArrowSchema *children_s[] = { &col_s };
    struct ArrowSchema schema = { .format = "+s", .n_children = 1, .children = children_s };

    const void *col_bufs[] = { valid, vals };
    struct ArrowArray col_a = { .length = (int64_t)n, .null_count = -1, .n_buffers = 2, .buffers = col_bufs };
    struct ArrowArray *children_a[] = { &col_a };
    struct ArrowArray batch = { .length = (int64_t)n, .n_children = 1, .children = children_a };

    /* brw_writer_open strips BRW_FORCE, so disable DECIMAL only and let FP_SPLIT beat RAW naturally. */
    brw_write_opts opts = { .rg_rows = 2048, .max_depth = 2, .disable = 1u << BRW_ENC_DECIMAL, .nthreads = 2 };
    snprintf(context, sizeof context, "file-write");
    brw_writer *w = NULL;
    CHECK(brw_writer_open(&w, path, &schema, &opts) == 0, "%s", brw_last_error());
    col_a.length = 2048;
    batch.length = 2048;
    CHECK(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
    const void *col_bufs2[] = { valid + 256, vals + 2048 };
    col_a.buffers = col_bufs2;
    CHECK(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
    CHECK(brw_writer_close(w) == 0, "%s", brw_last_error());

    /* Check version byte == 4 */
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL, "fopen");
    uint32_t hdr[2] = { 0 };
    CHECK(fread(hdr, 4, 2, fp) == 2 && hdr[1] == 4, "expected version 4, got %u", hdr[1]);
    fclose(fp);

    /* Verify + describe + version */
    snprintf(context, sizeof context, "file-verify");
    brw_file *f = brw_open(path, 0);
    CHECK(f != NULL, "%s", brw_last_error());
    CHECK(brw_verify(f) == 0, "%s", brw_last_error());
    char desc[128];
    CHECK(brw_describe(f, 0, 0, desc, sizeof desc) > 0, "%s", brw_last_error());
    CHECK(strncmp(desc, "fp_split(", 9) == 0, "expected fp_split, got %s", desc);

    /* brw_top asc & desc, nulls first & last, multi-thread */
    snprintf(context, sizeof context, "file-top");
    int64_t rows[32];
    brw_order asc = { .col = 0, .flags = 0 };
    CHECK(brw_top(f, NULL, 0, &asc, 1, 20, 4, rows) == 20, "%s", brw_last_error());
    for (int i = 1; i < 20; i++) {
        CHECK(brw_x_order(vals[rows[i - 1]] == UINT64_C(1) << 63 ? 0 : vals[rows[i - 1]])
              <= brw_x_order(vals[rows[i]] == UINT64_C(1) << 63 ? 0 : vals[rows[i]]),
              "top asc order violated at %d", i);
    }
    brw_order desc_nf = { .col = 0, .flags = BRW_ORDER_DESC | BRW_ORDER_NULLS_FIRST };
    CHECK(brw_top(f, NULL, 0, &desc_nf, 1, 20, 4, rows) == 20, "%s", brw_last_error());
    for (int i = 0; i < 20; i++) {
        CHECK(!(valid[rows[i] / 8] & (1u << (rows[i] % 8))), "expected null first at %d", i);
    }
    brw_close(f);

    /* Append one more row group */
    snprintf(context, sizeof context, "file-append");
    struct ArrowArray tail = { 0 };
    struct ArrowSchema tail_schema = { 0 };
    CHECK(brw_writer_append(&w, path, &schema, &opts, &tail, &tail_schema) == 0, "%s", brw_last_error());
    CHECK(tail.length == 0, "expected empty tail");
    if (tail.release) tail.release(&tail);
    if (tail_schema.release) tail_schema.release(&tail_schema);
    CHECK(brw_writer_write(w, &batch) == 0, "%s", brw_last_error());
    CHECK(brw_writer_close(w) == 0, "%s", brw_last_error());

    f = brw_open(path, 0);
    CHECK(f && brw_num_rows(f) == n + 2048 && brw_verify(f) == 0, "append verify failed");
    brw_close(f);

    unlink(path);
    free(vals);
    free(valid);
}

int main(void)
{
    test_bijection();
    test_nodes_and_ties();
    test_encoder_and_version();
    test_corrupt_rejection();
    test_file_integration();
    printf("ok test_fp_split (%d checks)\n", checks);
    return 0;
}
