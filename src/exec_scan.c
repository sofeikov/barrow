/* Which rows of a row group satisfy the predicates, and the values of the rows that are left. */
#include "exec.h"

/* From so many strings of a block on, all of them are decoded. */
#define MANY_STRINGS 256

int brw_x_scan_init(x_worker *w)
{
    const x_query *x = w->x;
    size_t rows = brw_blocks(brw_rg_size(x->f)) * BRW_BLOCK, nc = brw_max((size_t)x->ncols, 1);
    w->mask = brw_alloc_raw(&w->arena, rows / 8);
    w->idx = brw_alloc_raw(&w->arena, (rows / SPARSE_SHARE + 2 * VEC) * sizeof *w->idx);
    w->chunk = brw_alloc(&w->arena, nc * sizeof *w->chunk);
    w->num = brw_alloc(&w->arena, nc * sizeof *w->num);
    w->str = brw_alloc(&w->arena, nc * sizeof *w->str);
    w->seen = brw_alloc(&w->arena, nc * sizeof *w->seen);
    w->block_num = brw_alloc_raw(&w->arena, VEC * sizeof *w->block_num);
    if (!w->mask || !w->idx || !w->chunk || !w->num || !w->str || !w->seen || !w->block_num || brw_filter_work(&x->filter, &w->filter, &w->arena)) return -1;
    for (int c = 0; c < x->ncols; c++) {
        if (!x->col[c].values && !x->col[c].codes) continue;
        bool str = x->col[c].type->cls == BRW_CLS_STR;
        void *room = brw_alloc_raw(&w->arena, VEC * (str ? sizeof(brw_sv) : 8));
        if (!room) return -1;
        if (str) w->str[c] = room; else w->num[c] = room;
    }
    if (!(x->q->flags & BRW_Q_NO_LATE) || brw_filter_none(&x->filter)) return 0;
    w->full = brw_alloc(&w->arena, nc * sizeof *w->full);
    if (!w->full) return -1;
    for (int c = 0; c < x->ncols; c++) {
        const x_col *col = &x->col[c];
        bool str = col->type->cls == BRW_CLS_STR;
        if ((!col->codes && !col->values) || col->calc || col->joined) continue;
        if (col->codes && !(w->full[c].code = brw_alloc_raw(&w->arena, rows * 4))) return -1;
        if (str && !(w->full[c].str = brw_alloc_raw(&w->arena, rows * sizeof(brw_sv)))) return -1;
        if (!str && !(w->full[c].num = brw_alloc_raw(&w->arena, rows * 8))) return -1;
    }
    return 0;
}

const brw_chunk *brw_x_chunk(x_worker *w, int c)
{
    if (!w->chunk[c]) {
        uint32_t col = w->x->col[c].col;
        w->chunk[c] = brw_file_chunk(w->x->f, w->rg, col);
        bool counted = w->x->pre && c < w->x->npre && w->x->pre[w->task].used[c];
        if (w->chunk[c] && !counted) w->bytes += brw_chunk_bytes(w->x->f, w->rg, col);
    }
    return w->chunk[c];
}

void brw_x_done(x_worker *w) { for (int c = 0; c < w->x->ncols; c++) brw_chunk_done(w->chunk[c]); }

int brw_x_check(const x_worker *w)
{
    for (int c = 0; c < w->x->ncols; c++)
        if (w->chunk[c] && brw_chunk_check(w->x->f, w->rg, w->x->col[c].col, w->chunk[c])) return -1;
    return 0;
}

/* ---- memory for the strings of a vector ----
 *
 * One block of a heap that starts again at each vector. When a vector needed more, the next block
 * is larger. */

static int heap_reset(x_worker *w)
{
    brw_heap *h = &w->heap;
    if (w->heap_at && h->cur + h->left == w->heap_at + w->heap_cap) {
        h->cur = w->heap_at;
        h->left = w->heap_cap;
        return 0;
    }
    if (!h->cur) return 0;      /* nothing was decompressed yet */
    brw_heap_free(h);
    w->heap_cap = brw_max(2 * w->heap_cap, (size_t)2 << 20);
    w->heap_at = brw_heap_get(h, w->heap_cap);
    if (!w->heap_at) return -1;
    h->cur = w->heap_at;
    h->left = w->heap_cap;
    return 0;
}

