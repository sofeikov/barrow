/* String nodes: opening, reading, predicates, and the choice between encodings.
 *
 * STR_RAW, FSST and ZSTD are called text nodes here: offsets in kid 0 cut a run of bytes into strings.
 * Offsets are not checked when a node is opened, because that would mean unpacking all of them.
 * Every read brings the ones it uses into range instead, which costs next to nothing.
 */
#include "frames.h"
#include "fsst.h"
#include "fsst_search.h"

#include <stdio.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* Bytes that may be read after any string of a text node: at least the header of the offsets kid
 * follows them in the file, and buffers of this file have as many to spare. */
#define STR_SLACK 16
_Static_assert(FSST_SLACK >= STR_SLACK && FRAME_GAP >= STR_SLACK, "decompressed strings need it too");

/* ---- memory ---- */

/* The functions that read cannot report an error, and a wrong answer would be worse than none. */
static void *need(void *p)
{
    if (!p) {
        fprintf(stderr, "barrow: %s\n", brw_last_error());
        abort();
    }
    return p;
}

uint8_t *brw_heap_get(brw_heap *h, size_t n)
{
    if (n > h->left || !h->cur) {
        size_t cap = n > 1 << 20 ? n : brw_max(4 * n, 65536);
        uint8_t *p = brw_alloc_raw(&h->arena, cap);
        if (!p) return NULL;
        h->cur = p;
        h->left = cap;
    }
    uint8_t *p = h->cur;
    h->cur += n;
    h->left -= n;
    return p;
}

int brw_views_keep(brw_sv *v, size_t n, brw_heap *h)
{
    brw_sv last = { 0 };                 /* the one before, where it was. A row that repeats shares its copy */
    uint8_t *copy = NULL;
    for (size_t i = 0; i < n; i++) {
        if (v[i].len <= 12) continue;
        if (v[i].ptr != last.ptr || v[i].len != last.len) {
            last = v[i];
            if (!(copy = brw_heap_get(h, last.len))) return -1;
            memcpy(copy, last.ptr, last.len);
        }
        v[i].ptr = copy;
    }
    return 0;
}

/* Give back the last n bytes of what brw_heap_get returned last. */
static inline void heap_return(brw_heap *h, size_t n)
{
    h->cur -= n;
    h->left += n;
}

void brw_heap_free(brw_heap *h)
{
    brw_arena_free(&h->arena);
    memset(h, 0, sizeof *h);
}

/* ---- views ---- */

