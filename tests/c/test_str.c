/* Tests of the string nodes, of FSST and of zstd frames: every reading function against a loop over
 * plain strings.
 *
 *   test_str [corrupt rounds] [seed]
 *   test_str bench [files]            speeds; a file has a uint64 count, the uint32 length of each
 *                                     string, then the bytes */
#include "frames.h"
#include "fsst.h"
#include "fsst_search.h"
#include "zstd/zstd.h"

#include <stdio.h>
#include <time.h>

static int failures;
#define CHECK(cond, ...) do { \
        if (!(cond)) { \
            printf("%s:%d: %s: ", __FILE__, __LINE__, #cond); \
            printf(__VA_ARGS__); \
            printf("\n"); \
            if (++failures > 20) exit(1); \
        } \
    } while (0)

static uint64_t rnd_state = 42;
static uint64_t rnd(void) { return brw_mix(rnd_state += UINT64_C(0x9E3779B97F4A7C15)); }
static size_t below(size_t n) { return rnd() % n; }

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) { printf("out of memory\n"); exit(1); }
    return p;
}

/* ---- data ---- */

typedef struct {
    const char *name;
    size_t n;
    brw_sv *v;
    uint8_t *bytes;
} column;

static void column_free(column *c) { free(c->v); free(c->bytes); }

static size_t put_text(uint8_t *to, const char *s) { size_t n = strlen(s); memcpy(to, s, n); return n; }
static size_t put_random(uint8_t *to, size_t n) { for (size_t i = 0; i < n; i++) to[i] = (uint8_t)rnd(); return n; }

static size_t put_url(uint8_t *to)
{
    static const char *const HOST[] = { "http://www.example.com/", "https://shop.example.org/", "http://news.example.net/" };
    static const char *const PATH[] = { "search?q=", "catalog/item-", "index.php?id=", "articles/2013/07/", "img/", "" };
    size_t n = put_text(to, HOST[below(3)]);
    for (size_t k = below(3); k-- > 0;) n += put_text(to + n, PATH[below(6)]);
    return n + (size_t)snprintf((char *)to + n, 40, "%zu", below(100000));
}

/* The last one takes another of the kinds before it in every 700 rows. */
static const char *const KINDS[] = { "empty", "equal", "distinct", "short", "long", "url", "sparse", "runs", "bytes", "nested", "ladder", "few", "segments" };
#define NKINDS (sizeof KINDS / sizeof KINDS[0])

/* One string of at most 20,000 bytes. */
static size_t put_kind(const char *kind, size_t i, uint8_t *to)
{
    if (!strcmp(kind, "segments")) kind = KINDS[brw_mix(i / 700 + 3) % (NKINDS - 1)];
    if (!strcmp(kind, "empty")) return 0;
    if (!strcmp(kind, "equal")) return put_text(to, "all rows hold this string");
    if (!strcmp(kind, "distinct")) return (size_t)snprintf((char *)to, 60, "%zu-%zx", i * 7919 % 1000003, i);
    if (!strcmp(kind, "short")) return put_random(to, below(14));
    if (!strcmp(kind, "long")) return below(4) ? put_url(to) : put_random(to, below(20) ? below(300) : 2000 + below(18000));
    if (!strcmp(kind, "url")) return put_url(to);
    if (!strcmp(kind, "sparse")) return below(20) ? 0 : put_url(to);
    if (!strcmp(kind, "runs")) return (size_t)snprintf((char *)to, 60, "station %zu of the line", i / 300);
    if (!strcmp(kind, "bytes")) {          /* only 0x00 and 0xFF: the filler of the views and the escape */
        size_t n = below(20);
        for (size_t k = 0; k < n; k++) to[k] = below(2) ? 0xFF : 0;
        return n;
    }
    if (!strcmp(kind, "nested")) {         /* each is the start of the longer ones, but for the last byte of some */
        size_t n = below(600);
        for (size_t k = 0; k < n; k++) to[k] = (uint8_t)('a' + k % 7);
        if (n && below(5) == 0) to[n - 1] = 'z';
        return n;
    }
    if (!strcmp(kind, "ladder")) {         /* all have the same byte left when the shared ones are gone */
        size_t n = 1 + below(200);
        memset(to, 'x', n);
        return n;
    }
    size_t k = below(12);                  /* "few" */
    return k == 0 ? 0 : (size_t)snprintf((char *)to, 60, k < 6 ? "%zu" : "category %zu, a longer name", k);
}

static column make_column(const char *kind, size_t n)
{
    size_t cap = 1 << 16, len = 0;
    column c = { kind, n, xmalloc(n * sizeof(brw_sv)), xmalloc(cap) };
    size_t *end = xmalloc(n * sizeof *end);
    for (size_t i = 0; i < n; i++) {
        if (cap - len < 20000) c.bytes = realloc(c.bytes, cap *= 2);
        len += put_kind(kind, i, c.bytes + len);
        end[i] = len;
    }
    /* No bytes to spare after the last string, so that ASan sees a read past it. */
    c.bytes = realloc(c.bytes, len ? len : 1);
    for (size_t i = 0, at = 0; i < n; at = end[i++]) c.v[i] = brw_sv_make(c.bytes + at, end[i] - at);
    free(end);
    return c;
}

/* ---- plain versions ---- */

static int plain_cmp(const brw_sv *a, const brw_sv *b)
{
    size_t n = brw_min(a->len, b->len);
    int c = memcmp(brw_sv_data(a), brw_sv_data(b), n);
    return c ? c : a->len < b->len ? -1 : a->len > b->len;
}

static bool plain_contains(const brw_sv *v, const brw_sv *x)
{
    for (size_t i = 0; i + x->len <= v->len; i++) if (memcmp(brw_sv_data(v) + i, brw_sv_data(x), x->len) == 0) return true;
    return false;
}

static bool plain_test(const brw_cpred *p, const brw_sv *v)
{
    bool r = true;
    if (p->kind == BRW_P_SET) {
        r = false;
        for (uint32_t i = 0; i < p->nset; i++) r |= plain_cmp(v, &p->str[i]) == 0;
    } else if (p->kind == BRW_P_STR) {
        const brw_sv *x = p->str;
        int c = plain_cmp(v, x);
        switch (p->op1) {
        case BRW_OP_GT: r = c > 0; break;
        case BRW_OP_GE: r = c >= 0; break;
        case BRW_OP_LT: r = c < 0; break;
        case BRW_OP_LE: r = c <= 0; break;
        case BRW_OP_EQ: r = c == 0; break;
        case BRW_OP_NE: r = c != 0; break;
        case BRW_OP_BETWEEN: r = c >= 0 && plain_cmp(v, x + 1) <= 0; break;
        case BRW_OP_PREFIX: r = v->len >= x->len && memcmp(brw_sv_data(v), brw_sv_data(x), x->len) == 0; break;
        case BRW_OP_CONTAINS: r = plain_contains(v, x); break;
        case BRW_OP_NOT_CONTAINS: r = !plain_contains(v, x); break;
        }
    }
    return r != p->invert;
}

/* ---- predicates to try ---- */

#define MAX_OPERANDS 40
typedef struct {
    brw_cpred p;
    brw_sv str[MAX_OPERANDS];
    uint8_t bytes[2][64];
} trial;

static int by_bytes(const void *a, const void *b) { return plain_cmp(a, b); }

/* An operand near the data: a value, a piece of one, a changed one, or nothing like it. */
static brw_sv pick_operand(const column *c, uint8_t room[64])
{
    const brw_sv *v = &c->v[below(c->n)];
    size_t from = 0, len = v->len;
    switch (below(6)) {
    case 0: case 1: return *v;
    case 2: len = brw_min(len, 1 + below(12)); break;
    case 3: from = below(v->len + 1); len = brw_min(v->len - from, 1 + below(20)); break;
    case 4: len = brw_min(len, 40); break;
    default: return brw_sv_make(room, put_random(room, below(30)));
    }
    if (len > 60) len = 60;
    memcpy(room, brw_sv_data(v) + from, len);
    if (len && below(3) == 0) room[below(len)] ^= 1;
    if (below(4) == 0) room[len++] = (uint8_t)(below(2) ? 0 : rnd());
    return brw_sv_make(room, len);
}

static void make_trial(trial *t, const column *c, int which)
{
    memset(t, 0, sizeof *t);
    t->p.dom = BRW_DOM_STR;
    t->p.str = t->str;
    t->p.kind = BRW_P_STR;
    t->str[0] = pick_operand(c, t->bytes[0]);
    t->str[1] = pick_operand(c, t->bytes[1]);
    if (which <= BRW_OP_BETWEEN || which == BRW_OP_PREFIX || which == BRW_OP_CONTAINS || which == BRW_OP_NOT_CONTAINS) {
        t->p.op1 = (uint8_t)which;
        t->p.invert = below(4) == 0;
        if (which == BRW_OP_BETWEEN && below(4)) qsort(t->str, 2, sizeof(brw_sv), by_bytes);
    } else if (which == BRW_OP_IN) {
        t->p.kind = BRW_P_SET;
        t->p.invert = below(3) == 0;
        t->p.nset = (uint32_t)(below(8) ? 1 + below(8) : below(2) ? 0 : MAX_OPERANDS);
        for (uint32_t i = 2; i < t->p.nset; i++) t->str[i] = c->v[below(c->n)];
        qsort(t->str, t->p.nset, sizeof(brw_sv), by_bytes);
    } else {
        t->p.kind = BRW_P_ALL;
        t->p.invert = below(2);
    }
}
#define NTRIALS 12
#define NONE_YET UINT32_MAX

/* ---- encodings to force ---- */

#define ONLY(mask) (BRW_FORCE | (((1u << BRW_ENC_COUNT) - 1) & ~(uint32_t)(mask)))
#define BIT(enc) (1u << BRW_ENC_##enc)
static const struct {
    const char *name;
    uint32_t disable;
    int depth;
    int enc;              /* the encoding it must give, or -1 */
    int text;             /* BRW_TEXT_* */
} FORCED[] = {
    { "free", 0, 2, -1, BRW_TEXT_AUTO },
    { "free, depth 0", 0, 0, -1, BRW_TEXT_AUTO },
    { "free, small", 0, 2, -1, BRW_TEXT_SMALL },
    { "const", ONLY(BIT(CONST)), 2, -1, BRW_TEXT_AUTO },
    { "raw", ONLY(0), 2, BRW_ENC_STR_RAW, BRW_TEXT_AUTO },
    { "raw, packed", ONLY(BIT(BITPACK)), 2, BRW_ENC_STR_RAW, BRW_TEXT_AUTO },
    { "fsst", ONLY(BIT(FSST)), 2, BRW_ENC_FSST, BRW_TEXT_AUTO },
    { "fsst, packed", ONLY(BIT(FSST) | BIT(BITPACK)), 2, BRW_ENC_FSST, BRW_TEXT_AUTO },
    { "zstd", ONLY(BIT(ZSTD)), 2, BRW_ENC_ZSTD, BRW_TEXT_AUTO },
    { "zstd, packed", ONLY(BIT(ZSTD) | BIT(BITPACK)), 2, BRW_ENC_ZSTD, BRW_TEXT_AUTO },
    { "dict", ONLY(BIT(DICT)), 1, BRW_ENC_DICT, BRW_TEXT_AUTO },
    { "dict, front", ONLY(BIT(DICT) | BIT(FRONT)), 1, BRW_ENC_DICT, BRW_TEXT_AUTO },
    { "dict, front, packed fsst", ONLY(BIT(DICT) | BIT(FRONT) | BIT(FSST) | BIT(BITPACK)), 2, BRW_ENC_DICT, BRW_TEXT_AUTO },
    { "dict, packed fsst", ONLY(BIT(DICT) | BIT(FSST) | BIT(BITPACK)), 2, BRW_ENC_DICT, BRW_TEXT_AUTO },
    { "dict, front, zstd", ONLY(BIT(DICT) | BIT(FRONT) | BIT(ZSTD) | BIT(BITPACK)), 2, BRW_ENC_DICT, BRW_TEXT_SMALL },
    { "dict, zstd", ONLY(BIT(DICT) | BIT(ZSTD) | BIT(BITPACK)), 2, BRW_ENC_DICT, BRW_TEXT_SMALL },
    { "dict, runs", ONLY(BIT(DICT) | BIT(RLE)), 2, BRW_ENC_DICT, BRW_TEXT_AUTO },
};
#define NFORCED (sizeof FORCED / sizeof FORCED[0])

/* ZSTD refuses text without a byte, and text that shrinks so much that a reader would not trust it. */
static bool may_refuse(size_t f, size_t bytes) { return FORCED[f].enc == BRW_ENC_ZSTD && (bytes == 0 || bytes > 1 << 20); }

static size_t zstd_nodes, zstd_dicts;      /* that the tests have seen */
static void count_node(const brw_node *nd)
{
    zstd_nodes += nd->enc == BRW_ENC_ZSTD;
    zstd_dicts += nd->enc == BRW_ENC_DICT && nd->kid[1]->enc == BRW_ENC_ZSTD;
}

/* An encoded column in memory of exactly its size. */
static uint8_t *encode(const column *c, size_t f, size_t *len)
{
    brw_buf out = { 0 };
    brw_enc_opts o = { .depth = FORCED[f].depth, .disable = FORCED[f].disable, .text = FORCED[f].text };
    uint64_t before = 0x1122334455667788;       /* a node may start anywhere in the buffer */
    brw_buf_put(&out, &before, 8);
    CHECK(brw_enc_str((brw_strs){ .v = c->v, .n = c->n }, &o, &out) == 0, "%s as %s: %s", c->name, FORCED[f].name, brw_last_error());
    *len = out.len - 8;
    uint8_t *p = xmalloc(*len);
    memcpy(p, out.p + 8, *len);
    brw_buf_free(&out);
    return p;
}