/* The heap is used again for the next vector, and a chunk that is not kept goes with its row group. */
bool brw_x_str_fades(const x_worker *w, int c)
{
    const x_calc *k = w->x->col[c].calc;
    if (w->x->col[c].joined) return false;
    if (!k) return w->chunk[c]->root && (w->chunk[c]->root->enc == BRW_ENC_FSST || !w->chunk[c]->kept);
    for (int i = 0; i < k->n; i++) if (k->step[i].op == BRW_X_COL && k->step[i].form == X_STR && brw_x_str_fades(w, k->step[i].col)) return true;
    return false;
}

/* ---- filter ---- */

/* NO_PUSHDOWN: decode the blocks that are still wanted, and compare plain values. */
static int mask_decoded(x_worker *w, const brw_chunk *c, const brw_fpred *p, const uint64_t *sel, uint64_t *out)
{
    if (!c->root || p->p.kind == BRW_P_ALL) {       /* the values do not matter */
        brw_chunk_mask(c, p, 0, w->blocks, sel, out);
        return 0;
    }
    for (size_t b = 0; b < w->blocks; b++) {
        uint64_t *words = out + b * BRW_BLOCK_WORDS;
        size_t rows = brw_block_len(w->rows, b), nw = brw_words(rows);
        if (sel && brw_block_empty(sel + b * BRW_BLOCK_WORDS)) { memset(words, 0, nw * 8); continue; }
        if (p->p.dom == BRW_DOM_STR) {
            if (!w->is_full && heap_reset(w)) return -1;      /* the heap has the strings of `full` */
            brw_str_decode(c->root, b, 1, w->block_str, &w->heap);
            brw_str_test(&p->p, w->block_str, rows, words);
        } else {
            brw_num_decode(c->root, b, 1, w->block_num);
            brw_num_test(&p->p, w->block_num, rows, words);
        }
        if (c->valid) for (size_t i = 0; i < nw; i++) words[i] &= c->valid[b * BRW_BLOCK_WORDS + i];
    }
    return 0;
}

int brw_x_test_rows(x_worker *w, const brw_filter *f, const int *test_col, int test, const uint64_t *sel, uint64_t *out)
{
    const brw_fpred *p = &f->test[test];
    const brw_chunk *c = brw_x_chunk(w, test_col[test]);
    if (!c) return -1;
    if (w->x->q->flags & BRW_Q_NO_PUSHDOWN) return mask_decoded(w, c, p, sel, out);
    if (w->x->q->flags & BRW_Q_NO_FSST_SEARCH) {
        brw_fpred local = *p;
        local.p.no_fsst_search = 1;
        brw_chunk_mask(c, &local, 0, w->blocks, sel, out);
        return 0;
    }
    brw_chunk_mask(c, p, 0, w->blocks, sel, out);
    return 0;
}

static int test_rows(void *ctx, int test, const uint64_t *sel, uint64_t *out)
{
    x_worker *w = ctx;
    return brw_x_test_rows(w, &w->x->filter, w->x->test_col, test, sel, out);
}

/* NO_LATE: every column that is read after the filter, decoded before it. */
static int decode_all(x_worker *w)
{
    for (int c = 0; c < w->x->ncols; c++) {
        const x_col *col = &w->x->col[c];
        if ((!col->values && !col->codes) || col->calc || col->joined) continue;
        const brw_chunk *ch = brw_x_chunk(w, c);
        if (!ch) return -1;
        const brw_node *nd = ch->root;
        if (!nd) continue;
        bool codes = col->codes && nd->enc == BRW_ENC_DICT;
        if (codes) brw_num_decode_narrow(nd->kid[0], 0, w->blocks, 4, w->full[c].code);
        if (codes && !col->values) continue;
        if (nd->cls == BRW_CLS_STR) brw_str_decode(nd, 0, w->blocks, w->full[c].str, &w->heap);
        else brw_num_decode(nd, 0, w->blocks, w->full[c].num);
    }
    return 0;
}

/* The joins ran the filter before. */
static int known_rows(x_worker *w)
{
    const x_query *x = w->x;
    const x_pre *p = &x->pre[w->task];
    for (int c = 0; c < x->npre; c++) {
        w->chunk[c] = p->chunk[c];
        if (p->used[c]) w->bytes += brw_chunk_bytes(x->f, w->rg, x->col[c].col);
    }
    w->left = p->left;
    w->all = p->all;
    w->passed += p->passed;
    if (!w->all && w->left > 0) memcpy(w->mask, p->mask, (size_t)w->blocks * BRW_BLOCK / 8);
    return heap_reset(w) ? -1 : brw_x_join_filter(w, x->npre_filters);
}

