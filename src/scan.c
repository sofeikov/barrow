/* Arrow output: streams of row groups (brw_scan), and rows by number (brw_take). */
#include "arrow_parts.h"
#include "frames.h"
#include "fsst.h"

#include <errno.h>
#include <stdio.h>

/* Memory that is used again and again. */
typedef struct {
    void *p;
    size_t cap;
} scratch;

static void *scratch_get(scratch *s, size_t bytes)
{
    if (bytes > s->cap || !s->p) {
        free(s->p);
        s->cap = 0;
        s->p = malloc(brw_max(bytes, 4096));
        if (!s->p) { brw_fail("out of memory for %zu bytes", bytes); return NULL; }
        s->cap = brw_max(bytes, 4096);
    }
    return s->p;
}

/* What each worker has of it. */
typedef struct {
    scratch values, rows;
} memory;

/* The rows of a row group that go out. When few in each block do, `idx` lists them and they are
 * read one by one. Otherwise blocks are decoded and cut down to the rows of `mask`. */
typedef struct {
    size_t n;                  /* rows of the row group */
    size_t m;                  /* rows that go out, at least 1 */
    size_t live;               /* blocks with such rows */
    const uint64_t *mask;      /* NULL: all */
    const uint32_t *idx;       /* NULL: use `mask` */
} picked;

/* Up to so many rows in a live block, reading single rows is faster (M1 Pro). To decompress a string
 * takes about as long alone as among others, and then the memory for the others is saved too. */
static size_t few_in_block(int enc)
{
    bool plain = enc == BRW_ENC_STR_RAW || enc == BRW_ENC_ZSTD;
    return enc == BRW_ENC_FSST ? BRW_BLOCK * 5 / 8 : plain ? BRW_BLOCK * 3 / 8 : BRW_BLOCK / 8;
}

static size_t list_rows(const uint64_t *mask, size_t n, uint32_t *idx)
{
    size_t m = 0;
    for (size_t i = 0; i < brw_words(n); i++)
        for (uint64_t w = mask[i]; w; w &= w - 1) idx[m++] = (uint32_t)(i * 64 + (size_t)__builtin_ctzll(w));
    return m;
}

/* ---- numbers ---- */

#define PIECE 4096             /* rows read at a time, so that their values stay in the L1 cache */

static void gather_numbers(const brw_node *nd, const brw_col *c, const uint32_t *idx, size_t m, uint8_t *out)
{
    uint64_t v[PIECE];
    for (size_t at = 0; at < m; at += PIECE) {
        size_t k = brw_min(m - at, PIECE);
        brw_num_gather(nd, idx + at, k, v);
        brw_num_pack(c, v, k, out + (c->width ? at * c->width : at / 8));
    }
}

static void decode_block(const brw_node *nd, size_t b, unsigned width, void *out)
{
    if (width == 8) brw_num_decode(nd, b, 1, out);
    else brw_num_decode_narrow(nd, b, 1, width, out);
}

static void flip_signs(uint64_t *v, size_t n) { for (size_t i = 0; i < n; i++) v[i] ^= UINT64_C(1) << 63; }

/* The values of the marked rows as elements of `width` bytes. */
static void compress_numbers(const brw_node *nd, unsigned width, const picked *p, uint8_t *out)
{
    /* The kernel has a loop for 1, 4 and 8 bytes. */
    unsigned w = width == 2 ? 4 : width;
    for (size_t b = 0; b < brw_blocks(p->n); b++) {
        const uint64_t *mask = p->mask + b * BRW_BLOCK_WORDS;
        size_t rows = brw_block_len(p->n, b);
        if (brw_block_empty(mask)) continue;
        uint64_t v[BRW_BLOCK];
        decode_block(nd, b, w, v);
        if (width != 2) { out += width * bm_compress(v, mask, out, rows, width); continue; }
        uint32_t few[BRW_BLOCK];
        size_t k = bm_compress(v, mask, few, rows, 4);
        uint16_t *restrict to = (uint16_t *)(void *)out;
        for (size_t i = 0; i < k; i++) to[i] = (uint16_t)few[i];
        out += 2 * k;
    }
}

/* The same for decimals that take more than 8 bytes each. */
static void compress_wide(const brw_node *nd, const brw_col *c, const picked *p, uint8_t *out)
{
    for (size_t b = 0; b < brw_blocks(p->n); b++) {
        const uint64_t *mask = p->mask + b * BRW_BLOCK_WORDS;
        if (brw_block_empty(mask)) continue;
        uint64_t v[BRW_BLOCK], some[BRW_BLOCK];
        brw_num_decode(nd, b, 1, v);
        size_t k = bm_compress(v, mask, some, brw_block_len(p->n, b), 8);
        brw_num_pack(c, some, k, out);
        out += k * c->width;
    }
}

static void decode_numbers(const brw_node *nd, const brw_col *c, void *out)
{
    static const brw_cpred TRUE_BITS = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .lo = 1, .hi = 1 };
    size_t nb = brw_blocks(nd->n);
    if (c->is_bool) brw_num_mask(nd, &TRUE_BITS, 0, nb, NULL, out);
    else if (c->width == 8) brw_num_decode(nd, 0, nb, out);
    else if (c->width > 8) {
        for (size_t b = 0; b < nb; b++) {
            uint64_t v[BRW_BLOCK];
            brw_num_decode(nd, b, 1, v);
            brw_num_pack(c, v, brw_block_len(nd->n, b), (uint8_t *)out + b * BRW_BLOCK * c->width);
        }
    }
    else brw_num_decode_narrow(nd, 0, nb, c->width, out);
    if (c->xform == BRW_XF_U64) flip_signs(out, nd->n);
}

/* The bytes in the file, where they are the Arrow array already. */
static const void *as_stored(const brw_node *nd, const brw_col *c)
{
    const brw_narrow *v = &nd->u.raw;
    bool same = nd->enc == BRW_ENC_RAW && v->width == c->width && v->width > 0 && v->base == 0 && c->xform != BRW_XF_U64;
    return same && (uintptr_t)v->data % v->width == 0 ? v->data : NULL;
}

static int read_numbers(const brw_node *nd, const brw_col *c, const picked *p, scratch *s, void *out)
{
    if (!p->mask) {
        decode_numbers(nd, c, out);
    } else if (p->idx) {
        gather_numbers(nd, c, p->idx, p->m, out);
    } else if (c->is_bool) {
        uint8_t *bytes = scratch_get(s, p->m);
        if (!bytes) return -1;
        compress_numbers(nd, 1, p, bytes);
        bm_pack(bytes, out, p->m);
    } else if (c->width > 8) {
        compress_wide(nd, c, p, out);
    } else {
        compress_numbers(nd, c->width, p, out);
        if (c->xform == BRW_XF_U64) flip_signs(out, p->m);
    }
    return 0;
}

/* `nd` is NULL when every value is null. */
static int out_numbers(brw_own *o, brw_file *f, const brw_col *c, const brw_node *nd, const picked *p, scratch *s,
                       const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    const void *data = nd && !p->mask ? as_stored(nd, c) : NULL;
    if (data) {
        brw_own_pin(o, f);
    } else {
        size_t bytes = c->width ? p->m * c->width : brw_words(p->m) * 8;
        void *to = nd ? brw_alloc_raw(&o->arena, bytes) : brw_alloc(&o->arena, bytes);
        if (!to || (nd && read_numbers(nd, c, p, s, to))) return -1;
        data = to;
    }
    return brw_arr(o, valid, nulls, p->m, &data, 1, out);
}