/* brw_sv_make without a branch, for p with 12 readable bytes whatever `len` is. */
static inline brw_sv view_of(const uint8_t *p, size_t len)
{
    static const uint32_t HEAD[14] = { 0, 0xFF, 0xFFFF, 0xFFFFFF, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
    static const uint64_t REST[14] = {
        0, 0, 0, 0, 0, 0xFF, 0xFFFF, 0xFFFFFF, UINT32_MAX, UINT64_C(0xFFFFFFFFFF), UINT64_C(0xFFFFFFFFFFFF),
        UINT64_C(0xFFFFFFFFFFFFFF), UINT64_MAX, 0,
    };
    size_t k = brw_min(len, 13);
    uint64_t w[2] = { (uint32_t)len | (uint64_t)(load32(p) & HEAD[k]) << 32, load64(p + 4) & REST[k] };
    w[1] = len > 12 ? (uint64_t)(uintptr_t)p : w[1];
    brw_sv v;
    memcpy(&v, w, 16);
    return v;
}

/* ---- opening ---- */

/* The dictionary of a DICT node: `sv` is what u.dict.sv points to, and `text` holds the same
 * strings as a node that is not compressed, for searches over all of them. */
typedef struct {
    brw_node text;
    brw_sv sv[];
} dictionary;

static inline const brw_node *dict_text(const brw_node *nd)
{
    return (const brw_node *)((const uint8_t *)nd->u.dict.sv - offsetof(dictionary, sv));
}

static int open_u64(brw_in *in, uint64_t *out)
{
    const uint8_t *p = brw_take_bytes(in, 8);
    if (p) memcpy(out, p, 8);
    return p ? 0 : -1;
}

static int open_const(brw_node *nd, brw_in *in)
{
    uint64_t len;
    const uint8_t *p;
    if (open_u64(in, &len) || !(p = brw_take_bytes(in, len))) return -1;
    if (len > UINT32_MAX) return brw_fail("corrupt node: a string of %llu bytes", (unsigned long long)len);
    nd->u.cst.sv = brw_sv_make(p, len);
    return 0;
}

static int open_text(brw_node *nd, brw_in *in, brw_arena *a)
{
    uint64_t len = 0;
    if (nd->enc == BRW_ENC_FSST) {
        const uint8_t *p;
        if (open_u64(in, &len) || !(p = brw_take_bytes(in, len))) return -1;
        brw_fsst *t = brw_alloc_raw(a, sizeof *t);
        if (!t || brw_fsst_open(p, len, t)) return -1;
        nd->u.str.table = t;
    }
    if (nd->enc == BRW_ENC_ZSTD) {
        if (brw_frames_open(in, nd->n, a, &nd->u.str.frames)) return -1;
    } else if (open_u64(in, &len) || !(nd->u.str.data = brw_take_bytes(in, len))) {
        return -1;
    }
    brw_node *off = nd->kid[0] = brw_kid_open(in, a);
    if (!off) return -1;
    if (off->cls != BRW_CLS_I64 || off->n != (uint64_t)nd->n + 1) return brw_fail("corrupt node: offsets that do not fit %u strings", nd->n);
    if (nd->enc == BRW_ENC_ZSTD) {
        brw_frames *fr = nd->u.str.frames;
        if (brw_frames_place(fr, off, a)) return -1;
        nd->u.str.len = fr->f[fr->n - 1].to;
        return 0;
    }
    nd->u.str.len = len;
    uint32_t at[2] = { 0, nd->n };
    uint64_t ends[2];
    brw_num_gather(off, at, 2, ends);
    if (ends[0] != 0 || ends[1] != len) return brw_fail("corrupt node: offsets that do not span the strings");
    return 0;
}

/* Bring the offsets of block b, which never fall, into the frames that hold its strings. */
static void keep_in_frames(const brw_node *nd, size_t b, size_t rows, uint64_t *off)
{
    const brw_frames *fr = nd->u.str.frames;
    for (const brw_frame *f = &fr->f[fr->of[b]]; f->end < b * BRW_BLOCK + rows; f++) {
        size_t k = f->end - b * BRW_BLOCK;
        if (off[k] == f->to) continue;
        for (size_t i = 0; i < k; i++) off[i] = brw_min(off[i], f->to);
        for (size_t i = k; i <= rows; i++) off[i] = brw_max(off[i], f->to);
        off[k] = f->to;
    }
}

/* The strings of block b lie between off[0] and off[rows], which are in range and never fall. For a
 * ZSTD node, each string lies in its frame. */
static size_t block_offsets(const brw_node *nd, size_t b, uint64_t off[BRW_BLOCK + 1])
{
    size_t rows = brw_block_len(nd->n, b);
    brw_num_decode(nd->kid[0], b, 1, off);
    if (rows == BRW_BLOCK) {
        uint32_t next = (uint32_t)((b + 1) * BRW_BLOCK);
        brw_num_gather(nd->kid[0], &next, 1, off + BRW_BLOCK);
    }
    uint64_t from = 0, to = nd->u.str.len;
    if (nd->enc == BRW_ENC_ZSTD) {
        const brw_frames *fr = nd->u.str.frames;
        from = fr->f[fr->of[b]].from;
        to = fr->f[brw_frame_of(fr, b * BRW_BLOCK + rows - 1)].to;
    }
    /* A sign bit shows an offset beyond 2^63 or a step down. */
    uint64_t bad = 0;
    for (size_t i = 0; i < rows; i++) bad |= off[i] | (off[i + 1] - off[i]);
    if (bad >> 63 || off[0] < from || off[rows] > to) {
        for (size_t i = 0, last = from; i <= rows; i++) last = off[i] = brw_max(last, brw_min(off[i], to));
    }
    if (nd->enc == BRW_ENC_ZSTD) keep_in_frames(nd, b, rows, off);
    return rows;
}

/* Where the strings of a block are in memory: byte x of the node, or of the text of a ZSTD node, is
 * at bytes[x]. That holds for the strings before `to`. Only a ZSTD node has more than one such
 * piece in a block, and only where strings are long. */
typedef struct {
    const uint8_t *bytes;
    size_t to;
} piece;

/* The piece with string i of block b. This decompresses a frame at its first use. */
static piece piece_at(const brw_node *nd, size_t b, size_t rows, size_t i)
{
    if (nd->enc != BRW_ENC_ZSTD) return (piece){ nd->u.str.data, rows };
    brw_frames *fr = nd->u.str.frames;
    uint32_t f = brw_frame_of(fr, b * BRW_BLOCK + i);
    return (piece){ need((void *)(uintptr_t)brw_frames_text(fr, f)), brw_min(fr->f[f].end - b * BRW_BLOCK, rows) };
}

/* A dictionary of n strings with room for `room` bytes and FSST_SLACK after them. The caller fills
 * in the bytes, where each string ends, and the views. */
static dictionary *new_dictionary(size_t n, size_t room, brw_arena *a, uint8_t **bytes, uint64_t **end)
{
    dictionary *d = brw_alloc_raw(a, sizeof *d + n * sizeof *d->sv);
    brw_node *off = brw_alloc(a, sizeof *off);
    *end = brw_alloc_raw(a, (n + 1) * 8);
    *bytes = brw_alloc_raw(a, room + FSST_SLACK);
    if (!d || !off || !*end || !*bytes) return NULL;
    *off = (brw_node){ .enc = BRW_ENC_RAW, .cls = BRW_CLS_I64, .n = (uint32_t)n + 1 };
    off->u.raw = (brw_narrow){ .data = (const uint8_t *)*end, .width = 8 };
    d->text = (brw_node){ .enc = BRW_ENC_STR_RAW, .cls = BRW_CLS_STR, .n = (uint32_t)n, .kid = { off } };
    d->text.u.str.data = *bytes;
    return d;
}

/* `nd` as a STR_RAW node: the text of a ZSTD node, decompressed at once into `a`. */
static int unpack_text(brw_node *nd, brw_arena *a)
{
    uint8_t *text = brw_alloc_raw(a, nd->u.str.len + FSST_SLACK);
    if (!text || brw_frames_unpack(nd->u.str.frames, text)) return -1;
    memset(text + nd->u.str.len, 0, FSST_SLACK);
    nd->enc = BRW_ENC_STR_RAW;
    nd->u.str.data = text;
    return 0;
}

static dictionary *open_dictionary(const brw_node *kid, brw_arena *a)
{
    size_t n = kid->n, len = 0;
    bool fsst = kid->enc == BRW_ENC_FSST;
    uint8_t *bytes = NULL;
    uint64_t *end = NULL, next = 0;
    dictionary *d = fsst ? new_dictionary(n, 8 * kid->u.str.len, a, &bytes, &end) : brw_alloc_raw(a, sizeof *d + n * sizeof *d->sv);
    if (!d) return NULL;
    if (!fsst) d->text = *kid;            /* views into the file, or the unpacked text */
    if (kid->enc == BRW_ENC_CONST) {
        for (size_t i = 0; i < n; i++) d->sv[i] = kid->u.cst.sv;
        return d;
    }
    for (size_t b = 0; b < brw_blocks(n); b++) {
        uint64_t in[BRW_BLOCK + 1], out[BRW_BLOCK + 1];
        brw_sv *sv = d->sv + b * BRW_BLOCK;
        size_t rows = block_offsets(kid, b, in);
        /* Blocks that overlap could decompress to more than `bytes` holds. And whoever hands out the
         * views relies on it that the entries lie one after another: region_of in scan.c. */
        if (in[0] != next) {
            brw_fail("corrupt node: offsets that fall");
            return NULL;
        }
        next = in[rows];
        if (!fsst) {
            for (size_t i = 0; i < rows; i++) sv[i] = view_of(kid->u.str.data + in[i], in[i + 1] - in[i]);
            continue;
        }
        size_t more = brw_fsst_decode(kid->u.str.table, kid->u.str.data, in, rows, SIZE_MAX, bytes + len, out);
        for (size_t i = 0; i < rows; i++) sv[i] = view_of(bytes + len + out[i], out[i + 1] - out[i]);
        for (size_t i = 0; i <= rows; i++) end[b * BRW_BLOCK + i] = len + out[i];
        len += more;
    }
    if (fsst) d->text.u.str.len = len;
    return d;
}

/* Copy n bytes, 32 at a time. Up to 31 more are read and written, and these may be the bytes just
 * written: the parts of a dictionary lie one after another. */
static inline void copy32(uint8_t *to, const uint8_t *from, size_t n)
{
    for (size_t i = 0; i < n; i += 32) {
        uint64_t x[4];
        memcpy(x, from + i, 32);
        memcpy(to + i, x, 32);
    }
}
_Static_assert(FSST_SLACK >= 32, "there is room for it");

/* Entries that leave out the first shared[i] bytes, because the one before starts with them too.
 * `slack`: there are FSST_SLACK bytes behind the text of a STR_RAW node. */
static dictionary *open_front(const brw_node *kid, bool slack, const uint8_t *shared, brw_arena *tmp, brw_arena *a)
{
    bool fsst = kid->enc == BRW_ENC_FSST;
    if (!fsst && kid->enc != BRW_ENC_STR_RAW) {
        brw_fail("corrupt node: strings without their start in encoding %u", kid->enc);
        return NULL;
    }
    size_t n = kid->n, room = (fsst ? 8 : 1) * kid->u.str.len, len = 0, before = 0, cap = 0;
    uint8_t *bytes, *buf = NULL;
    uint64_t *end, next = 0;
    for (size_t i = 0; i < n; i++) room += shared[i];
    dictionary *d = new_dictionary(n, room, a, &bytes, &end);
    if (!d) return NULL;
    end[0] = 0;
    for (size_t b = 0; b < brw_blocks(n); b++, shared += BRW_BLOCK, end += BRW_BLOCK) {
        uint64_t in[BRW_BLOCK + 1], out[BRW_BLOCK + 1], *at = in;
        size_t rows = block_offsets(kid, b, in);
        const uint8_t *rest = kid->u.str.data;
        if (in[0] != next) {      /* as in open_dictionary */
            brw_fail("corrupt node: offsets that fall");
            return NULL;
        }
        next = in[rows];
        if (fsst) {
            /* One block at a time, so that this stays in the cache and in the same pages. */
            size_t most = 8 * (in[rows] - in[0]) + FSST_SLACK;
            if (most > cap && !(buf = brw_alloc_raw(tmp, cap = most))) return NULL;
            brw_fsst_decode(kid->u.str.table, rest, in, rows, SIZE_MAX, buf, out);
            rest = buf;
            at = out;
        }
        for (size_t i = 0; i < rows; i++) {
            size_t k = shared[i], m = at[i + 1] - at[i];
            uint8_t *to = bytes + len;
            if (k > before) {
                brw_fail("corrupt node: a string that shares %zu bytes with one of %zu", k, before);
                return NULL;
            }
            copy32(to, to - before, k);
            if (slack || fsst) copy32(to + k, rest + at[i], m);
            else memcpy(to + k, rest + at[i], m);
            before = k + m;
            end[i + 1] = len += before;
        }
        /* Only now, because an entry overwrites what was written after the end of the one before. */
        for (size_t i = 0; i < rows; i++) d->sv[b * BRW_BLOCK + i] = view_of(bytes + end[i], end[i + 1] - end[i]);
    }
    d->text.u.str.len = len;
    return d;
}

static int open_dict(brw_node *nd, brw_in *in, brw_arena *a)
{
    uint64_t size;
    if (open_u64(in, &size)) return -1;
    if (size < 1 || size > BRW_MAX_DICT || nd->flags & ~BRW_DICT_FRONT)
        return brw_fail("corrupt node: a dictionary of %llu, flags %u", (unsigned long long)size, nd->flags);
    brw_node *codes = nd->kid[0] = brw_kid_open(in, a);
    if (!codes) return -1;
    if (codes->n != nd->n) return brw_fail("corrupt node: %u codes for %u strings", codes->n, nd->n);
    if (brw_codes_check(codes, size)) return -1;
    brw_node *kid = nd->kid[1] = brw_kid_open(in, a);
    if (!kid) return -1;
    if (kid->cls != BRW_CLS_STR || kid->enc == BRW_ENC_DICT || kid->n != size) return brw_fail("corrupt node: a dictionary that is not one");
    dictionary *d = NULL;
    brw_node text = *kid;
    bool front = nd->flags & BRW_DICT_FRONT, zstd = kid->enc == BRW_ENC_ZSTD;
    brw_arena tmp = { NULL };           /* what is of no use once the entries are put together */
    const uint8_t *shared = front ? brw_take_bytes(in, size) : NULL;
    if ((!front || shared) && !(zstd && unpack_text(&text, front ? &tmp : a)))
        d = front ? open_front(&text, zstd, shared, &tmp, a) : open_dictionary(&text, a);
    brw_arena_free(&tmp);
    if (!d) return -1;
    nd->u.dict.size = (uint32_t)size;
    nd->u.dict.sv = d->sv;
    return 0;
}

int brw_str_open(brw_node *nd, brw_in *in, brw_arena *a)
{
    if (nd->flags && nd->enc != BRW_ENC_DICT) return brw_fail("corrupt node: flags %u for encoding %u", nd->flags, nd->enc);
    switch (nd->enc) {
    case BRW_ENC_CONST: return open_const(nd, in);
    case BRW_ENC_STR_RAW:
    case BRW_ENC_FSST:
    case BRW_ENC_ZSTD: return open_text(nd, in, a);
    case BRW_ENC_DICT: return open_dict(nd, in, a);
    default: return brw_fail("corrupt node: encoding %u does not hold strings", nd->enc);
    }
}

/* ---- reading ---- */

/* Decompress the strings off[0 .. n], and set `end` as brw_fsst_decode does. */
static uint8_t *decompress(const brw_node *nd, const uint64_t *off, size_t n, uint64_t *end, brw_heap *heap)
{
    size_t room = 8 * (off[n] - off[0]) + FSST_SLACK;
    uint8_t *out = need(brw_heap_get(heap, room));
    size_t len = brw_fsst_decode(nd->u.str.table, nd->u.str.data, off, n, SIZE_MAX, out, end);
    heap_return(heap, room - len);
    return out;
}

void brw_str_decode(const brw_node *nd, size_t b0, size_t nb, brw_sv *out, brw_heap *heap)
{
    for (size_t b = b0; b < b0 + nb; b++, out += BRW_BLOCK) {
        size_t rows = brw_block_len(nd->n, b);
        if (nd->enc == BRW_ENC_CONST) {
            for (size_t i = 0; i < rows; i++) out[i] = nd->u.cst.sv;
        } else if (nd->enc == BRW_ENC_DICT) {
            uint16_t code[BRW_BLOCK];
            brw_codes_decode(nd->kid[0], b, 1, code);
            for (size_t i = 0; i < rows; i++) out[i] = nd->u.dict.sv[code[i]];
        } else {
            uint64_t off[BRW_BLOCK + 1], end[BRW_BLOCK + 1];
            block_offsets(nd, b, off);
            if (nd->enc == BRW_ENC_FSST) {
                const uint8_t *bytes = decompress(nd, off, rows, end, heap);
                for (size_t i = 0; i < rows; i++) out[i] = view_of(bytes + end[i], end[i + 1] - end[i]);
                continue;
            }
            for (size_t i = 0; i < rows;) {
                for (piece p = piece_at(nd, b, rows, i); i < p.to; i++) out[i] = view_of(p.bytes + off[i], off[i + 1] - off[i]);
            }
        }
    }
}

#define GATHER 512       /* rows gathered at a time */

static void gather_text(const brw_node *nd, const uint32_t *idx, size_t m, brw_sv *out, brw_heap *heap)
{
    /* Both offsets of each row, in the rising order that brw_num_gather wants: a row that repeats
     * is looked up once. */
    uint32_t at[2 * GATHER];
    uint64_t off[2 * GATHER], end[2];
    size_t k = 0;
    for (size_t i = 0; i < m; i++) {
        if (i > 0 && idx[i] == idx[i - 1]) continue;
        at[k++] = idx[i];
        at[k++] = idx[i] + 1;
    }
    brw_num_gather(nd->kid[0], at, k, off);
    k = 0;
    for (size_t i = 0; i < m; i++) {
        if (i > 0 && idx[i] == idx[i - 1]) { out[i] = out[i - 1]; continue; }
        uint64_t *o = off + k;
        k += 2;
        uint64_t from = 0, to = nd->u.str.len;
        const uint8_t *p = nd->u.str.data;
        if (nd->enc == BRW_ENC_ZSTD) {
            brw_frames *fr = nd->u.str.frames;
            uint32_t f = brw_frame_of(fr, idx[i]);
            from = fr->f[f].from;
            to = fr->f[f].to;
            p = need((void *)(uintptr_t)brw_frames_text(fr, f));
        }
        o[1] = brw_max(from, brw_min(o[1], to));
        o[0] = brw_max(from, brw_min(o[0], o[1]));
        p += o[0];
        size_t len = o[1] - o[0];
        if (nd->enc == BRW_ENC_FSST) {
            p = decompress(nd, o, 1, end, heap);
            len = end[1];
        }
        out[i] = view_of(p, len);
    }
}

void brw_str_gather(const brw_node *nd, const uint32_t *idx, size_t m, brw_sv *out, brw_heap *heap)
{
    if (nd->enc == BRW_ENC_CONST) {
        for (size_t i = 0; i < m; i++) out[i] = nd->u.cst.sv;
        return;
    }
    for (size_t k; m > 0; idx += k, out += k, m -= k) {
        k = brw_min(m, GATHER);
        if (nd->enc == BRW_ENC_DICT) {
            uint64_t code[GATHER];
            brw_num_gather(nd->kid[0], idx, k, code);
            for (size_t i = 0; i < k; i++) out[i] = nd->u.dict.sv[code[i]];
        } else {
            gather_text(nd, idx, k, out, heap);
        }
    }
}

/* ---- frames before they are needed ---- */

/* Whether any of the rows [from, to) is selected. */
static bool any_row(const uint64_t *sel, size_t from, size_t to)
{
    for (size_t at = from, next; at < to; at = next) {
        next = brw_min((at / 64 + 1) * 64, to);
        if (sel[at / 64] >> (at % 64) & ~UINT64_C(0) >> (64 - (next - at))) return true;
    }
    return false;
}

typedef struct {
    brw_frames *fr;
    size_t n;
    uint32_t which[256];
} frame_list;

static void add_frame(frame_list *l, uint32_t i)
{
    if (atomic_load_explicit(&l->fr->f[i].done, memory_order_relaxed)) return;
    if (l->n == sizeof l->which / sizeof *l->which) {
        brw_frames_ahead(l->fr, l->which, l->n);
        l->n = 0;
    }
    l->which[l->n++] = i;
}

void brw_str_ahead(const brw_node *nd, size_t b0, size_t nb, const uint64_t *sel)
{
    if (nd->enc != BRW_ENC_ZSTD) return;
    frame_list l = { .fr = nd->u.str.frames };
    size_t first = b0 * BRW_BLOCK, stop = brw_min(first + nb * BRW_BLOCK, nd->n);
    for (uint32_t i = l.fr->of[b0]; i < l.fr->n && l.fr->f[i].row < stop; i++) {
        const brw_frame *f = &l.fr->f[i];
        if (!sel || any_row(sel, brw_max(f->row, first) - first, brw_min(f->end, stop) - first)) add_frame(&l, i);
    }
    brw_frames_ahead(l.fr, l.which, l.n);
}

void brw_str_ahead_of(const brw_node *nd, const uint32_t *idx, size_t m)
{
    if (nd->enc != BRW_ENC_ZSTD) return;
    frame_list l = { .fr = nd->u.str.frames };
    for (size_t i = 0; i < m;) {
        uint32_t f = brw_frame_of(l.fr, idx[i]);
        add_frame(&l, f);
        while (i < m && idx[i] < l.fr->f[f].end) i++;
    }
    brw_frames_ahead(l.fr, l.which, l.n);
}

/* ---- tests ---- */

/* A predicate in fewer forms: GT, GE, NE and NOT_CONTAINS are the others with `neg`. */
#define OP_ALL (-1)
typedef struct {
    int op;               /* OP_ALL or BRW_OP_LT, LE, EQ, BETWEEN, IN, PREFIX, CONTAINS, LIKE */
    bool neg;
    bool is_utf8;
    bool no_fsst_search;
    const brw_sv *str;
    size_t nstr;          /* sorted, for IN */
    const brw_like_plan *like;
} test;

static test simplify(const brw_cpred *p)
{
    test t = { OP_ALL, p->invert, p->is_utf8 != 0, p->no_fsst_search != 0, p->str, p->nset, NULL };
    if (p->kind == BRW_P_ALL) return t;
    if (p->kind == BRW_P_SET) {
        if (p->nset == 0) t.neg = !t.neg;
        else t.op = p->nset == 1 ? BRW_OP_EQ : BRW_OP_IN;
        return t;
    }
    t.op = p->op1;
    t.nstr = p->op1 == BRW_OP_BETWEEN ? 2 : 1;
    switch (p->op1) {
    case BRW_OP_GT: t.op = BRW_OP_LE; t.neg = !t.neg; break;
    case BRW_OP_GE: t.op = BRW_OP_LT; t.neg = !t.neg; break;
    case BRW_OP_NE: t.op = BRW_OP_EQ; t.neg = !t.neg; break;
    case BRW_OP_NOT_CONTAINS: t.op = BRW_OP_CONTAINS; t.neg = !t.neg; break;
    case BRW_OP_NOT_LIKE: t.op = BRW_OP_LIKE; t.neg = !t.neg; break;
    default: break;
    }
    if ((t.op == BRW_OP_CONTAINS || t.op == BRW_OP_PREFIX) && p->str[0].len == 0) t.op = OP_ALL;
    return t;
}

/* A string to search for. */
typedef struct {
    const uint8_t *p;
    size_t len;           /* at least 1 */
} needle;

#if defined(__aarch64__)
/* Which of the 16 positions from h have the first byte of the needle, and its last where it ends. */
static inline uint8x16_t both(const needle *x, const uint8_t *h, uint8x16_t first, uint8x16_t last)
{
    return vandq_u8(vceqq_u8(vld1q_u8(h), first), vceqq_u8(vld1q_u8(h + x->len - 1), last));
}
/* Four bits for each of them. */
static inline uint64_t nibbles(uint8x16_t m)
{
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}
static inline const uint8_t *verify(const needle *x, const uint8_t *h, uint64_t found)
{
    for (; found; found &= ~(UINT64_C(15) << (__builtin_ctzll(found) & 60))) {
        const uint8_t *q = h + __builtin_ctzll(found) / 4;
        if (memcmp(q, x->p, x->len) == 0) return q;
    }
    return NULL;
}
#endif

/* The first place in [h, end) where the needle is, or NULL. */
static const uint8_t *find(const needle *x, const uint8_t *h, const uint8_t *end)
{
    if ((size_t)(end - h) < x->len) return NULL;
    const uint8_t *stop = end - x->len;      /* the last place where it fits */
    uint8_t first = x->p[0], last = x->p[x->len - 1];
#if defined(__aarch64__)
    if (stop - h >= 15) {
        uint8x16_t c0 = vdupq_n_u8(first), c1 = vdupq_n_u8(last);
        const uint8_t *q;
        for (; stop - h >= 63; h += 64) {
            uint8x16_t m0 = both(x, h, c0, c1), m1 = both(x, h + 16, c0, c1);
            uint8x16_t m2 = both(x, h + 32, c0, c1), m3 = both(x, h + 48, c0, c1);
            if (nibbles(vorrq_u8(vorrq_u8(m0, m1), vorrq_u8(m2, m3))) == 0) continue;
            if ((q = verify(x, h, nibbles(m0)))) return q;
            if ((q = verify(x, h + 16, nibbles(m1)))) return q;
            if ((q = verify(x, h + 32, nibbles(m2)))) return q;
            if ((q = verify(x, h + 48, nibbles(m3)))) return q;
        }
        for (; stop - h >= 15; h += 16) {
            if ((q = verify(x, h, nibbles(both(x, h, c0, c1))))) return q;
        }
        return h > stop ? NULL : verify(x, stop - 15, nibbles(both(x, stop - 15, c0, c1)));
    }
#endif
    for (; h <= stop; h++) {
        if (h[0] == first && h[x->len - 1] == last && memcmp(h, x->p, x->len) == 0) return h;
    }
    return NULL;
}

static bool in_set(const brw_sv *set, size_t n, const brw_sv *v)
{
    size_t lo = 0;
    while (n > 0) {
        size_t half = n / 2;
        int c = brw_sv_cmp(&set[lo + half], v);
        if (c == 0) return true;
        lo += c < 0 ? half + 1 : 0;
        n = c < 0 ? n - half - 1 : half;
    }
    return false;
}

static inline bool starts_with(const brw_sv *v, const brw_sv *x)
{
    return v->len >= x->len && memcmp(brw_sv_data(v), brw_sv_data(x), x->len) == 0;
}

static inline void flip(uint64_t *words, size_t n) { bm_not(words, words, n); }

/* The test on n views, `neg` included. */
static void test_views(const test *t, const brw_sv *v, size_t n, uint64_t *words)
{
    const brw_sv *x = t->str;
    memset(words, 0, brw_words(n) * 8);
#define EACH(cond) for (size_t i = 0; i < n; i++) words[i / 64] |= (uint64_t)(cond) << (i % 64)
    switch (t->op) {
    case OP_ALL: brw_set_bits(words, 0, n); break;
    case BRW_OP_EQ: EACH(brw_sv_eq(&v[i], x)); break;
    case BRW_OP_LT: EACH(brw_sv_cmp(&v[i], x) < 0); break;
    case BRW_OP_LE: EACH(brw_sv_cmp(&v[i], x) <= 0); break;
    case BRW_OP_BETWEEN: EACH(brw_sv_cmp(&v[i], x) >= 0 && brw_sv_cmp(&v[i], x + 1) <= 0); break;
    case BRW_OP_IN: EACH(in_set(x, t->nstr, &v[i])); break;
    case BRW_OP_PREFIX: EACH(starts_with(&v[i], x)); break;
    case BRW_OP_CONTAINS: {
        needle y = { brw_sv_data(x), x->len };
        EACH(find(&y, brw_sv_data(&v[i]), brw_sv_data(&v[i]) + v[i].len) != NULL);
        break;
    }
    case BRW_OP_LIKE:
        if (t->like) {
            EACH(brw_like_plan_match(t->like, brw_sv_data(&v[i]), v[i].len));
        } else {
            EACH(brw_like_match(brw_sv_data(x), x->len, t->is_utf8, brw_sv_data(&v[i]), v[i].len));
        }
        break;
    }
#undef EACH
    if (t->neg) flip(words, n);
}

void brw_str_test(const brw_cpred *p, const brw_sv *v, size_t n, uint64_t *words)
{
    test t = simplify(p);
    if (n > 0) test_views(&t, v, n, words);
}

/* ---- predicates on text nodes ---- */

/* An operand of EQ or IN in the bytes that a node stores: compressed ones for FSST. */
typedef struct {
    const uint8_t *p;     /* with STR_SLACK bytes to spare */
    size_t len;
} key;

static int key_cmp(const void *a, const void *b)
{
    const key *x = a, *y = b;
    if (x->len != y->len) return x->len < y->len ? -1 : 1;
    return memcmp(x->p, y->p, x->len);
}

static key *make_keys(const brw_node *nd, const test *t, brw_heap *heap)
{
    size_t room = t->nstr * (sizeof(key) + 2 * STR_SLACK);
    for (size_t i = 0; i < t->nstr; i++) room += 2 * (size_t)t->str[i].len;
    key *keys = need(brw_heap_get(heap, room));       /* aligned: the first use of this heap */
    uint8_t *to = (uint8_t *)(keys + t->nstr);
    for (size_t i = 0; i < t->nstr; i++) {
        const uint8_t *p = brw_sv_data(&t->str[i]);
        size_t len = t->str[i].len;
        if (nd->enc == BRW_ENC_FSST) len = brw_fsst_encode_one(nd->u.str.table, p, len, to);
        else memcpy(to, p, len);
        keys[i] = (key){ to, len };
        to += len + STR_SLACK;
    }
    if (t->nstr > 1) qsort(keys, t->nstr, sizeof *keys, key_cmp);
    return keys;
}

/* Whether two strings of `len` > 0 bytes are equal. Most that differ do so near an end. */
static inline bool same_bytes(const uint8_t *a, const uint8_t *b, size_t len)
{
    if (len < 8) return (load64(a) ^ load64(b)) << (64 - 8 * len) == 0;
    return load64(a) == load64(b) && load64(a + len - 8) == load64(b + len - 8) && (len <= 16 || memcmp(a, b, len) == 0);
}

static bool key_in(const key *keys, size_t n, const uint8_t *p, size_t len)
{
    key x = { p, len };
    for (size_t lo = 0; n > 0;) {
        size_t half = n / 2;
        int c = key_cmp(&keys[lo + half], &x);
        if (c == 0) return true;
        lo += c < 0 ? half + 1 : 0;
        n = c < 0 ? n - half - 1 : half;
    }
    return false;
}

/* The rows of block b whose length is `len`, without unpacking the offsets. In a DELTA block an
 * offset minus the one before it is the block's step plus the packed field, so the packed fields
 * are compared with len - step. False for a block of another form. */
static bool rows_of_length(const brw_node *off, size_t b, size_t rows, uint64_t len, uint64_t words[BRW_BLOCK_WORDS])
{
    const bp_col *c = &off->u.bp;
    if (off->enc != BRW_ENC_BITPACK || c->modes[b] != BP_MODE_DELTA) return false;
    uint64_t field = len - (uint64_t)c->steps[b], bits[BRW_BLOCK_WORDS + 1] = { 0 };
    unsigned w = c->widths[b];
    if (w == 0) {
        if (field == 0) memset(bits, 0xFF, BRW_BLOCK_WORDS * 8);
    } else if (field <= bp256_mask(w)) {
        bp_ctx x = { .thr = field, .words = bits };
        bp256_run(c->payload + c->offsets[b], w, bp256_groups(brw_block_len(off->n, b)), &x, BP_EQ);
    }
    for (size_t p = c->patch_ends[b]; p < c->patch_ends[b + 1]; p++) {
        uint64_t bit = UINT64_C(1) << (c->patch_at[p] % 64), *word = &bits[c->patch_at[p] / 64];
        *word = c->patch_values[p] == field ? *word | bit : *word & ~bit;
    }
    /* Field i + 1 is about row i. The last row of a full block ends where the next block starts. */
    if (rows == BRW_BLOCK) bits[BRW_BLOCK_WORDS] = (uint64_t)c->mins[b + 1] - (uint64_t)c->maxs[b] == len;
    for (size_t i = 0; i < brw_words(rows); i++) words[i] = bits[i] >> 1 | bits[i + 1] << 63;
    words[brw_words(rows) - 1] &= bm_tail_mask(rows);
    return true;
}

/* So many keys, or fewer, are compared with the packed lengths one after the other. */
#define FEW_KEYS 8

/* Rows of block b that may equal one of the keys, because they are as long. */
static void rows_of_lengths(const key *keys, size_t nkeys, const uint64_t *off, size_t n, uint64_t *words)
{
    uint8_t hit[BRW_BLOCK];
    if (nkeys == 1) {
        for (size_t i = 0; i < n; i++) hit[i] = off[i + 1] - off[i] == keys[0].len;
    } else {
        uint64_t lens[4] = { 0 };        /* a bit for each length modulo 256 */
        for (size_t k = 0; k < nkeys; k++) lens[keys[k].len / 64 % 4] |= UINT64_C(1) << (keys[k].len % 64);
        for (size_t i = 0; i < n; i++) {
            uint64_t len = off[i + 1] - off[i];
            hit[i] = lens[len / 64 % 4] >> (len % 64) & 1;
        }
    }
    bm_pack(hit, words, n);
}

/* Rows of block b equal to one of the keys, which are sorted by length. The lengths rule out most
 * rows without a look at their bytes. */
static void equal_rows(const brw_node *nd, const key *keys, size_t nkeys, size_t b, const uint64_t *sel, uint64_t *words)
{
    size_t rows = brw_block_len(nd->n, b), nw = brw_words(rows);
    uint64_t off[BRW_BLOCK + 1], more[BRW_BLOCK_WORDS];
    bool packed = nkeys <= FEW_KEYS && rows_of_length(nd->kid[0], b, rows, keys[0].len, words);
    if (packed) {
        for (size_t k = 1; k < nkeys; k++) {
            if (keys[k].len == keys[k - 1].len) continue;
            rows_of_length(nd->kid[0], b, rows, keys[k].len, more);
            for (size_t i = 0; i < nw; i++) words[i] |= more[i];
        }
        if (!bm_any(words, rows)) return;
    }
    if (nkeys > 1 || keys[0].len > 0 || !packed) block_offsets(nd, b, off);
    if (!packed) rows_of_lengths(keys, nkeys, off, rows, words);
    if (nkeys == 1 && keys[0].len == 0) return;
    piece at = { NULL, 0 };              /* a frame is not decompressed for lengths alone */
    for (size_t w = 0; w < nw; w++) {
        if (sel) words[w] &= sel[w];
        for (uint64_t left = words[w]; left; left &= left - 1) {
            size_t i = 64 * w + (size_t)__builtin_ctzll(left);
            if (i >= at.to) at = piece_at(nd, b, rows, i);
            const uint8_t *p = at.bytes + off[i];
            size_t len = off[i + 1] - off[i];
            bool same = nkeys > 1 ? key_in(keys, nkeys, p, len) : len == keys[0].len && same_bytes(p, keys[0].p, len);
            if (!same) words[w] &= ~(left & -left);
        }
    }
}

/* Mark the rows from `i` to `to` that contain the needle, with one search over the bytes of all of them. */
static void rows_with(const needle *x, const uint8_t *bytes, const uint64_t *off, size_t i, size_t to, uint64_t *words)
{
    const uint8_t *h = bytes + off[i], *end = bytes + off[to];
    while ((h = find(x, h, end))) {
        uint64_t at = (uint64_t)(h - bytes);
        while (off[i + 1] <= at) i++;
        if (at + x->len <= off[i + 1]) {
            words[i / 64] |= UINT64_C(1) << (i % 64);
            h = bytes + off[i + 1];
        } else {
            h++;              /* it runs over the end of row i */
        }
    }
}

/* Which of the rows from `i` to `to` start with x, which is not empty: a byte in `hit` for each. */
static void rows_starting(const brw_sv *x, const uint8_t *bytes, const uint64_t *off, size_t i, size_t to, uint8_t *restrict hit)
{
    const uint8_t *p = brw_sv_data(x);
    size_t len = x->len;
    uint64_t head = load_upto8(p, len), mask = ~UINT64_C(0) >> (64 - 8 * brw_min(len, 8));
    for (size_t k = i; k < to; k++) hit[k] = (off[k + 1] - off[k] >= len) & (((load64(bytes + off[k]) ^ head) & mask) == 0);
    for (; len > 8 && i < to; i++) if (hit[i]) hit[i] = memcmp(bytes + off[i] + 8, p + 8, len - 8) == 0;
}

/* So many selected rows of a block, or fewer, are fetched one by one instead. */
#define FEW_ROWS 128

static void test_few(const brw_node *nd, const test *t, size_t b, const uint64_t *sel, size_t m, size_t rows,
                     brw_heap *heap, uint64_t *words)
{
    uint32_t idx[FEW_ROWS];
    brw_sv v[FEW_ROWS];
    uint64_t hit[FEW_ROWS / 64];
    size_t k = 0;
    for (size_t w = 0; w < brw_words(rows); w++) {
        for (uint64_t left = sel[w]; left; left &= left - 1) {
            idx[k++] = (uint32_t)(b * BRW_BLOCK + 64 * w + (size_t)__builtin_ctzll(left));
        }
    }
    brw_str_gather(nd, idx, m, v, heap);
    test_views(t, v, m, hit);
    memset(words, 0, brw_words(rows) * 8);
    for (size_t i = 0; i < m; i++) {
        size_t at = idx[i] % BRW_BLOCK;
        words[at / 64] |= (hit[i / 64] >> (i % 64) & 1) << (at % 64);
    }
}

/* Every row of the blocks, or none, without those that `sel` skips. */
static void mask_all(uint32_t n, size_t b0, size_t nb, const uint64_t *sel, bool on, uint64_t *words)
{
    for (size_t b = b0; b < b0 + nb; b++, words += BRW_BLOCK_WORDS, sel = sel ? sel + BRW_BLOCK_WORDS : NULL) {
        size_t rows = brw_block_len(n, b);
        memset(words, 0, brw_words(rows) * 8);
        if (on && !(sel && !bm_any(sel, rows))) brw_set_bits(words, 0, rows);
    }
}

/* Per-chunk FSST search plan, built once in mask_text() and shared read-only across threads. */
enum { FSST_NONE = 0, FSST_SHIFT_AND = 1, FSST_PREFIX = 2, FSST_DFA = 3 };
typedef struct {
    int kind;
    union {
        brw_fsst_shift_and sa;
        brw_fsst_prefix px;
        brw_fsst_dfa dfa;
    } u;
} fsst_plan;

static const fsst_plan *build_fsst_plan(const brw_node *nd, const test *t, brw_heap *heap)
{
    if (nd->enc != BRW_ENC_FSST || t->no_fsst_search) return NULL;
    const brw_fsst *tab = nd->u.str.table;
    if (t->op == BRW_OP_CONTAINS) {
        fsst_plan *fp = need(brw_alloc(&heap->arena, sizeof *fp));
        fp->kind = FSST_SHIFT_AND;
        brw_fsst_shift_and_build(tab, brw_sv_data(t->str), t->str[0].len, &fp->u.sa);
        return fp;
    }
    if (t->op == BRW_OP_PREFIX) {
        fsst_plan *fp = need(brw_alloc(&heap->arena, sizeof *fp));
        fp->kind = FSST_PREFIX;
        brw_fsst_prefix_build(tab, brw_sv_data(t->str), t->str[0].len, &fp->u.px);
        return fp;
    }
    if (t->op == BRW_OP_LIKE && t->like && t->like->kind == BRW_LIKE_DFA) {
        fsst_plan *fp = need(brw_alloc(&heap->arena, sizeof *fp));
        fp->kind = FSST_DFA;
        brw_fsst_dfa_build(t->like, tab, &fp->u.dfa);
        return fp;
    }
    return NULL;
}

/* `keys` are those of make_keys for EQ and IN, and NULL for the other tests. */
static void mask_blocks(const brw_node *nd, const test *t, const key *keys, const fsst_plan *fp, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    brw_heap heap = { .cur = NULL };
    needle x = { NULL, 0 };
    size_t limit = SIZE_MAX;         /* how much of each string decides the test */
    if (t->op == BRW_OP_CONTAINS) x = (needle){ brw_sv_data(t->str), t->str[0].len };
    else if (t->op == BRW_OP_LIKE) limit = SIZE_MAX;
    else if (!keys) limit = (size_t)brw_max(t->str[0].len, t->str[t->nstr - 1].len) + 1;

    uint8_t *text = NULL;            /* a decompressed block; reused, and grown when needed */
    size_t cap = 0;
    for (size_t b = b0; b < b0 + nb; b++, words += BRW_BLOCK_WORDS, sel = sel ? sel + BRW_BLOCK_WORDS : NULL) {
        size_t rows = brw_block_len(nd->n, b), wanted = sel ? bm_count(sel, rows) : rows;
        if (wanted == 0) {
            memset(words, 0, brw_words(rows) * 8);
            continue;
        }
        if (fp) {
            uint64_t off[BRW_BLOCK + 1];
            block_offsets(nd, b, off);
            bool sparse = wanted <= FEW_ROWS && wanted < rows;
            if (fp->kind == FSST_SHIFT_AND) {
                if (sparse) brw_fsst_shift_and_mask_sparse(&fp->u.sa, nd->u.str.table, nd->u.str.data, off, rows, sel, &heap, words);
                else brw_fsst_shift_and_mask_block(&fp->u.sa, nd->u.str.table, nd->u.str.data, off, rows, sel, &heap, words);
            } else if (fp->kind == FSST_PREFIX) {
                brw_fsst_prefix_mask_block(&fp->u.px, nd->u.str.table, nd->u.str.data, off, rows, sel, words);
            } else {
                if (sparse) brw_fsst_dfa_mask_sparse(&fp->u.dfa, nd->u.str.data, off, rows, sel, words);
                else brw_fsst_dfa_mask_block(&fp->u.dfa, nd->u.str.data, off, rows, sel, words);
            }
            if (t->neg) flip(words, rows);
            continue;
        }
        if (!keys && wanted <= FEW_ROWS && wanted < rows) {
            test_few(nd, t, b, sel, wanted, rows, &heap, words);
            continue;
        }
        if (keys) {
            equal_rows(nd, keys, t->nstr, b, sel, words);
            if (t->neg) flip(words, rows);
            continue;
        }
        uint64_t off[BRW_BLOCK + 1], end[BRW_BLOCK + 1], *at = off;
        block_offsets(nd, b, off);
        if (nd->enc == BRW_ENC_FSST) {
            size_t room = 8 * (off[rows] - off[0]) + FSST_SLACK;
            if (room > cap) text = need(brw_heap_get(&heap, cap = room + room / 2));
            brw_fsst_decode(nd->u.str.table, nd->u.str.data, off, rows, limit, text, end);
            at = end;
        }
        brw_sv v[BRW_BLOCK];
        uint8_t hit[BRW_BLOCK];
        memset(words, 0, brw_words(rows) * 8);
        for (size_t i = 0; i < rows;) {
            piece p = text ? (piece){ text, rows } : piece_at(nd, b, rows, i);
            if (t->op == BRW_OP_CONTAINS) rows_with(&x, p.bytes, at, i, p.to, words);
            else if (t->op == BRW_OP_PREFIX) rows_starting(t->str, p.bytes, at, i, p.to, hit);
            else for (size_t k = i; k < p.to; k++) v[k] = view_of(p.bytes + at[k], at[k + 1] - at[k]);
            i = p.to;
        }
        if (t->op == BRW_OP_PREFIX) bm_pack(hit, words, rows);
        if (t->op != BRW_OP_PREFIX && t->op != BRW_OP_CONTAINS) test_views(t, v, rows, words);
        else if (t->neg) flip(words, rows);
    }
    brw_heap_free(&heap);
}

typedef struct {
    const brw_node *nd;
    const test *t;
    const key *keys;
    const fsst_plan *fp;
    size_t b0, nb;
    const uint64_t *sel;
    uint64_t *words;
} text_job;

static void mask_piece(void *ctx, size_t piece, int worker)
{
    const text_job *j = ctx;
    size_t at = piece * brw_piece, word = at * BRW_BLOCK_WORDS;
    mask_blocks(j->nd, j->t, j->keys, j->fp, j->b0 + at, brw_min(brw_piece, j->nb - at), j->sel ? j->sel + word : NULL, j->words + word);
}

static void mask_text(const brw_node *nd, const test *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    bool equal = t->op == BRW_OP_EQ || t->op == BRW_OP_IN;
    brw_heap heap = { .cur = NULL };
    const key *keys = equal ? make_keys(nd, t, &heap) : NULL;
    const fsst_plan *fp = equal ? NULL : build_fsst_plan(nd, t, &heap);
    text_job j = { nd, t, keys, fp, b0, nb, sel, words };
    if (!equal) brw_str_ahead(nd, b0, nb, sel);
    brw_share_late((nb + brw_piece - 1) / brw_piece, false, mask_piece, &j);
    brw_heap_free(&heap);
}

/* ---- predicates on dictionaries ---- */

/* The first entry of the dictionary, from `lo` on, that is not below x; with `after`, the first
 * that is above it; with `prefix`, only the first x->len bytes of an entry count. */
static size_t dict_bound(const brw_node *nd, size_t lo, const brw_sv *x, bool after, bool prefix)
{
    const brw_sv *sv = nd->u.dict.sv;
    size_t n = nd->u.dict.size - lo;
    while (n > 0) {
        size_t half = n / 2;
        const brw_sv *v = &sv[lo + half];
        int c = prefix && starts_with(v, x) ? 0 : brw_sv_cmp(v, x);
        bool below = after ? c <= 0 : c < 0;
        lo += below ? half + 1 : 0;
        n = below ? n - half - 1 : half;
    }
    return lo;
}

/* Rows with a code in [lo, hi), or not. */
static void mask_codes(const brw_node *nd, size_t lo, size_t hi, bool neg, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    if (lo >= hi || (lo == 0 && hi == nd->u.dict.size)) {
        mask_all(nd->n, b0, nb, sel, (lo < hi) != neg, words);
        return;
    }
    brw_cpred p = { .dom = BRW_DOM_I64, .kind = BRW_P_RANGE, .invert = neg, .lo = (int64_t)lo, .hi = (int64_t)hi - 1 };
    brw_num_mask(nd->kid[0], &p, b0, nb, sel, words);
}

/* So many codes, or fewer, are quicker to compare with the packed codes than to look up. */
#define FEW_CODES 16

/* Rows whose code has a 1 in `hit`, or not. Changes `hit`. */
static void mask_hits(const brw_node *nd, uint8_t *hit, bool neg, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    size_t size = nd->u.dict.size, n = 0;
    uint64_t code[FEW_CODES + 1];
    for (const uint8_t *p = hit; n <= FEW_CODES && (p = memchr(p, 1, (size_t)(hit + size - p))); p++) code[n++] = (uint64_t)(p - hit);
    if (n == 0) {
        mask_all(nd->n, b0, nb, sel, neg, words);
    } else if (n <= FEW_CODES) {
        brw_cpred p = { .dom = BRW_DOM_I64, .kind = BRW_P_SET, .invert = neg, .nset = (uint32_t)n, .set = code };
        brw_num_mask(nd->kid[0], &p, b0, nb, sel, words);
    } else {
        for (size_t c = 0; neg && c < size; c++) hit[c] ^= 1;
        brw_codes_mask(nd->kid[0], hit, size, b0, nb, sel, words);
    }
}

/* CONTAINS or LIKE on few rows of a large dictionary: test only the entries that occur in them. */
static void match_in_rows(const brw_node *nd, const test *t, size_t b0, size_t nb, const uint64_t *sel, uint8_t *hit)
{
    enum { UNKNOWN, NO, YES };
    const brw_sv *sv = nd->u.dict.sv;
    needle x = { brw_sv_data(t->str), t->str[0].len };
    memset(hit, UNKNOWN, nd->u.dict.size);
    for (size_t b = b0; b < b0 + nb; b++) {
        const uint64_t *s = sel ? sel + (b - b0) * BRW_BLOCK_WORDS : NULL;
        size_t rows = brw_block_len(nd->n, b);
        if (s && !bm_any(s, rows)) continue;
        uint16_t code[BRW_BLOCK];
        brw_codes_decode(nd->kid[0], b, 1, code);
        for (size_t i = 0; i < rows; i++) {
            const brw_sv *v = &sv[code[i]];
            if (hit[code[i]] != UNKNOWN || (s && !(s[i / 64] >> (i % 64) & 1))) continue;
            bool ok;
            if (t->op == BRW_OP_LIKE) {
                ok = t->like ? brw_like_plan_match(t->like, brw_sv_data(v), v->len)
                             : brw_like_match(brw_sv_data(t->str), t->str[0].len, t->is_utf8, brw_sv_data(v), v->len);
            } else {
                ok = find(&x, brw_sv_data(v), brw_sv_data(v) + v->len) != NULL;
            }
            hit[code[i]] = ok ? YES : NO;
        }
    }
    for (size_t c = 0; c < nd->u.dict.size; c++) hit[c] = hit[c] == YES;
}

static void mask_dict(const brw_node *nd, const test *t, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    const brw_sv *x = t->str;
    size_t size = nd->u.dict.size, lo = 0, hi = 0;
    switch (t->op) {
    case BRW_OP_LT: hi = dict_bound(nd, 0, x, false, false); break;
    case BRW_OP_LE: hi = dict_bound(nd, 0, x, true, false); break;
    case BRW_OP_BETWEEN:
        lo = dict_bound(nd, 0, x, false, false);
        hi = dict_bound(nd, lo, x + 1, true, false);
        break;
    case BRW_OP_PREFIX:
        lo = dict_bound(nd, 0, x, false, false);
        hi = dict_bound(nd, lo, x, true, true);
        break;
    case BRW_OP_EQ:
        lo = dict_bound(nd, 0, x, false, false);
        hi = lo + (lo < size && brw_sv_eq(&nd->u.dict.sv[lo], x));
        break;
    default: {
        uint8_t hit[BRW_MAX_DICT];
        if (t->op == BRW_OP_IN) {
            memset(hit, 0, size);
            for (size_t k = 0; k < t->nstr && lo < size; k++) {
                lo = dict_bound(nd, lo, &x[k], false, false);
                if (lo < size && brw_sv_eq(&nd->u.dict.sv[lo], &x[k])) hit[lo] = 1;
            }
        } else if (nb * BRW_BLOCK * 4 < size) {
            match_in_rows(nd, t, b0, nb, sel, hit);
        } else {
            uint64_t bits[BRW_MAX_DICT / 64];
            const brw_node *text = dict_text(nd);
            test plain = *t;
            plain.neg = false;
            if (text->enc == BRW_ENC_CONST) test_views(&plain, nd->u.dict.sv, size, bits);
            else mask_text(text, &plain, 0, brw_blocks(size), NULL, bits);
            bm_unpack(bits, hit, size);
        }
        mask_hits(nd, hit, t->neg, b0, nb, sel, words);
        return;
    }
    }
    mask_codes(nd, lo, hi, t->neg, b0, nb, sel, words);
}

void brw_str_mask(const brw_node *nd, const brw_cpred *p, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    test t = simplify(p);
    brw_arena like_arena = { NULL };
    brw_like_plan like_plan;
    brw_sv lit;
    if (t.op == BRW_OP_LIKE) {
        if (brw_like_compile(brw_sv_data(t.str), t.str[0].len, t.is_utf8, &like_plan, &like_arena)) {
            fprintf(stderr, "barrow: %s\n", brw_last_error());
            abort();
        }
        switch (like_plan.kind) {
        case BRW_LIKE_ALL:
            t.op = OP_ALL;
            break;
        case BRW_LIKE_EQ:
            lit = brw_sv_make(like_plan.lit, like_plan.lit_len);
            t.op = BRW_OP_EQ;
            t.str = &lit;
            t.nstr = 1;
            break;
        case BRW_LIKE_PREFIX:
            lit = brw_sv_make(like_plan.lit, like_plan.lit_len);
            t.op = lit.len ? BRW_OP_PREFIX : OP_ALL;
            t.str = &lit;
            t.nstr = 1;
            break;
        case BRW_LIKE_CONTAINS:
            lit = brw_sv_make(like_plan.lit, like_plan.lit_len);
            t.op = lit.len ? BRW_OP_CONTAINS : OP_ALL;
            t.str = &lit;
            t.nstr = 1;
            break;
        default:
            t.like = &like_plan;
            break;
        }
    }
    if (t.op == OP_ALL) {
        mask_all(nd->n, b0, nb, sel, !t.neg, words);
    } else if (nd->enc == BRW_ENC_CONST) {
        uint64_t hit;
        test_views(&t, &nd->u.cst.sv, 1, &hit);
        mask_all(nd->n, b0, nb, sel, hit, words);
    } else if (nd->enc == BRW_ENC_DICT) {
        mask_dict(nd, &t, b0, nb, sel, words);
    } else {
        mask_text(nd, &t, b0, nb, sel, words);
    }
    brw_arena_free(&like_arena);
}

/* ---- sorting distinct strings ---- */

typedef struct {
    uint64_t key;         /* 8 bytes from the current depth on, big-endian, zeros after the end */
    const uint8_t *p;
    uint32_t len;
    uint32_t id;
} item;

static inline void load_key(item *x, size_t depth) { x->key = __builtin_bswap64(load_upto8(x->p + depth, x->len - depth)); }

/* The order of two strings that agree in their first `depth` bytes and have loaded keys. */
static bool item_less(const item *a, const item *b, size_t depth)
{
    if (a->key != b->key) return a->key < b->key;
    size_t n = brw_min(a->len, b->len);
    int c = n > depth + 8 ? memcmp(a->p + depth + 8, b->p + depth + 8, n - depth - 8) : 0;
    return c ? c < 0 : a->len < b->len;
}

static int by_length(const void *a, const void *b)
{
    const item *x = a, *y = b;
    return (x->len > y->len) - (x->len < y->len);
}

static int by_text(const void *a, const void *b)
{
    const item *x = a, *y = b;
    int c = memcmp(x->p, y->p, brw_min(x->len, y->len));
    return c ? c : by_length(a, b);
}

static inline void swap_items(item *a, item *b) { item t = *a; *a = *b; *b = t; }

/* Quicksort on 8 bytes at a time: strings that agree in them are sorted by the next 8. URLs share
 * long prefixes, which a sort that compares whole strings would read again and again. When the
 * pivots are bad so often that somebody must have chosen the strings for it, qsort does the rest. */
#define BAD_PIVOTS 16
static void sort_items(item *v, size_t n, size_t depth)
{
    for (int bad = 0; n > 16;) {
        if (bad > BAD_PIVOTS) { qsort(v, n, sizeof *v, by_text); return; }
        uint64_t a = v[n / 4].key, b = v[n / 2].key, c = v[n - n / 4].key;
        uint64_t pivot = a < b ? (b < c ? b : a < c ? c : a) : (a < c ? a : b < c ? c : b);
        size_t lo = 0, hi = n;       /* below the pivot: [0, lo), above it: [hi, n) */
        for (size_t i = 0; i < hi;) {
            if (v[i].key < pivot) swap_items(&v[i++], &v[lo++]);
            else if (v[i].key > pivot) swap_items(&v[i], &v[--hi]);
            else i++;
        }
        /* Strings that end within these 8 bytes come before those that go on. */
        size_t ended = lo;
        for (size_t i = lo; i < hi; i++) {
            if (v[i].len <= depth + 8) swap_items(&v[i], &v[ended++]);
        }
        qsort(v + lo, ended - lo, sizeof *v, by_length);
        for (size_t i = ended; i < hi; i++) load_key(&v[i], depth + 8);
        /* Loop on the largest part, so that the recursion is at most log2(n) deep. */
        item *part[3] = { v, v + ended, v + hi };
        size_t size[3] = { lo, hi - ended, n - hi }, at[3] = { depth, depth + 8, depth };
        int big = size[0] >= size[1] ? (size[0] >= size[2] ? 0 : 2) : size[1] >= size[2] ? 1 : 2;
        for (int k = 0; k < 3; k++) if (k != big) sort_items(part[k], size[k], at[k]);
        bad += big != 1 && size[big] > n - n / 8;
        v = part[big];
        n = size[big];
        depth = at[big];
    }
    for (size_t i = 1; i < n; i++) {
        item x = v[i];
        size_t j = i;
        for (; j > 0 && item_less(&x, &v[j - 1], depth); j--) v[j] = v[j - 1];
        v[j] = x;
    }
}

/* ---- distinct strings ---- */

typedef struct {
    uint32_t *code;       /* of each row, in order of first occurrence */
    brw_sv *val;          /* of each code */
    size_t size;
    size_t bytes;         /* of all distinct strings */
    size_t runs;          /* of equal neighbours */
    size_t most;          /* rows of the most frequent string */
} distinct;

/* Returns 1 when there are at most `limit` distinct strings, 0 as soon as there are more, and -1
 * when out of memory. */
static int find_distinct(brw_strs s, size_t limit, distinct *d, brw_arena *a)
{
    /* Slots hold 32 bits of the hash and 1 + the code. The table starts small, so that it stays in
     * the cache where there are few strings. */
    size_t cap = 1024;
    uint64_t *slot = brw_alloc(a, cap * 8);
    uint32_t *count = brw_alloc_raw(a, limit * 4);
    *d = (distinct){ brw_alloc_raw(a, s.n * 4), brw_alloc_raw(a, limit * sizeof(brw_sv)), 0, 0, 0, 0 };
    if (!slot || !count || !d->code || !d->val) return -1;
    for (size_t i = 0; i < s.n; i++) {
        if (i > 0 && brw_sv_eq(&s.v[i], &s.v[i - 1])) {
            count[d->code[i] = d->code[i - 1]]++;
            continue;
        }
        d->runs++;
        uint64_t h = brw_sv_hash(&s.v[i]) >> 32;
        size_t at = h & (cap - 1);
        for (; slot[at]; at = (at + 1) & (cap - 1)) {
            if (slot[at] >> 32 == h && brw_sv_eq(&s.v[i], &d->val[(uint32_t)slot[at] - 1])) break;
        }
        if (slot[at]) {
            count[d->code[i] = (uint32_t)slot[at] - 1]++;
            continue;
        }
        if (d->size == limit) return 0;
        d->val[d->size] = s.v[i];
        d->bytes += s.v[i].len;
        count[d->size] = 1;
        d->code[i] = (uint32_t)d->size++;
        slot[at] = h << 32 | d->size;
        if (2 * d->size > cap) {
            uint64_t *old = slot;
            size_t was = cap;
            cap *= 4;
            if (!(slot = brw_alloc(a, cap * 8))) return -1;
            for (size_t k = 0; k < was; k++) {
                if (!old[k]) continue;
                for (at = (old[k] >> 32) & (cap - 1); slot[at];) at = (at + 1) & (cap - 1);
                slot[at] = old[k];
            }
        }
    }
    for (size_t c = 0; c < d->size; c++) d->most = brw_max(d->most, count[c]);
    return 1;
}

/* ---- encoding ---- */

static inline bool allowed(const brw_enc_opts *o, int enc) { return !(o->disable >> enc & 1); }

static int put_const(brw_strs s, brw_buf *out)
{
    size_t at = brw_node_begin(out, BRW_ENC_CONST, BRW_CLS_STR, 0, s.n);
    uint64_t len = s.v[0].len;
    brw_buf_put(out, &len, 8);
    brw_buf_put(out, brw_sv_data(&s.v[0]), len);
    brw_node_end(out, at);
    return out->oom ? -1 : 0;
}

/* The offsets kid. It may not have kids itself: every read of the strings goes through it. */
static int put_offsets(const uint64_t *off, size_t n, const brw_enc_opts *o, brw_buf *out)
{
    brw_enc_opts leaf = { .disable = (o->disable & ~BRW_FORCE) | 1u << BRW_ENC_SCALE };
    return brw_enc_num(BRW_CLS_I64, off, n + 1, &leaf, out);
}

static int put_raw(brw_strs s, const brw_enc_opts *o, brw_buf *out, brw_arena *a)
{
    uint64_t *off = brw_alloc_raw(a, (s.n + 1) * 8);
    if (!off) return -1;
    off[0] = 0;
    for (size_t i = 0; i < s.n; i++) off[i + 1] = off[i] + s.v[i].len;
    size_t at = brw_node_begin(out, BRW_ENC_STR_RAW, BRW_CLS_STR, 0, s.n);
    brw_buf_put(out, &off[s.n], 8);
    uint8_t *to = brw_buf_grow(out, off[s.n]);
    if (!to) return -1;
    for (size_t i = 0; i < s.n; i++) memcpy(to + off[i], brw_sv_data(&s.v[i]), s.v[i].len);
    brw_buf_pad8(out);
    if (put_offsets(off, s.n, o, out)) return -1;
    brw_node_end(out, at);
    return out->oom ? -1 : 0;
}

static int put_fsst(brw_strs s, const brw_fsst_enc *e, const brw_enc_opts *o, brw_buf *out, brw_arena *a)
{
    uint64_t *off = brw_alloc_raw(a, (s.n + 1) * 8);
    if (!off) return -1;
    uint8_t table[FSST_MAX_TABLE];
    uint64_t len = brw_fsst_table_put(e, table);
    size_t at = brw_node_begin(out, BRW_ENC_FSST, BRW_CLS_STR, 0, s.n);
    brw_buf_put(out, &len, 8);
    brw_buf_put(out, table, len);
    brw_buf_pad8(out);
    size_t len_at = out->len;
    off[0] = 0;
    brw_buf_put(out, off, 8);                    /* the length, once it is known */
    for (size_t b = 0; b < brw_blocks(s.n); b++) {
        size_t from = b * BRW_BLOCK, to = from + brw_block_len(s.n, b), room = 0;
        for (size_t i = from; i < to; i++) room += 2 * (size_t)s.v[i].len;
        uint8_t *p = brw_buf_grow(out, room), *start = p;
        if (!p) return -1;
        for (size_t i = from; i < to; i++) {
            p += brw_fsst_encode(e, brw_sv_data(&s.v[i]), s.v[i].len, p);
            off[i + 1] = off[from] + (uint64_t)(p - start);
        }
        out->len -= room - (size_t)(p - start);
    }
    memcpy(out->p + len_at, &off[s.n], 8);
    brw_buf_pad8(out);
    if (put_offsets(off, s.n, o, out)) return -1;
    brw_node_end(out, at);
    return out->oom ? -1 : 0;
}

/* Levels of zstd. With the one for BRW_TEXT_SMALL, a file with much text takes 1.7 times as long to
 * write. It is read a little faster, because there is less to read. */
#define ZSTD_LEVEL 3
#define ZSTD_LEVEL_SMALL 9
/* Bytes of text in a frame. The more, the better it compresses, and the longer one string takes to
 * read: about 0.2 ms at this size. Above 256 KB, zstd also has better settings for its level than
 * below. All entries of a dictionary are needed at once. So a larger frame costs time only where
 * several threads could share the work, and SMALL has a single one. */
#define FRAME_ROWS ((size_t)256 << 10)
#define FRAME_ENTRIES ((size_t)512 << 10)
#define FRAME_ENTRIES_SMALL ((size_t)1 << 40)

/* 1, or 0 with nothing written when a reader would refuse text that is so much larger, or -1. */
static int put_zstd(brw_strs s, const brw_enc_opts *o, brw_buf *out, brw_arena *a)
{
    uint64_t *off = brw_alloc_raw(a, (s.n + 1) * 8);
    if (!off) return -1;
    off[0] = 0;
    for (size_t i = 0; i < s.n; i++) off[i + 1] = off[i] + s.v[i].len;
    uint8_t *text = brw_alloc_raw(a, off[s.n]);
    if (!text) return -1;
    for (size_t i = 0; i < s.n; i++) memcpy(text + off[i], brw_sv_data(&s.v[i]), s.v[i].len);
    size_t at = brw_node_begin(out, BRW_ENC_ZSTD, BRW_CLS_STR, 0, s.n);
    bool small = o->text == BRW_TEXT_SMALL;
    size_t least = !o->entries ? FRAME_ROWS : small ? FRAME_ENTRIES_SMALL : FRAME_ENTRIES;
    int done = brw_frames_put(text, off, s.n, least, small ? ZSTD_LEVEL_SMALL : ZSTD_LEVEL, out, a);
    if (done <= 0) {
        out->len = at;
        return done;
    }
    if (put_offsets(off, s.n, o, out)) return -1;
    brw_node_end(out, at);
    return out->oom ? -1 : 1;
}

/* How many of the first bytes of a and b are the same, up to 255. */
static size_t shared_bytes(const brw_sv *a, const brw_sv *b)
{
    const uint8_t *p = brw_sv_data(a), *q = brw_sv_data(b);
    size_t n = brw_min(brw_min(a->len, b->len), UINT8_MAX), i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t x = load64(p + i) ^ load64(q + i);
        if (x) return i + (size_t)__builtin_ctzll(x) / 8;
    }
    while (i < n && p[i] == q[i]) i++;
    return i;
}

