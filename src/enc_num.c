/* Choosing the encoding of a numeric node and writing it: a cascade, as in BtrBlocks.
 *
 * One pass gives the bounds, the runs and the share of the most frequent value. Together with a
 * sample of packed blocks this says what each encoding would take, its kids included. The best one
 * is then written for real, and once more in another form if it turns out larger than promised.
 * The kids of a node choose for themselves in the same way, one level less deep. */
#include "num.h"

#include <math.h>

/* Up to this many values every encoding is tried. An estimate says little about so few, because
 * headers and the padding to 256 values weigh as much as the values do. */
#define TRY_ALL 2048
/* Nothing but a CONST takes less than this: a RAW node this small stays RAW. */
#define SMALLEST 80
/* Blocks of a sample. */
#define SAMPLE_PACKED 8
#define SAMPLE_DECIMAL 6
/* Values looked at to guess the most frequent one. */
#define SAMPLE_TOP 64

#define BIT(enc) (1u << (enc))
#define CASCADES (BIT(BRW_ENC_DICT) | BIT(BRW_ENC_RLE) | BIT(BRW_ENC_SPARSE))

/* What is known about the values, and the arrays made of them on the way. */
typedef struct {
    int cls;
    const uint64_t *v;
    size_t n;
    int depth;
    uint32_t disable;
    int64_t min, max;             /* I64 */
    uint64_t factor;              /* I64: divides every value - min; 1 when nothing larger does */
    size_t runs;
    uint64_t top;                 /* a frequent value, and how many rows have another one */
    size_t others;
    size_t distinct;              /* DICT: the values, and the entry of each row */
    uint64_t *dict;
    uint16_t *codes;
    uint64_t *ends, *run_val;     /* RLE */
    uint64_t *pos, *other_val;    /* SPARSE */
    uint64_t *s0;                 /* FP_SPLIT: top 16 bits of brw_fp_key(v[i]) */
    size_t s0_distinct, s0_top_count;
    bool has_nan;
} values;

static inline unsigned bit_length(uint64_t x) { return x ? 64 - (unsigned)__builtin_clzll(x) : 0; }

/* ---- looking at the values ---- */

static void scan(values *s)
{
    const uint64_t *v = s->v;
    int64_t mn = (int64_t)v[0], mx = mn;
    uint64_t changes = 0;
    for (size_t i = 1; i < s->n; i++) {
        int64_t x = (int64_t)v[i];
        mn = x < mn ? x : mn;
        mx = x > mx ? x : mx;
        changes += v[i] != v[i - 1];
    }
    s->min = mn;
    s->max = mx;
    s->runs = changes + 1;
}

/* The greatest common divisor of all differences to the minimum. Values without one show it early. */
static uint64_t find_factor(const values *s)
{
    uint64_t base = (uint64_t)s->min, f = 0;
    for (size_t i = 0; i < s->n && f != 1; i++) {
        uint64_t x = s->v[i] - base;
        if (x == 0 || (f && x % f == 0)) continue;
        while (x) { uint64_t t = f % x; f = x; x = t; }
    }
    return f ? f : 1;
}

/* A value that fills more than half of the rows is all but certain to lead a sample of 64, and
 * SPARSE is of no use for one that does not. */
static void find_top(values *s)
{
    uint64_t sample[SAMPLE_TOP];
    size_t k = brw_min(s->n, SAMPLE_TOP), part = s->n / k, best = 0;
    for (size_t i = 0; i < k; i++) sample[i] = s->v[i * part + i * 37 % part];      /* uneven, against periods */
    for (size_t i = 0; i < k && best < k - i; i++) {
        size_t same = 0;
        for (size_t j = i; j < k; j++) same += sample[j] == sample[i];
        if (same > best) { best = same; s->top = sample[i]; }
    }
    uint64_t others = 0;
    for (size_t i = 0; i < s->n; i++) others += s->v[i] != s->top;
    s->others = others;
}

/* Widest range of integers that is counted by direct access. */
#define DIRECT_SPAN (1u << 18)