/* ---- checks ---- */

static void check_views(const column *c, const brw_sv *got, const uint32_t *idx, size_t from, size_t n, const char *what)
{
    for (size_t i = 0; i < n; i++) {
        const brw_sv *want = &c->v[idx ? idx[i] : from + i];
        bool same = brw_sv_eq(&got[i], want) && plain_cmp(&got[i], want) == 0;
        CHECK(same, "%s, n = %zu, %s: row %zu", c->name, c->n, what, idx ? idx[i] : from + i);
        if (!same) return;
    }
}

static void check_reads(const column *c, const brw_node *nd, const char *what)
{
    size_t nb = brw_blocks(c->n);
    brw_sv *got = xmalloc(brw_max(c->n, 4096) * sizeof *got);
    brw_heap heap = { .cur = NULL };
    brw_str_decode(nd, 0, nb, got, &heap);
    check_views(c, got, NULL, 0, c->n, what);
    for (int k = 0; k < 5; k++) {
        size_t b0 = below(nb), some = 1 + below(brw_min(nb - b0, 4));
        brw_str_decode(nd, b0, some, got, &heap);
        check_views(c, got, NULL, b0 * BRW_BLOCK, brw_min(c->n - b0 * BRW_BLOCK, some * BRW_BLOCK), what);
    }
    uint32_t idx[4096];
    for (size_t gap = 1; gap <= 5000; gap = gap * 3 + 1) {      /* the smallest gaps repeat rows */
        size_t m = 0;
        for (size_t row = below(gap); row < c->n && m < 4096; row += gap == 1 ? below(3) : 1 + below(2 * gap)) idx[m++] = (uint32_t)row;
        brw_str_gather(nd, idx, m, got, &heap);
        check_views(c, got, idx, 0, m, what);
    }
    idx[0] = (uint32_t)c->n - 1;
    brw_str_gather(nd, idx, 1, got, &heap);
    check_views(c, got, idx, 0, 1, what);
    brw_heap_free(&heap);
    free(got);
}

/* A selection of rows, of some density that differs from block to block. */
static void make_sel(uint64_t *sel, size_t n)
{
    memset(sel, 0, brw_words(n) * 8);
    for (size_t b = 0; b < brw_blocks(n); b++) {
        static const size_t ONE_IN[] = { 0, 1, 2, 30, 500 };
        size_t one_in = ONE_IN[below(5)];
        for (size_t i = b * BRW_BLOCK; one_in && i < b * BRW_BLOCK + brw_block_len(n, b); i++) {
            if (below(one_in) == 0) sel[i / 64] |= UINT64_C(1) << (i % 64);
        }
    }
}

typedef struct { const brw_node *nd; const brw_cpred *p; const uint64_t *sel; uint64_t *words; } mask_job;
static void mask_task(void *ctx, size_t task, int worker)
{
    const mask_job *j = ctx;
    brw_str_mask(j->nd, j->p, 0, brw_blocks(j->nd->n), j->sel, j->words);
}

/* main lets threads share pairs of blocks: here they do so for the first two of four tests. */
static void check_mask(const column *c, const brw_node *nd, const trial *t, const uint8_t *want, const char *what, int which)
{
    size_t nb = brw_blocks(c->n);
    for (int k = 0; k < 4; k++) {
        size_t b0 = k < 2 ? 0 : below(nb), some = k < 2 ? nb : 1 + below(brw_min(nb - b0, 3));
        size_t row0 = b0 * BRW_BLOCK, rows = brw_min(c->n - row0, some * BRW_BLOCK), nw = brw_words(rows);
        uint64_t *sel = NULL, *got = xmalloc(nw * 8);
        if (k != 0 && k != 2) { sel = xmalloc(nw * 8); make_sel(sel, rows); }
        memset(got, 0xAA, nw * 8);
        if (k < 2) brw_parallel(4, 1, mask_task, &(mask_job){ nd, &t->p, sel, got });
        else brw_str_mask(nd, &t->p, b0, some, sel, got);
        for (size_t i = 0; i < nw * 64; i++) {
            bool bit = got[i / 64] >> (i % 64) & 1, checked = i >= rows || !sel || (sel[i / 64] >> (i % 64) & 1);
            bool expect = i < rows && want[row0 + i];
            if (sel && i < rows) {       /* a block without selected rows must give zeros */
                size_t b = i / BRW_BLOCK;
                if (!bm_any(sel + b * BRW_BLOCK_WORDS, brw_block_len(rows, b))) { checked = true; expect = false; }
            }
            if (!checked || bit == expect) continue;
            CHECK(false, "%s, n = %zu, %s: test %d (invert %d, operand of %u bytes) gives %d for row %zu, blocks %zu + %zu, sel %d",
                  c->name, c->n, what, which, t->p.invert, t->str[0].len, bit, row0 + i, b0, some, sel != NULL);
            break;
        }
        free(got);
        free(sel);
    }
}

static size_t count_distinct(const column *c)
{
    brw_sv *v = xmalloc(c->n * sizeof *v);
    size_t k = 1;
    memcpy(v, c->v, c->n * sizeof *v);
    qsort(v, c->n, sizeof *v, by_bytes);
    for (size_t i = 1; i < c->n; i++) k += plain_cmp(&v[i], &v[i - 1]) != 0;
    free(v);
    return k;
}

static void test_column(const char *kind, size_t n)
{
    column c = make_column(kind, n);
    bool few = count_distinct(&c) <= BRW_MAX_DICT;
    size_t bytes = 0;
    for (size_t i = 0; i < n; i++) bytes += c.v[i].len;
    uint8_t *file[NFORCED];
    brw_arena arena[NFORCED];
    const brw_node *nd[NFORCED];
    memset(arena, 0, sizeof arena);
    for (size_t f = 0; f < NFORCED; f++) {
        size_t len;
        file[f] = encode(&c, f, &len);
        nd[f] = brw_node_open(file[f], len, &arena[f]);
        CHECK(nd[f], "%s, n = %zu, %s: %s", kind, n, FORCED[f].name, brw_last_error());
        if (!nd[f]) exit(1);
        CHECK(nd[f]->bytes == len && nd[f]->n == n, "%s: %zu bytes", FORCED[f].name, len);
        count_node(nd[f]);
        if (FORCED[f].enc >= 0 && (few || FORCED[f].enc != BRW_ENC_DICT) && !may_refuse(f, bytes)) CHECK(nd[f]->enc == FORCED[f].enc, "%s, n = %zu, %s: got %d", kind, n, FORCED[f].name, nd[f]->enc);
        check_reads(&c, nd[f], FORCED[f].name);
    }
    uint8_t *want = xmalloc(n);
    uint64_t *words = xmalloc(brw_words(n) * 8);
    for (int round = 0; round < (n > 10000 ? 2 : 6); round++) {
        for (int which = 0; which < NTRIALS; which++) {
            trial t;
            make_trial(&t, &c, which);
            for (size_t i = 0; i < n; i++) want[i] = plain_test(&t.p, &c.v[i]);
            brw_str_test(&t.p, c.v, n, words);
            for (size_t i = 0; i < brw_words(n) * 64; i++) {
                if ((words[i / 64] >> (i % 64) & 1) == (i < n && want[i])) continue;
                CHECK(false, "%s: brw_str_test %d at %zu", kind, which, i);
                break;
            }
            for (size_t f = 0; f < NFORCED; f++) check_mask(&c, nd[f], &t, want, FORCED[f].name, which);
        }
    }
    free(want);
    free(words);
    for (size_t f = 0; f < NFORCED; f++) { brw_arena_free(&arena[f]); free(file[f]); }
    column_free(&c);
}

/* ---- FSST by itself ---- */

static void test_fsst(void)
{
    uint8_t *bytes = xmalloc(1 << 20), *packed = xmalloc(2 << 20), *back = xmalloc((16 << 20) + FSST_SLACK), one[2 * 5000];
    brw_sv v[1000];
    uint64_t off[1001], end[1001];
    for (int round = 0; round < 60; round++) {
        /* Alphabets of 1 to 256 bytes, so that symbols grow long, or escapes are common. */
        size_t n = 1 + below(1000), at = 0, letters = 1 + below(round % 2 ? 256 : 6), most = 1 + below(1000);
        for (size_t i = 0; i < n; i++) {
            size_t len = below(most);
            for (size_t k = 0; k < len; k++) bytes[at + k] = (uint8_t)(255 - below(letters));
            v[i] = brw_sv_make(bytes + at, len);
            at += len;
        }
        double ratio;
        brw_fsst_enc *e = brw_fsst_train(v, round == 0 ? 0 : n, &ratio);    /* round 0: a table without symbols */
        uint8_t table[FSST_MAX_TABLE];
        brw_fsst t;
        size_t len = brw_fsst_table_put(e, table);
        CHECK(brw_fsst_open(table, len, &t) == 0, "%s", brw_last_error());
        off[0] = 0;
        for (size_t i = 0; i < n; i++) {
            const uint8_t *p = brw_sv_data(&v[i]);
            size_t k = brw_fsst_encode(e, p, v[i].len, packed + off[i]);
            off[i + 1] = off[i] + k;
            size_t k1 = brw_fsst_encode_one(&t, p, v[i].len, one);
            CHECK(k1 == k && memcmp(one, packed + off[i], k) == 0, "round %d: the encoders differ", round);
        }
        size_t got = brw_fsst_decode(&t, packed, off, n, SIZE_MAX, back, end);
        CHECK(got == at && memcmp(back, bytes, at) == 0, "round %d: %zu bytes came back as %zu", round, at, got);
        size_t limit = 1 + below(30), from = 0;
        brw_fsst_decode(&t, packed, off, n, limit, back, end);
        for (size_t i = 0; i < n; from += v[i++].len) {
            size_t k = end[i + 1] - end[i];
            CHECK(k >= brw_min(limit, v[i].len) && memcmp(back + end[i], bytes + from, k) == 0, "round %d: limit %zu", round, limit);
        }
        free(e);
    }
    free(bytes);
    free(packed);
    free(back);
}

/* ---- corrupt bytes ---- */

static void damage(uint8_t *p, size_t len)
{
    static const uint64_t ODD[] = { 0, 1, 255, 65536, UINT32_MAX, UINT64_C(1) << 40, INT64_MAX, UINT64_MAX };
    for (size_t k = 1 + below(3); k-- > 0;) {
        /* The headers at the start and the offsets at the end get more than their share. */
        size_t part = below(3), at = part == 0 ? below(brw_min(len, 128)) : part == 1 ? len - 1 - below(brw_min(len, 512)) : below(len);
        if (below(2)) p[at] ^= (uint8_t)(1 + below(255));
        else memcpy(p + at / 8 * 8, &ODD[below(8)], brw_min(8, len - at / 8 * 8));
    }
}

/* A dictionary whose offsets are in range and rise within each block, but where every block claims all
 * of the bytes. With FSST, they decompress to more than the bytes could give. With the others, the
 * entries do not lie one after another, and views of a scan would point in front of the buffer. */
static void test_overlap(uint32_t text, uint32_t front)
{
    enum { N = 5000 };
    column c = { "overlap", N, xmalloc(N * sizeof(brw_sv)), xmalloc(N * 100) };
    for (size_t i = 0, at = 0; i < N; i++) {
        size_t len = (size_t)snprintf((char *)c.bytes + at, 100, "abcdefgh%sabcdefgh%zu", "abcdefghabcdefghabcdefghabcdefghabcdefghabcdefgh", i);
        c.v[i] = brw_sv_make(c.bytes + at, len);
        at += len;
    }
    brw_buf out = { 0 };
    brw_enc_opts o = { .depth = 2, .disable = ONLY(BIT(DICT) | text | front), .text = BRW_TEXT_SMALL };
    CHECK(brw_enc_str((brw_strs){ .v = c.v, .n = N }, &o, &out) == 0, "%s", brw_last_error());
    /* The offsets are the last node: 16 bytes of header, the base, the width, then plain numbers.
     * Only the shared bytes of each entry may follow. */
    const uint8_t *stop = out.p + out.len - (front ? N : 0);
    size_t w = 2, bytes;
    for (; w <= 4; w *= 2) {
        uint64_t width;
        bytes = brw_align8((N + 1) * w);
        memcpy(&width, stop - bytes - 8, 8);
        if (width == w) break;
    }
    CHECK(w <= 4, "the offsets were not found");
    uint8_t *off = out.p + (stop - out.p) - bytes;
    for (size_t i = 0; i < N; i++) {
        if (i % BRW_BLOCK == 0) memset(off + i * w, 0, w);
        else memcpy(off + i * w, off + N * w, w);
    }
    memset(out.p + (stop - out.p), 0, front ? N : 0);
    brw_arena arena = { NULL };
    CHECK(!brw_node_open(out.p, out.len, &arena) && strstr(brw_last_error(), "offsets"), "overlapping blocks: %s", brw_last_error());
    brw_arena_free(&arena);
    brw_buf_free(&out);
    column_free(&c);
}

static bool opens(const brw_buf *b)
{
    brw_arena arena = { NULL };
    bool ok = brw_node_open(b->p, b->len, &arena) != NULL;
    brw_arena_free(&arena);
    return ok;
}