/* ---- validity ---- */

static void gather_bits(const uint64_t *bits, const uint32_t *idx, size_t m, uint64_t *restrict out)
{
    for (size_t i = 0; i < m; i += 64) {
        uint64_t w = 0;
        for (size_t k = 0; k < brw_min(m - i, 64); k++) w |= (bits[idx[i + k] / 64] >> (idx[i + k] % 64) & 1) << k;
        out[i / 64] = w;
    }
}

static int compress_bits(const uint64_t *bits, const picked *p, scratch *s, uint64_t *out)
{
    uint8_t *bytes = scratch_get(s, p->m), *to = bytes;
    if (!bytes) return -1;
    for (size_t b = 0; b < brw_blocks(p->n); b++) {
        const uint64_t *mask = p->mask + b * BRW_BLOCK_WORDS;
        size_t rows = brw_block_len(p->n, b);
        if (brw_block_empty(mask)) continue;
        uint8_t v[BRW_BLOCK];
        bm_unpack(bits + b * BRW_BLOCK_WORDS, v, rows);
        to += bm_compress(v, mask, to, rows, 1);
    }
    bm_pack(bytes, out, p->m);
    return 0;
}

/* The bitmap of the rows that go out, in `o`. NULL when none of them is null. */
static int out_valid(brw_own *o, const brw_chunk *ch, const picked *p, scratch *s, const uint64_t **valid, size_t *nulls)
{
    if (!p->mask && ch->root) return brw_copy_valid(o, ch->valid, p->n, valid, nulls);
    *valid = NULL;
    *nulls = 0;
    if (ch->root && !ch->valid) return 0;
    uint64_t *bits = brw_alloc(&o->arena, brw_words(p->m) * 8);
    if (!bits) return -1;
    if (ch->root && p->idx) gather_bits(ch->valid, p->idx, p->m, bits);
    else if (ch->root && compress_bits(ch->valid, p, s, bits)) return -1;
    *valid = bits;
    *nulls = p->m - bm_count(bits, p->m);
    return 0;
}

/* ---- strings ---- */

static void compress_views(const brw_node *nd, const picked *p, brw_sv *out, brw_heap *heap)
{
    for (size_t b = 0; b < brw_blocks(p->n); b++) {
        const uint64_t *mask = p->mask + b * BRW_BLOCK_WORDS;
        if (brw_block_empty(mask)) continue;
        brw_sv v[BRW_BLOCK];
        brw_str_decode(nd, b, 1, v, heap);
        out += bm_compress(v, mask, out, brw_block_len(p->n, b), sizeof *v);
    }
}

static void read_views(const brw_node *nd, const picked *p, brw_sv *out, brw_heap *heap)
{
    brw_str_ahead(nd, 0, brw_blocks(p->n), p->mask);
    if (!p->mask) brw_str_decode(nd, 0, brw_blocks(p->n), out, heap);
    else if (p->idx) brw_str_gather(nd, p->idx, p->m, out, heap);
    else compress_views(nd, p, out, heap);
}

/* Where the long strings of a node lie that is not FSST or ZSTD: in one place of the file or the chunk. */
static brw_region region_of(const brw_node *nd)
{
    const brw_node *kid = nd->kid[1];
    if (nd->enc == BRW_ENC_STR_RAW) return (brw_region){ nd->u.str.data, nd->u.str.len };
    if (nd->enc == BRW_ENC_DICT && kid->enc == BRW_ENC_STR_RAW && !(nd->flags & BRW_DICT_FRONT))
        return (brw_region){ kid->u.str.data, kid->u.str.len };
    /* The entries of other dictionaries were put one after another when the chunk was opened. */
    const brw_sv *a = nd->enc == BRW_ENC_DICT ? nd->u.dict.sv : &nd->u.cst.sv;
    const brw_sv *z = nd->enc == BRW_ENC_DICT ? a + nd->u.dict.size - 1 : a;
    while (a < z && a->len <= 12) a++;
    while (z > a && z->len <= 12) z--;
    return a->len > 12 ? (brw_region){ a->ptr, (size_t)(z->ptr + z->len - a->ptr) } : (brw_region){ NULL, 0 };
}

/* An FSST node: the strings are decompressed one after another into `r`, which lies in `o`. */
static int decompress(brw_own *o, const brw_node *nd, const picked *p, brw_sv *out, brw_region *r)
{
    brw_heap *h = &o->heap;
    size_t room = 8 * nd->u.str.len + FSST_SLACK;
    if (h->left < room) {
        if (!brw_heap_get(h, room)) return -1;
        h->cur -= room;
        h->left += room;
    }
    r->p = h->cur;
    read_views(nd, p, out, h);
    r->len = (size_t)(h->cur - r->p);
    return r->len <= room ? 0 : brw_fail("corrupt node: strings that overlap");
}

/* With many rows, the dictionary is translated instead of the views, so that each is written once. */
static int dict_views(const brw_node *nd, const picked *p, const uint8_t *base, scratch *s, brw_sv *out)
{
    size_t size = nd->u.dict.size;
    if (p->m < size) {
        read_views(nd, p, out, NULL);
        brw_views_translate(out, p->m, base, 0, out);
        return 0;
    }
    brw_node translated = *nd;
    brw_sv *dict = scratch_get(s, size * sizeof *dict);
    if (!dict) return -1;
    brw_views_translate(nd->u.dict.sv, size, base, 0, dict);
    translated.u.dict.sv = dict;
    read_views(&translated, p, out, NULL);
    return 0;
}

/* The rows [from, to) of a block that go out. They are in one frame. */
static size_t frame_views(const brw_node *nd, const picked *p, size_t from, size_t to, brw_sv *out)
{
    size_t b = from / BRW_BLOCK, rows = brw_block_len(p->n, b), n = 0;
    const uint64_t *mask = p->mask ? p->mask + b * BRW_BLOCK_WORDS : NULL;
    if (to - from == rows) {
        brw_sv v[BRW_BLOCK];
        if (mask && brw_block_empty(mask)) return 0;
        brw_str_decode(nd, b, 1, mask ? v : out, NULL);
        return mask ? bm_compress(v, mask, out, rows, sizeof *v) : rows;
    }
    /* Not all of the block, because the rest may be in frames that nobody needs. */
    uint32_t idx[BRW_BLOCK];
    for (size_t i = from; i < to; i++) {
        idx[n] = (uint32_t)i;
        n += !mask || (p->mask[i / 64] >> (i % 64) & 1);
    }
    brw_str_gather(nd, idx, n, out, NULL);
    return n;
}

/* A ZSTD node: views into the text that the chunk keeps. It has a region for each run of frames with
 * rows that go out, because the text of others may not be there. */