/* Shared bytes for each entry from which on they are left out. An entry then takes one byte more,
 * the rest compresses a little worse, and the dictionary must be put together when it is opened. */
#define FRONT_LEAST 4

/* Set `shared`, and cut that much off the start of every string. False when it is not worth it and
 * not forced. */
static bool cut_shared(brw_sv *sorted, size_t n, bool force, uint8_t *shared)
{
    size_t total = 0;
    shared[0] = 0;
    for (size_t k = 1; k < n; k++) total += shared[k] = (uint8_t)shared_bytes(&sorted[k - 1], &sorted[k]);
    if (total < FRONT_LEAST * n && !force) return false;
    for (size_t k = n; k-- > 1;) {
        brw_sv whole = sorted[k];
        sorted[k] = brw_sv_make(brw_sv_data(&whole) + shared[k], whole.len - shared[k]);
    }
    return true;
}

static int put_dict(brw_strs s, const distinct *d, const brw_enc_opts *o, brw_buf *out, brw_arena *a)
{
    item *v = brw_alloc_raw(a, d->size * sizeof *v);
    uint32_t *rank = brw_alloc_raw(a, d->size * 4);
    brw_sv *sorted = brw_alloc_raw(a, d->size * sizeof *sorted);
    uint64_t *code = brw_alloc_raw(a, s.n * 8);
    uint8_t *shared = brw_alloc_raw(a, d->size);
    if (!v || !rank || !sorted || !code || !shared) return -1;
    for (size_t c = 0; c < d->size; c++) {
        v[c] = (item){ .p = brw_sv_data(&d->val[c]), .len = d->val[c].len, .id = (uint32_t)c };
        load_key(&v[c], 0);
    }
    sort_items(v, d->size, 0);
    for (size_t k = 0; k < d->size; k++) {
        rank[v[k].id] = (uint32_t)k;
        sorted[k] = d->val[v[k].id];
    }
    for (size_t i = 0; i < s.n; i++) code[i] = rank[d->code[i]];

    bool front = allowed(o, BRW_ENC_FRONT) && cut_shared(sorted, d->size, o->disable & BRW_FORCE, shared);
    size_t at = brw_node_begin(out, BRW_ENC_DICT, BRW_CLS_STR, front ? BRW_DICT_FRONT : 0, s.n);
    uint64_t size = d->size;
    brw_buf_put(out, &size, 8);
    uint32_t disable = o->disable & ~BRW_FORCE;
    brw_enc_opts ko = { .depth = o->depth - 1, .disable = disable }, vo = ko;
    vo.text = o->text;
    vo.entries = true;
    vo.disable |= 1u << BRW_ENC_DICT;
    if (front) vo.disable |= 1u << BRW_ENC_CONST;       /* `open_front` knows text nodes only */
    if (brw_enc_num(BRW_CLS_I64, code, s.n, &ko, out)) return -1;
    if (brw_enc_str((brw_strs){ .v = sorted, .n = d->size }, &vo, out)) return -1;
    if (front) brw_buf_put(out, shared, d->size);
    brw_node_end(out, at);
    return out->oom ? -1 : 0;
}