/* Entries that share more than the one before has, and flags without a meaning. */
static void test_front(void)
{
    static const char *const TEXT[] = { "abc", "abcdef", "abd" };
    brw_sv v[3];
    for (int i = 0; i < 3; i++) v[i] = brw_sv_make((const uint8_t *)TEXT[i], strlen(TEXT[i]));
    brw_buf out = { 0 };
    brw_enc_opts o = { .depth = 1, .disable = ONLY(BIT(DICT) | BIT(FRONT)) };
    CHECK(brw_enc_str((brw_strs){ .v = v, .n = 3 }, &o, &out) == 0, "%s", brw_last_error());
    uint8_t *shared = out.p + out.len - 8;      /* the last thing in the node */
    CHECK(shared[0] == 0 && shared[1] == 3 && shared[2] == 2, "shared bytes %u %u %u", shared[0], shared[1], shared[2]);
    CHECK(opens(&out), "%s", brw_last_error());
    static const struct { int at; uint8_t shares; bool ok; } TRY[] = {
        { 0, 1, false }, { 1, 4, false }, { 1, 255, false }, { 2, 6, true }, { 2, 7, false },
    };
    for (size_t t = 0; t < sizeof TRY / sizeof TRY[0]; t++) {
        uint8_t was = shared[TRY[t].at];
        shared[TRY[t].at] = TRY[t].shares;
        CHECK(opens(&out) == TRY[t].ok, "entry %d that shares %u bytes", TRY[t].at, TRY[t].shares);
        shared[TRY[t].at] = was;
    }
    brw_buf_free(&out);

    column c = make_column("url", 3000);
    for (size_t f = 0; f < NFORCED; f++) {
        brw_enc_opts fo = { .depth = FORCED[f].depth, .disable = FORCED[f].disable, .text = FORCED[f].text };
        brw_buf b = { 0 };
        CHECK(brw_enc_str((brw_strs){ .v = c.v, .n = c.n }, &fo, &b) == 0 && opens(&b), "%s: %s", FORCED[f].name, brw_last_error());
        b.p[offsetof(brw_node_hdr, flags)] |= 2;
        CHECK(!opens(&b), "%s: an unknown flag was accepted", FORCED[f].name);
        brw_buf_free(&b);
    }
    column_free(&c);
}

static double cpu(void) { struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return (double)t.tv_sec + (double)t.tv_nsec * 1e-9; }

/* Strings chosen to make the pivots of `sort_items` as bad as they can be (McIlroy, "A Killer
 * Adversary for Quicksort"): this is the same sort on numbers, whose values are only decided when
 * they are compared. */
static uint32_t *killer, solid, candidate;
static int decide(uint32_t x, uint32_t y)
{
    if (killer[x] == NONE_YET && killer[y] == NONE_YET) killer[x == candidate ? x : y] = solid++;
    if (killer[x] == NONE_YET) candidate = x;
    else if (killer[y] == NONE_YET) candidate = y;
    return (killer[x] > killer[y]) - (killer[x] < killer[y]);
}