static int out_frames(brw_own *o, const brw_chunk *ch, const brw_node *nd, const picked *p,
                      const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    brw_frames *fr = nd->u.str.frames;
    brw_sv *v = brw_alloc_raw(&o->arena, p->m * sizeof *v), *to = v;
    brw_region *r = brw_alloc_raw(&o->arena, fr->n * sizeof *r);
    size_t nr = 0, first = 0;              /* regions, and the number of the first buffer of the last one */
    if (!v || !r || brw_own_keep(o, ch)) return -1;
    brw_str_ahead(nd, 0, brw_blocks(p->n), p->mask);
    for (uint32_t i = 0; i < fr->n; i++) {
        const brw_frame *f = &fr->f[i];
        const uint8_t *text = NULL;
        for (size_t at = f->row, next; at < f->end; at = next) {
            next = brw_min((at / BRW_BLOCK + 1) * BRW_BLOCK, f->end);
            size_t k = frame_views(nd, p, at, next, to);
            if (k == 0) continue;
            if (!text) {
                if (!(text = brw_frames_text(fr, i))) return -1;
                text += f->from;
                if (nr && r[nr - 1].p + r[nr - 1].len + FRAME_GAP == text) {
                    r[nr - 1].len += FRAME_GAP + (f->to - f->from);
                } else {
                    if (nr) first += brw_region_buffers(r[nr - 1].len);
                    r[nr++] = (brw_region){ text, f->to - f->from };
                }
            }
            brw_views_translate(to, k, r[nr - 1].p, first, to);
            to += k;
        }
    }
    return brw_arr_views(o, v, valid, nulls, p->m, r, nr, out);
}

static int out_views(brw_own *o, brw_file *f, const brw_chunk *ch, const brw_node *nd, const picked *p, scratch *s,
                     const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    brw_region r = nd->enc == BRW_ENC_FSST ? (brw_region){ NULL, 0 } : region_of(nd);
    brw_sv *v = brw_alloc_raw(&o->arena, p->m * sizeof *v), one;
    if (!v) return -1;
    if (r.len) {
        brw_own_pin(o, f);
        if (nd->enc != BRW_ENC_STR_RAW && brw_own_keep(o, ch)) return -1;      /* the strings of a dictionary may lie in the chunk */
    }
    switch (nd->enc) {
    case BRW_ENC_FSST:
        if (decompress(o, nd, p, v, &r)) return -1;
        brw_views_translate(v, p->m, r.p, 0, v);
        break;
    case BRW_ENC_DICT:
        if (dict_views(nd, p, r.p, s, v)) return -1;
        break;
    case BRW_ENC_CONST:
        brw_views_translate(&nd->u.cst.sv, 1, r.p, 0, &one);
        for (size_t i = 0; i < p->m; i++) v[i] = one;
        break;
    default:
        read_views(nd, p, v, NULL);
        brw_views_translate(v, p->m, r.p, 0, v);
        break;
    }
    return brw_arr_views(o, v, valid, nulls, p->m, &r, r.len > 0, out);
}

/* All strings of a STR_RAW or ZSTD node: offsets, and the bytes in the file or a copy of the text.
 * 1 when the offsets are wrong. */
static int out_stored_text(brw_own *o, brw_file *f, const brw_node *nd, const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    size_t n = nd->n;
    int32_t *off = brw_alloc_raw(&o->arena, (n + 1) * 4), falls = 0;
    if (!off) return -1;
    brw_num_decode_narrow(nd->kid[0], 0, brw_blocks(n + 1), 4, off);
    for (size_t i = 0; i < n; i++) falls |= off[i + 1] < off[i];
    if (falls) return 1;       /* the first is 0 and the last the length, as node_str.c checks */
    const uint8_t *text = nd->u.str.data;
    if (nd->enc == BRW_ENC_ZSTD) {
        uint8_t *to = brw_alloc_raw(&o->arena, brw_max(nd->u.str.len, 1));
        if (!to || brw_frames_unpack(nd->u.str.frames, to)) return -1;
        text = to;
    } else {
        brw_own_pin(o, f);
    }
    return brw_arr(o, valid, nulls, n, (const void *const[]){ off, text }, 2, out);
}

/* Strings of an FSST node, which come out one after another. 1 when these are not the rows asked
 * for and nothing else. */
static int out_decompressed(brw_own *o, const brw_node *nd, const picked *p, scratch *s,
                            const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    brw_region r;
    size_t at = 0;
    int32_t *off = brw_alloc_raw(&o->arena, (p->m + 1) * 4);
    brw_sv *v = scratch_get(s, p->m * sizeof *v);
    if (!off || !v || decompress(o, nd, p, v, &r)) return -1;
    for (size_t i = 0; i < p->m; i++) {
        off[i] = (int32_t)at;
        at += v[i].len;
    }
    off[p->m] = (int32_t)at;
    return at == r.len ? brw_arr(o, valid, nulls, p->m, (const void *const[]){ off, r.p }, 2, out) : 1;
}

/* The strings in a new place. */
static int out_copy(brw_own *o, const brw_col *c, const brw_node *nd, const picked *p, scratch *s, int strings,
                    const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    brw_heap heap = { 0 };
    brw_sv *v = scratch_get(s, p->m * sizeof *v);
    if (!v) return -1;
    read_views(nd, p, v, &heap);
    int bad = brw_arr_strings(o, c, v, valid, nulls, p->m, strings, 1, out);
    brw_heap_free(&heap);
    return bad;
}

static int out_text(brw_own *o, brw_file *f, const brw_col *c, const brw_node *nd, const picked *p, scratch *s,
                    const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    int done = 1;
    bool plain = nd->enc == BRW_ENC_STR_RAW || nd->enc == BRW_ENC_ZSTD;
    if (plain && !p->mask && nd->u.str.len <= INT32_MAX) done = out_stored_text(o, f, nd, valid, nulls, out);
    /* No symbol has more than 8 bytes. */
    if (nd->enc == BRW_ENC_FSST && (!p->mask || p->idx) && nd->u.str.len <= INT32_MAX / 8) done = out_decompressed(o, nd, p, s, valid, nulls, out);
    return done <= 0 ? done : out_copy(o, c, nd, p, s, BRW_STR_UTF8, valid, nulls, out);
}

static int out_dict(brw_own *o, const brw_col *c, const brw_node *nd, const picked *p, scratch *s,
                    const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    static const brw_col CODE = { .width = 4 };
    bool one = nd->enc == BRW_ENC_CONST;
    size_t size = nd->enc == BRW_ENC_DICT ? nd->u.dict.size : 1;
    /* With few rows, most of the dictionary would be of no use. */
    if ((!one && nd->enc != BRW_ENC_DICT) || p->m < size / 2) return out_copy(o, c, nd, p, s, BRW_STR_DICT, valid, nulls, out);
    uint32_t *codes = one ? brw_alloc(&o->arena, p->m * 4) : brw_alloc_raw(&o->arena, p->m * 4);
    if (!codes) return -1;
    if (one) return brw_arr_dict(o, c, codes, valid, nulls, p->m, &nd->u.cst.sv, 1, out);
    if (!p->mask) brw_num_decode_narrow(nd->kid[0], 0, brw_blocks(p->n), 4, codes);
    else if (p->idx) gather_numbers(nd->kid[0], &CODE, p->idx, p->m, (uint8_t *)codes);
    else compress_numbers(nd->kid[0], 4, p, (uint8_t *)codes);
    return brw_arr_dict(o, c, codes, valid, nulls, p->m, nd->u.dict.sv, size, out);
}

