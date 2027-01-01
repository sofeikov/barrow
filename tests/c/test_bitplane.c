/* Standalone unit and fuzz tests for the vertical bit-plane kernel (_bitplane.h/.c). */
#include "kernels/_bitmask.h"
#include "kernels/_bitplane.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t g_seed = 0x517cc1b727220a95ULL;
static uint64_t rnd(void)
{
    uint64_t x = g_seed += UINT64_C(0x9E3779B97F4A7C15);
    x = (x ^ (x >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94D049BB133111EB);
    return x ^ (x >> 31);
}

static size_t g_checks = 0;
#define CHECK(ok, ...) do { \
    g_checks++; \
    if (!(ok)) { printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); exit(1); } \
} while (0)

typedef struct {
    vp_col col;
    int64_t *mins, *maxs;
    uint8_t *widths, *tags, *payload;
    uint64_t *tag_offs, *offs;
} owned_vp;

static void vp_free(owned_vp *o)
{
    free(o->mins); free(o->maxs); free(o->widths);
    free(o->tags); free(o->tag_offs); free(o->offs); free(o->payload);
    memset(o, 0, sizeof *o);
}

static owned_vp vp_build(const int64_t *x, size_t n, bool use_tags)
{
    size_t nb = vp_blocks(n);
    owned_vp o = { 0 };
    o.mins = malloc(nb * 8);
    o.maxs = malloc(nb * 8);
    o.widths = malloc(nb);
    o.tag_offs = malloc((nb + 1) * 8);
    o.offs = malloc((nb + 1) * 8);
    o.tags = malloc(nb * 16 + 1);
    vp_header h = { .mins = o.mins, .maxs = o.maxs, .widths = o.widths, .tag_offsets = o.tag_offs, .offsets = o.offs };
    size_t tbytes = 0;
    int has_const = 0;
    vp_plan(x, n, &h, o.tags, &tbytes, &has_const);
    if (!use_tags || !has_const) {
        free(o.tags);
        free(o.tag_offs);
        o.tags = NULL;
        o.tag_offs = NULL;
        o.offs[0] = 0;
        for (size_t b = 0; b < nb; b++) {
            o.offs[b + 1] = o.offs[b] + (size_t)o.widths[b] * vp_words(vp_block_len(n, b)) * 8;
        }
    }
    o.payload = malloc(o.offs[nb] ? o.offs[nb] : 1);
    o.col = (vp_col){
        .n = n, .payload = o.payload, .mins = o.mins, .maxs = o.maxs,
        .widths = o.widths, .tags = o.tags, .tag_offsets = o.tag_offs, .offsets = o.offs
    };
    vp_pack(x, &o.col, o.payload);
    return o;
}

/* Build a single-block column with manually injected VP_PLANE_ONE tags for testing untrusted files. */
static owned_vp vp_build_with_ones(size_t n, unsigned w, int64_t base, uint64_t one_bits, int64_t *ref_out)
{
    size_t nw = vp_words(n);
    owned_vp o = { 0 };
    o.mins = malloc(8); o.maxs = malloc(8); o.widths = malloc(1);
    o.tag_offs = malloc(16); o.offs = malloc(16);
    o.tags = calloc(1, vp_tag_bytes_for_width(w) + 1);
    o.mins[0] = base;
    o.widths[0] = (uint8_t)w;
    o.tag_offs[0] = 0; o.tag_offs[1] = vp_tag_bytes_for_width(w);
    uint64_t *tmp = malloc(n * 8);
    int64_t mx = base;
    for (size_t i = 0; i < n; i++) {
        uint64_t r = (rnd() & vp_mask(w)) | (one_bits & vp_mask(w));
        tmp[i] = (uint64_t)base + r;
        ref_out[i] = (int64_t)tmp[i];
        if (i == 0 || ref_out[i] > mx) mx = ref_out[i];
    }
    o.maxs[0] = mx;
    size_t raw = 0;
    for (unsigned p = 0; p < w; p++) {
        unsigned bit = w - 1u - p;
        uint8_t tag = ((one_bits >> bit) & 1u) ? VP_PLANE_ONE : VP_PLANE_RAW;
        if (tag == VP_PLANE_RAW) raw++;
        o.tags[p >> 2] |= (uint8_t)(tag << ((p & 3u) << 1));
    }
    o.offs[0] = 0; o.offs[1] = raw * nw * 8;
    o.payload = malloc(o.offs[1] ? o.offs[1] : 1);
    o.col = (vp_col){
        .n = n, .payload = o.payload, .mins = o.mins, .maxs = o.maxs,
        .widths = o.widths, .tags = o.tags, .tag_offsets = o.tag_offs, .offsets = o.offs
    };
    vp_pack(ref_out, &o.col, o.payload);
    free(tmp);
    return o;
}