static void sort_killer(uint32_t *v, size_t n)
{
    while (n > 16) {
        uint32_t a = v[n / 4], b = v[n / 2], c = v[n - n / 4], t;
        uint32_t p = decide(a, b) < 0 ? (decide(b, c) < 0 ? b : decide(a, c) < 0 ? c : a) : (decide(a, c) < 0 ? a : decide(b, c) < 0 ? c : b);
        size_t lo = 0, hi = n;
        for (size_t i = 0; i < hi;) {
            int order = v[i] == p ? 0 : decide(v[i], p);
            if (order < 0) { t = v[i]; v[i++] = v[lo]; v[lo++] = t; }
            else if (order > 0) { t = v[i]; v[i] = v[--hi]; v[hi] = t; }
            else i++;
        }
        if (lo >= n - hi) { sort_killer(v + hi, n - hi); n = lo; }
        else { sort_killer(v, lo); v += hi; n -= hi; }
    }
    for (size_t i = 1; i < n; i++) for (size_t j = i; j > 0 && decide(v[j], v[j - 1]) < 0; j--) { uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
}

static void test_bad_pivots(void)
{
    enum { N = 60000 };
    uint32_t *order = xmalloc(N * sizeof *order);
    killer = xmalloc(N * sizeof *killer);
    column c = { "killer", 2 * N, xmalloc(2 * N * sizeof(brw_sv)), xmalloc(9 * N) };
    for (uint32_t i = 0; i < N; i++) { killer[i] = NONE_YET; order[i] = i; }
    sort_killer(order, N);
    for (uint32_t i = 0; i < N; i++) {
        if (killer[i] == NONE_YET) killer[i] = solid++;
        snprintf((char *)c.bytes + 9 * i, 9, "%08x", killer[i]);
        c.v[i] = c.v[N + i] = brw_sv_make(c.bytes + 9 * i, 8);
    }
    brw_buf out = { 0 };
    brw_enc_opts o = { .depth = 1, .disable = ONLY(BIT(DICT)) };
    double before = cpu();
    CHECK(brw_enc_str((brw_strs){ .v = c.v, .n = 2 * N }, &o, &out) == 0, "%s", brw_last_error());
    double took = cpu() - before;
    CHECK(took < 0.5, "sorting %d strings took %.2f s", N, took);
    brw_arena arena = { NULL };
    const brw_node *nd = brw_node_open(out.p, out.len, &arena);
    CHECK(nd && nd->enc == BRW_ENC_DICT && nd->u.dict.size == N, "%s", brw_last_error());
    for (size_t i = 1; nd && i < N; i++) CHECK(plain_cmp(&nd->u.dict.sv[i - 1], &nd->u.dict.sv[i]) < 0, "entry %zu", i);
    if (nd) check_reads(&c, nd, "killer");
    brw_arena_free(&arena);
    brw_buf_free(&out);
    free(order);
    free(killer);
    column_free(&c);
}

/* A dictionary may be larger than the text, because it is faster, but only by the 10% that
 * node_str.c allows, and by a little more where the size of the text is an estimate. */
static void test_margin(void)
{
    enum { N = 131072 };
    column c = { "margin", N, xmalloc(N * sizeof(brw_sv)), xmalloc(N * 20) };
    size_t dicts = 0;
    for (size_t round = 0; round < 60; round++) {
        size_t common = 25 + 5 * (round % 10), distinct = 20000 + 20000 * (round / 10 % 3), len = 2 + round / 30 + round % 3;
        for (size_t i = 0; i < N; i++) {
            uint64_t x = below(100) < common ? 0 : brw_mix(below(distinct));
            memcpy(c.bytes + 20 * i, &x, 8);
            c.v[i] = brw_sv_make(c.bytes + 20 * i, len);
        }
        size_t bytes[2];
        for (int k = 0; k < 2; k++) {
            brw_buf out = { 0 };
            brw_enc_opts o = { .depth = 2, .disable = k ? BIT(DICT) : 0, .text = BRW_TEXT_FAST };
            CHECK(brw_enc_str((brw_strs){ .v = c.v, .n = N }, &o, &out) == 0, "%s", brw_last_error());
            bytes[k] = out.len;
            brw_node_hdr h;
            memcpy(&h, out.p, sizeof h);
            dicts += h.enc == BRW_ENC_DICT;
            brw_buf_free(&out);
        }
        CHECK((double)bytes[0] <= 1.2 * (double)bytes[1], "%zu%% common, %zu distinct, %zu bytes long: %zu bytes, and %zu without a dictionary", common, distinct, len, bytes[0], bytes[1]);
    }
    CHECK(dicts > 10 && dicts < 50, "%zu dictionaries: the test does not see the margin", dicts);
    column_free(&c);
}

/* The slot of a null holds the string before it. A text node must not store that string again. */
static void test_nulls(const char *kind, size_t n)
{
    column c = make_column(kind, n);
    uint64_t *valid = xmalloc(brw_words(n) * 8);
    memset(valid, 0, brw_words(n) * 8);
    size_t bytes = 0;
    for (size_t i = 0; i < n; i++) {
        if (i == 0 || below(3) == 0) {
            valid[i / 64] |= UINT64_C(1) << (i % 64);
            bytes += c.v[i].len;
        } else {
            c.v[i] = c.v[i - 1];
        }
    }
    brw_sv *got = xmalloc(n * sizeof *got);
    for (size_t f = 0; f < NFORCED; f++) {
        brw_buf out = { 0 };
        brw_enc_opts o = { .depth = FORCED[f].depth, .disable = FORCED[f].disable, .text = FORCED[f].text };
        CHECK(brw_enc_str((brw_strs){ c.v, n, valid }, &o, &out) == 0, "%s as %s: %s", kind, FORCED[f].name, brw_last_error());
        brw_arena arena = { NULL };
        brw_heap heap = { .cur = NULL };
        const brw_node *nd = brw_node_open(out.p, out.len, &arena);
        CHECK(nd, "%s as %s: %s", kind, FORCED[f].name, brw_last_error());
        if (!nd) exit(1);
        bool text = nd->enc == BRW_ENC_STR_RAW || nd->enc == BRW_ENC_FSST || nd->enc == BRW_ENC_ZSTD;
        brw_str_decode(nd, 0, brw_blocks(n), got, &heap);
        for (size_t i = 0; i < n; i++) {
            bool null = !(valid[i / 64] >> (i % 64) & 1);
            CHECK(null && text ? got[i].len == 0 : brw_sv_eq(&got[i], &c.v[i]), "%s as %s: row %zu", kind, FORCED[f].name, i);
        }
        if (nd->enc == BRW_ENC_STR_RAW) CHECK(out.len <= bytes + 5 * n + 200, "%s: %zu bytes for %zu", kind, out.len, bytes);
        brw_heap_free(&heap);
        brw_arena_free(&arena);
        brw_buf_free(&out);
    }
    free(got);
    free(valid);
    column_free(&c);
}

/* ---- zstd frames ---- */

/* Text whose parts come back at distances and lengths that zstd sees and FSST does not. */
static size_t put_phrases(uint8_t *to)
{
    size_t n = 0;
    for (size_t k = 1 + below(4); k-- > 0;) {
        uint64_t phrase = below(300);
        for (int i = 0; i < 5; i++) n += (size_t)snprintf((char *)to + n, 20, "%011llx", (unsigned long long)(brw_mix(phrase * 5 + (uint64_t)i) >> 20));
    }
    return n + (size_t)snprintf((char *)to + n, 20, " %zu", below(1000));
}

static column make_phrases(size_t n)
{
    column c = { "phrases", n, xmalloc(n * sizeof(brw_sv)), xmalloc(n * 300) };
    for (size_t i = 0, at = 0; i < n; i++) {
        size_t len = put_phrases(c.bytes + at);
        c.v[i] = brw_sv_make(c.bytes + at, len);
        at += len;
    }
    return c;
}

static const brw_node *open_as(const column *c, const brw_enc_opts *o, brw_buf *out, brw_arena *a)
{
    *out = (brw_buf){ 0 };
    CHECK(brw_enc_str((brw_strs){ .v = c->v, .n = c->n }, o, out) == 0, "%s", brw_last_error());
    const brw_node *nd = brw_node_open(out->p, out->len, a);
    CHECK(nd, "%s: %s", c->name, brw_last_error());
    if (!nd) exit(1);
    return nd;
}

static size_t frames_done(const brw_node *nd)
{
    size_t k = 0;
    for (uint32_t i = 0; i < nd->u.str.frames->n; i++) k += atomic_load(&nd->u.str.frames->f[i].done);
    return k;
}

static const brw_enc_opts AS_ZSTD = { .depth = 2, .disable = ONLY(BIT(ZSTD) | BIT(BITPACK)), .text = BRW_TEXT_AUTO };

/* The bytes in the last block of a frame, or in its last string when it does not end with a block. */
static size_t last_of(const column *c, const brw_frame *f)
{
    size_t from = f->end % BRW_BLOCK && f->end < c->n ? f->end - 1 : (f->end - 1) / BRW_BLOCK * BRW_BLOCK, len = 0;
    for (size_t row = brw_max(from, f->row); row < f->end; row++) len += c->v[row].len;
    return len;
}

/* Frames end with a block, or with any string when these are long. They are of a sensible size, and
 * only those that a read needs are decompressed. */
static void test_frames(void)
{
    enum { N = 40 * BRW_BLOCK + 1 };
    column c = make_phrases(N);
    /* One string of 3 MB, longer than ten frames, and blocks without a byte in the middle. */
    size_t big = 3 << 20;
    uint8_t *text = xmalloc(big);
    for (size_t i = 0; i < big; i++) text[i] = (uint8_t)('a' + below(16));
    c.v[9 * BRW_BLOCK + 77] = brw_sv_make(text, big);
    for (size_t i = 20 * BRW_BLOCK - 1; i < 24 * BRW_BLOCK + 1; i++) c.v[i] = (brw_sv){ 0 };

    brw_buf out;
    brw_arena arena = { NULL };
    const brw_node *nd = open_as(&c, &AS_ZSTD, &out, &arena);
    CHECK(nd->enc == BRW_ENC_ZSTD, "encoding %d", nd->enc);
    const brw_frames *fr = nd->u.str.frames;
    CHECK(fr->n > 8 && frames_done(nd) == 0, "%u frames, %zu done", fr->n, frames_done(nd));
    for (uint32_t i = 0; i < fr->n; i++) {
        size_t len = fr->f[i].to - fr->f[i].from;
        CHECK(len > 128 << 10 && (i + 1 == fr->n || len - last_of(&c, &fr->f[i]) <= 256 << 10), "frame %u of %zu bytes", i, len);
        CHECK(len <= 640 << 10 || len > big, "frame %u of %zu bytes", i, len);
    }
    /* Rows at both ends of each frame, one frame after the other. */
    brw_sv got[4];
    for (uint32_t i = 0; i < fr->n; i++) {
        uint32_t a = fr->f[i].row, z = fr->f[i].end - 1, idx[4] = { a, a, brw_min(a + 1, z), z };
        brw_str_gather(nd, idx, 4, got, NULL);
        check_views(&c, got, idx, 0, 4, "frame ends");
        CHECK(frames_done(nd) == i + 1, "%zu frames done after %u", frames_done(nd), i + 1);
    }
    brw_arena_free(&arena);

    /* A length that no row has decides an equality, and the selection leaves out the rest. */
    nd = brw_node_open(out.p, out.len, &arena);
    uint64_t words[41 * BRW_BLOCK_WORDS], sel[41 * BRW_BLOCK_WORDS] = { 0 };
    brw_sv x = brw_sv_make(text, 5000);
    brw_cpred p = { .dom = BRW_DOM_STR, .kind = BRW_P_STR, .op1 = BRW_OP_EQ, .str = &x };
    brw_str_mask(nd, &p, 0, 41, NULL, words);
    CHECK(!bm_any(words, N) && frames_done(nd) == 0, "%zu frames done", frames_done(nd));
    for (int op = BRW_OP_GT; op <= BRW_OP_NOT_CONTAINS; op++) {
        if (op == BRW_OP_BETWEEN || op == BRW_OP_IN) continue;
        size_t row = 30 * BRW_BLOCK + 5;
        sel[row / 64] = UINT64_C(1) << (row % 64);
        x = c.v[row];
        p.op1 = (uint8_t)op;
        brw_str_mask(nd, &p, 0, 41, sel, words);
        CHECK((words[row / 64] >> (row % 64) & 1) == plain_test(&p, &x) && frames_done(nd) == 1, "test %d: %zu frames done", op, frames_done(nd));
    }
    check_reads(&c, nd, "frames");
    CHECK(brw_frames_check(nd->u.str.frames) == 0, "%s", brw_last_error());
    brw_arena_free(&arena);
    brw_buf_free(&out);

    /* A dictionary gets larger frames. */
    column u = make_phrases(12000);
    size_t all = 0, most = 0;
    for (size_t i = 0; i < u.n; i++) all += u.v[i].len;
    nd = open_as(&u, &(brw_enc_opts){ .depth = 1, .disable = ONLY(BIT(DICT) | BIT(ZSTD)), .text = BRW_TEXT_SMALL }, &out, &arena);
    CHECK(nd->enc == BRW_ENC_DICT && nd->kid[1]->enc == BRW_ENC_ZSTD && nd->kid[1]->u.str.frames->n == 1, "not a dictionary in one frame");
    check_reads(&u, nd, "dictionary in one frame");
    brw_arena_free(&arena);
    brw_buf_free(&out);
    nd = open_as(&u, &(brw_enc_opts){ .depth = 1, .disable = ONLY(BIT(DICT) | BIT(ZSTD)), .text = BRW_TEXT_AUTO }, &out, &arena);
    CHECK(nd->enc == BRW_ENC_DICT && nd->kid[1]->enc == BRW_ENC_ZSTD, "not a dictionary in frames");
    fr = nd->kid[1]->u.str.frames;
    for (uint32_t i = 0; i < fr->n; i++) most = brw_max(most, fr->f[i].to - fr->f[i].from);
    CHECK(fr->n > 1 && most > 512 << 10 && most < 800 << 10, "%u frames for %zu bytes, the largest has %zu", fr->n, all, most);
    check_reads(&u, nd, "dictionary in frames");
    brw_arena_free(&arena);
    brw_buf_free(&out);
    column_free(&u);
    free(text);
    column_free(&c);
}

/* Documents of some KB: a block of them would be a frame of several MB, so frames end inside of blocks. */
static void test_long_strings(void)
{
    enum { N = 3 * BRW_BLOCK + 500 };
    column c = make_phrases(N);
    size_t *len = xmalloc(N * sizeof *len), all = 0;
    for (size_t i = 0; i < N; i++) all += len[i] = i / BRW_BLOCK == 1 ? c.v[i].len : below(20) ? 2000 + below(6000) : below(3) * 300000;
    uint8_t *text = xmalloc(all + 400), *to = text;
    for (size_t at = 0; at < all;) at += put_phrases(text + at);
    for (size_t i = 0; i < N; i++) { c.v[i] = brw_sv_make(to, len[i]); to += len[i]; }

    brw_buf out;
    brw_arena arena = { NULL };
    const brw_node *nd = open_as(&c, &AS_ZSTD, &out, &arena);
    CHECK(nd->enc == BRW_ENC_ZSTD, "encoding %d", nd->enc);
    const brw_frames *fr = nd->u.str.frames;
    size_t inside = 0;
    for (uint32_t i = 0; i < fr->n; i++) {
        size_t size = fr->f[i].to - fr->f[i].from, last = last_of(&c, &fr->f[i]);
        CHECK(size <= 640 << 10 || size - last <= 256 << 10, "frame %u of %zu bytes", i, size);
        inside += fr->f[i].end % BRW_BLOCK != 0;
    }
    CHECK(inside > 20, "%zu of %u frames end inside of a block", inside, fr->n);
    /* A row needs one frame, however it is read. */
    for (size_t k = 0; k < 40; k++) {
        uint32_t row = (uint32_t)below(N);
        size_t was = frames_done(nd);
        const brw_frame *f = &fr->f[brw_frame_of(fr, row)];
        bool had = atomic_load(&f->done);
        brw_sv got;
        CHECK(row >= f->row && row < f->end, "row %u is not in its frame", row);
        brw_str_gather(nd, &row, 1, &got, NULL);
        check_views(&c, &got, &row, 0, 1, "one long string");
        CHECK(frames_done(nd) == was + !had, "%zu frames done for one row", frames_done(nd) - was);
    }
    check_reads(&c, nd, "long strings");
    CHECK(brw_frames_check(fr) == 0, "%s", brw_last_error());
    uint8_t *copy = xmalloc(all);
    CHECK(brw_frames_unpack(nd->u.str.frames, copy) == 0 && memcmp(copy, text, all) == 0, "%s", brw_last_error());
    brw_arena_free(&arena);
    nd = brw_node_open(out.p, out.len, &arena);
    CHECK(nd && brw_frames_unpack(nd->u.str.frames, copy) == 0 && memcmp(copy, text, all) == 0, "%s", brw_last_error());
    /* Which frames a selection needs. */
    uint64_t sel[4 * BRW_BLOCK_WORDS] = { 0 };
    fr = nd->u.str.frames;
    uint32_t idx[3] = { fr->f[2].end - 1, fr->f[2].end, fr->f[fr->n - 2].row };
    for (int i = 0; i < 3; i++) sel[idx[i] / 64] |= UINT64_C(1) << (idx[i] % 64);
    brw_str_ahead(nd, 0, 4, sel);
    CHECK(frames_done(nd) == 3 && atomic_load(&fr->f[2].done) && atomic_load(&fr->f[3].done) && atomic_load(&fr->f[fr->n - 2].done), "%zu frames", frames_done(nd));
    brw_str_ahead_of(nd, (uint32_t[]){ 0, idx[0], N - 1 }, 3);
    CHECK(frames_done(nd) == 5 && atomic_load(&fr->f[0].done) && atomic_load(&fr->f[fr->n - 1].done), "%zu frames", frames_done(nd));
    brw_arena_free(&arena);
    brw_buf_free(&out);
    free(copy);
    free(text);
    free(len);
    column_free(&c);
}

/* Several threads that read the same frames for the first time. */
typedef struct {
    const column *c;
    const brw_node *nd;
    atomic_int wrong;
} shared_read;

static void read_some(void *ctx, size_t task, int worker)
{
    shared_read *s = ctx;
    size_t b = brw_mix(task) % brw_blocks(s->c->n);
    brw_sv got[BRW_BLOCK];
    brw_str_decode(s->nd, b, 1, got, NULL);
    for (size_t i = 0; i < brw_block_len(s->c->n, b); i++) atomic_fetch_add(&s->wrong, !brw_sv_eq(&got[i], &s->c->v[b * BRW_BLOCK + i]));
}

static void test_frame_threads(void)
{
    column c = make_phrases(30 * BRW_BLOCK);
    for (int round = 0; round < 10; round++) {
        brw_buf out;
        brw_arena arena = { NULL };
        shared_read s = { .c = &c, .nd = open_as(&c, &AS_ZSTD, &out, &arena) };
        brw_parallel(8, 200, read_some, &s);
        CHECK(atomic_load(&s.wrong) == 0, "%d wrong strings", atomic_load(&s.wrong));
        brw_arena_free(&arena);
        brw_buf_free(&out);
    }
    column_free(&c);
}

/* What the profiles choose. */
static size_t encoded(const column *c, bool entries, uint32_t disable, int text, int *enc)
{
    brw_buf out;
    brw_arena arena = { NULL };
    const brw_node *nd = open_as(c, &(brw_enc_opts){ .depth = 2, .disable = disable, .text = text, .entries = entries }, &out, &arena);
    char is[300];
    brw_node_describe(nd, is, sizeof is);
    CHECK(text != BRW_TEXT_FAST || !strstr(is, "zstd"), "%s: 'fast' gives %s", c->name, is);
    *enc = nd->enc;
    size_t len = out.len;
    brw_arena_free(&arena);
    brw_buf_free(&out);
    return len;
}

static void test_profiles(void)
{
    int fast, best, small;
    for (size_t k = 0; k < NKINDS; k++) {
        column c = make_column(KINDS[k], 30000);
        size_t a = encoded(&c, false, 0, BRW_TEXT_FAST, &fast), b = encoded(&c, false, 0, BRW_TEXT_AUTO, &best), s = encoded(&c, false, 0, BRW_TEXT_SMALL, &small);
        CHECK((double)b <= 1.05 * (double)a && (double)s <= 1.05 * (double)b, "%s: %zu, %zu and %zu bytes", KINDS[k], a, b, s);
        column_free(&c);
    }
    column c = make_phrases(30000);
    size_t a = encoded(&c, false, 0, BRW_TEXT_FAST, &fast), b = encoded(&c, false, 0, BRW_TEXT_SMALL, &small);
    CHECK(fast == BRW_ENC_FSST && small == BRW_ENC_ZSTD && 2 * b < a, "encodings %d and %d, %zu and %zu bytes", fast, small, a, b);
    /* AUTO leaves rows to FSST, which opens single ones, and gives a dictionary to ZSTD. */
    b = encoded(&c, false, 0, BRW_TEXT_AUTO, &best);
    CHECK(best == BRW_ENC_FSST && a == b, "encoding %d for rows, %zu and %zu bytes", best, a, b);
    encoded(&c, true, BIT(DICT), BRW_TEXT_AUTO, &best);
    CHECK(best == BRW_ENC_ZSTD, "encoding %d for entries", best);
    encoded(&c, false, BIT(ZSTD), BRW_TEXT_SMALL, &small);
    CHECK(small == BRW_ENC_FSST, "encoding %d where zstd is not allowed", small);
    for (size_t i = 5000; i < 30000; i++) c.v[i] = c.v[i % 5000];
    a = encoded(&c, false, 0, BRW_TEXT_FAST, &fast), b = encoded(&c, false, 0, BRW_TEXT_AUTO, &best);
    CHECK(fast == BRW_ENC_DICT && best == BRW_ENC_DICT && 3 * b < 2 * a, "encodings %d and %d, %zu and %zu bytes", fast, best, a, b);
    column_free(&c);
    /* zstd saves a little here: too little for AUTO. */
    c = make_column("url", 30000);
    encoded(&c, true, BIT(DICT), BRW_TEXT_AUTO, &best);
    CHECK(best == BRW_ENC_FSST, "encoding %d for short addresses", best);
    column_free(&c);
    /* Rising times as text, each four times. zstd saves much against FSST, but little against a
     * dictionary, on which predicates and groups are much faster. */
    enum { TIMES = 65536 };
    c = (column){ "times", TIMES, xmalloc(TIMES * sizeof(brw_sv)), xmalloc(TIMES * 32) };
    for (size_t i = 0; i < TIMES; i++) {
        size_t t = i / 4 * 5;
        c.v[i] = brw_sv_make(c.bytes + i * 32, (size_t)snprintf((char *)c.bytes + i * 32, 32, "2013-07-14 %02zu:%02zu:%02zu", t / 3600, t / 60 % 60, t % 60));
    }
    encoded(&c, false, 0, BRW_TEXT_FAST, &fast);
    encoded(&c, false, 0, BRW_TEXT_AUTO, &best);
    encoded(&c, false, 0, BRW_TEXT_SMALL, &small);
    CHECK(fast == BRW_ENC_DICT && best == BRW_ENC_DICT && small == BRW_ENC_ZSTD, "encodings %d, %d and %d", fast, best, small);
    column_free(&c);
}

/* A ZSTD node made by hand, of n equal strings in one frame. */
static brw_buf put_by_hand(size_t n, size_t len, const uint8_t *packed, size_t size)
{
    brw_buf out = { 0 };
    uint64_t one = 1, *off = xmalloc((n + 1) * 8);
    int64_t last = (int64_t)n, end = (int64_t)size;
    size_t at = brw_node_begin(&out, BRW_ENC_ZSTD, BRW_CLS_STR, 0, n);
    for (size_t i = 0; i <= n; i++) off[i] = i * len;
    brw_buf_put(&out, &one, 8);
    brw_put_narrow(&out, &last, 1);
    brw_put_narrow(&out, &end, 1);
    brw_buf_put(&out, packed, size);
    brw_buf_pad8(&out);
    CHECK(brw_enc_num(BRW_CLS_I64, off, n + 1, &(brw_enc_opts){ .depth = 0 }, &out) == 0, "%s", brw_last_error());
    brw_node_end(&out, at);
    free(off);
    return out;
}

static void test_bad_frames(void)
{
    column c = make_phrases(8 * BRW_BLOCK);
    brw_buf out;
    brw_arena arena = { NULL };
    const brw_node *nd = open_as(&c, &AS_ZSTD, &out, &arena);
    const brw_frames *fr = nd->u.str.frames;
    uint32_t n = fr->n;
    CHECK(n >= 3, "%u frames", n);
    size_t last = (size_t)(fr->f[n - 1].packed - out.p), size = fr->f[n - 1].size;
    brw_arena_free(&arena);

    /* Bytes that do not decompress: the other frames are good, and this one gives zeros, or whatever its
     * strings are cut from, and an error to those who ask. */
    size_t refused = 0;
    brw_sv *got = xmalloc(c.n * sizeof *got);
    for (int round = 0; round < 40; round++) {
        size_t at = last + 12 + below(size - 12);
        uint8_t was = out.p[at];
        out.p[at] ^= (uint8_t)(1 + below(255));
        nd = brw_node_open(out.p, out.len, &arena);
        CHECK(nd, "%s", brw_last_error());
        size_t before = nd->u.str.frames->f[n - 1].row, good = before / BRW_BLOCK;
        CHECK(before % BRW_BLOCK == 0, "a frame of short strings ends inside of a block");
        brw_str_decode(nd, 0, good, got, NULL);
        check_views(&c, got, NULL, 0, before, "frames before a damaged one");
        CHECK(brw_frames_check(nd->u.str.frames) == 0, "%s", brw_last_error());
        brw_str_decode(nd, good, brw_blocks(c.n) - good, got, NULL);
        for (size_t i = before; i < c.n; i++) CHECK(got[i - before].len == c.v[i].len, "row %zu has %u bytes", i, got[i - before].len);
        if (brw_frames_check(nd->u.str.frames)) {
            refused++;
            for (size_t i = 0; i < c.n - before; i++)
                for (size_t k = 0; k < got[i].len; k++) CHECK(brw_sv_data(&got[i])[k] == 0, "a damaged frame gives text");
            uint8_t *all = xmalloc(nd->u.str.len);
            CHECK(brw_frames_unpack(nd->u.str.frames, all) == -1, "a damaged frame was unpacked");
            free(all);
        }
        brw_arena_free(&arena);
        out.p[at] = was;
    }
    CHECK(refused > 3, "%zu of 40 damaged frames do not decompress", refused);

    /* The table: the number of frames, then for each the string after its last one, and its end. */
    uint64_t was;
    memcpy(&was, out.p + 16, 8);
    static const uint64_t COUNT[] = { 0, 1, 9, UINT64_C(1) << 61, UINT64_MAX };
    for (size_t k = 0; k < sizeof COUNT / 8; k++) {
        memcpy(out.p + 16, &COUNT[k], 8);
        CHECK(!opens(&out), "%llu frames were accepted", (unsigned long long)COUNT[k]);
    }
    memcpy(out.p + 16, &was, 8);
    CHECK(opens(&out), "%s", brw_last_error());
    for (size_t at = 24; at < last / 8 * 8 && at < 24 + 2 * (16 + brw_align8(8 * n)) && at < (size_t)(out.len); at++) {
        /* Any change in the table is either refused or harmless. */
        out.p[at] ^= 0x15;
        nd = brw_node_open(out.p, out.len, &arena);
        if (nd) brw_str_decode(nd, 0, brw_blocks(nd->n), got, NULL);
        brw_arena_free(&arena);
        out.p[at] ^= 0x15;
    }
    brw_buf_free(&out);
    free(got);
    column_free(&c);

    /* A small file must not ask for much memory: up to 1 MB more than 256 times the frames. */
    enum { N = 5000 };
    static const struct { size_t len; bool ok; } TRY[] = { { 100, true }, { 200, true }, { 260, false }, { 6000, false } };
    for (size_t t = 0; t < sizeof TRY / sizeof TRY[0]; t++) {
        size_t bytes = N * TRY[t].len, cap = ZSTD_compressBound(bytes);
        uint8_t *text = xmalloc(bytes), *packed = xmalloc(cap);
        memset(text, 'x', bytes);
        size_t k = ZSTD_compress(packed, cap, text, bytes, 3);
        brw_buf b = put_by_hand(N, TRY[t].len, packed, k);
        CHECK(opens(&b) == TRY[t].ok, "%zu bytes of text in a node of %zu", bytes, b.len);
        brw_buf_free(&b);
        /* A frame that holds more or less than its strings have. */
        b = put_by_hand(N, TRY[t].len + 1, packed, k);
        CHECK(!opens(&b), "a frame that is too short was accepted");
        brw_buf_free(&b);
        b = put_by_hand(N, TRY[t].len - 1, packed, k);
        CHECK(!opens(&b), "a frame that is too long was accepted");
        brw_buf_free(&b);
        /* The writer keeps to the limit too. */
        column e = { "x", N, xmalloc(N * sizeof(brw_sv)), text };
        for (size_t i = 0; i < N; i++) e.v[i] = brw_sv_make(text + i * TRY[t].len, TRY[t].len);
        nd = open_as(&e, &AS_ZSTD, &b, &arena);
        CHECK((nd->enc == BRW_ENC_ZSTD) == TRY[t].ok, "%zu bytes of text are written as %d", bytes, nd->enc);
        brw_arena_free(&arena);
        brw_buf_free(&b);
        column_free(&e);
        free(packed);
    }
}

/* Use whatever opens. Only a sanitizer or a crash can tell that something is wrong. */
static size_t test_corrupt(const char *kind, size_t n, int rounds)
{
    column c = make_column(kind, n);
    size_t opened = 0, nb = brw_blocks(n);
    brw_sv *got = xmalloc(n * sizeof *got);
    uint64_t *words = xmalloc(brw_words(n) * 8), *sel = xmalloc(brw_words(n) * 8), sum = 0;
    for (size_t f = 0; f < NFORCED; f++) {
        size_t len;
        uint8_t *file = encode(&c, f, &len);
        for (int round = 0; round < rounds; round++) {
            size_t part = below(8) ? len : below(len);
            uint8_t *p = xmalloc(part);
            memcpy(p, file, part);
            if (part && (part == len || below(2))) damage(p, part);
            brw_arena arena = { NULL };
            brw_heap heap = { .cur = NULL };
            const brw_node *nd = brw_node_open(p, part, &arena);
            if (nd && nd->cls == BRW_CLS_STR && nd->n <= n) {
                opened++;
                size_t blocks = brw_blocks(nd->n);
                brw_str_decode(nd, 0, blocks, got, &heap);
                for (size_t i = 0; i < nd->n; i++) sum += got[i].len ? brw_sv_hash(&got[i]) : 0;
                uint32_t idx[300];
                size_t m = 0;
                for (size_t row = below(20); row < nd->n && m < 300; row += below(30)) idx[m++] = (uint32_t)row;
                brw_str_gather(nd, idx, m, got, &heap);
                for (size_t i = 0; i < m; i++) sum += got[i].len ? brw_sv_hash(&got[i]) : 0;
                for (int which = 0; which < NTRIALS; which++) {
                    trial t;
                    make_trial(&t, &c, which);
                    make_sel(sel, nd->n);
                    brw_str_mask(nd, &t.p, 0, blocks, below(2) ? sel : NULL, words);
                    if (blocks == nb) brw_str_mask(nd, &t.p, nb - 1, 1, NULL, words);
                    sum += words[0];
                }
            }
            brw_heap_free(&heap);
            brw_arena_free(&arena);
            free(p);
        }
        free(file);
    }
    if (sum == 1) printf("(unlikely)\n");       /* the reads must not be optimized away */
    free(got);
    free(words);
    free(sel);
    column_free(&c);
    return opened;
}

/* ---- speed ---- */

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

/* Best time of several runs, in seconds. */
#define BEST(out, ...) do { \
        out = 1e9; \
        for (int run_ = 0; run_ < 9; run_++) { \
            double t_ = now(); \
            __VA_ARGS__; \
            t_ = now() - t_; \
            if (t_ < out) out = t_; \
        } \
    } while (0)