/* ---- one column of one row group ---- */

static int out_strings(brw_own *o, brw_file *f, const brw_col *c, const brw_chunk *ch, picked p, int strings, memory *w,
                       const uint64_t *valid, size_t nulls, struct ArrowArray *out)
{
    const brw_node empty = { .enc = BRW_ENC_CONST, .cls = BRW_CLS_STR, .n = ch->n };    /* where all are null */
    const brw_node *nd = ch->root ? ch->root : &empty;
    if (p.mask && !p.idx && p.m <= p.live * few_in_block(nd->enc)) {
        uint32_t *idx = scratch_get(&w->rows, p.m * sizeof *idx);
        if (!idx) return -1;
        list_rows(p.mask, p.n, idx);
        p.idx = idx;
    }
    /* A few strings are copied, so that they do not keep all the text of a chunk in memory. */
    if (strings == BRW_STR_VIEW && nd->enc == BRW_ENC_ZSTD)
        return p.idx ? out_copy(o, c, nd, &p, &w->values, strings, valid, nulls, out) : out_frames(o, ch, nd, &p, valid, nulls, out);
    if (strings == BRW_STR_VIEW) return out_views(o, f, ch, nd, &p, &w->values, valid, nulls, out);
    if (strings == BRW_STR_UTF8) return out_text(o, f, c, nd, &p, &w->values, valid, nulls, out);
    return out_dict(o, c, nd, &p, &w->values, valid, nulls, out);
}

/* The chunk is not kept in the file: whoever reads all of a file seldom does it twice, and the
 * dictionaries of all chunks may need several times the memory of the file. */
static int out_chunk(brw_own *o, brw_file *f, uint32_t rg, uint32_t col, const picked *p, int strings, memory *w, struct ArrowArray *out)
{
    const brw_col *c = brw_file_col(f, col);
    const brw_chunk *ch = brw_file_chunk_once(f, rg, col);
    const uint64_t *valid;
    size_t nulls;
    if (!ch) return -1;
    int bad = c->is_null ? brw_arr_null(o, p->m, out) : out_valid(o, ch, p, &w->values, &valid, &nulls);
    if (!bad && !c->is_null) bad = c->cls != BRW_CLS_STR ? out_numbers(o, f, c, ch->root, p, &w->values, valid, nulls, out)
                                          : out_strings(o, f, c, ch, *p, strings, w, valid, nulls, out);
    if (brw_chunk_check(f, rg, col, ch)) {      /* also after an error, which this one says better */
        if (!bad) out->release = NULL;
        bad = -1;
    }
    brw_chunk_release(ch);
    return bad;
}

/* ---- the columns of a result ---- */

/* What AUTO is for a column. When a chunk takes at most 2 bytes for each row, the rows share few strings. A few
 * rows cannot show that, so a group that is small beside the others counts only in the sum of all.
 * The footer has the size, so nothing is read for this. The text of a chunk of 4 MB is always shorter than
 * the 2 GB that a dictionary can have: zstd gives at most 256 times the bytes. */
static uint8_t auto_layout(const brw_file *f, uint32_t col)
{
    uint64_t all = 0;
    for (uint32_t rg = 0; rg < brw_num_rgs(f); rg++) {
        uint64_t bytes = brw_chunk_bytes(f, rg, col), rows = brw_rg_rows(f, rg);
        if (bytes > 4 << 20 || (bytes > 2 * rows && rows > brw_rg_size(f) / 16)) return BRW_STR_VIEW;
        all += bytes;
    }
    return all > 2 * brw_num_rows(f) ? BRW_STR_VIEW : BRW_STR_DICT;
}

/* Copy the list of columns, or make one of all of them. `layout` gets the layout of each, if it has strings.
 * NULL on error. */
static uint32_t *choose_columns(const brw_file *f, const int32_t *cols, int32_t ncols, int strings, brw_arena *a, int32_t *count, uint8_t **layout)
{
    uint32_t all = brw_num_cols(f);
    if (strings < BRW_STR_VIEW || strings > BRW_STR_AUTO) { brw_fail("unknown layout %d for strings", strings); return NULL; }
    if (ncols < 0 && all > INT32_MAX) { brw_fail("%u columns", all); return NULL; }
    *count = ncols < 0 ? (int32_t)all : ncols;
    uint32_t *out = brw_alloc_raw(a, (size_t)*count * sizeof *out);
    if (!(*layout = brw_alloc_raw(a, (size_t)*count))) return NULL;
    for (int32_t i = 0; out && i < *count; i++) {
        int64_t c = ncols < 0 ? i : cols[i];
        if (c < 0 || c >= all) { brw_fail("column %lld; the file has %u columns", (long long)c, all); return NULL; }
        if (brw_file_col(f, (uint32_t)c)->format[0] == 0) { brw_fail("column %lld: the footer describes the column wrongly", (long long)c); return NULL; }
        out[i] = (uint32_t)c;
        (*layout)[i] = strings == BRW_STR_AUTO ? auto_layout(f, out[i]) : (uint8_t)strings;
    }
    return out;
}

static int columns_schema(const brw_file *f, const uint32_t *cols, int32_t ncols, const uint8_t *strings, struct ArrowSchema *out)
{
    brw_arena tmp = { NULL };
    const brw_col **types = brw_alloc_raw(&tmp, (size_t)ncols * sizeof *types);
    const char **names = brw_alloc_raw(&tmp, (size_t)ncols * sizeof *names);
    int bad = types && names ? 0 : -1;
    for (int32_t i = 0; !bad && i < ncols; i++) {
        types[i] = brw_file_col(f, cols[i]);
        names[i] = types[i]->name;
    }
    if (!bad) bad = brw_out_schema(types, names, ncols, strings, out);
    brw_arena_free(&tmp);
    return bad;
}

/* The owner that a worker fills, made at its first use. */
static brw_own *worker_own(brw_own **owns, int worker)
{
    if (!owns[worker]) owns[worker] = brw_own_new();
    return owns[worker];
}

/* A struct of the kids, which lie in the owners of several workers. It gets a reference to each. */
static int join_columns(brw_own **owns, int workers, struct ArrowArray *kids, int32_t ncols, size_t n, struct ArrowArray *out)
{
    brw_own *first = worker_own(owns, 0);
    if (!first || brw_out_struct(first, kids, ncols, n, out)) return -1;
    owns[0] = NULL;            /* it belongs to the struct now */
    for (int w = 1; w < workers; w++) { brw_own_free(owns[w]); owns[w] = NULL; }
    return 0;
}

/* ---- scan ---- */

/* A row group on its way out. */
typedef struct {
    uint32_t rg;
    int bad;                   /* the filter failed */
    picked rows;
    uint64_t *mask;            /* these two are one piece of memory for `room` rows, kept from one window to the next */
    uint32_t *idx;
    size_t room;
    brw_own **owns;            /* one for each worker */
    struct ArrowArray *kids;   /* released where the column failed */
} slot;