/* Distinct integers in a narrow range, in order. 1, 0 when there are more than `limit`, or -1. */
static int distinct_direct(values *s, size_t limit)
{
    size_t span = (size_t)(s->max - s->min) + 1, d = 0;
    uint8_t *seen = calloc(span, 1);
    uint16_t *rank = malloc(span * 2);
    uint64_t base = (uint64_t)s->min;
    if (!seen || !rank) { free(seen); free(rank); return brw_fail("out of memory for %zu bytes", span * 2); }
    for (size_t i = 0; i < s->n; i++) seen[s->v[i] - base] = 1;
    for (size_t i = 0; i < span; i++) d += seen[i];
    if (d <= limit) {
        s->distinct = d;
        d = 0;
        for (size_t i = 0; i < span; i++) {
            rank[i] = (uint16_t)d;
            if (seen[i]) s->dict[d++] = base + i;
        }
        for (size_t i = 0; i < s->n; i++) s->codes[i] = rank[s->v[i] - base];
    }
    free(seen);
    free(rank);
    return s->distinct != 0;
}

typedef struct { uint64_t key, id; } entry;

/* Put the entries of the dictionary in order, by a radix sort of their bytes, and renumber the
 * codes. */
static int sort_dict(values *s)
{
    size_t d = s->distinct;
    uint64_t sign = s->cls == BRW_CLS_I64 ? UINT64_C(1) << 63 : 0;
    uint32_t count[8][256] = { { 0 } };
    entry *mem = malloc(2 * d * sizeof *mem);
    uint16_t *rank = malloc(d * 2);
    if (!mem || !rank) { free(mem); free(rank); return brw_fail("out of memory for %zu bytes", 2 * d * sizeof *mem); }
    entry *a = mem, *b = mem + d;
    for (size_t i = 0; i < d; i++) {
        a[i] = (entry){ s->dict[i] ^ sign, i };
        for (int k = 0; k < 8; k++) count[k][a[i].key >> 8 * k & 255]++;
    }
    for (int k = 0; k < 8; k++) {
        uint32_t at = 0;
        if (count[k][a[0].key >> 8 * k & 255] == d) continue;       /* all have the same byte here */
        for (int j = 0; j < 256; j++) { uint32_t c = count[k][j]; count[k][j] = at; at += c; }
        for (size_t i = 0; i < d; i++) b[count[k][a[i].key >> 8 * k & 255]++] = a[i];
        entry *t = a; a = b; b = t;
    }
    for (size_t i = 0; i < d; i++) {
        s->dict[i] = a[i].key ^ sign;
        rank[a[i].id] = (uint16_t)i;
    }
    for (size_t i = 0; i < s->n; i++) s->codes[i] = rank[s->codes[i]];
    free(mem);
    free(rank);
    return 0;
}

/* Distinct values in the order they first appear, by a hash table that starts small, so that a
 * few values stay in the first-level cache. Values can be chosen to collide. Random ones need about
 * half a step past the first slot for each row, so after many more there is no dictionary. */
#define MOST_STEPS 32
static int distinct_hashed(values *s, size_t limit)
{
    unsigned shift = 64 - 9;
    size_t d = 0, steps = 0;
    uint32_t *slot = calloc((size_t)1 << (64 - shift), 4);      /* entry + 1, or 0 */
    for (size_t i = 0; slot && i < s->n; i++) {
        size_t mask = ((size_t)1 << (64 - shift)) - 1, h = brw_mix(s->v[i]) >> shift;
        for (; slot[h] && s->dict[slot[h] - 1] != s->v[i]; steps++) h = (h + 1) & mask;
        if (steps > MOST_STEPS * s->n) { free(slot); return 0; }
        if (slot[h]) { s->codes[i] = (uint16_t)(slot[h] - 1); continue; }
        if (d == limit) { free(slot); return 0; }
        s->dict[d] = s->v[i];
        s->codes[i] = (uint16_t)d;
        slot[h] = (uint32_t)++d;
        if (2 * d <= mask) continue;
        free(slot);
        shift -= 2;
        mask = ((size_t)1 << (64 - shift)) - 1;
        if (!(slot = calloc(mask + 1, 4))) break;
        for (size_t k = 0; k < d; k++) {
            for (h = brw_mix(s->dict[k]) >> shift; slot[h] && steps <= MOST_STEPS * s->n; steps++) h = (h + 1) & mask;
            slot[h] = (uint32_t)k + 1;
        }
    }
    if (!slot) return brw_fail("out of memory for a hash table");
    free(slot);
    s->distinct = d;
    return sort_dict(s) ? -1 : 1;
}

/* Fill `dict` and `codes`. 1, 0 when there are more than `limit` distinct values, or -1. */
static int find_distinct(values *s, size_t limit)
{
    if (limit == 0) return 0;
    s->dict = malloc(limit * 8);
    s->codes = malloc(s->n * 2);
    if (!s->dict || !s->codes) return brw_fail("out of memory for %zu bytes", s->n * 2);
    uint64_t span = (uint64_t)s->max - (uint64_t)s->min;
    if (s->cls == BRW_CLS_I64 && span < DIRECT_SPAN && span < 4 * s->n) return distinct_direct(s, limit);
    return distinct_hashed(s, limit);
}