static column load_column(const char *path, size_t most)
{
    FILE *f = fopen(path, "rb");
    uint64_t n = 0;
    if (!f || fread(&n, 8, 1, f) != 1) { printf("cannot read %s\n", path); exit(1); }
    uint32_t *len = xmalloc(n * 4);
    size_t total = 0, k = brw_min(n, most);
    if (fread(len, 4, n, f) != n) exit(1);
    for (size_t i = 0; i < k; i++) total += len[i];
    column c = { path, k, xmalloc(k * sizeof(brw_sv)), xmalloc(total) };
    if (fread(c.bytes, 1, total, f) != total) exit(1);
    for (size_t i = 0, at = 0; i < k; at += len[i++]) c.v[i] = brw_sv_make(c.bytes + at, len[i]);
    free(len);
    fclose(f);
    return c;
}

static void bench(const column *c)
{
    size_t n = c->n, bytes = 0, nb = brw_blocks(n);
    for (size_t i = 0; i < n; i++) bytes += c->v[i].len;
    printf("%s: %zu strings, %.1f bytes on average\n", c->name, n, (double)bytes / (double)n);

    double ratio, train, comp;
    brw_fsst_enc *e = NULL;
    BEST(train, free(e); e = brw_fsst_train(c->v, n, &ratio));
    uint8_t *packed = xmalloc(2 * bytes);
    size_t len = 0;
    BEST(comp, len = 0; for (size_t i = 0; i < n; i++) len += brw_fsst_encode(e, brw_sv_data(&c->v[i]), c->v[i].len, packed + len));
    printf("  fsst: ratio %.2f, train %.2f ms, compress %.0f MB/s\n", (double)bytes / (double)len, train * 1e3, (double)bytes / comp / 1e6);
    free(packed);
    free(e);

    brw_sv *got = xmalloc(n * sizeof *got);
    uint64_t *words = xmalloc(brw_words(n) * 8);
    uint32_t idx[1000];
    for (size_t i = 0; i < 1000; i++) idx[i] = (uint32_t)(i * n / 1000);
    static const struct { const char *name; uint32_t disable; int depth, text; } HOW[] = {
        { "fast", 0, 2, BRW_TEXT_FAST },
        { "auto", 0, 2, BRW_TEXT_AUTO },
        { "small", 0, 2, BRW_TEXT_SMALL },
        { "str", BIT(DICT) | BIT(FSST) | BIT(ZSTD), 2, BRW_TEXT_FAST },
        { "fsst", BRW_FORCE | BIT(DICT), 2, BRW_TEXT_FAST },
        { "zstd", BRW_FORCE | BIT(DICT) | BIT(FSST), 2, BRW_TEXT_SMALL },
        { "dict", BRW_FORCE, 2, BRW_TEXT_FAST },
        { "dictz", BRW_FORCE, 2, BRW_TEXT_SMALL },
    };
    for (size_t h = 0; h < sizeof HOW / sizeof HOW[0]; h++) {
        brw_buf out = { 0 };
        brw_enc_opts o = { .depth = HOW[h].depth, .disable = HOW[h].disable, .text = HOW[h].text };
        double enc = now();
        if (brw_enc_str((brw_strs){ .v = c->v, .n = n }, &o, &out)) exit(1);
        enc = now() - enc;
        brw_arena arena = { NULL };
        const brw_node *nd = NULL;
        double t;
        BEST(t, brw_arena_free(&arena); nd = brw_node_open(out.p, out.len, &arena));
        char text[200];
        brw_node_describe(nd, text, sizeof text);
        printf("  %-6s %-46s %9zu bytes, encode %5.1f ms, open %6.1f us\n", HOW[h].name, text, out.len, enc * 1e3, t * 1e6);
        check_reads(c, nd, HOW[h].name);
        BEST(t, brw_heap heap = { .cur = NULL }; brw_str_decode(nd, 0, nb, got, &heap); brw_heap_free(&heap));
        printf("    decode %.0f us (%.0f MB/s)", t * 1e6, (double)bytes / t / 1e6);
        BEST(t, brw_heap heap = { .cur = NULL }; brw_str_gather(nd, idx, 1000, got, &heap); brw_heap_free(&heap));
        printf(", gather 1000: %.0f us", t * 1e6);
        BEST(t, brw_heap heap = { .cur = NULL }; for (int i = 0; i < 1000; i++) brw_str_gather(nd, &idx[i], 1, got, &heap); brw_heap_free(&heap));
        printf(", one by one: %.0f us\n    masks, us:", t * 1e6);
        brw_sv x[9] = { c->v[n / 3], brw_sv_make((const uint8_t *)"google", 6), brw_sv_make((const uint8_t *)"http://", 7),
                        brw_sv_make((const uint8_t *)"q", 1), brw_sv_make((const uint8_t *)"zzz", 3) };
        for (int i = 5; i < 9; i++) x[i] = c->v[n / 9 * (size_t)i];
        qsort(x + 5, 4, sizeof *x, by_bytes);
        const struct { const char *name; int kind, op; const brw_sv *str; uint32_t nset; } Q[] = {
            { "=", BRW_P_STR, BRW_OP_EQ, x, 0 },       { "<>", BRW_P_STR, BRW_OP_NE, x, 0 },
            { "<", BRW_P_STR, BRW_OP_LT, x, 0 },       { "prefix", BRW_P_STR, BRW_OP_PREFIX, x + 2, 0 },
            { "in 4", BRW_P_SET, 0, x + 5, 4 },        { "contains 'google'", BRW_P_STR, BRW_OP_CONTAINS, x + 1, 0 },
            { "'http://'", BRW_P_STR, BRW_OP_CONTAINS, x + 2, 0 }, { "'zzz'", BRW_P_STR, BRW_OP_CONTAINS, x + 4, 0 },
        };
        for (size_t q = 0; q < sizeof Q / sizeof Q[0]; q++) {
            brw_cpred p = { .dom = BRW_DOM_STR, .kind = (uint8_t)Q[q].kind, .op1 = (uint8_t)Q[q].op, .str = Q[q].str, .nset = Q[q].nset };
            BEST(t, brw_str_mask(nd, &p, 0, nb, NULL, words));
            printf(" %s %.0f (%zu)", Q[q].name, t * 1e6, bm_count(words, n));
        }
        brw_cpred p = { .dom = BRW_DOM_STR, .kind = BRW_P_STR, .op1 = BRW_OP_EQ, .str = x };
        BEST(t, for (size_t b = 0; b < nb; b++) brw_str_mask(nd, &p, b, 1, NULL, words));
        printf(", = block by block %.0f", t * 1e6);
        p.op1 = BRW_OP_CONTAINS;
        p.str = x + 1;
        BEST(t, for (size_t b = 0; b < nb; b++) brw_str_mask(nd, &p, b, 1, NULL, words));
        printf(", 'google' block by block %.0f\n", t * 1e6);
        brw_arena_free(&arena);
        brw_buf_free(&out);
    }
    free(got);
    free(words);
}