typedef struct {
    brw_file *f;
    brw_arena arena;
    uint32_t *cols;
    uint8_t *strings;          /* the layout of each column */
    int32_t ncols;
    brw_filter filter;
    brw_fwork *work;           /* one for each worker */
    int nthreads, workers;
    memory *memory;            /* one for each worker */
    /* The window: row groups that are filtered together. slots[at .. ready) are decoded as well. */
    slot *slots;
    size_t nslots, at, ready, filled;
    size_t first;              /* where the slots begin that are being decoded */
    size_t enough;             /* rows to decode in one go */
    size_t most;               /* a window takes no further row group once it has so many rows */
    uint32_t next;             /* the first row group that was not in a window yet */
    bool failed;
    char error[512];
} scan;

static int slot_memory(const scan *s, slot *t)
{
    size_t rows = brw_blocks(brw_rg_rows(s->f, t->rg)) * BRW_BLOCK, words = rows / 64;
    if (t->room >= rows && t->room <= 4 * rows) return 0;
    free(t->mask);             /* too small, or a waste: the row groups of many files may differ a lot */
    t->room = 0;
    t->mask = malloc(words * sizeof *t->mask + rows * sizeof *t->idx);
    if (!t->mask) return brw_fail("out of memory");
    t->idx = (uint32_t *)(t->mask + words);
    t->room = rows;
    return 0;
}

typedef struct { const scan *s; uint32_t rg; } group_rows;

static int test_rows(void *ctx, int test, const uint64_t *sel, uint64_t *out)
{
    const group_rows *g = ctx;
    brw_file *f = g->s->f;
    const brw_fpred *p = &g->s->filter.test[test];
    const brw_chunk *ch = brw_file_chunk(f, g->rg, (uint32_t)p->col);
    if (!ch) return -1;
    brw_chunk_mask(ch, p, 0, brw_blocks(brw_rg_rows(f, g->rg)), sel, out);
    int bad = brw_chunk_check(f, g->rg, (uint32_t)p->col, ch);
    brw_chunk_done(ch);
    return bad;
}

/* Find the rows that satisfy the predicates. */
static int filter(const scan *s, slot *t, int worker)
{
    size_t n = brw_rg_rows(s->f, t->rg), nb = brw_blocks(n);
    uint32_t left;
    t->rows = (picked){ .n = n, .m = n };
    if (brw_filter_none(&s->filter)) return 0;
    if (slot_memory(s, t) || brw_filter_rows(&s->filter, &s->work[worker], t->rg, true, test_rows, &(group_rows){ s, t->rg }, NULL, t->mask, &left)) return -1;
    t->rows.m = left;
    if (left == 0 || left == n) return 0;
    t->rows.mask = t->mask;
    for (size_t b = 0; b < nb; b++) t->rows.live += !brw_block_empty(t->mask + b * BRW_BLOCK_WORDS);
    if (t->rows.m > t->rows.live * few_in_block(BRW_ENC_RAW)) return 0;
    list_rows(t->mask, n, t->idx);
    t->rows.idx = t->idx;
    return 0;
}

static void filter_task(void *ctx, size_t task, int worker)
{
    scan *s = ctx;
    s->slots[task].bad = filter(s, &s->slots[task], worker);
}

static int scan_column(scan *s, slot *t, size_t i, int worker)
{
    brw_own *o = worker_own(t->owns, worker);
    return o ? out_chunk(o, s->f, t->rg, s->cols[i], &t->rows, s->strings[i], &s->memory[worker], &t->kids[i]) : -1;
}

static void column_task(void *ctx, size_t task, int worker)
{
    scan *s = ctx;
    slot *t = &s->slots[s->first + task / (size_t)s->ncols];
    if (!t->bad && t->rows.m) scan_column(s, t, task % (size_t)s->ncols, worker);
}

#define SMALL_GROUP 65536      /* see size_window */

/* Filter the next row groups that the zone maps do not rule out. */
static void fill_window(scan *s)
{
    s->at = s->ready = s->filled = 0;
    for (size_t rows = 0; s->next < brw_num_rgs(s->f) && s->filled < s->nslots && rows < s->most; s->next++) {
        if (brw_filter_zone(&s->filter, &s->work[0], s->next) == 0) continue;
        rows += brw_min(brw_rg_rows(s->f, s->next), SMALL_GROUP);
        slot *t = &s->slots[s->filled++];
        t->rg = s->next;
        for (int32_t i = 0; i < s->ncols; i++) t->kids[i].release = NULL;
    }
    for (size_t i = s->filled; i < s->nslots; i++) {
        free(s->slots[i].mask);
        s->slots[i].mask = NULL;
        s->slots[i].room = 0;
    }
    brw_parallel(s->nthreads, s->filled, filter_task, s);
}

static void decode_some(scan *s)
{
    s->first = s->ready;
    for (size_t rows = 0; s->ready < s->filled && rows < s->enough; s->ready++) rows += brw_min(s->slots[s->ready].rows.m, SMALL_GROUP);
    brw_parallel(s->nthreads, (s->ready - s->first) * (size_t)s->ncols, column_task, s);
}

static void drop_slot(const scan *s, slot *t)
{
    for (int w = 0; w < s->workers; w++) { brw_own_free(t->owns[w]); t->owns[w] = NULL; }
}

/* The batch of a slot. What failed in a worker is done again, for the message in this thread. */
static int finish_slot(scan *s, slot *t, struct ArrowArray *out)
{
    if (t->bad && (t->bad = filter(s, t, 0))) return -1;
    if (t->rows.m == 0) return 0;
    for (int32_t i = 0; i < s->ncols; i++) if (!t->kids[i].release && scan_column(s, t, (size_t)i, 0)) return -1;
    return join_columns(t->owns, s->workers, t->kids, s->ncols, t->rows.m, out);
}

/* Keep the message: the stream may be asked for it on another thread. */
static int stream_fail(scan *s)
{
    snprintf(s->error, sizeof s->error, "%s", brw_last_error());
    return EIO;
}

static int stream_next(struct ArrowArrayStream *st, struct ArrowArray *out)
{
    scan *s = st->private_data;
    out->release = NULL;       /* the end of the stream */
    if (s->failed) return EIO;
    while (!out->release) {
        if (s->at == s->filled) fill_window(s);
        if (s->filled == 0) return 0;
        if (s->at == s->ready) decode_some(s);
        slot *t = &s->slots[s->at++];
        int bad = finish_slot(s, t, out);
        drop_slot(s, t);
        s->failed = bad;
        if (bad) return stream_fail(s);
    }
    return 0;
}

static int stream_schema(struct ArrowArrayStream *st, struct ArrowSchema *out)
{
    scan *s = st->private_data;
    out->release = NULL;
    return columns_schema(s->f, s->cols, s->ncols, s->strings, out) ? stream_fail(s) : 0;
}

static const char *stream_error(struct ArrowArrayStream *st)
{
    scan *s = st->private_data;
    return s->error[0] ? s->error : NULL;
}

static void scan_free(scan *s)
{
    for (size_t i = 0; s->slots && i < s->nslots; i++) {
        slot *t = &s->slots[i];
        if (t->owns) drop_slot(s, t);
        free(t->mask);
    }
    for (int w = 0; s->memory && w < s->workers; w++) { free(s->memory[w].values.p); free(s->memory[w].rows.p); }
    brw_close(s->f);
    brw_arena_free(&s->arena);
    free(s);
}

