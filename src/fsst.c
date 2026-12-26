/* The FSST codec: training a symbol table, compression and decompression. */
#include "fsst.h"

static inline uint64_t low_bytes(unsigned len) { return ~UINT64_C(0) >> (64 - 8 * len); }   /* 1..8 */

/* ---- the table of the decoder ---- */

int brw_fsst_open(const uint8_t *p, size_t len, brw_fsst *t)
{
    memset(t, 0, sizeof *t);
    size_t n = len ? p[0] : 0, at = 1 + n;
    if (len < at) return brw_fail("corrupt node: a symbol table of %zu bytes", len);
    for (size_t c = 0; c < n; c++) {
        unsigned k = p[1 + c];
        if (k < 1 || k > 8 || k > len - at) return brw_fail("corrupt node: a symbol of %u bytes", k);
        t->sym[c] = load_upto8(p + at, k);
        t->len[c] = (uint8_t)k;
        at += k;
    }
    /* Two counting sorts in one: by first byte, and longest first within it. */
    for (size_t c = 0; c < n; c++) t->first[(t->sym[c] & 255) + 1]++;
    for (int b = 0; b < 256; b++) t->first[b + 1] = (uint16_t)(t->first[b + 1] + t->first[b]);
    uint16_t next[256];
    memcpy(next, t->first, sizeof next);
    for (unsigned k = 8; k >= 1; k--) {
        for (size_t c = 0; c < n; c++) {
            if (t->len[c] == k) t->order[next[t->sym[c] & 255]++] = (uint8_t)c;
        }
    }
    return 0;
}

size_t brw_fsst_encode_one(const brw_fsst *t, const uint8_t *p, size_t len, uint8_t *out)
{
    uint8_t *const start = out;
    for (const uint8_t *end = p + len; p < end;) {
        size_t left = (size_t)(end - p);
        uint64_t w = load_upto8(p, left);
        unsigned i = t->first[*p], stop = t->first[*p + 1];
        while (i < stop) {
            unsigned c = t->order[i], k = t->len[c];
            if (k <= left && ((w ^ t->sym[c]) & low_bytes(k)) == 0) break;
            i++;
        }
        if (i < stop) {
            *out++ = t->order[i];
            p += t->len[t->order[i]];
        } else {
            *out++ = FSST_ESC;
            *out++ = *p++;
        }
    }
    return (size_t)(out - start);
}

/* ---- decompression ---- */

/* Each symbol is stored as 8 bytes, of which the next one overwrites what is too much. */
#define PUT(code) do { unsigned c_ = (code); memcpy(out, &t->sym[c_], 8); out += t->len[c_]; } while (0)

/* A high bit in each byte of w that is 255. */
static inline uint32_t escapes(uint32_t w)
{
    return w & UINT32_C(0x80808080) & ((w & UINT32_C(0x7F7F7F7F)) + UINT32_C(0x01010101));
}

static inline __attribute__((always_inline)) size_t
decode(const brw_fsst *t, const uint8_t *in, const uint64_t *off, size_t n, size_t limit, uint8_t *out0, uint64_t *end)
{
    uint8_t *restrict out = out0;
    end[0] = 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *p = in + off[i], *stop = in + off[i + 1];
        const uint8_t *start = out;
        while (stop - p >= 4 && (size_t)(out - start) < limit) {
            uint32_t w = load32(p), esc = escapes(w);
            if (__builtin_expect(esc == 0, 1)) {
                PUT(w & 255);
                PUT(w >> 8 & 255);
                PUT(w >> 16 & 255);
                PUT(w >> 24);
                p += 4;
                continue;
            }
            for (int k = __builtin_ctz(esc) / 8; k > 0; k--) PUT(*p++);
            if (stop - p < 2) break;
            *out++ = p[1];
            p += 2;
        }
        if (stop - p > 3) p = stop;           /* `limit` was reached */
        uint32_t w = load32(p);
        unsigned left = (unsigned)(stop - p);
        if (__builtin_expect((escapes(w) & (uint32_t)((UINT64_C(1) << (8 * left)) - 1)) == 0, 1)) {
            /* Write three symbols and keep `left` of them: no branch on the length. */
            uint8_t *at[4];
            at[0] = out; PUT(w & 255);
            at[1] = out; PUT(w >> 8 & 255);
            at[2] = out; PUT(w >> 16 & 255);
            at[3] = out;
            out = at[left];
        } else {
            while (p < stop) {
                if (*p != FSST_ESC) { PUT(*p++); continue; }
                if (stop - p >= 2) *out++ = p[1];     /* a lone escape at the end stands for nothing */
                p += 2;
            }
        }
        end[i + 1] = (uint64_t)(out - out0);
    }
    return (size_t)(out - out0);
}