int brw_x_filter(x_worker *w)
{
    const x_query *x = w->x;
    memset(w->chunk, 0, (size_t)x->ncols * sizeof *w->chunk);       /* those of the row group before are given back */
    w->rows = brw_rg_rows(x->f, w->rg);
    w->blocks = (uint32_t)brw_blocks(w->rows);
    if (x->pre && x->pre[w->task].known) return known_rows(w);
    w->is_full = w->full != NULL;
    if (heap_reset(w) || (w->is_full && decode_all(w))) return -1;
    if (brw_filter_rows(&x->filter, &w->filter, w->rg, !(x->q->flags & BRW_Q_NO_ZONEMAP), test_rows, w, NULL, w->mask, &w->left)) return -1;
    w->all = w->left == w->rows;
    w->passed += w->left;
    return brw_x_join_filter(w, 0);
}

/* ---- walking over the rows that are left ---- */

size_t brw_x_rows_in_block(const x_worker *w, size_t b, uint32_t *out)
{
    const uint64_t *words = w->mask + b * BRW_BLOCK_WORDS;
    size_t rows = brw_block_len(w->rows, b), n = w->all ? rows : bm_count(words, rows);
    if (n == 0 || n == rows) return n;
    int64_t at[VEC];
    bm_nonzero(words, at, rows, n);
    for (size_t i = 0; i < n; i++) out[i] = (uint32_t)(b * BRW_BLOCK) + (uint32_t)at[i];
    return n;
}

void brw_x_start(x_worker *w)
{
    for (int c = 0; c < w->x->ncols && !w->is_full; c++) {
        const x_col *col = &w->x->col[c];
        const brw_node *nd = w->chunk[c] ? w->chunk[c]->root : NULL;
        if ((col->values || col->codes) && nd && nd->cls == BRW_CLS_STR) brw_str_ahead(nd, 0, w->blocks, w->all ? NULL : w->mask);
    }
    w->sparse = !w->all && !w->is_full && w->left < w->rows / SPARSE_SHARE;
    w->at = 0;
    w->end = w->sparse ? w->left : w->blocks;
    w->list = w->idx;
    if (!w->sparse) return;
    size_t n = 0;
    for (size_t b = 0; b < w->blocks; b++) {
        size_t k = brw_x_rows_in_block(w, b, w->idx + n);
        if (k == brw_block_len(w->rows, b)) for (size_t i = 0; i < k; i++) w->idx[n + i] = (uint32_t)(b * BRW_BLOCK + i);
        n += k;
    }
}

void brw_x_turn(x_worker *w)
{
    if (!w->is_full) heap_reset(w);
    w->now++;
}

bool brw_x_next(x_worker *w, x_vec *v)
{
    brw_x_turn(w);
    v->sparse = w->sparse;
    if (w->sparse) {
        v->n = (uint32_t)brw_min(VEC, w->end - w->at);
        v->idx = w->list + w->at;
        w->at += v->n;
        return v->n > 0;
    }
    for (; w->at < w->end; w->at++) {
        size_t rows = brw_block_len(w->rows, w->at);
        v->n = (uint32_t)brw_x_rows_in_block(w, w->at, w->idx);
        v->idx = v->n == rows ? NULL : w->idx;
        v->block = (uint32_t)w->at;
        if (v->n > 0) { w->at++; return true; }
    }
    return false;
}

/* ---- values ---- */

/* The rows of a joined table that a vector has, for a column of that table. */
static const uint32_t *joined_rows(const x_worker *w, int c) { return w->dim_row[w->x->joined[w->x->col[c].joined - 1].top]; }
static const x_dim *joined_table(const x_worker *w, int c) { return &w->x->dim[w->x->joined[w->x->col[c].joined - 1].top]; }