static void stream_release(struct ArrowArrayStream *st)
{
    scan_free(st->private_data);
    st->release = NULL;
}

/* Decode so many rows in one go that each thread has 16 columns to do, but no more: memory that the
 * caller gives back is used again, and fresh pages are slow. A filter may leave few rows, so with
 * one the window is larger. Many files may have small row groups. Then more of them are in the window: as many as
 * have the rows of so many groups with SMALL_GROUP rows. A larger group counts like one of these. */
static void size_window(scan *s)
{
    size_t threads = (size_t)s->workers, most = threads == 1 ? 1 : 2 * threads;
    size_t groups = brw_min(16 * threads / brw_max((size_t)s->ncols, 1) + 1, most), nrgs = brw_max(brw_num_rgs(s->f), 1);
    size_t size = brw_max(brw_num_rows(s->f) / nrgs, 1024);
    s->enough = groups * SMALL_GROUP;
    if (!brw_filter_none(&s->filter)) groups = most;
    s->most = groups * SMALL_GROUP;
    s->nslots = brw_min(groups * brw_max(SMALL_GROUP / size, 1), nrgs);
}

static int scan_memory(scan *s)
{
    s->memory = brw_alloc(&s->arena, (size_t)s->workers * sizeof *s->memory);
    s->slots = brw_alloc(&s->arena, s->nslots * sizeof *s->slots);
    s->work = brw_alloc(&s->arena, (size_t)s->workers * sizeof *s->work);
    if (!s->memory || !s->slots || !s->work) return -1;
    for (int i = 0; i < s->workers; i++) if (brw_filter_work(&s->filter, &s->work[i], &s->arena)) return -1;
    for (size_t i = 0; i < s->nslots; i++) {
        s->slots[i].kids = brw_alloc(&s->arena, (size_t)s->ncols * sizeof *s->slots[i].kids);
        s->slots[i].owns = brw_alloc(&s->arena, (size_t)s->workers * sizeof *s->slots[i].owns);
        if (!s->slots[i].kids || !s->slots[i].owns) return -1;
    }
    return 0;
}

int brw_scan(brw_file *f, const int32_t *cols, int32_t ncols, const brw_pred *preds, int32_t npreds,
             int strings, int nthreads, struct ArrowArrayStream *out)
{
    if (npreds < 0) return brw_fail("%d predicates", npreds);
    scan *s = calloc(1, sizeof *s);
    if (!s) return brw_fail("out of memory");
    brw_file_retain(f);
    s->f = f;
    s->nthreads = nthreads;
    s->workers = brw_workers(nthreads);
    s->cols = choose_columns(f, cols, ncols, strings, &s->arena, &s->ncols, &s->strings);
    if (!s->cols || brw_filter_compile(&s->filter, f, preds, npreds, &s->arena)) { scan_free(s); return -1; }
    size_window(s);
    if (scan_memory(s)) { scan_free(s); return -1; }
    *out = (struct ArrowArrayStream){
        .get_schema = stream_schema, .get_next = stream_next, .get_last_error = stream_error, .release = stream_release, .private_data = s,
    };
    return 0;
}

/* ---- take: the order of the rows ---- */

/* Rows of one row group: idx[from .. to) of the plan. */
typedef struct {
    uint32_t rg;
    size_t from, to;
} part;
#define PART_ROWS 65536        /* a part has no more, so that threads can share a large row group */
#define SMALL_TAKE 4096        /* up to here, all rows are sorted in one go */

/* The rows in rising order: number i is row idx[i] of its row group, and belongs in place at[i] of
 * the result, or i when `at` is NULL. */
typedef struct {
    size_t n;
    uint32_t *idx, *at;
    part *parts;
    size_t nparts;
} plan;

static unsigned bits_for(uint64_t x) { return x ? 64 - (unsigned)__builtin_clzll(x) : 0; }

/* Sort by the bits [low, low + bits) of a key. The result is in `key` or in `tmp`. */
static uint64_t *radix_sort(uint64_t *key, uint64_t *tmp, size_t n, unsigned low, unsigned bits)
{
    if (n <= 48) {
        for (size_t i = 1; i < n; i++) {
            uint64_t x = key[i];
            size_t at = i;
            for (; at > 0 && key[at - 1] > x; at--) key[at] = key[at - 1];
            key[at] = x;
        }
        return key;
    }
    unsigned passes = (bits + 8) / 9, digit = passes ? (bits + passes - 1) / passes : 0;
    for (unsigned p = 0; p < passes; p++, low += digit) {
        uint32_t start[512] = { 0 }, sum = 0, mask = (1u << digit) - 1;
        for (size_t i = 0; i < n; i++) start[key[i] >> low & mask]++;
        for (uint32_t d = 0; d <= mask; d++) { uint32_t k = start[d]; start[d] = sum; sum += k; }
        for (size_t i = 0; i < n; i++) tmp[start[key[i] >> low & mask]++] = key[i];
        uint64_t *t = key;
        key = tmp;
        tmp = t;
    }
    return key;
}

static void add_parts(plan *p, uint32_t rg, size_t from, size_t to)
{
    for (; from < to; from += PART_ROWS) p->parts[p->nparts++] = (part){ rg, from, brw_min(to, from + PART_ROWS) };
}

/* Rising rows. */
static void plan_rising(plan *p, const int64_t *rows, const brw_rg_map *m)
{
    for (size_t i = 0; i < p->n;) {
        uint32_t rg = brw_rg_of(m, (uint64_t)rows[i]);
        uint64_t start = brw_rg_first(m, rg), size = brw_rg_first(m, rg + 1) - start;
        size_t from = i;
        for (; i < p->n && (uint64_t)rows[i] - start < size; i++) p->idx[i] = (uint32_t)((uint64_t)rows[i] - start);
        add_parts(p, rg, from, i);
    }
}

static int plan_small(plan *p, const int64_t *rows, const brw_rg_map *m, uint64_t total, brw_arena *a)
{
    size_t n = p->n;
    unsigned low = bits_for(n - 1);     /* at most 12, and a file has fewer than 2^52 rows */
    uint64_t *key = brw_alloc_raw(a, 2 * n * 8);
    int64_t *sorted = brw_alloc_raw(a, n * 8);
    if (!key || !sorted) return -1;
    for (size_t i = 0; i < n; i++) key[i] = (uint64_t)rows[i] << low | i;
    key = radix_sort(key, key + n, n, low, bits_for(total - 1));
    for (size_t i = 0; i < n; i++) {
        sorted[i] = (int64_t)(key[i] >> low);
        p->at[i] = (uint32_t)(key[i] & ((UINT64_C(1) << low) - 1));
    }
    plan_rising(p, sorted, m);
    return 0;
}

/* Many rows: deal them out to their row groups, then sort each of these. */
typedef struct {
    plan *p;
    const int64_t *rows;
    uint64_t *key;             /* row in the row group << 32 | place in the result */
    size_t *at;                /* for each piece of `rows` and each row group: rows, then where the next goes */
    size_t pieces, nrgs;
    brw_rg_map map;
    atomic_bool bad;
} sort_job;