size_t brw_fsst_decode(const brw_fsst *t, const uint8_t *in, const uint64_t *off, size_t n, size_t limit,
                       uint8_t *out, uint64_t *end)
{
    return limit == SIZE_MAX ? decode(t, in, off, n, SIZE_MAX, out, end) : decode(t, in, off, n, limit, out, end);
}

/* ---- the table of the encoder ---- */

/* What the lookup finds, in the low bits of a number: the code, the bytes it stands for << 8, and
 * the bytes it takes << 12 (2 for an escape). */
#define FOUND(code, len, takes) ((uint32_t)(code) | (uint32_t)(len) << 8 | (uint32_t)(takes) << 12)
#define FOUND_LEN(m) ((m) >> 8 & 15)
#define FOUND_TAKES(m) ((m) >> 12)

/* A symbol of 3 bytes or more lives in a hash table under its first 3 bytes, one to a slot:
 * training drops a symbol that finds its slot taken by a better one. So a lookup that hits there
 * has the longest symbol. Shorter ones are in a table indexed with 2 bytes. */
#define SLOTS_LOG2 10
#define SLOTS (1u << SLOTS_LOG2)

typedef struct {
    uint64_t sym;
    uint64_t meta;       /* FOUND << 8 | 64 - bits of the symbol; 0 when empty */
} entry;

struct brw_fsst_enc {
    entry slot[SLOTS];
    uint16_t two[65536];     /* by the next 2 bytes: a symbol of 2 bytes, else of 1, else an escape */
    uint16_t one[256];       /* the same for the last byte of a string */
    unsigned n;
    uint64_t sym[255];
    uint8_t len[255];
};

static inline unsigned slot_of(uint64_t w)
{
    return (uint32_t)(w & 0xFFFFFF) * UINT32_C(2654435761) >> (32 - SLOTS_LOG2);
}

static inline bool matches(const entry *s, uint64_t w) { return (w ^ s->sym) << (s->meta & 63) == 0; }

/* The longest symbol at the start of w, which holds at least 8 bytes of the string. */
static inline uint32_t find(const brw_fsst_enc *e, uint64_t w)
{
    const entry *s = &e->slot[slot_of(w)];
    return matches(s, w) ? (uint32_t)(s->meta >> 8) : e->two[w & 0xFFFF];
}

/* The same when only `left` < 8 bytes are left; the bytes of w after them are 0. */
static inline uint32_t find_tail(const brw_fsst_enc *e, uint64_t w, size_t left)
{
    const entry *s = &e->slot[slot_of(w)];
    uint32_t m = (uint32_t)(s->meta >> 8);
    if (matches(s, w) && FOUND_LEN(m) <= left) return m;
    return left >= 2 ? e->two[w & 0xFFFF] : e->one[w & 255];
}

static void enc_clear(brw_fsst_enc *e)
{
    for (unsigned i = 0; i < SLOTS; i++) {
        /* An empty slot matches only 8 bytes that would never look into it. */
        uint64_t never = 0;
        while (slot_of(never) == i) never++;
        e->slot[i] = (entry){ .sym = never };
    }
    for (int b = 0; b < 256; b++) e->one[b] = FOUND(FSST_ESC, 1, 2);
    e->n = 0;
}