static void fill_width(int64_t *x, size_t n, unsigned w, int64_t base, int sparse_bits)
{
    uint64_t mask = vp_mask(w);
    if (sparse_bits) mask &= 0x5555555555555555ULL | ((uint64_t)1 << (w ? w - 1 : 0));
    for (size_t i = 0; i < n; i++) {
        uint64_t r = w == 0 ? 0 : (rnd() & mask);
        if (i % VP_BLOCK_SIZE == 0) r = 0;
        x[i] = (int64_t)((uint64_t)base + r);
    }
}

static void make_mask(uint64_t *m, size_t n, int mode)
{
    size_t nw = vp_words(n);
    if (mode == 0) { memset(m, 0, nw * 8); return; }
    if (mode == 1) {
        for (size_t i = 0; i < nw; i++) m[i] = i + 1 < nw ? ~UINT64_C(0) : vp_tail_mask(n);
        return;
    }
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = mode == 2 ? (rnd() & rnd()) : rnd();
        if (i + 1 == nw) w &= vp_tail_mask(n);
        m[i] = w;
    }
}

static int cmp_op_ref(int op, int64_t a, int64_t b)
{
    switch (op) {
    case BM_CMP_GT: return a > b;
    case BM_CMP_GE: return a >= b;
    case BM_CMP_LT: return a < b;
    case BM_CMP_LE: return a <= b;
    case BM_CMP_EQ: return a == b;
    default:        return a != b;
    }
}