/* Without a branch for each row, which would be mispredicted at every short run. */
static int find_runs(values *s)
{
    size_t r = 0;
    s->ends = malloc(s->runs * 8);
    s->run_val = malloc(s->runs * 8);
    if (!s->ends || !s->run_val) return brw_fail("out of memory for %zu bytes", s->runs * 8);
    for (size_t i = 1; i < s->n; i++) {
        s->run_val[r] = s->v[i - 1];
        s->ends[r] = i;
        r += s->v[i] != s->v[i - 1];
    }
    s->run_val[r] = s->v[s->n - 1];
    s->ends[r] = s->n;
    return 0;
}

static int find_others(values *s)
{
    size_t e = 0;
    s->pos = malloc((s->others + 1) * 8);       /* one more is written, and not kept */
    s->other_val = malloc((s->others + 1) * 8);
    if (!s->pos || !s->other_val) return brw_fail("out of memory for %zu bytes", s->others * 8);
    for (size_t i = 0; i < s->n; i++) {
        s->pos[e] = i;
        s->other_val[e] = s->v[i];
        e += s->v[i] != s->top;
    }
    return 0;
}

/* ---- writing ---- */

static void put_padded(brw_buf *out, const void *p, size_t bytes)
{
    brw_buf_put(out, p, bytes);
    brw_buf_pad8(out);
}

static int put_const(const values *s, brw_buf *out)
{
    brw_buf_put(out, s->v, 8);
    return 0;
}

static int put_raw(const values *s, brw_buf *out)
{
    if (s->cls == BRW_CLS_I64) brw_put_narrow(out, (const int64_t *)s->v, s->n);
    else brw_buf_put(out, s->v, s->n * 8);
    return 0;
}

/* a[i] -= b[i] */
static void subtract(int64_t *restrict a, const int64_t *restrict b, size_t n)
{
    for (size_t i = 0; i < n; i++) a[i] = (int64_t)((uint64_t)a[i] - (uint64_t)b[i]);
}

/* Running totals to counts, in place. */
static void counts_of(uint64_t *ends, size_t n)
{
    for (size_t i = 0; i < n; i++) ends[i] = ends[i + 1] - ends[i];
}

/* The header goes out before the payload, whose patches are only known once it is packed. So a
 * node with patches is packed on the side. */
static int put_packed_payload(const values *s, const bp_col *c, uint64_t *patch_ends, brw_buf *out)
{
    size_t nb = brw_blocks(s->n), bytes = c->offsets[nb], patches = patch_ends[nb];
    if (patches == 0) {
        uint8_t *to = brw_buf_grow(out, bytes);
        if (to) bp_pack(s->v, BP_INT64, c, to, NULL, NULL);
        return 0;
    }
    uint64_t *value = malloc(patches * 8);
    uint16_t *at = malloc(patches * 2);
    uint8_t *payload = malloc(bytes + 1);
    if (value && at && payload) {
        bp_pack(s->v, BP_INT64, c, payload, at, value);
        counts_of(patch_ends, nb);
        brw_put_narrow(out, (const int64_t *)patch_ends, nb);
        put_padded(out, at, patches * 2);
        brw_put_narrow(out, (const int64_t *)value, patches);
        brw_buf_put(out, payload, bytes);
    }
    int bad = !value || !at || !payload;
    free(value);
    free(at);
    free(payload);
    return bad ? brw_fail("out of memory for %zu bytes", bytes) : 0;
}