static void count_task(void *ctx, size_t piece, int worker)
{
    const sort_job j = *(const sort_job *)ctx;
    size_t *count = j.at + piece * j.nrgs, n = j.p->n, to = (piece + 1) * n / j.pieces;
    for (size_t i = piece * n / j.pieces; i < to; i++) count[brw_rg_of(&j.map, (uint64_t)j.rows[i])]++;
}

static void deal_task(void *ctx, size_t piece, int worker)
{
    const sort_job j = *(const sort_job *)ctx;
    size_t *at = j.at + piece * j.nrgs, n = j.p->n, to = (piece + 1) * n / j.pieces;
    for (size_t i = piece * n / j.pieces; i < to; i++) {
        uint64_t row = (uint64_t)j.rows[i];
        uint32_t rg = brw_rg_of(&j.map, row);
        j.key[at[rg]++] = (row - brw_rg_first(&j.map, rg)) << 32 | i;
    }
}

static void sort_task(void *ctx, size_t rg, int worker)
{
    sort_job *j = ctx;
    /* What the last piece put in the group before ends where this one starts. */
    const size_t *end = j->at + (j->pieces - 1) * j->nrgs;
    size_t from = rg ? end[rg - 1] : 0, n = end[rg] - from;
    uint64_t *tmp = malloc(brw_max(n, 1) * sizeof *tmp);
    if (!tmp) { atomic_store_explicit(&j->bad, true, memory_order_relaxed); return; }
    const uint64_t *key = radix_sort(j->key + from, tmp, n, 32, bits_for(j->map.rg_rows - 1));
    for (size_t i = 0; i < n; i++) {
        j->p->idx[from + i] = (uint32_t)(key[i] >> 32);
        j->p->at[from + i] = (uint32_t)key[i];
    }
    free(tmp);
}

static void sort_all(void *ctx, size_t task, int worker) { brw_share_late(((sort_job *)ctx)->nrgs, false, sort_task, ctx); }

static int plan_large(plan *p, const int64_t *rows, const brw_rg_map *m, uint32_t nrgs, int nthreads, brw_arena *a)
{
    sort_job j = { .p = p, .rows = rows, .map = *m, .nrgs = nrgs };
    j.pieces = brw_min((size_t)brw_workers(nthreads), p->n / PART_ROWS + 1);
    j.key = brw_alloc_raw(a, p->n * sizeof *j.key);
    j.at = brw_alloc(a, j.pieces * nrgs * sizeof *j.at);
    if (!j.key || !j.at) return -1;
    brw_parallel(nthreads, j.pieces, count_task, &j);
    size_t sum = 0;
    for (size_t g = 0; g < nrgs; g++) {
        for (size_t k = 0; k < j.pieces; k++) {
            size_t *at = &j.at[k * nrgs + g], count = *at;
            *at = sum;
            sum += count;
        }
    }
    brw_parallel(nthreads, j.pieces, deal_task, &j);
    brw_parallel(nthreads, 1, sort_all, &j);
    if (atomic_load(&j.bad)) return brw_fail("out of memory");
    const size_t *end = j.at + (j.pieces - 1) * nrgs;
    for (uint32_t g = 0; g < nrgs; g++) add_parts(p, g, g ? end[g - 1] : 0, end[g]);
    return 0;
}

static int make_plan(plan *p, const brw_file *f, const int64_t *rows, size_t n, int nthreads, brw_arena *a)
{
    uint64_t total = brw_num_rows(f), wrong = 0, falls = 0;
    if (n > UINT32_MAX) return brw_fail("%zu rows in one take; at most %u are possible", n, UINT32_MAX);
    if (n) wrong = (uint64_t)rows[0] >= total;
    for (size_t i = 1; i < n; i++) {
        wrong |= (uint64_t)rows[i] >= total;
        falls |= rows[i] < rows[i - 1];
    }
    for (size_t i = 0; wrong && i < n; i++)
        if ((uint64_t)rows[i] >= total) return brw_fail("row %lld is not in the file, which has %llu rows", (long long)rows[i], (unsigned long long)total);
    uint32_t nrgs = brw_num_rgs(f);
    const brw_rg_map *m = brw_file_map(f);
    *p = (plan){ .n = n, .idx = brw_alloc_raw(a, n * 4), .at = falls ? brw_alloc_raw(a, n * 4) : NULL };
    p->parts = brw_alloc_raw(a, (brw_min(n, nrgs) + n / PART_ROWS) * sizeof *p->parts);
    if (!p->idx || !p->parts || (falls && !p->at)) return -1;
    if (falls) return n <= SMALL_TAKE ? plan_small(p, rows, m, total, a) : plan_large(p, rows, m, nrgs, nthreads, a);
    plan_rising(p, rows, m);
    return 0;
}

/* ---- take: one column ---- */

typedef struct {
    brw_file *f;
    const plan *p;
    uint32_t col;
    const brw_col *c;
    unsigned width;            /* of `values`: a bool takes a byte, since threads cannot share bytes of bits */
    void *values;              /* numbers, or brw_sv */
    uint8_t *valid;            /* a byte for each row, or NULL when none is null */
    brw_heap *heaps;           /* strings: one for each part */
    atomic_bool bad;
} take_job;

static void put_numbers(const uint64_t *restrict v, const uint32_t *restrict at, size_t n, unsigned width, void *restrict out)
{
    switch (width) {
#define X(W, T) case W: { T *restrict o = out; for (size_t i = 0; i < n; i++) o[at[i]] = (T)v[i]; return; }
    X(1, uint8_t) X(2, uint16_t) X(4, uint32_t) X(8, uint64_t)
#undef X
    default: {                 /* decimals: the other words repeat the sign */
        uint64_t *restrict o = out;
        size_t words = width / 8;
        for (size_t i = 0; i < n; i++)
            for (size_t k = 0; k < words; k++) o[at[i] * words + k] = k ? (uint64_t)((int64_t)v[i] >> 63) : v[i];
    }
    }
}

static void take_numbers(const take_job *j, const brw_node *nd, const uint32_t *idx, size_t from, size_t n)
{
    static const brw_col BYTE = { .width = 1 };
    const brw_col *c = j->c->is_bool ? &BYTE : j->c;
    uint64_t v[PIECE];
    for (size_t i = 0; i < n; i += PIECE) {
        size_t k = brw_min(n - i, PIECE);
        if (nd) brw_num_gather(nd, idx + i, k, v);
        else memset(v, 0, k * 8);
        if (!j->p->at) { brw_num_pack(c, v, k, (uint8_t *)j->values + (from + i) * j->width); continue; }
        if (nd && c->xform == BRW_XF_U64) flip_signs(v, k);
        put_numbers(v, j->p->at + from + i, k, j->width, j->values);
    }
}

static int take_strings(const take_job *j, const brw_chunk *ch, const uint32_t *idx, size_t from, size_t n, brw_heap *heap)
{
    brw_str_ahead_of(ch->root, idx, n);
    for (size_t i = 0; i < n; i += BRW_BLOCK) {
        size_t k = brw_min(n - i, BRW_BLOCK);
        const uint32_t *at = j->p->at ? j->p->at + from + i : NULL;
        brw_sv *out = j->values, some[BRW_BLOCK], *v = at ? some : out + from + i;
        brw_str_gather(ch->root, idx + i, k, v, heap);
        if (!ch->kept && brw_views_keep(v, k, heap)) return -1;
        for (size_t x = 0; at && x < k; x++) out[at[x]] = v[x];
    }
    return 0;
}