static void test_roundtrip_and_ops(size_t n, unsigned w, int64_t base, int sparse, bool use_tags)
{
    int64_t *x = malloc(n * 8);
    fill_width(x, n, w, base, sparse);
    owned_vp ov = vp_build(x, n, use_tags);
    size_t nb = vp_blocks(n);

    /* Decode full blocks */
    uint64_t dec[VP_BLOCK_SIZE];
    for (size_t b = 0; b < nb; b++) {
        size_t cnt = vp_block_len(n, b);
        vp_decode_block(&ov.col, b, dec);
        for (size_t i = 0; i < cnt; i++)
            CHECK((int64_t)dec[i] == x[b * VP_BLOCK_SIZE + i], "decode n=%zu w=%u b=%zu i=%zu", n, w, b, i);
    }

    /* Gather (sparse and dense) */
    uint32_t idx[300];
    uint64_t got[300];
    size_t m = n < 300 ? n : 300;
    for (size_t i = 0; i < m; i++) idx[i] = (uint32_t)(i * n / m);
    vp_gather(&ov.col, idx, m, got);
    for (size_t i = 0; i < m; i++)
        CHECK((int64_t)got[i] == x[idx[i]], "gather n=%zu w=%u i=%zu", n, w, i);

    /* Filtered & nullable SUM */
    size_t total_words = nb * VP_BLOCK_WORDS;
    uint64_t *sel = calloc(total_words, 8), *val = calloc(total_words, 8);
    for (int smode = 0; smode < 4; smode++) {
        const uint64_t *sp = NULL, *vp = NULL;
        if (smode > 0) {
            for (size_t b = 0; b < nb; b++) make_mask(sel + b * VP_BLOCK_WORDS, vp_block_len(n, b), smode - 1);
            sp = sel;
        }
        if (smode == 2 || smode == 3) {
            for (size_t b = 0; b < nb; b++) make_mask(val + b * VP_BLOCK_WORDS, vp_block_len(n, b), 2);
            vp = val;
        }
        __int128 want = 0;
        uint64_t want_cnt = 0;
        for (size_t b = 0; b < nb; b++) {
            size_t cnt = vp_block_len(n, b);
            for (size_t i = 0; i < cnt; i++) {
                bool s = !sp || ((sp[b * VP_BLOCK_WORDS + (i >> 6)] >> (i & 63)) & 1);
                bool v = !vp || ((vp[b * VP_BLOCK_WORDS + (i >> 6)] >> (i & 63)) & 1);
                if (s && v) { want += x[b * VP_BLOCK_SIZE + i]; want_cnt++; }
            }
        }
        uint64_t got_cnt = 0;
        __int128 got_sum = vp_sum_masked(&ov.col, 0, nb, sp, vp, &got_cnt);
        CHECK(got_sum == want && got_cnt == want_cnt, "sum n=%zu w=%u smode=%d", n, w, smode);
    }

    /* Range comparisons, count_le, min_gt, top-k */
    for (size_t b = 0; b < nb; b++) {
        size_t cnt = vp_block_len(n, b), nw = vp_words(cnt);
        const int64_t *bx = x + b * VP_BLOCK_SIZE;
        int64_t mn = ov.mins[b], mx = ov.maxs[b];
        int64_t probes[6][2] = {
            { mn, mx },
            { mn, mn },
            { mx, mx },
            { bx[0], bx[cnt - 1] },
            { (int64_t)((uint64_t)mn + ((uint64_t)mx - (uint64_t)mn) / 3),
              (int64_t)((uint64_t)mn + ((uint64_t)mx - (uint64_t)mn) * 2 / 3) },
            { INT64_MIN, INT64_MAX },
        };
        uint64_t out[VP_BLOCK_WORDS], cm[VP_BLOCK_WORDS];
        for (int t = 0; t < 6; t++) {
            int64_t lo = probes[t][0], hi = probes[t][1];
            if (lo > hi) { int64_t z = lo; lo = hi; hi = z; }
            vp_range_block(&ov.col, b, lo, hi, out);
            for (size_t i = 0; i < cnt; i++) {
                bool want = bx[i] >= lo && bx[i] <= hi;
                bool g = ((out[i >> 6] >> (i & 63)) & 1u) != 0;
                CHECK(g == want, "range n=%zu w=%u b=%zu t=%d i=%zu", n, w, b, t, i);
            }
            CHECK((out[nw - 1] & ~vp_tail_mask(cnt)) == 0, "range tail dirty");
        }
        make_mask(cm, cnt, 3);
        int64_t thr = bx[cnt / 2];
        uint64_t le_out[VP_BLOCK_WORDS];
        size_t cle = vp_count_le_block(&ov.col, b, thr, INT64_MIN, INT64_MAX, cm, le_out);
        size_t want_le = 0;
        for (size_t i = 0; i < cnt; i++) {
            bool in = ((cm[i >> 6] >> (i & 63)) & 1u) != 0;
            bool le = in && bx[i] <= thr;
            want_le += le;
            CHECK((((le_out[i >> 6] >> (i & 63)) & 1u) != 0) == le, "count_le mask");
        }
        CHECK(cle == want_le, "count_le n=%zu w=%u", n, w);

        int64_t got_min_gt = 0, want_min_gt = 0;
        int found_w = 0;
        for (size_t i = 0; i < cnt; i++) {
            if (!((cm[i >> 6] >> (i & 63)) & 1u)) continue;
            if (bx[i] > thr && (!found_w || bx[i] < want_min_gt)) { want_min_gt = bx[i]; found_w = 1; }
        }
        int found_g = vp_min_gt_block(&ov.col, b, thr, cm, &got_min_gt);
        CHECK(found_g == found_w && (!found_w || got_min_gt == want_min_gt), "min_gt n=%zu w=%u", n, w);

        /* Radix TOP-K */
        size_t ks[4] = { 1, cnt / 4 + 1, cnt / 2 + 1, cnt };
        for (int ki = 0; ki < 4; ki++) {
            for (int desc = 0; desc < 2; desc++) {
                for (int ties = 0; ties < 2; ties++) {
                    size_t k = ks[ki];
                    const uint64_t *sp = ki % 2 ? cm : NULL;
                    uint64_t win[VP_BLOCK_WORDS];
                    int64_t kth = 0;
                    size_t nw_got = vp_select_topk_block(&ov.col, b, sp, k, desc != 0, ties != 0, win, &kth);
                    size_t avail = 0;
                    int64_t vals[VP_BLOCK_SIZE];
                    for (size_t i = 0; i < cnt; i++) {
                        if (sp && !((sp[i >> 6] >> (i & 63)) & 1u)) continue;
                        vals[avail++] = bx[i];
                    }
                    if (avail == 0) { CHECK(nw_got == 0, "topk empty"); continue; }
                    for (size_t i = 0; i < avail; i++)
                        for (size_t j = i + 1; j < avail; j++)
                            if (desc ? vals[j] > vals[i] : vals[j] < vals[i]) { int64_t z = vals[i]; vals[i] = vals[j]; vals[j] = z; }
                    size_t eff = k < avail ? k : avail;
                    int64_t want_kth = vals[eff - 1];
                    CHECK(kth == want_kth, "topk kth n=%zu w=%u desc=%d k=%zu", n, w, desc, k);
                    size_t cnt_win = 0;
                    for (size_t i = 0; i < cnt; i++) {
                        bool chosen = ((win[i >> 6] >> (i & 63)) & 1u) != 0;
                        if (!chosen) continue;
                        CHECK(!sp || ((sp[i >> 6] >> (i & 63)) & 1u), "topk unselected");
                        CHECK(desc ? bx[i] >= want_kth : bx[i] <= want_kth, "topk bad value");
                        cnt_win++;
                    }
                    CHECK(cnt_win == nw_got, "topk count mismatch");
                    if (!ties) CHECK(nw_got == eff, "topk exact count");
                    else {
                        size_t want_ties = 0;
                        for (size_t i = 0; i < cnt; i++) {
                            if (sp && !((sp[i >> 6] >> (i & 63)) & 1u)) continue;
                            if (desc ? bx[i] >= want_kth : bx[i] <= want_kth) want_ties++;
                        }
                        CHECK(nw_got == want_ties, "topk ties count");
                    }
                }
            }
        }
    }

    free(sel);
    free(val);
    vp_free(&ov);
    free(x);
}