/* Add a symbol unless its slot is taken. `enc_finish` makes the additions visible. */
static void enc_add(brw_fsst_enc *e, uint64_t sym, unsigned len)
{
    unsigned code = e->n;
    if (len == 1) e->one[sym] = FOUND(code, 1, 1);
    if (len >= 3) {
        entry *s = &e->slot[slot_of(sym)];
        if (s->meta) return;
        *s = (entry){ sym, (uint64_t)FOUND(code, len, 1) << 8 | (64 - 8 * len) };
    }
    e->sym[code] = sym;
    e->len[code] = (uint8_t)len;
    e->n++;
}

static void enc_finish(brw_fsst_enc *e)
{
    for (int hi = 0; hi < 256; hi++) memcpy(e->two + 256 * hi, e->one, sizeof e->one);
    for (unsigned c = 0; c < e->n; c++) {
        if (e->len[c] == 2) e->two[e->sym[c]] = FOUND(c, 2, 1);
    }
}

size_t brw_fsst_table_put(const brw_fsst_enc *e, uint8_t out[FSST_MAX_TABLE])
{
    size_t at = 1 + e->n;
    out[0] = (uint8_t)e->n;
    memcpy(out + 1, e->len, e->n);
    for (unsigned c = 0; c < e->n; c++) {
        memcpy(out + at, &e->sym[c], e->len[c]);
        at += e->len[c];
    }
    return at;
}

/* ---- compression ---- */

size_t brw_fsst_encode(const brw_fsst_enc *e, const uint8_t *p, size_t len, uint8_t *out)
{
    uint8_t *const start = out;
    const uint8_t *const end = p + len;
    while (end - p >= 8) {
        uint64_t w = load64(p);
        uint32_t m = find(e, w);
        out[0] = (uint8_t)m;
        out[1] = (uint8_t)w;          /* counts only after an escape */
        out += FOUND_TAKES(m);
        p += FOUND_LEN(m);
    }
    size_t left = (size_t)(end - p);
    uint64_t w = load_upto8(p, left);
    while (left > 0) {
        uint32_t m = find_tail(e, w, left);
        unsigned k = FOUND_LEN(m);
        out[0] = (uint8_t)m;
        if (FOUND_TAKES(m) == 2) out[1] = (uint8_t)w;
        out += FOUND_TAKES(m);
        left -= k;
        w = w >> 4 * k >> 4 * k;      /* k may be 8 */
    }
    return (size_t)(out - start);
}

/* ---- training ---- */

#define SAMPLE_BYTES 32768
#define PIECE 512                  /* most bytes from one place */
/* The paper stops after 5 rounds. On the string columns of ClickBench, 8 rounds that keep the best
 * table make the output 3 to 6% smaller. */
#define ROUNDS 8
#define GROWING 3                  /* the first rounds, which see only a part of the sample */

/* While training, a byte without a symbol has the id of its value, and code c the id 256 + c. */
#define IDS 512

typedef struct {
    uint64_t sym;
    uint32_t len;
    uint32_t gain;
} cand;

typedef struct {
    uint8_t *bytes;                /* the pieces of the sample, one after another */
    uint32_t *end;                 /* where each ends */
    size_t npieces, len;
    uint64_t scale;                /* the strings have so many times the bytes of the sample */
    uint32_t one[IDS];             /* how often a symbol was used */
    uint32_t *two;                 /* IDS * IDS: how often one followed another */
    uint32_t *seen;                /* the pairs that occurred */
    size_t nseen;
    cand *cands;
    size_t ncands;
    uint32_t *slots;               /* hash table of 1 + index in `cands` */
    size_t nslots;
} trainer;

static void take_sample(trainer *t, const brw_sv *v, size_t n)
{
    size_t total = 0;
    for (size_t i = 0; i < n; i++) total += v[i].len;
    /* Number the pieces of all strings and take every step-th on average. Steps vary, so that a
     * pattern in the data cannot fall in with them; the generator is fixed, so output repeats. */
    size_t step = total / SAMPLE_BYTES + (total > SAMPLE_BYTES), piece = 0, next = 0;
    uint64_t rnd = 1;
    for (size_t i = 0; i < n; i++) {
        for (size_t at = 0; at < v[i].len; at += PIECE, piece++) {
            if (piece != next) continue;
            size_t k = brw_min(brw_min(v[i].len - at, PIECE), SAMPLE_BYTES - t->len);
            memcpy(t->bytes + t->len, brw_sv_data(&v[i]) + at, k);
            t->len += k;
            t->end[t->npieces++] = (uint32_t)t->len;
            if (t->len == SAMPLE_BYTES) return;
            rnd = brw_mix(rnd + 1);
            next += step <= 1 ? 1 : 1 + rnd % (2 * step - 1);
        }
    }
}