static void take_valid(const take_job *j, const brw_chunk *ch, const uint32_t *idx, size_t from, size_t n)
{
    for (size_t i = 0; i < n; i++)
        j->valid[j->p->at ? j->p->at[from + i] : from + i] = ch->root && (!ch->valid || (ch->valid[idx[i] / 64] >> (idx[i] % 64) & 1));
}

static void take_part(void *ctx, size_t task, int worker)
{
    take_job *j = ctx;
    const part *q = &j->p->parts[task];
    const uint32_t *idx = j->p->idx + q->from;
    size_t n = q->to - q->from;
    const brw_chunk *ch = brw_file_chunk(j->f, q->rg, j->col);
    int bad = ch ? 0 : -1;
    if (ch && j->valid) take_valid(j, ch, idx, q->from, n);
    if (ch && j->c->cls != BRW_CLS_STR) take_numbers(j, ch->root, idx, q->from, n);
    else if (ch && ch->root) bad = take_strings(j, ch, idx, q->from, n, &j->heaps[task]);
    if (!bad) bad = brw_chunk_check(j->f, q->rg, j->col, ch);
    brw_chunk_done(ch);
    if (bad) atomic_store_explicit(&j->bad, true, memory_order_relaxed);
}

static bool any_nulls(const take_job *j)
{
    for (size_t i = 0; i < j->p->nparts; i++) if (brw_file_zone(j->f, j->p->parts[i].rg, j->col)->nulls) return true;
    return false;
}

static int pack_bytes(brw_own *o, const uint8_t *bytes, size_t n, uint64_t **out)
{
    *out = brw_alloc_raw(&o->arena, brw_words(n) * 8);
    if (*out) bm_pack(bytes, *out, n);
    return *out ? 0 : -1;
}

/* Fill the job's arrays and turn them into an Arrow array. What does not go out lies in `tmp`. */
static int run_take(take_job *j, brw_own *o, brw_arena *tmp, int strings, int nthreads, struct ArrowArray *out)
{
    size_t n = j->p->n, nulls = 0;
    uint64_t *valid = NULL;
    bool text = j->c->cls == BRW_CLS_STR;
    if (j->c->is_null) {
        for (size_t i = 0; i < j->p->nparts; i++) {        /* only for the checks */
            const brw_chunk *ch = brw_file_chunk(j->f, j->p->parts[i].rg, j->col);
            if (!ch) return -1;
            brw_chunk_done(ch);
        }
        return brw_arr_null(o, n, out);
    }
    j->width = text ? sizeof(brw_sv) : j->c->is_bool ? 1 : j->c->width;
    j->values = brw_alloc_raw(text || j->c->is_bool ? tmp : &o->arena, n * j->width);
    if (text) j->heaps = brw_alloc(tmp, j->p->nparts * sizeof *j->heaps);
    if (!j->values || (text && !j->heaps) || (any_nulls(j) && !(j->valid = brw_alloc_raw(tmp, n)))) return -1;
    brw_share_late(j->p->nparts, false, take_part, j);
    bool again = atomic_exchange(&j->bad, false);      /* for the message in this thread */
    for (size_t i = 0; again && i < j->p->nparts; i++) {
        take_part(j, i, 0);
        if (atomic_load(&j->bad)) return -1;
    }
    if (j->valid) {
        if (pack_bytes(o, j->valid, n, &valid)) return -1;
        nulls = n - bm_count(valid, n);
    }
    if (text) return brw_arr_strings(o, j->c, j->values, nulls ? valid : NULL, nulls, n, strings, nthreads, out);
    uint64_t *bits = j->values;
    if (j->c->is_bool && pack_bytes(o, j->values, n, &bits)) return -1;
    return brw_arr(o, valid, nulls, n, (const void *const[]){ bits }, 1, out);
}

/* ---- take: all columns ---- */

typedef struct {
    brw_file *f;
    plan p;
    const uint32_t *cols;
    uint8_t *strings;          /* the layout of each column */
    int32_t ncols;
    int nthreads, workers;
    brw_own **owns;            /* one for each worker */
    struct ArrowArray *kids;   /* released where the column failed */
} take;

static int take_column(take *t, size_t i, int worker)
{
    brw_own *o = worker_own(t->owns, worker);
    take_job j = { .f = t->f, .p = &t->p, .col = t->cols[i], .c = brw_file_col(t->f, t->cols[i]) };
    brw_arena tmp = { NULL };
    if (!o) return -1;
    int bad = run_take(&j, o, &tmp, t->strings[i], t->nthreads, &t->kids[i]);
    for (size_t k = 0; j.heaps && k < t->p.nparts; k++) brw_heap_free(&j.heaps[k]);
    brw_arena_free(&tmp);
    return bad;
}

static void take_task(void *ctx, size_t task, int worker) { take_column(ctx, task, worker); }

/* The only task of a call. Threads share the columns or the rows, whichever has more parts. */
static void take_columns(void *ctx, size_t task, int worker)
{
    take *t = ctx;
    if (t->p.nparts < (size_t)t->ncols) brw_share_late((size_t)t->ncols, false, take_task, t);
    else for (int32_t i = 0; i < t->ncols; i++) take_column(t, (size_t)i, worker);
}

static int take_all(take *t, brw_arena *a, struct ArrowArray *out)
{
    t->workers = brw_workers(t->nthreads);
    t->owns = brw_alloc(a, (size_t)t->workers * sizeof *t->owns);
    t->kids = brw_alloc(a, (size_t)t->ncols * sizeof *t->kids);
    if (!t->owns || !t->kids) return -1;
    brw_parallel(t->nthreads, 1, take_columns, t);
    int bad = 0;
    for (int32_t i = 0; !bad && i < t->ncols; i++) if (!t->kids[i].release) bad = take_column(t, (size_t)i, 0);
    if (!bad) bad = join_columns(t->owns, t->workers, t->kids, t->ncols, t->p.n, out);
    for (int w = 0; w < t->workers; w++) brw_own_free(t->owns[w]);
    return bad;
}

int brw_take(brw_file *f, const int32_t *cols, int32_t ncols, const int64_t *rows, size_t nrows,
             int strings, int nthreads, struct ArrowArray *out, struct ArrowSchema *out_schema)
{
    brw_arena a = { NULL };
    struct ArrowSchema schema;
    take t = { .f = f, .nthreads = nthreads };
    t.cols = choose_columns(f, cols, ncols, strings, &a, &t.ncols, &t.strings);
    int bad = !t.cols || make_plan(&t.p, f, rows, nrows, nthreads, &a) || columns_schema(f, t.cols, t.ncols, t.strings, &schema) ? -1 : 0;
    if (!bad) {
        bad = take_all(&t, &a, out);
        if (bad) schema.release(&schema);
        else *out_schema = schema;
    }
    brw_arena_free(&a);
    return bad;
}