static void test_ones_plane(void)
{
    size_t sizes[] = { 1, 63, 64, 65, 1023, 1024 };
    for (size_t si = 0; si < sizeof(sizes) / sizeof(*sizes); si++) {
        size_t n = sizes[si];
        int64_t *x = malloc(n * 8);
        uint64_t one_bits = 0x1234ULL;
        owned_vp ov = vp_build_with_ones(n, 16, -500, one_bits, x);
        uint64_t dec[VP_BLOCK_SIZE];
        vp_decode_block(&ov.col, 0, dec);
        for (size_t i = 0; i < n; i++) CHECK((int64_t)dec[i] == x[i], "ones decode n=%zu i=%zu", n, i);
        uint64_t sel[VP_BLOCK_WORDS];
        make_mask(sel, n, 3);
        uint64_t cnt = 0;
        __int128 got = vp_sum_masked(&ov.col, 0, 1, sel, NULL, &cnt), want = 0;
        uint64_t want_cnt = 0;
        for (size_t i = 0; i < n; i++) if ((sel[i >> 6] >> (i & 63)) & 1u) { want += x[i]; want_cnt++; }
        CHECK(got == want && cnt == want_cnt, "ones sum n=%zu", n);
        uint64_t dcnt = 0;
        __int128 dgot = vp_dot_masked(&ov.col, NULL, 3, 2, &ov.col, NULL, -1, 1, true, 0, 1, sel, &dcnt);
        __int128 dwant = 0;
        for (size_t i = 0; i < n; i++) if ((sel[i >> 6] >> (i & 63)) & 1u) dwant += (__int128)(3 + 2 * x[i]) * (__int128)(-1 + x[i]);
        CHECK(dgot == dwant && dcnt == want_cnt, "ones dot n=%zu", n);
        vp_free(&ov);
        free(x);
    }
}