/* `flags` gets the parts that are present. */
static int put_bitpack(const values *s, brw_buf *out, uint16_t *flags)
{
    size_t nb = brw_blocks(s->n), k = nb + 1;
    int64_t *mem = malloc(6 * k * 8 + 2 * k);
    if (!mem) return brw_fail("out of memory for %zu bytes", 6 * k * 8);
    bp_header h = {
        .bases = mem, .steps = mem + k, .mins = mem + 2 * k, .maxs = mem + 3 * k,
        .offsets = (uint64_t *)mem + 4 * k, .patch_ends = (uint64_t *)mem + 5 * k,
        .widths = (uint8_t *)(mem + 6 * k), .modes = (uint8_t *)(mem + 6 * k) + k,
    };
    bp_plan(s->v, BP_INT64, s->n, BP_MODE_AUTO, &h);
    bp_col c = { .n = s->n, .bases = h.bases, .steps = h.steps, .widths = h.widths, .modes = h.modes,
                 .offsets = h.offsets, .patch_ends = h.patch_ends };
    bool deltas = false, bases = false;
    for (size_t b = 0; b < nb; b++) { deltas |= h.modes[b] == BP_MODE_DELTA; bases |= h.bases[b] != h.mins[b]; }
    *flags = (uint16_t)((deltas ? BP_FLAG_MODES : 0) | (bases ? BP_FLAG_BASES : 0) | (h.patch_ends[nb] ? BP_FLAG_PATCHES : 0));
    subtract(h.maxs, h.mins, nb);
    put_padded(out, h.widths, nb);
    brw_put_narrow(out, h.mins, nb);
    brw_put_narrow(out, h.maxs, nb);
    if (deltas) {
        put_padded(out, h.modes, nb);
        brw_put_narrow(out, h.steps, nb);
    }
    if (bases) {
        subtract(h.bases, h.mins, nb);
        brw_put_narrow(out, h.bases, nb);
        for (size_t b = 0; b < nb; b++) h.bases[b] = (int64_t)((uint64_t)h.bases[b] + (uint64_t)h.mins[b]);
    }
    int bad = put_packed_payload(s, &c, h.patch_ends, out);
    free(mem);
    return bad;
}

static int put_decimal(const values *s, brw_buf *out)
{
    dec_owned d;
    size_t nb = brw_blocks(s->n);
    if (!dec_encode((const double *)s->v, s->n, SAMPLE_DECIMAL, &d)) return brw_fail("out of memory for a decimal node");
    subtract(d.q_maxs, d.bases, nb);
    counts_of(d.exc_ends, nb);
    put_padded(out, d.widths, nb);
    put_padded(out, d.modes, nb);
    put_padded(out, d.scales, nb);
    brw_put_narrow(out, d.bases, nb);
    brw_put_narrow(out, d.q_maxs, nb);
    brw_put_narrow(out, (const int64_t *)d.exc_ends, nb);
    put_padded(out, d.exc_pos, d.total_exc * 2);
    brw_buf_put(out, d.exc_bits, d.total_exc * 8);
    brw_buf_put(out, d.payload, d.payload_bytes);
    dec_owned_free(&d);
    return 0;
}

/* A kid chooses freely among what is not disabled, also below a node that was forced. */
static int put_kid(const values *s, int cls, const uint64_t *v, size_t n, int depth, uint32_t disable, brw_buf *out)
{
    brw_enc_opts o = { .depth = depth, .disable = (s->disable | disable) & ~BRW_FORCE };
    return brw_enc_num(cls, v, n, &o, out);
}

/* The entries of a dictionary, run ends and positions rise, so nothing repeats in them and only
 * the packed forms can help. Those get depth 0. */
static int put_dict(const values *s, brw_buf *out)
{
    uint64_t size = s->distinct, *wide = malloc(s->n * 8);
    if (!wide) return brw_fail("out of memory for %zu bytes", s->n * 8);
    for (size_t i = 0; i < s->n; i++) wide[i] = s->codes[i];
    brw_buf_put(out, &size, 8);
    int bad = put_kid(s, BRW_CLS_I64, wide, s->n, s->depth - 1, BIT(BRW_ENC_DICT), out)
           || put_kid(s, s->cls, s->dict, s->distinct, 0, 0, out);
    free(wide);
    return bad ? -1 : 0;
}

static int put_rle(const values *s, brw_buf *out)
{
    uint64_t runs = s->runs;
    brw_buf_put(out, &runs, 8);
    return put_kid(s, BRW_CLS_I64, s->ends, s->runs, 0, 0, out)
        || put_kid(s, s->cls, s->run_val, s->runs, s->depth - 1, BIT(BRW_ENC_RLE), out) ? -1 : 0;
}

static int put_sparse(const values *s, brw_buf *out)
{
    uint64_t head[2] = { s->others, s->top };
    brw_buf_put(out, head, 16);
    return put_kid(s, BRW_CLS_I64, s->pos, s->others, 0, 0, out)
        || put_kid(s, s->cls, s->other_val, s->others, s->depth - 1, 0, out) ? -1 : 0;
}