static inline double bits_of(size_t x) { return x ? 64 - __builtin_clzll(x) : 0; }

/* About what the offsets of n strings with `bytes` bytes in all take: packed differences. */
static double offsets_cost(size_t n, double bytes) { return 100 + (double)n * bits_of((size_t)(2 * bytes / (double)n)) / 8; }

/* About what the codes take: packed, as runs, or as the exceptions to one frequent code. */
static double codes_cost(const distinct *d, size_t n)
{
    double w = bits_of(d->size - 1), row = bits_of(n);
    double packed = (double)n * w, runs = (double)d->runs * (w + row), sparse = (double)(n - d->most) * (w + 8);
    double least = packed < runs ? packed : runs;
    return 100 + (least < sparse ? least : sparse) / 8;
}

/* A dictionary may be so much larger than the best alternative: predicates, grouping and random
 * access are much faster on it. */
#define DICT_MARGIN 1.1
/* FSST must be this much smaller than plain bytes. */
#define FSST_GAIN 0.85
/* Text rarely shrinks more than this, so a dictionary that beats it is taken without training. */
#define FSST_BEST 0.2
/* Fewer bytes than this do not pay for a symbol table, or for a table of frames. */
#define PACK_LEAST 512
/* ZSTD in the profile SMALL must be this much smaller than the best of the others. */
#define ZSTD_GAIN 0.9
/* In AUTO it must save this share of the text against FSST, or against plain bytes, which need no time
 * at all to decompress. zstd takes up to 0.6 ms longer than FSST for 1 MB of text. At 0.45 ms, the
 * first share saves time as well where a thread gets less than about 330 MB/s from the disk. */