/* Views that move to a heap: neighbours that point to the same bytes share their copy. */
static void test_keep(void)
{
    enum { N = 3000 };
    uint8_t bytes[100];
    brw_sv was[N], v[N];
    brw_heap heap = { .cur = NULL };
    put_random(bytes, sizeof bytes);
    for (size_t i = 0; i < N; i++) {
        was[i] = i % 3 ? was[i - 1] : brw_sv_make(bytes + below(50), below(50));
        if (i % 9 == 1) was[i].len -= was[i].len > 13;       /* the same place, and shorter */
    }
    memcpy(v, was, sizeof v);
    CHECK(brw_views_keep(v, N, &heap) == 0, "%s", brw_last_error());
    for (size_t i = 0; i < N; i++) {
        CHECK(brw_sv_eq(&v[i], &was[i]) && (v[i].len <= 12 || v[i].ptr != was[i].ptr), "view %zu", i);
        if (i > 0 && v[i].len > 12 && was[i].ptr == was[i - 1].ptr && was[i].len == was[i - 1].len) CHECK(v[i].ptr == v[i - 1].ptr, "two copies for view %zu", i);
    }
    brw_heap_free(&heap);
}

/* ---- FSST direct search & LIKE DFA oracle tests ---- */

/* Independent RFC 3629 UTF-8 code-point length at s[0..rem), or 0 if invalid. */
static size_t oracle_utf8_len(const uint8_t *s, size_t rem)
{
    if (rem == 0) return 0;
    uint8_t b0 = s[0];
    if (b0 <= 0x7F) return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (rem < 2) return 0;
        return (s[1] & 0xC0) == 0x80 ? 2 : 0;
    }
    if (b0 == 0xE0) {
        if (rem < 3) return 0;
        return (s[1] >= 0xA0 && s[1] <= 0xBF && (s[2] & 0xC0) == 0x80) ? 3 : 0;
    }
    if ((b0 >= 0xE1 && b0 <= 0xEC) || b0 == 0xEE || b0 == 0xEF) {
        if (rem < 3) return 0;
        return ((s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) ? 3 : 0;
    }
    if (b0 == 0xED) {
        if (rem < 3) return 0;
        return (s[1] >= 0x80 && s[1] <= 0x9F && (s[2] & 0xC0) == 0x80) ? 3 : 0;
    }
    if (b0 == 0xF0) {
        if (rem < 4) return 0;
        return (s[1] >= 0x90 && s[1] <= 0xBF && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) ? 4 : 0;
    }
    if (b0 >= 0xF1 && b0 <= 0xF3) {
        if (rem < 4) return 0;
        return ((s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) ? 4 : 0;
    }
    if (b0 == 0xF4) {
        if (rem < 4) return 0;
        return (s[1] >= 0x80 && s[1] <= 0x8F && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) ? 4 : 0;
    }
    return 0;
}

/* Independent DP SQL LIKE oracle matching RFC 3629 UTF-8 `_` when is_utf8 is true. */
static bool oracle_like(const uint8_t *pat, size_t plen, bool is_utf8, const uint8_t *s, size_t slen)
{
    uint8_t *dp = xmalloc((plen + 1) * (slen + 1));
    memset(dp, 0, (plen + 1) * (slen + 1));
    dp[0] = 1;
    for (size_t i = 0; i < plen; i++) {
        uint8_t pc = pat[i];
        uint8_t *cur = dp + i * (slen + 1);
        uint8_t *nxt = dp + (i + 1) * (slen + 1);
        if (pc == '%') {
            bool seen = false;
            for (size_t j = 0; j <= slen; j++) {
                if (cur[j]) seen = true;
                if (seen) nxt[j] = 1;
            }
        } else if (pc == '_') {
            for (size_t j = 0; j < slen; j++) {
                if (!cur[j]) continue;
                size_t step = is_utf8 ? oracle_utf8_len(s + j, slen - j) : 1;
                if (step > 0 && j + step <= slen) nxt[j + step] = 1;
            }
        } else {
            for (size_t j = 0; j < slen; j++) {
                if (cur[j] && s[j] == pc) nxt[j + 1] = 1;
            }
        }
    }
    bool ok = dp[plen * (slen + 1) + slen] != 0;
    free(dp);
    return ok;
}

static bool oracle_contains(const uint8_t *s, size_t slen, const uint8_t *p, size_t plen)
{
    if (plen == 0) return true;
    if (plen > slen) return false;
    for (size_t i = 0; i + plen <= slen; i++) {
        if (memcmp(s + i, p, plen) == 0) return true;
    }
    return false;
}

static bool oracle_prefix(const uint8_t *s, size_t slen, const uint8_t *p, size_t plen)
{
    return plen <= slen && (plen == 0 || memcmp(s, p, plen) == 0);
}

/* Decode a single FSST row using the exact reference rule (lone trailing 0xFF = nothing, len[c]==0 = 0 bytes). */
static size_t oracle_fsst_decode_one(const brw_fsst *t, const uint8_t *p, const uint8_t *stop, uint8_t *out)
{
    size_t n = 0;
    while (p < stop) {
        uint8_t c = *p++;
        if (c == FSST_ESC) {
            if (p == stop) break;
            out[n++] = *p++;
        } else {
            uint8_t k = t->len[c];
            if (k) {
                memcpy(out + n, &t->sym[c], k);
                n += k;
            }
        }
    }
    return n;
}

static void fsst_put_sym(brw_fsst *t, uint8_t code, const char *s, uint8_t len)
{
    t->len[code] = len;
    t->sym[code] = 0;
    memcpy(&t->sym[code], s, len);
}

static void test_fsst_search_contains_prefix_edges(void)
{
    /* Crafted symbol table exercising:
     * - multi-byte symbols (1..8 bytes)
     * - unused codes (len[c] == 0), e.g., codes 200..254
     * - 0x00 and 0xFF literal bytes inside symbols
     * - cross-symbol patterns of 2..8 symbols
     * - overlapping symbols ("aa", "ab", "ba")
     */
    brw_fsst t;
    memset(&t, 0, sizeof t);
    fsst_put_sym(&t, 0, "g", 1);
    fsst_put_sym(&t, 1, "oo", 2);
    fsst_put_sym(&t, 2, "gle/", 4);
    fsst_put_sym(&t, 3, "google.c", 8);
    fsst_put_sym(&t, 4, "goo", 3);
    fsst_put_sym(&t, 5, "a", 1);
    fsst_put_sym(&t, 6, "aa", 2);
    fsst_put_sym(&t, 7, "ab", 2);
    fsst_put_sym(&t, 8, "ba", 2);
    fsst_put_sym(&t, 9, "bc", 2);
    fsst_put_sym(&t, 10, "01234567", 8);
    fsst_put_sym(&t, 11, "89abcdef", 8);
    fsst_put_sym(&t, 12, "xyz", 3);
    fsst_put_sym(&t, 13, "\x00\xff\x00", 3);
    fsst_put_sym(&t, 14, "\xff", 1);
    fsst_put_sym(&t, 15, "\x00", 1);
    fsst_put_sym(&t, 16, "http://", 7);
    fsst_put_sym(&t, 17, "https://", 8);
    fsst_put_sym(&t, 18, "www.", 4);
    fsst_put_sym(&t, 19, "Q", 1);
    fsst_put_sym(&t, 20, "Z", 1);
    /* Codes 21..254 are unused (len[c] == 0). */

    /* Build rows with exact-size buffer (zero slack past off[rows]) so ASan catches over-reads. */
    enum { NROWS = 200 };
    uint8_t *enc[NROWS];
    size_t elen[NROWS];
    uint8_t *dec[NROWS];
    size_t dlen[NROWS];
    size_t total = 0;

    static const uint8_t R0[] = { 0 };                                      /* empty */
    static const uint8_t R1[] = { 4, 2 };                                   /* "goo"+"gle/" = "google/" */
    static const uint8_t R2[] = { 0, 1, 2 };                                /* "g"+"oo"+"gle/" */
    static const uint8_t R3[] = { 3 };                                      /* whole[3] = "google.c" */
    static const uint8_t R4[] = { 255, 'g', 255, 'o', 255, 'o', 2 };        /* escapes + cross-sym */
    static const uint8_t R5[] = { 255, 'x', 3 };                            /* escape THEN whole[c] (tests sentinel!) */
    static const uint8_t R6[] = { 255, 'g', 255 };                          /* lone trailing 0xFF */
    static const uint8_t R7[] = { 255 };                                    /* single lone 0xFF */
    static const uint8_t R8[] = { 200, 4, 201, 2, 202 };                    /* unused len==0 codes */
    static const uint8_t R9[] = { 200, 201, 202 };                          /* only unused codes -> "" */
    static const uint8_t R10[] = { 5, 6, 5 };                               /* "aaaa" */
    static const uint8_t R11[] = { 7, 7, 7, 9 };                            /* "abababbc" */
    static const uint8_t R12[] = { 7, 7, 9 };                               /* "ababbc" */
    static const uint8_t R13[] = { 5, 8, 8, 9 };                            /* "abababc" */
    static const uint8_t R14[] = { 13, 14, 15, 255, 0xFF, 255, 0x00 };      /* 0x00 and 0xFF */
    static const uint8_t R15[] = { 16, 18, 3 };                             /* "http://www.google.c" */
    static const uint8_t R16[] = { 17, 255, 'w', 255, 'w', 255, 'w', 255, '.' };
    static const uint8_t R17[] = { 255, 'h', 255, 't', 255, 't', 255, 'p', 255, ':', 255, '/', 255, '/' };
    static const uint8_t R18[] = { 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 10, 11 }; /* 128B */
    static const uint8_t R19[] = { 255, '0', 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 10, 11, 255 };
    static const uint8_t R20[] = { 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20 };

    const struct { const uint8_t *p; size_t n; } FIXED[] = {
        { R0, 0 }, { R1, sizeof R1 }, { R2, sizeof R2 }, { R3, sizeof R3 }, { R4, sizeof R4 },
        { R5, sizeof R5 }, { R6, sizeof R6 }, { R7, sizeof R7 }, { R8, sizeof R8 }, { R9, sizeof R9 },
        { R10, sizeof R10 }, { R11, sizeof R11 }, { R12, sizeof R12 }, { R13, sizeof R13 }, { R14, sizeof R14 },
        { R15, sizeof R15 }, { R16, sizeof R16 }, { R17, sizeof R17 }, { R18, sizeof R18 }, { R19, sizeof R19 },
        { R20, sizeof R20 },
    };
    const size_t nfixed = sizeof FIXED / sizeof FIXED[0];
    for (size_t i = 0; i < NROWS; i++) {
        if (i < nfixed) {
            elen[i] = FIXED[i].n;
            enc[i] = xmalloc(elen[i] ? elen[i] : 1);
            if (elen[i]) memcpy(enc[i], FIXED[i].p, elen[i]);
        } else {
            size_t k = below(40);
            enc[i] = xmalloc(k ? k : 1);
            size_t at = 0;
            while (at < k) {
                if (below(5) == 0) {
                    enc[i][at++] = FSST_ESC;
                    if (at < k && below(6) != 0) enc[i][at++] = (uint8_t)(below(4) == 0 ? (below(2) ? 0x00 : 0xFF) : 'a' + below(26));
                } else if (below(10) == 0) {
                    enc[i][at++] = (uint8_t)(21 + below(234)); /* unused code */
                } else {
                    enc[i][at++] = (uint8_t)below(21);
                }
            }
            elen[i] = at;
        }
        dec[i] = xmalloc(elen[i] * 8 + 16);
        dlen[i] = oracle_fsst_decode_one(&t, enc[i], enc[i] + elen[i], dec[i]);
        total += elen[i];
    }
    uint8_t *data = xmalloc(total ? total : 1);
    uint64_t off[NROWS + 1];
    off[0] = 0;
    for (size_t i = 0; i < NROWS; i++) {
        if (elen[i]) memcpy(data + off[i], enc[i], elen[i]);
        off[i + 1] = off[i] + elen[i];
    }

    /* CONTAINS length sweep: 1, 2, 3, 6, 7, 8, 9, 15, 16, 31, 32, 63, 64, 65, 128, 256 (plus m==0 via brw_str_mask). */
    static const size_t LENS[] = { 1, 2, 3, 6, 7, 8, 9, 15, 16, 31, 32, 63, 64, 65, 128, 256 };
    uint8_t pat_buf[256];
    uint64_t words[brw_words(NROWS)], sel[brw_words(NROWS)];
    brw_heap heap = { .cur = NULL };
    for (size_t li = 0; li < sizeof LENS / sizeof LENS[0]; li++) {
        size_t m = LENS[li];
        /* Build up to 5 patterns of length m covering repeating digits, "google", "aaaa", "abababc", 0x00/0xFF. */
        for (int variant = 0; variant < 5; variant++) {
            if (variant == 0) {
                for (size_t k = 0; k < m; k++) pat_buf[k] = (uint8_t)("0123456789abcdef"[k % 16]);
            } else if (variant == 1) {
                for (size_t k = 0; k < m; k++) pat_buf[k] = (uint8_t)("google.c"[k % 8]);
            } else if (variant == 2) {
                memset(pat_buf, 'a', m);
            } else if (variant == 3) {
                for (size_t k = 0; k < m; k++) pat_buf[k] = (uint8_t)(k + 1 == m ? 'c' : (k % 2 ? 'b' : 'a'));
            } else {
                for (size_t k = 0; k < m; k++) pat_buf[k] = (uint8_t)(k % 2 ? 0xFF : 0x00);
            }
            brw_fsst_shift_and sa;
            brw_fsst_shift_and_build(&t, pat_buf, m, &sa);
            CHECK(sa.m == (m > 64 ? 64 : m), "m=%zu", m);
            CHECK(sa.is_prefix_filter == (m > 64), "prefix_filter mismatch for m=%zu", m);
            CHECK(sa.use_sentinel == (m >= 2 && m <= 63), "sentinel mismatch for m=%zu", m);

            for (size_t i = 0; i < NROWS; i++) {
                bool want = oracle_contains(dec[i], dlen[i], pat_buf, m);
                bool got = brw_fsst_shift_and_match_one(&sa, &t, data + off[i], data + off[i + 1], &heap);
                CHECK(got == want, "shift_and_match_one m=%zu var=%d row=%zu: got %d want %d", m, variant, i, got, want);
            }
            /* Block scan with sel == NULL */
            memset(words, 0xAA, sizeof words);
            brw_fsst_shift_and_mask_block(&sa, &t, data, off, NROWS, NULL, &heap, words);
            for (size_t i = 0; i < brw_words(NROWS) * 64; i++) {
                bool want = i < NROWS && oracle_contains(dec[i], dlen[i], pat_buf, m);
                bool got = (words[i / 64] >> (i % 64)) & 1;
                CHECK(got == want, "shift_and_mask_block m=%zu var=%d row=%zu", m, variant, i);
            }
            /* Block scan & sparse scan with sparse sel (including skipping rows that contain trigger bytes). */
            memset(sel, 0, sizeof sel);
            for (size_t i = 0; i < NROWS; i++) if (i % 7 == 0 || i == 5 || i == 6 || i == 19) sel[i / 64] |= UINT64_C(1) << (i % 64);
            memset(words, 0xAA, sizeof words);
            brw_fsst_shift_and_mask_block(&sa, &t, data, off, NROWS, sel, &heap, words);
            for (size_t i = 0; i < NROWS; i++) {
                if (!((sel[i / 64] >> (i % 64)) & 1)) continue;
                bool want = oracle_contains(dec[i], dlen[i], pat_buf, m);
                bool got = (words[i / 64] >> (i % 64)) & 1;
                CHECK(got == want, "shift_and_mask_block sel m=%zu var=%d row=%zu", m, variant, i);
            }
            memset(words, 0xAA, sizeof words);
            brw_fsst_shift_and_mask_sparse(&sa, &t, data, off, NROWS, sel, &heap, words);
            for (size_t i = 0; i < NROWS; i++) {
                if (!((sel[i / 64] >> (i % 64)) & 1)) continue;
                bool want = oracle_contains(dec[i], dlen[i], pat_buf, m);
                bool got = (words[i / 64] >> (i % 64)) & 1;
                CHECK(got == want, "shift_and_mask_sparse m=%zu var=%d row=%zu", m, variant, i);
            }
        }
    }

    /* Extra specific sentinel test: escape byte followed by whole[3] ("google.c") with m = 6 ("google"). */
    {
        brw_fsst_shift_and sa;
        brw_fsst_shift_and_build(&t, (const uint8_t *)"google", 6, &sa);
        CHECK(sa.use_sentinel == 1 && sa.whole[3] == 1, "expected sentinel mode and whole[3]=1");
        CHECK(brw_fsst_shift_and_match_one(&sa, &t, R5, R5 + sizeof R5, &heap) == true, "escape before whole[c] failed");
        CHECK(brw_fsst_shift_and_match_one(&sa, &t, R1, R1 + sizeof R1, &heap) == true, "goo+gle/ failed");
        CHECK(brw_fsst_shift_and_match_one(&sa, &t, R2, R2 + sizeof R2, &heap) == true, "g+oo+gle/ failed");
        CHECK(brw_fsst_shift_and_match_one(&sa, &t, R4, R4 + sizeof R4, &heap) == true, "esc+gle/ failed");
        CHECK(brw_fsst_shift_and_match_one(&sa, &t, R6, R6 + sizeof R6, &heap) == false, "lone trailing 0xFF");
        CHECK(brw_fsst_shift_and_match_one(&sa, &t, R8, R8 + sizeof R8, &heap) == true, "unused codes around match");
        /* Test ntrig > 4 path too: single-byte pattern 'o' hits multiple codes or add more below. */
        brw_fsst_shift_and_build(&t, (const uint8_t *)"a", 1, &sa);
        CHECK(sa.m == 1 && sa.use_sentinel == 0, "m==1");
        for (size_t i = 0; i < NROWS; i++) {
            CHECK(brw_fsst_shift_and_match_one(&sa, &t, data + off[i], data + off[i + 1], NULL) == oracle_contains(dec[i], dlen[i], (const uint8_t *)"a", 1),
                  "m==1 row %zu", i);
        }
    }

    /* PREFIX tests: 1B, exact symbol, cross-symbol, escape inside prefix, unused code, longer than string, 0x00/0xFF. */
    static const char *const PREFIXES[] = {
        "h", "http://", "https://", "http://www.", "http://www.google.c", "http://www.google.com/long",
        "g", "goo", "google/", "google.c", "aaa", "abab", "abababc", "0123456789abcdef",
    };
    for (size_t pi = 0; pi < sizeof PREFIXES / sizeof PREFIXES[0]; pi++) {
        const uint8_t *pat = (const uint8_t *)PREFIXES[pi];
        size_t plen = strlen(PREFIXES[pi]);
        brw_fsst_prefix px;
        brw_fsst_prefix_build(&t, pat, plen, &px);
        for (size_t i = 0; i < NROWS; i++) {
            bool want = oracle_prefix(dec[i], dlen[i], pat, plen);
            bool got = brw_fsst_prefix_match_one(&px, &t, data + off[i], data + off[i + 1]);
            CHECK(got == want, "prefix '%s' row %zu: got %d want %d", PREFIXES[pi], i, got, want);
        }
        brw_fsst_prefix_mask_block(&px, &t, data, off, NROWS, NULL, words);
        for (size_t i = 0; i < NROWS; i++) {
            CHECK(((words[i / 64] >> (i % 64)) & 1) == oracle_prefix(dec[i], dlen[i], pat, plen), "prefix mask '%s' row %zu", PREFIXES[pi], i);
        }
        memset(sel, 0, sizeof sel);
        for (size_t i = 0; i < NROWS; i += 5) sel[i / 64] |= UINT64_C(1) << (i % 64);
        brw_fsst_prefix_mask_block(&px, &t, data, off, NROWS, sel, words);
        for (size_t i = 0; i < NROWS; i += 5) {
            CHECK(((words[i / 64] >> (i % 64)) & 1) == oracle_prefix(dec[i], dlen[i], pat, plen), "prefix sel '%s' row %zu", PREFIXES[pi], i);
        }
    }
    /* Prefix with 0x00 and 0xFF */
    {
        static const uint8_t BP[] = { 0x00, 0xFF, 0x00, 0xFF };
        brw_fsst_prefix px;
        brw_fsst_prefix_build(&t, BP, sizeof BP, &px);
        for (size_t i = 0; i < NROWS; i++) {
            CHECK(brw_fsst_prefix_match_one(&px, &t, data + off[i], data + off[i + 1]) == oracle_prefix(dec[i], dlen[i], BP, sizeof BP),
                  "binary prefix row %zu", i);
        }
    }

    /* Clean up */
    brw_heap_free(&heap);
    free(data);
    for (size_t i = 0; i < NROWS; i++) { free(enc[i]); free(dec[i]); }
}

static void test_like_and_dfa(void)
{
    static const char *const PATS[] = {
        "", "%", "%%", "%%%", "abc", "abc%", "%abc", "%abc%", "%%abc%%",
        "%a%b%", "%a%b%c%", "a%b", "%aba", "_", "__", "___", "a_b", "_%", "%_",
        "a_b%c_d", "%a_b%", "h%://%.c_m", "____", "\xc3\xa9_x", "%\xf0\x9f\x98\x80%",
        /* > Q_MAX = 64 states (both KMP %-only and _ NFA subset construction) */
        "%abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ01234567890",
        "%a______b",
        "a_______b",
        "%a________________b",
    };
    static const char *const SAMPLES[] = {
        "", "a", "ab", "aba", "ababa", "abab", "abc", "abcd", "xabcy", "axb", "aXb", "a\x01""b",
        "a\xc3\xa9""b", "a\xe2\x82\xac""b", "a\xf0\x9f\x98\x80""b",
        "\xc3\xa9\xc3\xa9x", "\xf0\x9f\x98\x80", "xx\xf0\x9f\x98\x80yy",
        "http://example.com", "https://foo.cim", "a1b2c3d", "a123456b", "a1234567b",
        "zzzz", "zzz", "zzzzz",
        /* Invalid UTF-8 sequences */
        "a\x80""b", "a\xc0\xaf""b", "a\xc1\xbf""b", "a\xe0\x9f\xbf""b",
        "a\xed\xa0\x80""b", "a\xed\xbf\xbf""b", "a\xf0\x8f\xbf\xbf""b", "a\xf4\x90\x80\x80""b",
        "a\xf5\x80\x80\x80""b", "a\xc3""b", "a\xe2\x82""b", "a\xf0\x9f\x98""b",
        "a\xff""b",
        /* Long match for > Q_MAX KMP */
        "xxxabcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ01234567890",
        "xxxabcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ01234567891",
    };

    /* Build an FSST table over valid & invalid UTF-8 symbols + unused codes. */
    brw_fsst t;
    memset(&t, 0, sizeof t);
    fsst_put_sym(&t, 0, "a", 1);
    fsst_put_sym(&t, 1, "b", 1);
    fsst_put_sym(&t, 2, "ab", 2);
    fsst_put_sym(&t, 3, "aba", 3);
    fsst_put_sym(&t, 4, "http://", 7);
    fsst_put_sym(&t, 5, "\xc3\xa9", 2);         /* valid 2-byte UTF-8 */
    fsst_put_sym(&t, 6, "\xe2\x82\xac", 3);     /* valid 3-byte UTF-8 */
    fsst_put_sym(&t, 7, "\xf0\x9f\x98\x80", 4); /* valid 4-byte UTF-8 */
    fsst_put_sym(&t, 8, "\xed\xa0\x80", 3);     /* surrogate (invalid UTF-8) */
    fsst_put_sym(&t, 9, "\xf4\x90\x80\x80", 4); /* > U+10FFFF (invalid UTF-8) */
    fsst_put_sym(&t, 10, ".com", 4);
    fsst_put_sym(&t, 11, "xyz", 3);
    fsst_put_sym(&t, 12, "abc", 3);
    fsst_put_sym(&t, 13, "zzzz", 4);
    fsst_put_sym(&t, 14, "\xc3", 1);            /* split 2-byte UTF-8 lead */
    fsst_put_sym(&t, 15, "\xa9", 1);            /* split 2-byte UTF-8 cont */
    /* Codes 16..254 unused */

    /* Encode samples with FSST (exact-size buffer). */
    const size_t nsamples = sizeof SAMPLES / sizeof SAMPLES[0];
    uint8_t *packed = xmalloc(nsamples * 64 + 1);
    uint64_t off[sizeof SAMPLES / sizeof SAMPLES[0] + 1];
    off[0] = 0;
    for (size_t i = 0; i < nsamples; i++) {
        size_t slen = strlen(SAMPLES[i]);
        size_t k = brw_fsst_encode_one(&t, (const uint8_t *)SAMPLES[i], slen, packed + off[i]);
        off[i + 1] = off[i] + k;
    }
    /* Append a lone trailing 0xFF sample and an unused-code sample. */
    uint8_t extra_buf[32];
    uint64_t extra_off[3] = { 0, 1, 5 };
    extra_buf[0] = FSST_ESC;
    extra_buf[1] = 200; extra_buf[2] = 0; extra_buf[3] = 201; extra_buf[4] = 1; /* unused + "ab" */

    bool saw_fallback = false, saw_dfa = false;
    for (int utf8 = 0; utf8 < 2; utf8++) {
        bool is_utf8 = utf8 != 0;
        for (size_t pi = 0; pi < sizeof PATS / sizeof PATS[0]; pi++) {
            const uint8_t *pat = (const uint8_t *)PATS[pi];
            size_t plen = strlen(PATS[pi]);
            brw_arena a = { NULL };
            brw_like_plan plan;
            CHECK(brw_like_compile(pat, plen, is_utf8, &plan, &a) == 0, "like_compile '%s'", PATS[pi]);
            if (plan.kind == BRW_LIKE_FALLBACK) saw_fallback = true;
            if (plan.kind == BRW_LIKE_DFA) saw_dfa = true;
            CHECK(plan.kind != BRW_LIKE_DFA || (plan.nstates >= 1 && plan.nstates <= BRW_LIKE_Q_MAX), "bad nstates %u for '%s'", plan.nstates, PATS[pi]);

            for (size_t si = 0; si < nsamples; si++) {
                const uint8_t *s = (const uint8_t *)SAMPLES[si];
                size_t slen = strlen(SAMPLES[si]);
                bool want = oracle_like(pat, plen, is_utf8, s, slen);
                CHECK(brw_like_match(pat, plen, is_utf8, s, slen) == want, "brw_like_match utf8=%d pat='%s' s='%s'", utf8, PATS[pi], SAMPLES[si]);
                CHECK(brw_like_plan_match(&plan, s, slen) == want, "brw_like_plan_match utf8=%d pat='%s' s='%s'", utf8, PATS[pi], SAMPLES[si]);
            }
            if (plan.kind == BRW_LIKE_DFA) {
                brw_fsst_dfa dfa;
                brw_fsst_dfa_build(&plan, &t, &dfa);
                uint64_t words[brw_words(sizeof SAMPLES / sizeof SAMPLES[0])];
                brw_fsst_dfa_mask_block(&dfa, packed, off, nsamples, NULL, words);
                for (size_t si = 0; si < nsamples; si++) {
                    bool want = oracle_like(pat, plen, is_utf8, (const uint8_t *)SAMPLES[si], strlen(SAMPLES[si]));
                    bool got = brw_fsst_dfa_match_one(&dfa, packed + off[si], packed + off[si + 1]);
                    CHECK(got == want, "dfa_match_one utf8=%d pat='%s' s=%zu: got %d want %d", utf8, PATS[pi], si, got, want);
                    CHECK(((words[si / 64] >> (si % 64)) & 1) == want, "dfa_mask_block utf8=%d pat='%s' s=%zu", utf8, PATS[pi], si);
                }
                /* Sparse sel */
                uint64_t sel[brw_words(sizeof SAMPLES / sizeof SAMPLES[0])];
                memset(sel, 0, sizeof sel);
                for (size_t si = 0; si < nsamples; si += 3) sel[si / 64] |= UINT64_C(1) << (si % 64);
                brw_fsst_dfa_mask_sparse(&dfa, packed, off, nsamples, sel, words);
                for (size_t si = 0; si < nsamples; si += 3) {
                    bool want = oracle_like(pat, plen, is_utf8, (const uint8_t *)SAMPLES[si], strlen(SAMPLES[si]));
                    CHECK(((words[si / 64] >> (si % 64)) & 1) == want, "dfa_mask_sparse utf8=%d pat='%s' s=%zu", utf8, PATS[pi], si);
                }
                /* Lone trailing 0xFF and unused codes */
                CHECK(brw_fsst_dfa_match_one(&dfa, extra_buf, extra_buf + extra_off[1]) == oracle_like(pat, plen, is_utf8, (const uint8_t *)"", 0),
                      "dfa lone 0xFF pat='%s'", PATS[pi]);
                CHECK(brw_fsst_dfa_match_one(&dfa, extra_buf + extra_off[1], extra_buf + extra_off[2]) == oracle_like(pat, plen, is_utf8, (const uint8_t *)"ab", 2),
                      "dfa unused codes pat='%s'", PATS[pi]);
            }
            brw_arena_free(&a);
        }
    }
    CHECK(saw_dfa && saw_fallback, "expected both DFA and FALLBACK plans (dfa=%d fallback=%d)", saw_dfa, saw_fallback);

    /* Randomized fuzz of LIKE against oracle_like (both UTF-8 and binary). */
    for (int round = 0; round < 300; round++) {
        bool is_utf8 = round % 2 == 0;
        uint8_t pat[24];
        size_t plen = below(12);
        for (size_t i = 0; i < plen; i++) {
            size_t k = below(8);
            if (k < 2) pat[i] = '%';
            else if (k < 4) pat[i] = '_';
            else if (k < 6) pat[i] = (uint8_t)('a' + below(3));
            else pat[i] = (uint8_t)(below(2) ? 'a' + below(3) : 0xC3);
        }
        brw_arena a = { NULL };
        brw_like_plan plan;
        CHECK(brw_like_compile(pat, plen, is_utf8, &plan, &a) == 0, "fuzz like_compile");
        brw_fsst_dfa dfa;
        if (plan.kind == BRW_LIKE_DFA) brw_fsst_dfa_build(&plan, &t, &dfa);
        for (int sround = 0; sround < 20; sround++) {
            uint8_t s[32];
            size_t slen = 0;
            size_t pieces = below(10);
            for (size_t i = 0; i < pieces && slen + 4 <= sizeof s; i++) {
                size_t k = below(8);
                if (k < 4) s[slen++] = (uint8_t)('a' + below(3));
                else if (k == 4) { s[slen++] = 0xC3; s[slen++] = 0xA9; }
                else if (k == 5) { s[slen++] = 0xE2; s[slen++] = 0x82; s[slen++] = 0xAC; }
                else if (k == 6) { s[slen++] = 0xF0; s[slen++] = 0x9F; s[slen++] = 0x98; s[slen++] = 0x80; }
                else s[slen++] = (uint8_t)(0x80 + below(0x80)); /* possibly invalid UTF-8 */
            }
            bool want = oracle_like(pat, plen, is_utf8, s, slen);
            CHECK(brw_like_match(pat, plen, is_utf8, s, slen) == want, "fuzz brw_like_match r=%d sr=%d", round, sround);
            CHECK(brw_like_plan_match(&plan, s, slen) == want, "fuzz brw_like_plan_match r=%d sr=%d", round, sround);
            if (plan.kind == BRW_LIKE_DFA) {
                uint8_t enc[64];
                size_t elen = brw_fsst_encode_one(&t, s, slen, enc);
                CHECK(brw_fsst_dfa_match_one(&dfa, enc, enc + elen) == want, "fuzz dfa r=%d sr=%d utf8=%d", round, sround, is_utf8);
            }
        }
        brw_arena_free(&a);
    }

    /* End-to-end brw_str_mask parity: no_fsst_search = 0 vs no_fsst_search = 1 across encodings & LIKE/CONTAINS/PREFIX. */
    column c = make_column("url", 5000);
    brw_buf raw_buf;
    brw_arena nd_a = { NULL };
    const size_t ENCS[] = { 4, 6, 8, 10 }; /* raw, fsst, zstd, dict */
    static const char *const E2E_PATS[] = {
        "%", "%%", "http://%", "%example%", "%example%catalog%", "http://%example%.com%",
        "http://www.example.com/________%", "http://_%", "no_such_pattern_%", "%abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz0123456789%",
    };
    for (size_t ei = 0; ei < sizeof ENCS / sizeof ENCS[0]; ei++) {
        size_t f = ENCS[ei];
        size_t len;
        uint8_t *file = encode(&c, f, &len);
        const brw_node *nd = brw_node_open(file, len, &nd_a);
        CHECK(nd != NULL, "e2e open %s", FORCED[f].name);
        size_t nb = brw_blocks(c.n);
        uint64_t *w_fast = xmalloc(brw_words(c.n) * 8);
        uint64_t *w_slow = xmalloc(brw_words(c.n) * 8);
        uint64_t *sel = xmalloc(brw_words(c.n) * 8);
        make_sel(sel, c.n);
        for (size_t pi = 0; pi < sizeof E2E_PATS / sizeof E2E_PATS[0]; pi++) {
            brw_sv pat_sv = brw_sv_make((const uint8_t *)E2E_PATS[pi], strlen(E2E_PATS[pi]));
            for (int op_i = 0; op_i < 2; op_i++) {
                uint8_t op = op_i == 0 ? BRW_OP_LIKE : BRW_OP_NOT_LIKE;
                for (int inv = 0; inv < 2; inv++) {
                    brw_cpred p0 = { .dom = BRW_DOM_STR, .kind = BRW_P_STR, .op1 = op, .invert = (uint8_t)inv, .is_utf8 = 1, .no_fsst_search = 0, .str = &pat_sv };
                    brw_cpred p1 = p0;
                    p1.no_fsst_search = 1;
                    for (int use_sel = 0; use_sel < 2; use_sel++) {
                        const uint64_t *s = use_sel ? sel : NULL;
                        memset(w_fast, 0x55, brw_words(c.n) * 8);
                        memset(w_slow, 0xAA, brw_words(c.n) * 8);
                        brw_parallel(4, 1, mask_task, &(mask_job){ nd, &p0, s, w_fast });
                        brw_str_mask(nd, &p1, 0, nb, s, w_slow);
                        for (size_t i = 0; i < c.n; i++) {
                            if (s && !((s[i / 64] >> (i % 64)) & 1)) continue;
                            bool bf = (w_fast[i / 64] >> (i % 64)) & 1;
                            bool bs = (w_slow[i / 64] >> (i % 64)) & 1;
                            bool want = oracle_like((const uint8_t *)E2E_PATS[pi], strlen(E2E_PATS[pi]), true, brw_sv_data(&c.v[i]), c.v[i].len);
                            if (op == BRW_OP_NOT_LIKE) want = !want;
                            if (inv) want = !want;
                            CHECK(bf == want && bs == want, "e2e %s pat='%s' op=%d inv=%d sel=%d row=%zu: fast=%d slow=%d want=%d",
                                  FORCED[f].name, E2E_PATS[pi], op, inv, use_sel, i, bf, bs, want);
                        }
                    }
                }
            }
        }
        /* Also compare CONTAINS/PREFIX with no_fsst_search=0 vs 1 including empty needle. */
        static const char *const CP_PATS[] = { "", "g", "http://", "example.com", "catalog/item-" };
        for (size_t pi = 0; pi < sizeof CP_PATS / sizeof CP_PATS[0]; pi++) {
            brw_sv pat_sv = brw_sv_make((const uint8_t *)CP_PATS[pi], strlen(CP_PATS[pi]));
            static const uint8_t OPS[] = { BRW_OP_CONTAINS, BRW_OP_NOT_CONTAINS, BRW_OP_PREFIX };
            for (size_t oi = 0; oi < 3; oi++) {
                brw_cpred p0 = { .dom = BRW_DOM_STR, .kind = BRW_P_STR, .op1 = OPS[oi], .is_utf8 = 1, .no_fsst_search = 0, .str = &pat_sv };
                brw_cpred p1 = p0;
                p1.no_fsst_search = 1;
                brw_parallel(4, 1, mask_task, &(mask_job){ nd, &p0, sel, w_fast });
                brw_str_mask(nd, &p1, 0, nb, sel, w_slow);
                for (size_t i = 0; i < c.n; i++) {
                    if (!((sel[i / 64] >> (i % 64)) & 1)) continue;
                    bool bf = (w_fast[i / 64] >> (i % 64)) & 1;
                    bool bs = (w_slow[i / 64] >> (i % 64)) & 1;
                    CHECK(bf == bs, "e2e cp %s op=%d pat='%s' row=%zu: fast=%d slow=%d", FORCED[f].name, OPS[oi], CP_PATS[pi], i, bf, bs);
                }
            }
        }
        free(w_fast);
        free(w_slow);
        free(sel);
        brw_arena_free(&nd_a);
        free(file);
    }
    (void)raw_buf;
    column_free(&c);
    free(packed);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        column c = make_column("url", BRW_DEFAULT_RG);
        bench(&c);
        column_free(&c);
        for (int i = 2; i < argc; i++) {
            c = load_column(argv[i], BRW_DEFAULT_RG);
            bench(&c);
            column_free(&c);
        }
        return failures != 0;
    }
    static const size_t SIZES[] = { 1, 2, 1023, 1024, 1025, 5000, 131072 };
    brw_help_ns = 0;
    brw_piece = 2;
    test_fsst();
    test_fsst_search_contains_prefix_edges();
    test_like_and_dfa();
    test_front();
    test_overlap(BIT(FSST), 0);
    test_overlap(BIT(FSST), BIT(FRONT));
    test_overlap(BIT(ZSTD), 0);
    test_overlap(BIT(STR_RAW), 0);
    test_bad_pivots();
    test_keep();
    test_margin();
    test_frames();
    test_long_strings();
    test_frame_threads();
    test_profiles();
    test_bad_frames();
    for (size_t k = 0; k < NKINDS; k++) { test_nulls(KINDS[k], 1); test_nulls(KINDS[k], 5000); }
    for (size_t s = 0; s < sizeof SIZES / sizeof SIZES[0]; s++) {
        for (size_t k = 0; k < NKINDS; k++) test_column(KINDS[k], SIZES[s]);
    }
    CHECK(zstd_nodes > 100 && zstd_dicts > 50, "only %zu ZSTD nodes and %zu dictionaries of them", zstd_nodes, zstd_dicts);
    int rounds = argc > 1 ? atoi(argv[1]) : 60;
    if (argc > 2) rnd_state = strtoull(argv[2], NULL, 10);
    size_t opened = 0;
    for (size_t k = 0; k < NKINDS; k++) opened += test_corrupt(KINDS[k], k % 2 ? 2500 : 40, rounds);
    printf("%zu of %zu corrupt nodes opened\n", opened, NKINDS * NFORCED * (size_t)rounds);
    printf(failures ? "%d FAILURES\n" : "ok\n", failures);
    return failures != 0;
}
