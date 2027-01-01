/* Serialized encoding nodes: their header, opening them, and describing them as text. */
#include "frames.h"
#include "num.h"

#include <stdio.h>

size_t brw_node_begin(brw_buf *out, int enc, int cls, unsigned flags, size_t n)
{
    size_t at = out->len;
    brw_node_hdr h = { .enc = (uint8_t)enc, .cls = (uint8_t)cls, .flags = (uint16_t)flags, .n = (uint32_t)n };
    brw_buf_put(out, &h, sizeof h);
    return at;
}

void brw_node_end(brw_buf *out, size_t at)
{
    brw_buf_pad8(out);
    if (out->oom) return;
    uint64_t bytes = out->len - at;
    memcpy(out->p + at + offsetof(brw_node_hdr, bytes), &bytes, 8);
}

uint32_t brw_node_version(const uint8_t *node)
{
    brw_node_hdr h, k0;
    uint32_t v = 1;
    memcpy(&h, node, sizeof h);
    if (h.enc == BRW_ENC_BITPLANE) return 4;
    if (h.enc == BRW_ENC_ZSTD) return 2;
    if (h.enc == BRW_ENC_SCALE) return brw_node_version(node + sizeof h + 16);
    if (h.enc == BRW_ENC_DICT || h.enc == BRW_ENC_RLE) {
        const uint8_t *p = node + sizeof h + 8;
        memcpy(&k0, p, sizeof k0);
        v = brw_node_version(p);
        uint32_t v2 = brw_node_version(p + k0.bytes);
        return v2 > v ? v2 : v;
    }
    if (h.enc == BRW_ENC_SPARSE) {
        const uint8_t *p = node + sizeof h + 16;
        memcpy(&k0, p, sizeof k0);
        v = brw_node_version(p);
        uint32_t v2 = brw_node_version(p + k0.bytes);
        return v2 > v ? v2 : v;
    }
    if (h.enc == BRW_ENC_STR_RAW) {
        uint64_t len;
        memcpy(&len, node + sizeof h, 8);
        return brw_node_version(node + sizeof h + 8 + brw_align8((size_t)len));
    }
    if (h.enc == BRW_ENC_FSST) {
        uint64_t tlen, dlen;
        const uint8_t *p = node + sizeof h;
        memcpy(&tlen, p, 8);
        p += 8 + brw_align8((size_t)tlen);
        memcpy(&dlen, p, 8);
        return brw_node_version(p + 8 + brw_align8((size_t)dlen));
    }
    return v;
}

/* Kids nest at most this deep, so that corrupt bytes cannot exhaust the stack. */
#define MAX_NESTING 8
static _Thread_local int nesting;

brw_node *brw_node_open(const uint8_t *p, size_t avail, brw_arena *a)
{
    brw_node_hdr h;
    if (avail < sizeof h) { brw_fail("corrupt node: no header"); return NULL; }
    memcpy(&h, p, sizeof h);
    if (h.enc >= BRW_ENC_COUNT) {
        brw_fail("a node of the unknown encoding %u: the file is corrupt, or it needs a newer version of this library", h.enc);
        return NULL;
    }
    if (h.bytes < sizeof h || h.bytes > avail || h.bytes % 8 || h.n == 0 || h.n > BRW_MAX_RG + 1 || h.cls > BRW_CLS_STR) {
        brw_fail("corrupt node: a header that is not possible");
        return NULL;
    }
    brw_node *nd = brw_alloc(a, sizeof *nd);
    if (!nd) return NULL;
    nd->enc = h.enc;
    nd->cls = h.cls;
    nd->flags = h.flags;
    nd->n = h.n;
    nd->bytes = h.bytes;
    if (nesting >= MAX_NESTING) { brw_fail("corrupt node: nested too deep"); return NULL; }
    brw_in in = { p + sizeof h, p + h.bytes };
    nesting++;
    int bad = h.cls == BRW_CLS_STR ? brw_str_open(nd, &in, a) : brw_num_open(nd, &in, a);
    nesting--;
    /* The root of a chunk gets room for its text. A dictionary is unpacked when it is opened. */
    if (!bad && nd->enc == BRW_ENC_ZSTD && nesting == 0) bad = brw_frames_reserve(nd->u.str.frames, a);
    return bad ? NULL : nd;
}

brw_node *brw_kid_open(brw_in *in, brw_arena *a)
{
    brw_node *kid = brw_node_open(in->p, (size_t)(in->end - in->p), a);
    if (kid) in->p += kid->bytes;
    return kid;
}

int brw_node_describe(const brw_node *nd, char *out, size_t cap)
{
    static const char *const NAME[BRW_ENC_COUNT] = {
        "const", "raw", "bitpack", "decimal", "dict", "rle", "sparse", "str", "fsst", "scale", "front", "zstd", "bitplane",
    };
    size_t len = 0;
#define ADD(...) do { \
        int k_ = snprintf(len < cap ? out + len : NULL, len < cap ? cap - len : 0, __VA_ARGS__); \
        len += k_ > 0 ? (size_t)k_ : 0; \
    } while (0)
    ADD("%s", NAME[nd->enc]);
    if (nd->enc == BRW_ENC_DICT) ADD("[%u]", nd->u.dict.size);
    if (nd->enc == BRW_ENC_RLE) ADD("[%u]", nd->u.rle.runs);
    if (nd->enc == BRW_ENC_SPARSE) ADD("[%u]", nd->u.sparse.count);
    if (nd->enc == BRW_ENC_SCALE) ADD("[%llu]", (unsigned long long)nd->u.scale.factor);
    if (nd->enc == BRW_ENC_RAW) ADD("%u", nd->u.raw.width * 8);
    if (nd->enc == BRW_ENC_BITPACK) {
        size_t nb = brw_blocks(nd->n), deltas = 0, bits = 0;
        for (size_t b = 0; b < nb; b++) { deltas += nd->u.bp.modes[b] == BP_MODE_DELTA; bits += nd->u.bp.widths[b]; }
        ADD("<%s%.1f%s>", deltas == 0 ? "for:" : deltas == nb ? "delta:" : "mixed:", (double)bits / (double)nb,
            nd->u.bp.patch_ends[nb] ? "+patches" : "");
    }
    if (nd->enc == BRW_ENC_BITPLANE) {
        size_t nb = brw_blocks(nd->n), raw_planes = 0;
        const vp_col *vp = &nd->u.vp;
        for (size_t b = 0; b < nb; b++) {
            unsigned w = vp->widths[b];
            if (!vp->tags) raw_planes += w;
            else for (unsigned p = 0; p < w; p++) raw_planes += vp_tag_at(vp->tags, vp->tag_offsets[b], p) == VP_PLANE_RAW;
        }
        ADD("<%.1f%s>", (double)raw_planes / (double)nb, nd->flags & VP_FLAG_TAGS ? "+tags" : "");
    }
    for (int k = 0; k < 2; k++) {
        if (!nd->kid[k]) continue;
        ADD(k == 0 ? "(" : ", ");
        if (k == 1 && nd->cls == BRW_CLS_STR && nd->flags & BRW_DICT_FRONT) ADD("%s ", NAME[BRW_ENC_FRONT]);
        int w = brw_node_describe(nd->kid[k], len < cap ? out + len : NULL, len < cap ? cap - len : 0);
        len += w > 0 ? (size_t)w : 0;
    }
    if (nd->kid[0]) ADD(")");
#undef ADD
    return (int)len;
}