static int put_scale(const values *s, brw_buf *out)
{
    uint64_t base = (uint64_t)s->min, f = s->factor, head[2] = { base, f }, *q = malloc(s->n * 8);
    if (!q) return brw_fail("out of memory for %zu bytes", s->n * 8);
    for (size_t i = 0; i < s->n; i++) q[i] = (s->v[i] - base) / f;
    brw_buf_put(out, head, 16);
    int bad = put_kid(s, BRW_CLS_I64, q, s->n, 0, BIT(BRW_ENC_SCALE), out);
    free(q);
    return bad;
}

#define FP_K_NEG_INF UINT64_C(0x000FFFFFFFFFFFFF)
#define FP_K_POS_INF UINT64_C(0xFFF0000000000000)

static int prepare_s0(values *s)
{
    if (s->s0) return 0;
    size_t n = s->n;
    uint64_t *s0 = malloc(n * 8);
    if (!s0) return brw_fail("out of memory for %zu bytes", n * 8);
    uint64_t seen[1024] = { 0 };
    bool has_nan = false;
    uint16_t cand = 0;
    size_t votes = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t u = brw_fp_key(s->v[i]);
        uint16_t h = (uint16_t)(u >> 48);
        s0[i] = h;
        has_nan |= u < FP_K_NEG_INF || u > FP_K_POS_INF;
        seen[h >> 6] |= UINT64_C(1) << (h & 63);
        if (votes == 0) { cand = h; votes = 1; }
        else if (h == cand) votes++;
        else votes--;
    }
    size_t distinct = 0, top_count = 0;
    for (size_t i = 0; i < 1024; i++) distinct += (size_t)__builtin_popcountll(seen[i]);
    for (size_t i = 0; i < n; i++) top_count += s0[i] == cand;
    s->s0 = s0;
    s->s0_distinct = distinct;
    s->s0_top_count = top_count;
    s->has_nan = has_nan;
    return 0;
}

static int put_fp_split(values *s, brw_buf *out, uint16_t *flags)
{
    size_t n = s->n;
    if (prepare_s0(s)) return -1;
    *flags = s->has_nan ? BRW_FP_SPLIT_HAS_NAN : 0;
    if (put_kid(s, BRW_CLS_I64, s->s0, n, s->depth > 0 ? s->depth - 1 : 0, BIT(BRW_ENC_SCALE), out)) return -1;
    size_t s1_bytes = brw_align8(n * 2), s2_bytes = brw_align8(n * 4);
    uint8_t *dst1 = brw_buf_grow(out, s1_bytes);
    if (!dst1) return -1;
    for (size_t i = 0; i < n; i++) {
        uint16_t m = (uint16_t)(brw_fp_key(s->v[i]) >> 32);
        memcpy(dst1 + i * 2, &m, 2);
    }
    if (s1_bytes > n * 2) memset(dst1 + n * 2, 0, s1_bytes - n * 2);
    uint8_t *dst2 = brw_buf_grow(out, s2_bytes);
    if (!dst2) return -1;
    for (size_t i = 0; i < n; i++) {
        uint32_t l = (uint32_t)brw_fp_key(s->v[i]);
        memcpy(dst2 + i * 4, &l, 4);
    }
    if (s2_bytes > n * 4) memset(dst2 + n * 4, 0, s2_bytes - n * 4);
    return 0;
}

static int put_node(values *s, int enc, brw_buf *out)
{
    uint16_t flags = 0;
    size_t at = brw_node_begin(out, enc, s->cls, 0, s->n);
    int bad = enc == BRW_ENC_CONST ? put_const(s, out) : enc == BRW_ENC_RAW ? put_raw(s, out)
            : enc == BRW_ENC_BITPACK ? put_bitpack(s, out, &flags) : enc == BRW_ENC_DECIMAL ? put_decimal(s, out)
            : enc == BRW_ENC_DICT ? put_dict(s, out) : enc == BRW_ENC_RLE ? put_rle(s, out)
            : enc == BRW_ENC_SCALE ? put_scale(s, out) : enc == BRW_ENC_FP_SPLIT ? put_fp_split(s, out, &flags)
            : put_sparse(s, out);
    if (!out->oom) memcpy(out->p + at + offsetof(brw_node_hdr, flags), &flags, 2);
    brw_node_end(out, at);
    return bad || out->oom ? -1 : 0;
}

/* ---- estimates, in bytes ---- */

static size_t raw_bytes(int cls, uint64_t span, size_t n)
{
    unsigned w = span == 0 ? 0 : span <= UINT8_MAX ? 1 : span <= UINT16_MAX ? 2 : span <= UINT32_MAX ? 4 : 8;
    return cls == BRW_CLS_F64 ? 16 + n * 8 : 32 + brw_align8(n * w);
}