static inline unsigned id_of(uint32_t m, uint64_t w) { return FOUND_TAKES(m) == 2 ? (unsigned)(w & 255) : 256 + (m & 255); }

static inline void count_pair(trainer *t, unsigned a, unsigned b)
{
    uint32_t pair = a * IDS + b;
    if (t->two[pair]++ == 0) t->seen[t->nseen++] = pair;
}

/* Compress the first `npieces` pieces and count what is used. Returns the compressed size. */
static size_t count_uses(trainer *t, const brw_fsst_enc *e, size_t npieces)
{
    size_t size = 0, from = 0;
    memset(t->one, 0, sizeof t->one);
    for (size_t i = 0; i < t->nseen; i++) t->two[t->seen[i]] = 0;
    t->nseen = 0;
    for (size_t i = 0; i < npieces; i++) {
        const uint8_t *p = t->bytes + from, *end = t->bytes + t->end[i];
        from = t->end[i];
        unsigned prev = IDS;
        while (p < end) {
            size_t left = (size_t)(end - p);
            uint64_t w = load_upto8(p, left);
            uint32_t m = left >= 8 ? find(e, w) : find_tail(e, w, left);
            unsigned id = id_of(m, w), len = FOUND_LEN(m);
            size += FOUND_TAKES(m);
            t->one[id]++;
            if (prev != IDS) count_pair(t, prev, id);
            /* The first byte alone is an option too, on its own and after the previous symbol. */
            if (len > 1) {
                unsigned b = (unsigned)(w & 255);
                t->one[b]++;
                if (prev != IDS) count_pair(t, prev, b);
            }
            prev = id;
            p += len;
        }
    }
    return size;
}

static void add_cand(trainer *t, uint64_t sym, unsigned len, uint64_t gain)
{
    size_t i = brw_mix(sym + len) & (t->nslots - 1);
    for (; t->slots[i]; i = (i + 1) & (t->nslots - 1)) {
        cand *c = &t->cands[t->slots[i] - 1];
        if (c->sym == sym && c->len == len) { c->gain += (uint32_t)gain; return; }
    }
    t->cands[t->ncands++] = (cand){ sym, len, (uint32_t)gain };
    t->slots[i] = (uint32_t)t->ncands;
}

static inline bool better(const cand *a, const cand *b)
{
    if (a->gain != b->gain) return a->gain > b->gain;
    return a->len != b->len ? a->len > b->len : a->sym < b->sym;
}

static void sift(cand *h, size_t n, size_t i)
{
    cand x = h[i];
    for (size_t k; (k = 2 * i + 1) < n; i = k) {
        if (k + 1 < n && better(&h[k + 1], &h[k])) k++;
        if (!better(&h[k], &x)) break;
        h[i] = h[k];
    }
    h[i] = x;
}

/* Whether a symbol that is used `count` times in the sample saves the k + 1 bytes that it takes in
 * the table. It saves at least one byte at each use. */
static inline bool pays(const trainer *t, uint32_t count, unsigned k) { return count * t->scale > k + 1; }

/* Fill `e` with the symbols that would have saved most: those of the `old` table, single bytes, and
 * concatenations of two that were seen side by side at least `least` times. */