static void test_dot_products(void)
{
    static const unsigned WS[][2] = { {0, 0}, {0, 5}, {4, 4}, {6, 4}, {8, 8}, {12, 12}, {16, 4}, {20, 20} };
    size_t n = 2500;
    int64_t *a = malloc(n * 8), *b = malloc(n * 8);
    size_t nb = vp_blocks(n);
    uint64_t *sel = calloc(nb * VP_BLOCK_WORDS, 8);
    uint64_t *va = calloc(nb * VP_BLOCK_WORDS, 8);
    uint64_t *vb = calloc(nb * VP_BLOCK_WORDS, 8);
    for (size_t wi = 0; wi < sizeof(WS) / sizeof(*WS); wi++) {
        fill_width(a, n, WS[wi][0], -10, wi % 2);
        fill_width(b, n, WS[wi][1], 5, (wi + 1) % 2);
        owned_vp oa = vp_build(a, n, true);
        owned_vp ob = vp_build(b, n, true);
        for (size_t blk = 0; blk < nb; blk++) {
            size_t cnt = vp_block_len(n, blk);
            make_mask(sel + blk * VP_BLOCK_WORDS, cnt, 3);
            make_mask(va + blk * VP_BLOCK_WORDS, cnt, 2);
            make_mask(vb + blk * VP_BLOCK_WORDS, cnt, 2);
        }
        struct { __int128 ao, am, bo, bm; bool same; } cases[] = {
            { 0, 1, 0, 1, false },
            { 0, 1, 100, -1, false },
            { 7, -3, -5, 2, false },
            { 0, 1, 0, 1, true },
            { 3, 2, 3, 2, true },
        };
        for (size_t ci = 0; ci < sizeof(cases) / sizeof(*cases); ci++) {
            uint64_t gcnt = 0, wcnt = 0;
            const uint64_t *sp = ci % 2 ? sel : NULL;
            const uint64_t *vap = ci == 1 ? va : NULL;
            const uint64_t *vbp = ci == 1 ? vb : NULL;
            __int128 got = vp_dot_masked(&oa.col, vap, cases[ci].ao, cases[ci].am,
                                         cases[ci].same ? &oa.col : &ob.col, cases[ci].same ? vap : vbp,
                                         cases[ci].bo, cases[ci].bm, cases[ci].same, 0, nb, sp, &gcnt);
            __int128 want = 0;
            for (size_t blk = 0; blk < nb; blk++) {
                size_t cnt = vp_block_len(n, blk);
                for (size_t i = 0; i < cnt; i++) {
                    size_t woff = blk * VP_BLOCK_WORDS + (i >> 6);
                    unsigned sh = (unsigned)(i & 63);
                    if (sp && !((sp[woff] >> sh) & 1u)) continue;
                    if (vap && !((vap[woff] >> sh) & 1u)) continue;
                    if (!cases[ci].same && vbp && !((vbp[woff] >> sh) & 1u)) continue;
                    __int128 x = cases[ci].ao + cases[ci].am * (__int128)a[blk * VP_BLOCK_SIZE + i];
                    __int128 y = cases[ci].bo + cases[ci].bm * (__int128)(cases[ci].same ? a : b)[blk * VP_BLOCK_SIZE + i];
                    want += x * y;
                    wcnt++;
                }
            }
            CHECK(got == want && gcnt == wcnt, "dot wi=%zu ci=%zu", wi, ci);
        }
        vp_free(&oa);
        vp_free(&ob);
    }
    free(a); free(b); free(sel); free(va); free(vb);
}