#define ZSTD_SAVES 0.15
#define ZSTD_SAVES_RAW 0.33

/* Whether to use ZSTD where it takes `zstd` bytes and the best other text node takes `other`. */
static bool take_zstd(const brw_enc_opts *o, double zstd, double other, bool fsst, double bytes)
{
    if (o->text == BRW_TEXT_SMALL || o->disable & BRW_FORCE) return zstd <= ZSTD_GAIN * other;
    return other - zstd >= (fsst ? ZSTD_SAVES : ZSTD_SAVES_RAW) * bytes;
}

/* The strings as a text node stores them, with nothing in the slots of nulls: a copy of the string before
 * would take its full length again. Codes and constants are small, and they repeat it. */
static int blank_nulls(brw_strs *s, brw_arena *a)
{
    if (!s->valid) return 0;
    brw_sv *v = brw_alloc_raw(a, s->n * sizeof *v);
    if (!v) return -1;
    for (size_t i = 0; i < s->n; i++) v[i] = s->valid[i / 64] >> (i % 64) & 1 ? s->v[i] : (brw_sv){ 0 };
    *s = (brw_strs){ .v = v, .n = s->n };
    return 0;
}

static size_t text_bytes(brw_strs s)
{
    size_t bytes = 0;
    if (!s.valid) for (size_t i = 0; i < s.n; i++) bytes += s.v[i].len;
    else for (size_t i = 0; i < s.n; i++) bytes += s.valid[i / 64] >> (i % 64) & 1 ? s.v[i].len : 0;
    return bytes;
}