/* The better of RAW and the packed form of the class, for values that are first divided by
 * `factor`. */
static size_t leaf_bytes(const values *s, int cls, const uint64_t *v, size_t n, uint64_t span, uint64_t factor)
{
    size_t head = factor > 1 ? 32 : 0, raw = head + raw_bytes(cls, span / factor, n), nb = brw_blocks(n), packed;
    if (s->n <= TRY_ALL || s->disable & BIT(cls == BRW_CLS_I64 ? BRW_ENC_BITPACK : BRW_ENC_DECIMAL)) return raw;
    if (cls == BRW_CLS_I64) {
        /* Widths, and minimum and span of each block in as many bytes as they need. */
        packed = head + 56 + nb * (1 + 2 * (size_t)((bit_length(span / factor) + 7) / 8));
        double bits = bp_probe_bits(v, BP_INT64, n, BP_MODE_AUTO, SAMPLE_PACKED) - log2((double)factor);
        packed += bits > 0 ? (size_t)(bits * (double)n / 8) : 0;
    } else {
        packed = 64 + nb * 12 + (size_t)(dec_probe_bits((const double *)v, n, SAMPLE_DECIMAL) * (double)n / 8);
    }
    return brw_min(raw, packed);
}

static uint64_t span_of(const uint64_t *v, size_t n)
{
    int64_t mn = (int64_t)v[0], mx = mn;
    for (size_t i = 1; i < n; i++) {
        int64_t x = (int64_t)v[i];
        mn = x < mn ? x : mn;
        mx = x > mx ? x : mx;
    }
    return (uint64_t)mx - (uint64_t)mn;
}

/* `count` codes and the entries of the dictionary, which take no more than the values do on
 * average (`leaf` bytes for all of them). Sorted integers are stored by their differences, a few
 * of which are far above the average. */
static size_t dict_bytes(const values *s, size_t count, size_t leaf)
{
    size_t d = s->distinct, bits = brw_min(64, leaf * 8 / s->n + 1);
    if (s->cls == BRW_CLS_I64) bits = brw_min(bits, bit_length(((uint64_t)s->max - (uint64_t)s->min) / s->factor / d) + 3);
    return 120 + count * bit_length(d - 1) / 8 + brw_blocks(count) * 4 + d * bits / 8;
}

/* ---- choosing ----
 *
 * What counts is size, weighed by what it costs to scan: BITPACK must be 6% smaller than RAW to be
 * taken, DICT 6% smaller than BITPACK, and RLE with a run for every other row 1.7 times smaller.
 * The cost of RAW is 1. The others are the time to decode, compare and add up a row group, as
 * `test_num bench` shows it.
 *
 * BITPACK, SCALE and DECIMAL compare on their fields, and decoding them takes a little arithmetic. DICT
 * compares its codes as quickly, but decodes and adds with a lookup for every row. RLE and SPARSE
 * work once for each run or listed value, and a row costs no more than a fill. So they are as cheap
 * as RAW while those are few, are level with DICT at about one for every ten rows, and are by far
 * the worst when there is one for every other row. */
#define SCAN_WEIGHT 0.1
#define COST_DELTA 3.5      /* BITPACK with DELTA blocks: decoded for a comparison */

static size_t fp_split_bytes(const values *s)
{
    size_t n = s->n;
    size_t base = 16 + brw_align8(n * 2) + brw_align8(n * 4);
    uint64_t span = span_of(s->s0, n);
    size_t s0_bytes = raw_bytes(BRW_CLS_I64, span, n);
    if (n > TRY_ALL && !(s->disable & BIT(BRW_ENC_BITPACK))) {
        size_t nb = brw_blocks(n);
        size_t packed = 56 + nb * (1 + 2 * (size_t)((bit_length(span) + 7) / 8));
        double bits = bp_probe_bits(s->s0, BP_INT64, n, BP_MODE_AUTO, SAMPLE_PACKED);
        packed += bits > 0 ? (size_t)(bits * (double)n / 8) : 0;
        s0_bytes = brw_min(s0_bytes, packed);
    }
    if (s->depth > 0 && !(s->disable & BIT(BRW_ENC_DICT)) && s->s0_distinct > 0 && s->s0_distinct <= brw_min(BRW_MAX_DICT, n / 2)) {
        size_t bits = bit_length(s->s0_distinct - 1);
        size_t dict = 120 + n * bits / 8 + brw_blocks(n) * 4 + s->s0_distinct * 2;
        s0_bytes = brw_min(s0_bytes, dict);
    }
    return base + s0_bytes;
}