const uint64_t *brw_x_num(x_worker *w, int c, const x_vec *v)
{
    uint64_t *out = w->num[c];
    if (w->seen[c] == w->now) return out;
    if (w->x->col[c].joined) {
        const uint64_t *val = joined_table(w, c)->num[w->x->col[c].joined - 1];
        const uint32_t *row = joined_rows(w, c);
        for (size_t i = 0; i < v->n; i++) out[i] = val[row[i]];
        w->seen[c] = w->now;
        return out;
    }
    const brw_node *nd = w->chunk[c]->root;
    const uint64_t *from = w->is_full ? w->full[c].num : NULL;
    if (from && !v->idx) return from + (size_t)v->block * BRW_BLOCK;
    w->seen[c] = w->now;
    if (v->sparse) { brw_num_gather(nd, v->idx, v->n, out); return out; }
    if (!v->idx) { brw_num_decode(nd, v->block, 1, out); return out; }
    if (!from) {
        brw_num_decode(nd, v->block, 1, w->block_num);
        for (size_t i = 0; i < v->n; i++) out[i] = w->block_num[v->idx[i] % BRW_BLOCK];
    } else {
        for (size_t i = 0; i < v->n; i++) out[i] = from[v->idx[i]];
    }
    return out;
}

brw_sv *brw_x_str(x_worker *w, int c, const x_vec *v)
{
    brw_sv *out = w->str[c];
    if (w->seen[c] == w->now) return out;
    w->seen[c] = w->now;
    if (w->x->col[c].joined) {
        const brw_sv *val = joined_table(w, c)->str[w->x->col[c].joined - 1];
        const uint32_t *row = joined_rows(w, c);
        for (size_t i = 0; i < v->n; i++) out[i] = val[row[i]];
        return out;
    }
    const brw_node *nd = w->chunk[c]->root;
    const brw_sv *from = w->is_full ? w->full[c].str : NULL;
    if (from) {
        size_t first = (size_t)v->block * BRW_BLOCK;
        for (size_t i = 0; i < v->n; i++) out[i] = from[v->idx ? v->idx[i] : first + i];
    } else if (!v->idx) {
        brw_str_decode(nd, v->block, 1, out, &w->heap);
    } else if (v->sparse || v->n < MANY_STRINGS) {
        brw_str_gather(nd, v->idx, v->n, out, &w->heap);
    } else {
        brw_str_decode(nd, v->block, 1, w->block_str, &w->heap);
        for (size_t i = 0; i < v->n; i++) out[i] = w->block_str[v->idx[i] % BRW_BLOCK];
    }
    return out;
}

void brw_x_codes(x_worker *w, int c, const x_vec *v, uint32_t *out)
{
    const brw_node *codes = w->chunk[c]->root->kid[0];
    const uint32_t *from = w->is_full ? w->full[c].code : NULL;
    if (from) {
        size_t first = (size_t)v->block * BRW_BLOCK;
        if (!v->idx) memcpy(out, from + first, v->n * sizeof *out);
        else for (size_t i = 0; i < v->n; i++) out[i] = from[v->idx[i]];
    } else if (v->sparse) {
        brw_num_gather(codes, v->idx, v->n, w->block_num);
        for (size_t i = 0; i < v->n; i++) out[i] = (uint32_t)w->block_num[i];
    } else if (!v->idx) {
        brw_num_decode_narrow(codes, v->block, 1, 4, out);
    } else {
        brw_num_decode_narrow(codes, v->block, 1, 4, w->block_code);
        for (size_t i = 0; i < v->n; i++) out[i] = w->block_code[v->idx[i] % BRW_BLOCK];
    }
}

size_t brw_x_nulls(x_worker *w, int c, const x_vec *v, uint16_t *out)
{
    size_t n = 0;
    if (w->x->col[c].calc) {
        const uint8_t *flag = w->flag[c];
        for (size_t i = 0; flag && i < v->n; i++) { out[n] = (uint16_t)i; n += flag[i] != 0; }
        return n;
    }
    if (w->x->col[c].joined) {
        const uint8_t *null = joined_table(w, c)->null[w->x->col[c].joined - 1];
        const uint32_t *row = joined_rows(w, c);
        for (size_t i = 0; null && i < v->n; i++) { out[n] = (uint16_t)i; n += null[row[i]]; }
        return n;
    }
    const uint64_t *valid = w->chunk[c]->valid;
    if (!valid) return 0;
    if (v->idx) {
        for (size_t i = 0; i < v->n; i++) {
            out[n] = (uint16_t)i;
            n += ~valid[v->idx[i] / 64] >> (v->idx[i] % 64) & 1;
        }
        return n;
    }
    for (size_t i = 0; i < brw_words(v->n); i++) {
        uint64_t holes = ~valid[(size_t)v->block * BRW_BLOCK_WORDS + i];
        if (i == v->n / 64) holes &= bm_tail_mask(v->n);
        for (; holes; holes &= holes - 1) out[n++] = (uint16_t)(i * 64 + (size_t)__builtin_ctzll(holes));
    }
    return n;
}