/* Write the dictionary, and keep it when it takes at most `most` bytes. 1, 0 or -1. `size` gets what
 * it takes, which mostly was an estimate before. */
static int try_dict(brw_strs s, const distinct *d, const brw_enc_opts *o, double most, double *size, brw_buf *out, brw_arena *a)
{
    size_t start = out->len;
    if (put_dict(s, d, o, out, a)) return -1;
    *size = (double)(out->len - start);
    if (*size <= most) return 1;
    out->len = start;
    return 0;
}

static int encode(brw_strs s, const brw_enc_opts *o, brw_buf *out, brw_arena *a, brw_fsst_enc **table)
{
    bool force = o->disable & BRW_FORCE, dict = allowed(o, BRW_ENC_DICT) && o->depth > 0, fsst = allowed(o, BRW_ENC_FSST);
    /* A query that needs few rows would decompress whole frames for them, and FSST opens single rows.
     * The entries of a dictionary are needed together anyway. So AUTO uses ZSTD only there. */
    bool zstd = allowed(o, BRW_ENC_ZSTD) && o->text != BRW_TEXT_FAST && (o->text == BRW_TEXT_SMALL || o->entries || force);
    size_t same = 1;
    for (; same < s.n && brw_sv_eq(&s.v[same], &s.v[0]); same++) {}
    if (same == s.n && allowed(o, BRW_ENC_CONST)) return put_const(s, out);
    size_t bytes = text_bytes(s);

    distinct d;
    if (dict) {
        int found = find_distinct(s, brw_min(BRW_MAX_DICT, force ? s.n : s.n / 2), &d, a);
        if (found < 0) return -1;
        dict = found;
    }
    if (dict && force) return put_dict(s, &d, o, out, a);

    fsst = fsst && (force || bytes >= PACK_LEAST);
    zstd = zstd && (force ? bytes > 0 : bytes >= PACK_LEAST);
    double raw = (double)bytes + offsets_cost(s.n, (double)bytes), ratio = 1;
    double dict_rest = dict ? codes_cost(&d, s.n) + offsets_cost(d.size, (double)d.bytes) : 0, dict_size = dict_rest + (dict ? (double)d.bytes : 0);
    bool written = false;           /* then dict_size is no estimate */
    if (dict) {
        double best = FSST_BEST * (double)bytes + offsets_cost(s.n, FSST_BEST * (double)bytes), most = DICT_MARGIN * (fsst || zstd ? best : raw);
        written = dict_size <= most;
        int kept = written ? try_dict(s, &d, o, most, &dict_size, out, a) : 0;
        if (kept) return kept < 0 ? -1 : 0;
    }
    double text = raw;              /* the best text node */
    size_t table_len = 0;
    brw_strs t = s;
    if (blank_nulls(&t, a)) return -1;
    if (fsst) {
        if (!(*table = brw_fsst_train(t.v, t.n, &ratio))) return -1;
        uint8_t symbols[FSST_MAX_TABLE];
        table_len = brw_fsst_table_put(*table, symbols);
        double small = ratio * (double)bytes + (double)table_len + offsets_cost(s.n, ratio * (double)bytes);
        fsst = force || small <= FSST_GAIN * raw;
        if (fsst) text = small;
    }
    double other = text;            /* the best one but ZSTD */
    if (zstd) {
        double r = brw_frames_ratio(t.v, t.n, bytes, a), small = r * (double)bytes + offsets_cost(s.n, (double)bytes);
        if (r < 0) return -1;
        zstd = (force && !fsst) || take_zstd(o, small, other, fsst, (double)bytes);
        if (zstd) {
            text = small;
            ratio = r;
            table_len = 0;
        }
    }
    if (dict) {
        double small = dict_rest + ratio * (double)d.bytes + (double)table_len;
        if (!written && (fsst || zstd) && small < dict_size) dict_size = small;
        double most = DICT_MARGIN * text;
        int kept = dict_size <= most ? try_dict(s, &d, o, most, &dict_size, out, a) : 0;
        if (kept) return kept < 0 ? -1 : 0;
    }
    size_t start = out->len;
    if (zstd) {
        int done = put_zstd(t, o, out, a);
        if (done < 0) return -1;
        zstd = done && (force || (double)(out->len - start) <= other);
        if (!zstd) out->len = start;        /* the sample promised too much */
    }
    if (!zstd && fsst) {
        if (put_fsst(t, *table, o, out, a)) return -1;
        if (!force && (double)(out->len - start) > FSST_GAIN * raw) {
            out->len = start;               /* the sample promised too much */
            fsst = false;
        }
    }
    if (!zstd && !fsst && put_raw(t, o, out, a)) return -1;
    /* Where most strings are empty, the offsets take far more than their estimate says. So compare
     * the dictionary once more with what was written. */
    size_t end = out->len;
    double most = DICT_MARGIN * (double)(end - start);
    int kept = dict && dict_size <= most ? try_dict(s, &d, o, most, &dict_size, out, a) : 0;
    if (kept < 0) return -1;
    if (kept) {
        memmove(out->p + start, out->p + end, out->len - end);
        out->len -= end - start;
    }
    return 0;
}

int brw_enc_str(brw_strs s, const brw_enc_opts *o, brw_buf *out)
{
    brw_arena tmp = { NULL };
    brw_fsst_enc *table = NULL;
    int bad = encode(s, o, out, &tmp, &table);
    free(table);
    brw_arena_free(&tmp);
    return bad;
}