static double scan_cost(const values *s, int enc)
{
    double n = (double)s->n, cost;
    switch (enc) {
    case BRW_ENC_RAW: return 1;
    case BRW_ENC_FP_SPLIT: return 1.15;
    case BRW_ENC_BITPACK: return 1.7;
    case BRW_ENC_DECIMAL: case BRW_ENC_SCALE: return 2;
    case BRW_ENC_DICT: return 2.4;
    case BRW_ENC_RLE: cost = 0.6 + 18 * (double)s->runs / n; break;
    default: cost = 0.5 + 22 * (double)s->others / n; break;
    }
    return cost < 1 ? 1 : cost;      /* none below RAW, so that nothing larger than RAW is taken */
}

typedef struct {
    int enc;
    size_t bytes;     /* estimated, then real */
    size_t at;        /* where it was written */
    double cost;
} option;

static size_t pick(const option *c, size_t k)
{
    size_t best = 0;
    double least = 1e300;
    for (size_t i = 0; i < k; i++) {
        double score = (double)c[i].bytes * (1 + SCAN_WEIGHT * c[i].cost);
        if (score < least) { least = score; best = i; }
    }
    return best;
}

static bool has_deltas(const uint8_t *node)
{
    brw_node_hdr h;
    memcpy(&h, node, sizeof h);
    if (h.enc == BRW_ENC_SCALE) return has_deltas(node + sizeof h + 16);     /* its kid */
    return h.enc == BRW_ENC_BITPACK && h.flags & BP_FLAG_MODES;
}

/* The options so far. */
typedef struct {
    option o[8];
    size_t n;
} menu;

static void offer(menu *m, const values *s, int enc, size_t bytes)
{
    m->o[m->n++] = (option){ .enc = enc, .bytes = bytes, .cost = scan_cost(s, enc) };
}

static int leaf_encoding(int cls) { return cls == BRW_CLS_I64 ? BRW_ENC_BITPACK : BRW_ENC_DECIMAL; }

/* What each allowed encoding takes, RAW first and the others in no order. An encoding that cannot
 * win is left out, or with `any` only one that cannot hold the values. */
static int estimate(values *s, uint32_t allowed, bool any, menu *m)
{
    size_t n = s->n, leaf, ends = 0, rle = 0;
    uint64_t span = (uint64_t)s->max - (uint64_t)s->min;
    offer(m, s, BRW_ENC_RAW, raw_bytes(s->cls, span, n));
    leaf = leaf_bytes(s, s->cls, s->v, n, span, 1);
    if (allowed & BIT(leaf_encoding(s->cls))) offer(m, s, leaf_encoding(s->cls), leaf);
    if (s->factor > 1) {
        size_t bytes = leaf_bytes(s, s->cls, s->v, n, span, s->factor);
        offer(m, s, BRW_ENC_SCALE, bytes);
        leaf = brw_min(leaf, bytes);
    }
    size_t best = leaf;
    if (allowed & BIT(BRW_ENC_FP_SPLIT)) {
        if (prepare_s0(s)) return -1;
        bool clustered = s->s0_distinct < 8 || s->s0_top_count * 2 > n;
        if (any || !clustered) {
            size_t bytes = fp_split_bytes(s);
            if (any || bytes < m->o[0].bytes) {
                offer(m, s, BRW_ENC_FP_SPLIT, bytes);
                best = brw_min(best, bytes);
            }
        }
    }
    if (allowed & BIT(BRW_ENC_RLE) && (any || s->runs <= n / 2)) {
        if (find_runs(s)) return -1;
        ends = 24 + leaf_bytes(s, BRW_CLS_I64, s->ends, s->runs, n, 1);
        rle = m->n;
        offer(m, s, BRW_ENC_RLE, ends + leaf_bytes(s, s->cls, s->run_val, s->runs, span, s->factor));
        best = brw_min(best, m->o[rle].bytes);
    }
    if (allowed & BIT(BRW_ENC_SPARSE)) {
        find_top(s);
        if (s->others > 0 && (any || s->others <= n / 2)) {
            if (find_others(s)) return -1;
            size_t bytes = 32 + leaf_bytes(s, BRW_CLS_I64, s->pos, s->others, n, 1);
            bytes += leaf_bytes(s, s->cls, s->other_val, s->others, span_of(s->other_val, s->others), s->factor);
            offer(m, s, BRW_ENC_SPARSE, bytes);
            best = brw_min(best, bytes);
        }
    }
    if (allowed & BIT(BRW_ENC_DICT)) {
        /* More entries than this need codes wider than what the best one takes for a value. */
        size_t limit = any ? BRW_MAX_DICT : brw_min((size_t)1 << brw_min(best * 8 / n, 16), n / 2);
        int found = find_distinct(s, brw_min(limit, n));
        if (found < 0) return -1;
        if (!found) return 0;
        size_t bytes = dict_bytes(s, n, leaf);
        if (ends && s->depth > 1) {
            /* The runs of codes, or a dictionary for the values of the runs. */
            size_t both = ends + dict_bytes(s, s->runs, leaf);
            bytes = brw_min(bytes, both);
            m->o[rle].bytes = brw_min(m->o[rle].bytes, both);
        }
        offer(m, s, BRW_ENC_DICT, bytes);
    }
    return 0;
}