static void choose(trainer *t, const brw_fsst_enc *old, brw_fsst_enc *e, unsigned least)
{
    uint64_t sym[IDS];
    unsigned len[IDS];
    for (unsigned b = 0; b < 256; b++) { sym[b] = b; len[b] = 1; }
    for (unsigned c = 0; c < old->n; c++) { sym[256 + c] = old->sym[c]; len[256 + c] = old->len[c]; }

    memset(t->slots, 0, t->nslots * sizeof *t->slots);
    t->ncands = 0;
    for (unsigned a = 0; a < 256 + old->n; a++) {
        /* A symbol of one byte saves an escape. As in the paper it gets a bonus on top, which
         * keeps escapes rare and so makes decompression fast. */
        if (t->one[a] >= least && pays(t, t->one[a], len[a])) add_cand(t, sym[a], len[a], (uint64_t)t->one[a] * (len[a] == 1 ? 8 : len[a]));
    }
    for (size_t i = 0; i < t->nseen; i++) {
        unsigned a = t->seen[i] / IDS, b = t->seen[i] % IDS;
        uint32_t count = t->two[t->seen[i]];
        if (count < least || len[a] == 8) continue;
        unsigned k = (unsigned)brw_min(len[a] + len[b], 8);
        if (!pays(t, count, k)) continue;
        add_cand(t, (sym[a] | sym[b] << 8 * len[a]) & low_bytes(k), k, (uint64_t)count * k);
    }

    enc_clear(e);
    size_t n = t->ncands;
    for (size_t i = n / 2; i-- > 0;) sift(t->cands, n, i);
    while (n > 0 && e->n < 255) {
        enc_add(e, t->cands[0].sym, t->cands[0].len);
        t->cands[0] = t->cands[--n];
        if (n) sift(t->cands, n, 0);
    }
    enc_finish(e);
}

brw_fsst_enc *brw_fsst_train(const brw_sv *v, size_t n, double *ratio)
{
    brw_arena tmp = { NULL };
    trainer *t = brw_alloc(&tmp, sizeof *t);
    brw_fsst_enc *e = malloc(sizeof *e), *best = malloc(sizeof *best), *next = malloc(sizeof *next);
    size_t total = 0;
    for (size_t i = 0; i < n; i++) total += v[i].len;
    size_t len = brw_min(total, SAMPLE_BYTES);
    size_t most = 2 * len + IDS;               /* two pairs for each byte, and every id alone */
    if (t) {
        t->scale = total / brw_max(len, 1);
        t->nslots = 1;
        while (t->nslots < 2 * most) t->nslots *= 2;
        t->bytes = brw_alloc_raw(&tmp, len);
        t->end = brw_alloc_raw(&tmp, len * sizeof *t->end);
        t->two = brw_alloc(&tmp, IDS * IDS * sizeof *t->two);
        t->seen = brw_alloc_raw(&tmp, 2 * len * sizeof *t->seen);
        t->cands = brw_alloc_raw(&tmp, most * sizeof *t->cands);
        t->slots = brw_alloc_raw(&tmp, t->nslots * sizeof *t->slots);
    }
    if (!best || !e || !next || !t || !t->bytes || !t->end || !t->two || !t->seen || !t->cands || !t->slots) {
        brw_fail("out of memory");
        brw_arena_free(&tmp);
        free(best);
        free(e);
        free(next);
        return NULL;
    }
    take_sample(t, v, n);
    enc_clear(e);
    enc_finish(e);
    /* Each round compresses with the last table and makes the next one from the counts. A table can
     * be worse than the one before it, so keep the best. */
    size_t least_size = SIZE_MAX;
    for (int round = 0;; round++) {
        size_t some = round >= GROWING ? t->npieces : t->npieces * (size_t)(round + 1) / (GROWING + 1);
        size_t size = count_uses(t, e, some);
        const brw_fsst_enc *last = e;
        /* A small chunk does not pay for rounds that change little. */
        bool enough = some == t->npieces && total < SAMPLE_BYTES && size > least_size - least_size / 100;
        if (some == t->npieces && size < least_size) {
            least_size = size;
            e = best;                          /* its place is free now */
            best = (brw_fsst_enc *)last;
        }
        if (round == ROUNDS || enough) break;
        choose(t, last, next, 2 + (unsigned)(3 * (some ? t->end[some - 1] : 0) / SAMPLE_BYTES));
        brw_fsst_enc *swap = e;
        e = next;
        next = swap;
    }
    *ratio = t->len ? (double)least_size / (double)t->len : 1;
    brw_arena_free(&tmp);
    free(e);
    free(next);
    return best;
}