static void test_cmp_cols(void)
{
    static const struct { unsigned wa, wb; int64_t ba, bb; } C[] = {
        { 0, 0, 5, 5 }, { 0, 0, 5, 10 }, { 4, 4, 0, 0 }, { 4, 8, 10, 10 },
        { 6, 4, 100, 95 }, { 4, 6, 95, 100 }, { 8, 16, -200, -300 },
        { 1, 64, 0, INT64_MIN }, { 64, 1, INT64_MIN, 0 }, { 64, 64, INT64_MIN, INT64_MIN },
        { 12, 12, -50, 50 }, { 16, 16, 1000, 1000 },
    };
    size_t n = 1091;
    int64_t *a = malloc(n * 8), *b = malloc(n * 8);
    for (size_t ci = 0; ci < sizeof(C) / sizeof(*C); ci++) {
        fill_width(a, n, C[ci].wa, C[ci].ba, 0);
        fill_width(b, n, C[ci].wb, C[ci].bb, 0);
        owned_vp oa = vp_build(a, n, true);
        owned_vp ob = vp_build(b, n, true);
        for (size_t blk = 0; blk < vp_blocks(n); blk++) {
            size_t cnt = vp_block_len(n, blk), nw = vp_words(cnt);
            uint64_t sel[VP_BLOCK_WORDS], out[VP_BLOCK_WORDS];
            for (int sm = 0; sm < 2; sm++) {
                if (sm) make_mask(sel, cnt, 3);
                for (int op = BM_CMP_GT; op <= BM_CMP_NE; op++) {
                    vp_cmp_col_block(&oa.col, &ob.col, blk, op, sm ? sel : NULL, out);
                    for (size_t i = 0; i < cnt; i++) {
                        bool s = !sm || ((sel[i >> 6] >> (i & 63)) & 1u);
                        bool want = s && cmp_op_ref(op, a[blk * VP_BLOCK_SIZE + i], b[blk * VP_BLOCK_SIZE + i]);
                        bool got = ((out[i >> 6] >> (i & 63)) & 1u) != 0;
                        CHECK(got == want, "cmp ci=%zu blk=%zu sm=%d op=%d i=%zu", ci, blk, sm, op, i);
                    }
                    CHECK((out[nw - 1] & ~vp_tail_mask(cnt)) == 0, "cmp tail dirty");
                }
            }
        }
        vp_free(&oa);
        vp_free(&ob);
    }
    free(a); free(b);
}

int main(void)
{
    static const size_t NS[] = { 1, 2, 7, 63, 64, 65, 255, 256, 1023, 1024, 1025, 3073 };
    static const unsigned WS[] = { 0, 1, 2, 3, 4, 7, 8, 9, 12, 16, 24, 32, 48, 63, 64 };
    for (size_t ni = 0; ni < sizeof(NS) / sizeof(*NS); ni++) {
        for (size_t wi = 0; wi < sizeof(WS) / sizeof(*WS); wi++) {
            int64_t base = WS[wi] == 64 ? INT64_MIN : (wi % 3 == 0 ? 0 : wi % 3 == 1 ? -1000 : 123456789);
            test_roundtrip_and_ops(NS[ni], WS[wi], base, 0, false);
            test_roundtrip_and_ops(NS[ni], WS[wi], base, 1, true);
        }
    }
    test_ones_plane();
    test_dot_products();
    test_cmp_cols();
    printf("bitplane ok: %zu checks\n", g_checks);
    return 0;
}