/* The only encoding a caller has left, or the first of those it has: its way to see one. RAW
 * takes the place of one that is larger, unless `force` says otherwise. */
static int write_given(values *s, const menu *m, bool force, brw_buf *out)
{
    size_t start = out->len;
    int enc = BRW_ENC_COUNT;
    for (size_t i = 1; i < m->n; i++) enc = m->o[i].enc < enc ? m->o[i].enc : enc;
    if (enc == BRW_ENC_COUNT) return put_node(s, BRW_ENC_RAW, out);
    if (put_node(s, enc, out)) return -1;
    if (force || out->len - start <= m->o[0].bytes) return 0;
    out->len = start;
    return put_node(s, BRW_ENC_RAW, out);
}

/* Write the most promising option, then others as long as one of them may still be better than
 * what has been written, and keep the best. RAW is among them with its exact size. */
static int write_best(values *s, menu *m, brw_buf *out)
{
    menu done = { .n = 0 };
    size_t start = out->len;
    while (m->n > 0) {
        size_t i = pick(m->o, m->n);
        option o = m->o[i];
        if (done.n > 0 && s->n > TRY_ALL) {
            option two[2] = { done.o[pick(done.o, done.n)], o };
            if (pick(two, 2) == 0) break;
        }
        m->o[i] = m->o[--m->n];
        o.at = out->len;
        if (put_node(s, o.enc, out)) return -1;
        o.bytes = out->len - o.at;
        /* Only now it is known whether there are DELTA blocks, which must be added up to be compared. */
        if (has_deltas(out->p + o.at)) o.cost = COST_DELTA;
        done.o[done.n++] = o;
    }
    option best = done.o[pick(done.o, done.n)];
    memmove(out->p + start, out->p + best.at, best.bytes);
    out->len = start + best.bytes;
    return 0;
}

static int choose(values *s, brw_buf *out)
{
    uint32_t scale = s->cls == BRW_CLS_I64 ? BIT(BRW_ENC_SCALE) : 0;
    uint32_t f64_extra = s->cls == BRW_CLS_F64 ? BIT(BRW_ENC_FP_SPLIT) : 0;
    uint32_t allowed = (BIT(leaf_encoding(s->cls)) | scale | f64_extra | CASCADES) & ~s->disable;
    bool force = s->disable & BRW_FORCE, given = force || __builtin_popcount(allowed) == 1;
    if (s->depth <= 0) allowed &= ~CASCADES;
    scan(s);
    if (s->runs == 1 && !(s->disable & BIT(BRW_ENC_CONST))) return put_node(s, BRW_ENC_CONST, out);
    size_t raw = raw_bytes(s->cls, (uint64_t)s->max - (uint64_t)s->min, s->n);
    if (!allowed || (raw < SMALLEST && !force)) return put_node(s, BRW_ENC_RAW, out);
    s->factor = allowed & scale ? find_factor(s) : 1;
    menu m = { .n = 0 };
    if (estimate(s, allowed, given, &m)) return -1;
    return given ? write_given(s, &m, force, out) : write_best(s, &m, out);
}

int brw_enc_num(int cls, const uint64_t *v, size_t n, const brw_enc_opts *o, brw_buf *out)
{
    if (n == 0 || n > BRW_MAX_RG + 1) return brw_fail("a node of %zu values", n);
    values s = { .cls = cls, .v = v, .n = n, .depth = o->depth, .disable = o->disable };
    int bad = choose(&s, out);
    free(s.dict);
    free(s.codes);
    free(s.ends);
    free(s.run_val);
    free(s.pos);
    free(s.other_val);
    free(s.s0);
    return bad ? -1 : 0;
}
