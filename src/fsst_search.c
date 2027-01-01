/* Bit-parallel Shift-And, prefix dispatch, and symbol-striding LIKE DFA on compressed FSST bytes. */
#include "fsst_search.h"

#include <stdio.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__x86_64__) && defined(__SSSE3__)
#include <tmmintrin.h>
#elif defined(__x86_64__) && defined(__SSE2__)
#include <emmintrin.h>
#endif

/* ---- shared helpers ---- */

static inline size_t next_selected(const uint64_t *sel, size_t i, size_t rows)
{
    size_t nw = (rows + 63) >> 6;
    size_t w = i >> 6;
    if (w >= nw) return rows;
    uint64_t mask = sel[w] & (~UINT64_C(0) << (i & 63));
    while (!mask) {
        if (++w >= nw) return rows;
        mask = sel[w];
    }
    size_t r = (w << 6) + (size_t)__builtin_ctzll(mask);
    return r < rows ? r : rows;
}

/* Safe exact substring search on plain bytes (no over-read slack required). */
static bool find_plain(const uint8_t *hay, size_t hay_len, const uint8_t *pat, size_t pat_len)
{
    if (pat_len == 0) return true;
    if (hay_len < pat_len) return false;
    if (pat_len == 1) return memchr(hay, pat[0], hay_len) != NULL;
    const uint8_t first = pat[0], last = pat[pat_len - 1];
    const uint8_t *p = hay, *end = hay + hay_len - pat_len + 1;
    while (p < end) {
        p = memchr(p, first, (size_t)(end - p));
        if (!p) return false;
        if (p[pat_len - 1] == last && memcmp(p + 1, pat + 1, pat_len - 2) == 0) return true;
        p++;
    }
    return false;
}

/* Safe single-row FSST decode: never reads past `stop` and writes at most 8 * (stop - p) bytes. */
static size_t decode_row_safe(const brw_fsst *t, const uint8_t *p, const uint8_t *stop, uint8_t *out)
{
    uint8_t *dst = out;
    while (p < stop) {
        uint8_t c = *p++;
        if (c != FSST_ESC) {
            unsigned k = t->len[c];
            if (k) {
                memcpy(dst, &t->sym[c], k);
                dst += k;
            }
        } else {
            if (p >= stop) break; /* lone trailing 0xFF stands for nothing */
            *dst++ = *p++;
        }
    }
    return (size_t)(dst - out);
}

/* Verify a candidate row for patterns longer than 64 bytes. Uses `scratch` (grown via `heap` when
 * needed) or a stack buffer for short rows. */
static bool verify_full_row(const brw_fsst_shift_and *sa, const brw_fsst *t,
                            const uint8_t *row_p, const uint8_t *row_stop,
                            brw_heap *heap, uint8_t **scratch, size_t *scratch_cap)
{
    size_t comp_len = (size_t)(row_stop - row_p);
    if (comp_len > SIZE_MAX / 8) return false;
    size_t max_out = comp_len * 8;
    uint8_t stack[2048];
    uint8_t *buf = stack;
    bool owned = false;
    if (max_out > sizeof stack) {
        if (scratch && max_out <= *scratch_cap) {
            buf = *scratch;
        } else if (heap) {
            size_t cap = max_out + max_out / 2;
            if (cap < max_out) cap = max_out;
            buf = brw_heap_get(heap, cap);
            if (!buf) {
                fprintf(stderr, "barrow: %s\n", brw_last_error());
                abort();
            }
            if (scratch && scratch_cap) {
                *scratch = buf;
                *scratch_cap = cap;
            }
        } else {
            buf = malloc(max_out);
            if (!buf) abort();
            owned = true;
        }
    }
    size_t dec_len = decode_row_safe(t, row_p, row_stop, buf);
    bool hit = find_plain(buf, dec_len, sa->full_pat, sa->full_len);
    if (owned) free(buf);
    return hit;
}

/* ---- Shift-And (Shift-Or dual) for CONTAINS / NOT_CONTAINS on FSST ---- */

typedef struct {
    const uint8_t *trigger;
    const uint64_t *A;
    const uint64_t *C;
    const uint64_t *H;
    const uint64_t *B;
    const uint8_t *L;
    const uint8_t *whole;
    const uint8_t *trig_codes;
    uint16_t ntrig;
    uint8_t m;
    uint8_t use_sentinel;
    uint8_t pat_byte0;
    uint64_t hit_bit;
} sa_view;

static inline sa_view sa_active_view(const brw_fsst_shift_and *sa)
{
    if (sa->use_alt) {
        return (sa_view){
            sa->alt.trigger, sa->alt.A, sa->alt.C, sa->alt.H, sa->alt.B,
            sa->alt.L, sa->alt.whole, sa->alt.trig_codes, sa->alt.ntrig,
            sa->alt.m, sa->alt.use_sentinel, 0, sa->alt.hit_bit
        };
    }
    return (sa_view){
        sa->trigger, sa->A, sa->C, sa->H, sa->B,
        sa->L, sa->whole, sa->trig_codes, sa->ntrig,
        sa->m, sa->use_sentinel, sa->pat_byte0, sa->hit_bit
    };
}

static void sa_fill_tables(const brw_fsst *t, const uint8_t *pat, uint8_t m, uint8_t use_sentinel,
                           uint64_t hit_bit, uint8_t trigger[256], uint64_t A[256], uint64_t C[256],
                           uint64_t H[256], uint64_t B[256], uint8_t L[256], uint8_t whole[256],
                           uint8_t trig_codes[4], uint16_t *out_ntrig)
{
    const uint64_t SENTINEL = UINT64_C(1) << 63;

    memset(trigger, 0, 256);
    memset(A, 0, 256 * sizeof *A);
    memset(C, 0, 256 * sizeof *C);
    memset(H, 0, 256 * sizeof *H);
    memset(B, 0, 256 * sizeof *B);
    memset(L, 0, 256 * sizeof *L);
    memset(whole, 0, 256 * sizeof *whole);
    memset(trig_codes, 0, 4);

    for (unsigned j = 0; j < m; j++) {
        B[pat[j]] |= UINT64_C(1) << j;
    }

    for (unsigned c = 0; c < 256; c++) {
        if (c == FSST_ESC) {
            L[c] = 0;
            trigger[c] = 0xFF;
            continue;
        }
        unsigned kmax = t->len[c];
        L[c] = (uint8_t)kmax;
        if (kmax == 0) {
            /* Unused or corrupt code: exact identity no-op. */
            A[c] = ~UINT64_C(0);
            C[c] = use_sentinel ? SENTINEL : 0;
            H[c] = 0;
            whole[c] = 0;
            continue;
        }
        if (m == 1) {
            uint8_t w_cur = 0;
            for (unsigned k = 0; k < kmax; k++) {
                uint8_t b = (uint8_t)(t->sym[c] >> (8 * k));
                if (b == pat[0]) {
                    w_cur = 1;
                    break;
                }
            }
            whole[c] = w_cur;
            /* C[c] remains 0 so trigger[c] marks only FSST_ESC and whole[c]. */
            if (w_cur) trigger[c] = 0xFF;
            continue;
        }

        uint64_t a_cur = ~UINT64_C(0);
        uint64_t c_cur = 0;
        uint64_t h_cur = 0;
        uint8_t w_cur = 0;
        for (unsigned k = 1; k <= kmax; k++) {
            uint8_t b = (uint8_t)(t->sym[c] >> (8 * (k - 1)));
            a_cur = (a_cur << 1) & B[b];
            c_cur = ((c_cur << 1) | 1) & B[b];
            if (c_cur & hit_bit) w_cur = 1;
            if (a_cur & hit_bit) h_cur |= UINT64_C(1) << (m - 1 - k);
        }
        A[c] = a_cur;
        whole[c] = w_cur;
        if (use_sentinel) {
            C[c] = c_cur | SENTINEL;
            H[c] = w_cur ? (h_cur | SENTINEL) : h_cur;
        } else {
            C[c] = c_cur;
            H[c] = h_cur;
        }
        if (w_cur || c_cur) trigger[c] = 0xFF;
    }

    uint16_t ntrig = 0;
    for (unsigned c = 0; c < 256; c++) {
        if (trigger[c]) {
            if (ntrig < 4) trig_codes[ntrig] = (uint8_t)c;
            ntrig++;
        }
    }
    *out_ntrig = ntrig;
}

/* Count trigger codes for sub-window pat[0..m-1] (m >= 2), stopping early once count >= limit. */
static uint16_t count_window_triggers(const brw_fsst *t, const uint8_t *pat, uint8_t m, uint16_t limit)
{
    uint64_t B[256] = { 0 };
    const uint64_t hit_bit = UINT64_C(1) << (m - 1);
    for (unsigned j = 0; j < m; j++) B[pat[j]] |= UINT64_C(1) << j;

    uint16_t nt = 1; /* FSST_ESC */
    if (nt >= limit) return nt;
    for (unsigned c = 0; c < 255; c++) {
        unsigned kmax = t->len[c];
        if (kmax == 0) continue;
        uint64_t c_cur = 0;
        uint8_t w_cur = 0;
        uint64_t sym = t->sym[c];
        for (unsigned k = 0; k < kmax; k++) {
            uint8_t b = (uint8_t)(sym >> (8 * k));
            c_cur = ((c_cur << 1) | 1) & B[b];
            if (c_cur & hit_bit) { w_cur = 1; break; }
        }
        if (w_cur || c_cur) {
            if (++nt >= limit) return nt;
        }
    }
    return nt;
}

void brw_fsst_shift_and_build(const brw_fsst *t, const uint8_t *pat, size_t len, brw_fsst_shift_and *out)
{
    memset(out, 0, sizeof *out);
    if (len == 0) return;

    const uint8_t m = len > BRW_FSST_SHIFT_MAX ? BRW_FSST_SHIFT_MAX : (uint8_t)len;

    out->m = m;
    out->use_sentinel = (m >= 2 && m <= 63) ? 1 : 0;
    out->is_prefix_filter = (len > BRW_FSST_SHIFT_MAX) ? 1 : 0;
    out->pat_byte0 = pat[0];
    out->hit_bit = UINT64_C(1) << (m - 1);
    out->full_pat = pat;
    out->full_len = len;

    sa_fill_tables(t, pat, m, out->use_sentinel, out->hit_bit,
                   out->trigger, out->A, out->C, out->H, out->B, out->L, out->whole,
                   out->trig_codes, &out->ntrig);

    /* If the pattern is long enough and its prefix triggers frequently, search for a rarer
     * contiguous sub-window (min length 5) to cut trigger-skip frequency and use NEON vceqq_u8. */
    if (len >= 8 && out->ntrig > 4) {
        uint16_t end_cnt[256] = { 0 };
        for (unsigned c = 0; c < 255; c++) {
            unsigned kmax = t->len[c];
            if (kmax > 0) {
                uint8_t last_b = (uint8_t)(t->sym[c] >> (8 * (kmax - 1)));
                end_cnt[last_b]++;
            }
        }
        size_t max_off = len - 5;
        if (max_off > 60) max_off = 60;
        size_t best_off = 0;
        uint8_t best_m = 0;
        uint16_t best_nt = out->ntrig;
        for (size_t off = 1; off <= max_off; off++) {
            /* Any symbol ending in pat[off] always triggers, so skip dominated offsets cheaply. */
            if ((uint16_t)(1 + end_cnt[pat[off]]) >= best_nt) continue;
            size_t rem = len - off;
            uint8_t wm = rem > BRW_FSST_SHIFT_MAX ? BRW_FSST_SHIFT_MAX : (uint8_t)rem;
            uint16_t nt = count_window_triggers(t, pat + off, wm, best_nt);
            if (nt < best_nt) {
                best_nt = nt;
                best_off = off;
                best_m = wm;
                if (best_nt <= 2) break;
            }
        }
        if (best_off > 0 && (best_nt <= 4 || (uint32_t)best_nt + 2 <= out->ntrig)) {
            uint8_t alt_sent = (best_m >= 2 && best_m <= 63) ? 1 : 0;
            uint64_t alt_hit = UINT64_C(1) << (best_m - 1);
            out->use_alt = 1;
            out->alt.m = best_m;
            out->alt.use_sentinel = alt_sent;
            out->alt.hit_bit = alt_hit;
            sa_fill_tables(t, pat + best_off, best_m, alt_sent, alt_hit,
                           out->alt.trigger, out->alt.A, out->alt.C, out->alt.H,
                           out->alt.B, out->alt.L, out->alt.whole,
                           out->alt.trig_codes, &out->alt.ntrig);
        }
    }
}

#if defined(__aarch64__)
static inline uint64_t sa_nibbles(uint8x16_t m)
{
    return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}

typedef struct {
    uint8x16_t c0, c1, c2, c3;
    uint8x16x4_t t0, t1, t2, t3;
    uint8x16_t o64, o128, o192;
    uint16_t ntrig;
} sa_skip_ctx;

static inline void sa_skip_init(sa_skip_ctx *ctx, const sa_view *sv)
{
    ctx->ntrig = sv->ntrig;
    if (sv->ntrig <= 4) {
        ctx->c0 = vdupq_n_u8(sv->trig_codes[0]);
        ctx->c1 = vdupq_n_u8(sv->trig_codes[sv->ntrig > 1 ? 1 : 0]);
        ctx->c2 = vdupq_n_u8(sv->trig_codes[sv->ntrig > 2 ? 2 : 0]);
        ctx->c3 = vdupq_n_u8(sv->trig_codes[sv->ntrig > 3 ? 3 : 0]);
    } else {
        ctx->t0 = (uint8x16x4_t){ { vld1q_u8(sv->trigger), vld1q_u8(sv->trigger + 16),
                                    vld1q_u8(sv->trigger + 32), vld1q_u8(sv->trigger + 48) } };
        ctx->t1 = (uint8x16x4_t){ { vld1q_u8(sv->trigger + 64), vld1q_u8(sv->trigger + 80),
                                    vld1q_u8(sv->trigger + 96), vld1q_u8(sv->trigger + 112) } };
        ctx->t2 = (uint8x16x4_t){ { vld1q_u8(sv->trigger + 128), vld1q_u8(sv->trigger + 144),
                                    vld1q_u8(sv->trigger + 160), vld1q_u8(sv->trigger + 176) } };
        ctx->t3 = (uint8x16x4_t){ { vld1q_u8(sv->trigger + 192), vld1q_u8(sv->trigger + 208),
                                    vld1q_u8(sv->trigger + 224), vld1q_u8(sv->trigger + 240) } };
        ctx->o64 = vdupq_n_u8(64);
        ctx->o128 = vdupq_n_u8(128);
        ctx->o192 = vdupq_n_u8(192);
    }
}

static inline const uint8_t *skip_to_trigger_ctx(const sa_skip_ctx *ctx, const sa_view *sv,
                                                 const uint8_t *p, const uint8_t *end)
{
    if (ctx->ntrig <= 4) {
        switch (ctx->ntrig) {
        case 1:
            while (p + 16 <= end) {
                uint64_t mask = sa_nibbles(vceqq_u8(vld1q_u8(p), ctx->c0));
                if (mask) return p + (__builtin_ctzll(mask) >> 2);
                p += 16;
            }
            break;
        case 2:
            while (p + 16 <= end) {
                uint8x16_t v = vld1q_u8(p);
                uint64_t mask = sa_nibbles(vorrq_u8(vceqq_u8(v, ctx->c0), vceqq_u8(v, ctx->c1)));
                if (mask) return p + (__builtin_ctzll(mask) >> 2);
                p += 16;
            }
            break;
        case 3:
            while (p + 16 <= end) {
                uint8x16_t v = vld1q_u8(p);
                uint64_t mask = sa_nibbles(vorrq_u8(vorrq_u8(vceqq_u8(v, ctx->c0), vceqq_u8(v, ctx->c1)),
                                                    vceqq_u8(v, ctx->c2)));
                if (mask) return p + (__builtin_ctzll(mask) >> 2);
                p += 16;
            }
            break;
        default:
            while (p + 16 <= end) {
                uint8x16_t v = vld1q_u8(p);
                uint64_t mask = sa_nibbles(vorrq_u8(vorrq_u8(vceqq_u8(v, ctx->c0), vceqq_u8(v, ctx->c1)),
                                                    vorrq_u8(vceqq_u8(v, ctx->c2), vceqq_u8(v, ctx->c3))));
                if (mask) return p + (__builtin_ctzll(mask) >> 2);
                p += 16;
            }
            break;
        }
    } else {
        while (p + 16 <= end) {
            uint8x16_t v = vld1q_u8(p);
            uint8x16_t m = vorrq_u8(
                vorrq_u8(vqtbl4q_u8(ctx->t0, v), vqtbl4q_u8(ctx->t1, vsubq_u8(v, ctx->o64))),
                vorrq_u8(vqtbl4q_u8(ctx->t2, vsubq_u8(v, ctx->o128)), vqtbl4q_u8(ctx->t3, vsubq_u8(v, ctx->o192)))
            );
            uint64_t mask = sa_nibbles(m);
            if (mask) return p + (__builtin_ctzll(mask) >> 2);
            p += 16;
        }
    }
    while (p < end && !sv->trigger[*p]) p++;
    return p;
}
#endif

/* Find first byte position q in [p, end) with sv->trigger[*q] != 0, or `end`. */
static inline const uint8_t *skip_to_trigger(const sa_view *sv, const uint8_t *p, const uint8_t *end)
{
#if defined(__aarch64__)
    sa_skip_ctx ctx;
    sa_skip_init(&ctx, sv);
    return skip_to_trigger_ctx(&ctx, sv, p, end);
#elif defined(__x86_64__) && (defined(__SSSE3__) || defined(__SSE2__))
    if (sv->ntrig <= 4) {
        __m128i c0 = _mm_set1_epi8((char)sv->trig_codes[0]);
        __m128i c1 = _mm_set1_epi8((char)sv->trig_codes[sv->ntrig > 1 ? 1 : 0]);
        __m128i c2 = _mm_set1_epi8((char)sv->trig_codes[sv->ntrig > 2 ? 2 : 0]);
        __m128i c3 = _mm_set1_epi8((char)sv->trig_codes[sv->ntrig > 3 ? 3 : 0]);
        while (p + 16 <= end) {
            __m128i v = _mm_loadu_si128((const __m128i *)p);
            __m128i m = _mm_cmpeq_epi8(v, c0);
            if (sv->ntrig >= 2) m = _mm_or_si128(m, _mm_cmpeq_epi8(v, c1));
            if (sv->ntrig >= 3) m = _mm_or_si128(m, _mm_cmpeq_epi8(v, c2));
            if (sv->ntrig >= 4) m = _mm_or_si128(m, _mm_cmpeq_epi8(v, c3));
            int mask = _mm_movemask_epi8(m);
            if (mask) return p + __builtin_ctz((unsigned)mask);
            p += 16;
        }
    } else {
        while (p + 8 <= end) {
            uint8_t any = sv->trigger[p[0]] | sv->trigger[p[1]] | sv->trigger[p[2]] | sv->trigger[p[3]]
                        | sv->trigger[p[4]] | sv->trigger[p[5]] | sv->trigger[p[6]] | sv->trigger[p[7]];
            if (any) break;
            p += 8;
        }
    }
#else
    while (p + 8 <= end) {
        uint8_t any = sv->trigger[p[0]] | sv->trigger[p[1]] | sv->trigger[p[2]] | sv->trigger[p[3]]
                    | sv->trigger[p[4]] | sv->trigger[p[5]] | sv->trigger[p[6]] | sv->trigger[p[7]];
        if (any) break;
        p += 8;
    }
#endif
    while (p < end && !sv->trigger[*p]) p++;
    return p;
}

/* Scalar Shift-And starting at trigger position `p` inside [p, stop).
 * Returns true on match; otherwise sets *out_p to where trigger-skip should resume (or stop). */
static inline bool shift_and_scalar_sentinel(const sa_view *sv, const uint8_t *p,
                                             const uint8_t *stop, const uint8_t **out_p)
{
    const uint64_t SENTINEL = UINT64_C(1) << 63;
    const uint64_t hit_bit = sv->hit_bit;
    uint64_t M = SENTINEL;
    while (p < stop) {
        uint8_t c = *p++;
        if (__builtin_expect(c != FSST_ESC, 1)) {
            if (M & sv->H[c]) return true;
            M = ((M << sv->L[c]) & sv->A[c]) | sv->C[c];
        } else {
            if (p >= stop) {
                *out_p = stop;
                return false;
            }
            uint8_t b = *p++;
            M = (((M << 1) | 1) & sv->B[b]) | SENTINEL;
            if (M & hit_bit) return true;
        }
        if (M == SENTINEL) {
            *out_p = p;
            return false;
        }
    }
    *out_p = stop;
    return false;
}

static inline bool shift_and_scalar_m64(const sa_view *sv, const uint8_t *p,
                                        const uint8_t *stop, const uint8_t **out_p)
{
    const uint64_t hit_bit = sv->hit_bit;
    uint64_t M = 0;
    while (p < stop) {
        uint8_t c = *p++;
        if (__builtin_expect(c != FSST_ESC, 1)) {
            if (sv->whole[c] || (M & sv->H[c])) return true;
            M = ((M << sv->L[c]) & sv->A[c]) | sv->C[c];
        } else {
            if (p >= stop) {
                *out_p = stop;
                return false;
            }
            uint8_t b = *p++;
            M = ((M << 1) | 1) & sv->B[b];
            if (M & hit_bit) return true;
        }
        if (M == 0) {
            *out_p = p;
            return false;
        }
    }
    *out_p = stop;
    return false;
}

static inline bool shift_and_prefix_match_row(const sa_view *sv,
                                              const uint8_t *p, const uint8_t *stop)
{
    if (sv->m == 1) {
        const uint8_t b0 = sv->pat_byte0;
        while (p < stop) {
            const uint8_t *q = skip_to_trigger(sv, p, stop);
            if (q >= stop) return false;
            if (*q != FSST_ESC) return true;
            if (q + 1 >= stop) return false;
            if (q[1] == b0) return true;
            p = q + 2;
        }
        return false;
    }
    if (sv->use_sentinel) {
        while (p < stop) {
            const uint8_t *q = skip_to_trigger(sv, p, stop);
            if (q >= stop) return false;
            if (shift_and_scalar_sentinel(sv, q, stop, &p)) return true;
        }
        return false;
    }
    while (p < stop) {
        const uint8_t *q = skip_to_trigger(sv, p, stop);
        if (q >= stop) return false;
        if (shift_and_scalar_m64(sv, q, stop, &p)) return true;
    }
    return false;
}

bool brw_fsst_shift_and_match_one(const brw_fsst_shift_and *sa, const brw_fsst *t,
                                  const uint8_t *p, const uint8_t *stop, brw_heap *heap)
{
    sa_view sv = sa_active_view(sa);
    if (!shift_and_prefix_match_row(&sv, p, stop)) return false;
    if (!sa->is_prefix_filter && !sa->use_alt) return true;
    return verify_full_row(sa, t, p, stop, heap, NULL, NULL);
}

void brw_fsst_shift_and_mask_block(const brw_fsst_shift_and *sa, const brw_fsst *t,
                                   const uint8_t *data, const uint64_t *off, size_t rows,
                                   const uint64_t *sel, brw_heap *heap, uint64_t *words)
{
    size_t nw = brw_words(rows);
    memset(words, 0, nw * 8);
    if (rows == 0) return;

    size_t i = sel ? next_selected(sel, 0, rows) : 0;
    if (i >= rows) return;

    const sa_view sv = sa_active_view(sa);
    const bool need_verify = sa->is_prefix_filter || sa->use_alt;
    const uint8_t *end = data + off[rows];
    const uint8_t *p = data + off[i];
    uint8_t *scratch = NULL;
    size_t scratch_cap = 0;

#if defined(__aarch64__)
    sa_skip_ctx skip_ctx;
    sa_skip_init(&skip_ctx, &sv);
#endif

    while (i < rows) {
        const uint8_t *stop = data + off[i + 1];
        if (p >= stop) {
            i = sel ? next_selected(sel, i + 1, rows) : i + 1;
            if (i < rows) p = data + off[i];
            continue;
        }
#if defined(__aarch64__)
        const uint8_t *q = skip_to_trigger_ctx(&skip_ctx, &sv, p, end);
#else
        const uint8_t *q = skip_to_trigger(&sv, p, end);
#endif
        if (q >= end) break;
        if (q >= stop) {
            /* Advance past all rows ending at or before q; they contain no trigger. */
            while (i < rows && data + off[i + 1] <= q) i++;
            if (i >= rows) break;
            if (sel && !(sel[i >> 6] >> (i & 63) & 1)) {
                /* Unselected row contains q: restart trigger-skip at next selected row boundary. */
                i = next_selected(sel, i + 1, rows);
                if (i < rows) p = data + off[i];
                continue;
            }
            stop = data + off[i + 1];
        }

        bool hit = false;
        const uint8_t *resume = stop;
        if (sv.m == 1) {
            if (*q != FSST_ESC) {
                hit = true;
            } else if (q + 1 < stop) {
                if (q[1] == sv.pat_byte0) hit = true;
                else resume = q + 2;
            }
        } else if (sv.use_sentinel) {
            hit = shift_and_scalar_sentinel(&sv, q, stop, &resume);
        } else {
            hit = shift_and_scalar_m64(&sv, q, stop, &resume);
        }

        if (hit) {
            bool ok = true;
            if (need_verify) {
                ok = verify_full_row(sa, t, data + off[i], stop, heap, &scratch, &scratch_cap);
            }
            if (ok) words[i >> 6] |= UINT64_C(1) << (i & 63);
            i = sel ? next_selected(sel, i + 1, rows) : i + 1;
            if (i < rows) p = data + off[i];
        } else {
            p = resume;
            if (p >= stop) {
                i = sel ? next_selected(sel, i + 1, rows) : i + 1;
                if (i < rows) p = data + off[i];
            }
        }
    }
}

void brw_fsst_shift_and_mask_sparse(const brw_fsst_shift_and *sa, const brw_fsst *t,
                                    const uint8_t *data, const uint64_t *off, size_t rows,
                                    const uint64_t *sel, brw_heap *heap, uint64_t *words)
{
    size_t nw = brw_words(rows);
    memset(words, 0, nw * 8);
    if (rows == 0 || !sel) return;

    const sa_view sv = sa_active_view(sa);
    const bool need_verify = sa->is_prefix_filter || sa->use_alt;
    uint8_t *scratch = NULL;
    size_t scratch_cap = 0;

    for (size_t w = 0; w < nw; w++) {
        uint64_t left = sel[w];
        while (left) {
            unsigned bit = (unsigned)__builtin_ctzll(left);
            size_t i = (w << 6) + bit;
            if (i >= rows) break;
            const uint8_t *rp = data + off[i];
            const uint8_t *rstop = data + off[i + 1];
            if (shift_and_prefix_match_row(&sv, rp, rstop)) {
                bool ok = !need_verify
                        || verify_full_row(sa, t, rp, rstop, heap, &scratch, &scratch_cap);
                if (ok) words[w] |= UINT64_C(1) << bit;
            }
            left &= left - 1;
        }
    }
}

/* ---- Zero-decompression PREFIX on FSST ---- */

void brw_fsst_prefix_build(const brw_fsst *t, const uint8_t *pat, size_t len, brw_fsst_prefix *out)
{
    out->pat = pat;
    out->len = len;
    if (len == 0) {
        memset(out->first_code, 2, sizeof out->first_code);
        return;
    }
    for (unsigned c = 0; c < 255; c++) {
        unsigned k = t->len[c];
        if (k == 0) {
            /* Unused or corrupt code: treat as 0-byte identity no-op (matching brw_fsst_decode). */
            out->first_code[c] = 1;
            continue;
        }
        size_t cmp = k < len ? k : len;
        if (memcmp(&t->sym[c], pat, cmp) != 0) {
            out->first_code[c] = 0;
        } else if (k >= len) {
            out->first_code[c] = 2;
        } else {
            out->first_code[c] = 1;
        }
    }
    out->first_code[FSST_ESC] = 3;
}

static inline bool prefix_walk_after_first(const brw_fsst_prefix *px, const brw_fsst *t,
                                           const uint8_t *p, const uint8_t *stop, uint8_t fc)
{
    const uint8_t *pat = px->pat;
    const size_t len = px->len;
    size_t pos;
    if (fc == 1) {
        pos = t->len[*p++];
    } else {
        /* fc == 3: FSST_ESC */
        p++;
        if (p >= stop || *p++ != pat[0]) return false;
        pos = 1;
        if (pos == len) return true;
    }

    while (p < stop) {
        uint8_t c = *p++;
        if (__builtin_expect(c != FSST_ESC, 1)) {
            unsigned k = t->len[c];
            if (k == 0) continue; /* unused/corrupt code: identity no-op */
            size_t rem = len - pos;
            size_t cmp = k < rem ? k : rem;
            uint64_t mask = ~UINT64_C(0) >> (64 - 8 * cmp);
            uint64_t pw = rem >= 8 ? load64(pat + pos) : load_upto8(pat + pos, rem);
            if (((t->sym[c] ^ pw) & mask) != 0) return false;
            pos += cmp;
            if (pos == len) return true;
        } else {
            if (p >= stop || *p++ != pat[pos]) return false;
            if (++pos == len) return true;
        }
    }
    return false;
}

bool brw_fsst_prefix_match_one(const brw_fsst_prefix *px, const brw_fsst *t,
                               const uint8_t *p, const uint8_t *stop)
{
    if (px->len == 0) return true;
    if (p >= stop) return false;

    uint8_t fc = px->first_code[*p];
    if ((fc & 1) == 0) return fc == 2;
    return prefix_walk_after_first(px, t, p, stop, fc);
}

void brw_fsst_prefix_mask_block(const brw_fsst_prefix *px, const brw_fsst *t,
                                const uint8_t *data, const uint64_t *off, size_t rows,
                                const uint64_t *sel, uint64_t *words)
{
    size_t nw = brw_words(rows);
    memset(words, 0, nw * 8);
    if (rows == 0) return;

    const uint8_t *fc_tbl = px->first_code;
    if (!sel && px->len > 0 && rows <= BRW_BLOCK) {
        uint8_t hit[BRW_BLOCK];
        for (size_t i = 0; i < rows; i++) {
            uint64_t a = off[i], b = off[i + 1];
            hit[i] = (a < b) ? fc_tbl[data[a]] : 0;
        }
        for (size_t i = 0; i < rows; i++) {
            uint8_t fc = hit[i];
            if (fc & 1) {
                hit[i] = prefix_walk_after_first(px, t, data + off[i], data + off[i + 1], fc) ? 1 : 0;
            } else {
                hit[i] = (uint8_t)(fc >> 1);
            }
        }
        bm_pack(hit, words, rows);
        return;
    }

    if (!sel) {
        for (size_t i = 0; i < rows; i++) {
            if (brw_fsst_prefix_match_one(px, t, data + off[i], data + off[i + 1])) {
                words[i >> 6] |= UINT64_C(1) << (i & 63);
            }
        }
        return;
    }
    for (size_t w = 0; w < nw; w++) {
        uint64_t left = sel[w];
        while (left) {
            unsigned bit = (unsigned)__builtin_ctzll(left);
            size_t i = (w << 6) + bit;
            if (i >= rows) break;
            if (brw_fsst_prefix_match_one(px, t, data + off[i], data + off[i + 1])) {
                words[w] |= UINT64_C(1) << bit;
            }
            left &= left - 1;
        }
    }
}

/* ---- LIKE compilation, symbol-striding DFA, and plain-byte matcher ---- */

/* Exact RFC 3629 UTF-8 code point byte length at s[0..rem), or 0 if invalid/incomplete. */
static inline size_t utf8_cp_len(const uint8_t *s, size_t rem)
{
    if (rem == 0) return 0;
    uint8_t b0 = s[0];
    if (b0 <= 0x7F) return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        return (rem >= 2 && (s[1] & 0xC0) == 0x80) ? 2 : 0;
    }
    if (b0 == 0xE0) {
        return (rem >= 3 && s[1] >= 0xA0 && s[1] <= 0xBF && (s[2] & 0xC0) == 0x80) ? 3 : 0;
    }
    if ((b0 >= 0xE1 && b0 <= 0xEC) || b0 == 0xEE || b0 == 0xEF) {
        return (rem >= 3 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) ? 3 : 0;
    }
    if (b0 == 0xED) {
        return (rem >= 3 && s[1] >= 0x80 && s[1] <= 0x9F && (s[2] & 0xC0) == 0x80) ? 3 : 0;
    }
    if (b0 == 0xF0) {
        return (rem >= 4 && s[1] >= 0x90 && s[1] <= 0xBF && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) ? 4 : 0;
    }
    if (b0 >= 0xF1 && b0 <= 0xF3) {
        return (rem >= 4 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) ? 4 : 0;
    }
    if (b0 == 0xF4) {
        return (rem >= 4 && s[1] >= 0x80 && s[1] <= 0x8F && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) ? 4 : 0;
    }
    return 0;
}

bool brw_like_match(const uint8_t *pat, size_t pat_len, bool is_utf8, const uint8_t *s, size_t s_len)
{
    size_t pi = 0, si = 0;
    size_t star_p = SIZE_MAX, star_s = 0;
    while (si < s_len) {
        if (pi < pat_len && pat[pi] == '%') {
            star_p = ++pi;
            star_s = si;
        } else if (pi < pat_len && pat[pi] == '_') {
            size_t cl = is_utf8 ? utf8_cp_len(s + si, s_len - si) : 1;
            if (cl) {
                pi++;
                si += cl;
            } else if (star_p != SIZE_MAX) {
                pi = star_p;
                si = ++star_s;
            } else {
                return false;
            }
        } else if (pi < pat_len && pat[pi] == s[si]) {
            pi++;
            si++;
        } else if (star_p != SIZE_MAX) {
            pi = star_p;
            si = ++star_s;
        } else {
            return false;
        }
    }
    while (pi < pat_len && pat[pi] == '%') pi++;
    return pi == pat_len;
}

bool brw_like_plan_match(const brw_like_plan *plan, const uint8_t *s, size_t s_len)
{
    switch (plan->kind) {
    case BRW_LIKE_ALL:
        return true;
    case BRW_LIKE_EQ:
        return s_len == plan->lit_len && (s_len == 0 || memcmp(s, plan->lit, s_len) == 0);
    case BRW_LIKE_PREFIX:
        return s_len >= plan->lit_len && (plan->lit_len == 0 || memcmp(s, plan->lit, plan->lit_len) == 0);
    case BRW_LIKE_CONTAINS:
        return find_plain(s, s_len, plan->lit, plan->lit_len);
    case BRW_LIKE_DFA: {
        uint8_t st = plan->start;
        const uint8_t acc = plan->accept_state, dead = plan->dead_state;
        const uint8_t *bt = plan->byte_T;
        for (size_t i = 0; i < s_len; i++) {
            if (st == acc) return true;
            if (st == dead) return false;
            st = bt[(size_t)st * 256 + s[i]];
        }
        return ((plan->accept_mask >> st) & 1) != 0;
    }
    default:
        return brw_like_match(plan->pat, plan->pat_len, plan->is_utf8 != 0, s, s_len);
    }
}

typedef struct {
    const uint8_t *p;
    size_t len;
} like_seg;

static int compile_kmp_dfa(const like_seg *segs, size_t nseg, bool lead_pct, bool trail_pct,
                           brw_like_plan *out, brw_arena *a)
{
    size_t nstates = 0;
    for (size_t i = 0; i < nseg; i++) nstates += segs[i].len;
    /* One extra state for either absorbing accept_state (trail_pct) or final accept state (!trail_pct). */
    nstates += 1;
    /* Anchored prefix needs an absorbing dead_state (nseg >= 2 here). */
    if (!lead_pct) nstates += 1;

    if (nstates > BRW_LIKE_Q_MAX) {
        out->kind = BRW_LIKE_FALLBACK;
        return 0;
    }

    uint8_t *bt = brw_alloc_raw(a, nstates * 256);
    if (!bt) return -1;

    uint8_t dead_state = BRW_LIKE_NO_STATE;
    uint8_t accept_state = BRW_LIKE_NO_STATE;
    uint64_t accept_mask = 0;

    uint8_t base[BRW_LIKE_Q_MAX];
    size_t cur = 0;
    for (size_t i = 0; i < nseg; i++) {
        base[i] = (uint8_t)cur;
        cur += segs[i].len;
    }
    if (trail_pct) {
        accept_state = (uint8_t)cur++;
        accept_mask |= UINT64_C(1) << accept_state;
        memset(bt + (size_t)accept_state * 256, accept_state, 256);
    } else {
        uint8_t final_acc = (uint8_t)cur++;
        accept_mask |= UINT64_C(1) << final_acc;
    }
    if (!lead_pct) {
        dead_state = (uint8_t)cur++;
        memset(bt + (size_t)dead_state * 256, dead_state, 256);
    }

    for (size_t si = 0; si < nseg; si++) {
        const uint8_t *p = segs[si].p;
        const size_t L = segs[si].len;
        const uint8_t b = base[si];
        const bool is_last = (si + 1 == nseg);
        const uint8_t target_done = is_last
            ? (trail_pct ? accept_state : (uint8_t)(b + L))
            : base[si + 1];

        if (si == 0 && !lead_pct) {
            /* Anchored prefix: mismatch transitions to dead_state. */
            for (size_t j = 0; j < L; j++) {
                uint8_t *row = bt + (size_t)(b + j) * 256;
                memset(row, dead_state, 256);
                row[p[j]] = (j + 1 == L) ? target_done : (uint8_t)(b + j + 1);
            }
            continue;
        }

        /* Compute KMP failure links for floating segment p[0..L-1]. */
        uint8_t lps[BRW_LIKE_Q_MAX];
        lps[0] = 0;
        for (size_t j = 1; j < L; j++) {
            size_t k = lps[j - 1];
            while (k > 0 && p[k] != p[j]) k = lps[k - 1];
            if (p[k] == p[j]) k++;
            lps[j] = (uint8_t)k;
        }

        /* State b + 0 */
        uint8_t *row0 = bt + (size_t)b * 256;
        memset(row0, b, 256);
        row0[p[0]] = (L == 1) ? target_done : (uint8_t)(b + 1);

        /* States b + 1 .. b + L - 1 */
        for (size_t j = 1; j < L; j++) {
            uint8_t *row = bt + (size_t)(b + j) * 256;
            memcpy(row, bt + (size_t)(b + lps[j - 1]) * 256, 256);
            row[p[j]] = (j + 1 == L) ? target_done : (uint8_t)(b + j + 1);
        }

        /* Non-absorbing accepting state for final segment without trailing '%'. */
        if (is_last && !trail_pct) {
            uint8_t *acc_row = bt + (size_t)(b + L) * 256;
            memcpy(acc_row, bt + (size_t)(b + lps[L - 1]) * 256, 256);
        }
    }

    out->kind = BRW_LIKE_DFA;
    out->nstates = (uint8_t)nstates;
    out->start = 0;
    out->accept_state = accept_state;
    out->dead_state = dead_state;
    out->accept_mask = accept_mask;
    out->byte_T = bt;
    return 0;
}

typedef struct {
    uint8_t lo, hi;
    uint16_t to;
    int32_t next;
} nfa_edge;

typedef struct {
    uint8_t self_loop;
    int32_t head;
} nfa_state;

typedef struct {
    nfa_state *st;
    nfa_edge *ed;
    uint32_t nst, cap_st;
    uint32_t ned, cap_ed;
    brw_arena *a;
} nfa_builder;

static int nfa_add_state(nfa_builder *nb, uint32_t *idx)
{
    if (nb->nst == nb->cap_st) {
        uint32_t ncap = nb->cap_st ? nb->cap_st * 2 : 64;
        nfa_state *ns = brw_alloc_raw(nb->a, ncap * sizeof *ns);
        if (!ns) return -1;
        if (nb->nst) memcpy(ns, nb->st, nb->nst * sizeof *ns);
        nb->st = ns;
        nb->cap_st = ncap;
    }
    *idx = nb->nst++;
    nb->st[*idx] = (nfa_state){ 0, -1 };
    return 0;
}

static int nfa_add_edge(nfa_builder *nb, uint32_t from, uint8_t lo, uint8_t hi, uint32_t to)
{
    if (nb->ned == nb->cap_ed) {
        uint32_t ncap = nb->cap_ed ? nb->cap_ed * 2 : 128;
        nfa_edge *ne = brw_alloc_raw(nb->a, ncap * sizeof *ne);
        if (!ne) return -1;
        if (nb->ned) memcpy(ne, nb->ed, nb->ned * sizeof *ne);
        nb->ed = ne;
        nb->cap_ed = ncap;
    }
    int32_t idx = (int32_t)nb->ned++;
    nb->ed[idx] = (nfa_edge){ lo, hi, (uint16_t)to, nb->st[from].head };
    nb->st[from].head = idx;
    return 0;
}

static inline void bs_set(uint64_t *bs, uint32_t bit) { bs[bit >> 6] |= UINT64_C(1) << (bit & 63); }
static inline bool bs_get(const uint64_t *bs, uint32_t bit) { return (bs[bit >> 6] >> (bit & 63) & 1) != 0; }
static inline bool bs_empty(const uint64_t *bs, size_t nw)
{
    uint64_t acc = 0;
    for (size_t i = 0; i < nw; i++) acc |= bs[i];
    return acc == 0;
}
static inline bool bs_eq(const uint64_t *a, const uint64_t *b, size_t nw)
{
    return memcmp(a, b, nw * 8) == 0;
}

static int compile_wildcard_dfa(const uint8_t *pat, size_t len, bool is_utf8,
                                bool trail_pct, brw_like_plan *out, brw_arena *a)
{
    /* Each '_' advances minimum match length by 1, so >= BRW_LIKE_Q_MAX underscores always need > 64 states. */
    size_t n_under = 0;
    for (size_t i = 0; i < len; i++) {
        if (pat[i] == '_') n_under++;
    }
    if (n_under >= BRW_LIKE_Q_MAX) {
        out->kind = BRW_LIKE_FALLBACK;
        return 0;
    }

    brw_arena tmp = { NULL };
    nfa_builder nb = { .a = &tmp };
    uint32_t cur;
    if (nfa_add_state(&nb, &cur)) {
        brw_arena_free(&tmp);
        return -1;
    }

    bool prev_pct = false;
    for (size_t i = 0; i < len; i++) {
        uint8_t ch = pat[i];
        if (ch == '%') {
            if (!prev_pct) {
                nb.st[cur].self_loop = 1;
                prev_pct = true;
            }
            continue;
        }
        prev_pct = false;
        if (ch != '_') {
            uint32_t next;
            if (nfa_add_state(&nb, &next) || nfa_add_edge(&nb, cur, ch, ch, next)) {
                brw_arena_free(&tmp);
                return -1;
            }
            cur = next;
        } else if (!is_utf8) {
            uint32_t next;
            if (nfa_add_state(&nb, &next) || nfa_add_edge(&nb, cur, 0x00, 0xFF, next)) {
                brw_arena_free(&tmp);
                return -1;
            }
            cur = next;
        } else {
            /* Exact RFC 3629 UTF-8 code point trie from cur to next. */
            uint32_t t1, t2, t3, e0m, edm, f0m, f4m, next;
            if (nfa_add_state(&nb, &t1) || nfa_add_state(&nb, &t2) || nfa_add_state(&nb, &t3)
                || nfa_add_state(&nb, &e0m) || nfa_add_state(&nb, &edm)
                || nfa_add_state(&nb, &f0m) || nfa_add_state(&nb, &f4m)
                || nfa_add_state(&nb, &next)) {
                brw_arena_free(&tmp);
                return -1;
            }
            /* Add all outgoing edges from `cur` consecutively. */
            if (nfa_add_edge(&nb, cur, 0x00, 0x7F, next)
                || nfa_add_edge(&nb, cur, 0xC2, 0xDF, t1)
                || nfa_add_edge(&nb, cur, 0xE0, 0xE0, e0m)
                || nfa_add_edge(&nb, cur, 0xE1, 0xEC, t2)
                || nfa_add_edge(&nb, cur, 0xEE, 0xEF, t2)
                || nfa_add_edge(&nb, cur, 0xED, 0xED, edm)
                || nfa_add_edge(&nb, cur, 0xF0, 0xF0, f0m)
                || nfa_add_edge(&nb, cur, 0xF1, 0xF3, t3)
                || nfa_add_edge(&nb, cur, 0xF4, 0xF4, f4m)
                || nfa_add_edge(&nb, e0m, 0xA0, 0xBF, t1)
                || nfa_add_edge(&nb, edm, 0x80, 0x9F, t1)
                || nfa_add_edge(&nb, f0m, 0x90, 0xBF, t2)
                || nfa_add_edge(&nb, f4m, 0x80, 0x8F, t2)
                || nfa_add_edge(&nb, t3, 0x80, 0xBF, t2)
                || nfa_add_edge(&nb, t2, 0x80, 0xBF, t1)
                || nfa_add_edge(&nb, t1, 0x80, 0xBF, next)) {
                brw_arena_free(&tmp);
                return -1;
            }
            cur = next;
        }
    }

    const uint32_t nfa_acc = cur;
    const size_t nw = (nb.nst + 63) >> 6;
    if (nb.nst > UINT16_MAX) {
        brw_arena_free(&tmp);
        out->kind = BRW_LIKE_FALLBACK;
        return 0;
    }

    /* Subset construction capped at BRW_LIKE_Q_MAX states. */
    uint64_t *sets = brw_alloc(&tmp, (size_t)BRW_LIKE_Q_MAX * nw * 8);
    uint64_t *next_buf = brw_alloc(&tmp, 256 * nw * 8);
    uint64_t *self_bs = brw_alloc(&tmp, nw * 8);
    uint8_t *tmp_bt = brw_alloc_raw(&tmp, BRW_LIKE_Q_MAX * 256);
    if (!sets || !next_buf || !self_bs || !tmp_bt) {
        brw_arena_free(&tmp);
        return -1;
    }

    uint8_t dead_state = BRW_LIKE_NO_STATE;
    uint8_t accept_state = BRW_LIKE_NO_STATE;
    uint8_t nstates = 1;
    bs_set(sets, 0); /* start state is {0} */
    if (trail_pct && bs_get(sets, nfa_acc)) {
        accept_state = 0;
    }

    for (uint8_t s = 0; s < nstates; s++) {
        uint8_t *row = tmp_bt + (size_t)s * 256;
        if (s == dead_state || s == accept_state) {
            memset(row, s, 256);
            continue;
        }

        const uint64_t *cur_bs = sets + (size_t)s * nw;
        memset(self_bs, 0, nw * 8);
        for (size_t w = 0; w < nw; w++) {
            uint64_t bits = cur_bs[w];
            while (bits) {
                uint32_t u = (uint32_t)(w << 6) + (uint32_t)__builtin_ctzll(bits);
                if (nb.st[u].self_loop) bs_set(self_bs, u);
                bits &= bits - 1;
            }
        }
        for (unsigned b = 0; b < 256; b++) {
            memcpy(next_buf + (size_t)b * nw, self_bs, nw * 8);
        }

        for (size_t w = 0; w < nw; w++) {
            uint64_t bits = cur_bs[w];
            while (bits) {
                uint32_t u = (uint32_t)(w << 6) + (uint32_t)__builtin_ctzll(bits);
                for (int32_t ei = nb.st[u].head; ei >= 0; ei = nb.ed[ei].next) {
                    const nfa_edge *e = &nb.ed[ei];
                    for (unsigned b = e->lo; b <= e->hi; b++) {
                        bs_set(next_buf + (size_t)b * nw, e->to);
                    }
                }
                bits &= bits - 1;
            }
        }

        for (unsigned b = 0; b < 256; b++) {
            const uint64_t *nb_bs = next_buf + (size_t)b * nw;
            if (b > 0 && bs_eq(nb_bs, next_buf + (size_t)(b - 1) * nw, nw)) {
                row[b] = row[b - 1];
                continue;
            }
            if (bs_empty(nb_bs, nw)) {
                if (dead_state == BRW_LIKE_NO_STATE) {
                    if (nstates == BRW_LIKE_Q_MAX) goto fallback;
                    dead_state = nstates++;
                }
                row[b] = dead_state;
                continue;
            }
            if (trail_pct && bs_get(nb_bs, nfa_acc)) {
                if (accept_state == BRW_LIKE_NO_STATE) {
                    if (nstates == BRW_LIKE_Q_MAX) goto fallback;
                    accept_state = nstates++;
                }
                row[b] = accept_state;
                continue;
            }
            uint8_t found = BRW_LIKE_NO_STATE;
            for (uint8_t k = 0; k < nstates; k++) {
                if (k == dead_state || k == accept_state) continue;
                if (bs_eq(sets + (size_t)k * nw, nb_bs, nw)) {
                    found = k;
                    break;
                }
            }
            if (found == BRW_LIKE_NO_STATE) {
                if (nstates == BRW_LIKE_Q_MAX) goto fallback;
                found = nstates++;
                memcpy(sets + (size_t)found * nw, nb_bs, nw * 8);
            }
            row[b] = found;
        }
    }

    uint64_t accept_mask = 0;
    for (uint8_t s = 0; s < nstates; s++) {
        if (s == dead_state) continue;
        if (s == accept_state || bs_get(sets + (size_t)s * nw, nfa_acc)) {
            accept_mask |= UINT64_C(1) << s;
        }
    }

    uint8_t *bt = brw_alloc_raw(a, (size_t)nstates * 256);
    if (!bt) {
        brw_arena_free(&tmp);
        return -1;
    }
    memcpy(bt, tmp_bt, (size_t)nstates * 256);
    brw_arena_free(&tmp);

    out->kind = BRW_LIKE_DFA;
    out->nstates = nstates;
    out->start = 0;
    out->accept_state = accept_state;
    out->dead_state = dead_state;
    out->accept_mask = accept_mask;
    out->byte_T = bt;
    return 0;

fallback:
    brw_arena_free(&tmp);
    out->kind = BRW_LIKE_FALLBACK;
    return 0;
}

int brw_like_compile(const uint8_t *pat, size_t len, bool is_utf8, brw_like_plan *out, brw_arena *a)
{
    memset(out, 0, sizeof *out);
    out->is_utf8 = is_utf8 ? 1 : 0;
    out->accept_state = BRW_LIKE_NO_STATE;
    out->dead_state = BRW_LIKE_NO_STATE;
    out->pat_len = len;
    if (len > 0) {
        uint8_t *pcopy = brw_alloc_raw(a, len);
        if (!pcopy) return -1;
        memcpy(pcopy, pat, len);
        out->pat = pcopy;
    }

    bool has_pct = false, has_under = false;
    for (size_t i = 0; i < len; i++) {
        if (pat[i] == '%') has_pct = true;
        else if (pat[i] == '_') has_under = true;
    }

    bool lead_pct = len > 0 && pat[0] == '%';
    bool trail_pct = len > 0 && pat[len - 1] == '%';

    if (!has_under) {
        if (!has_pct) {
            out->kind = BRW_LIKE_EQ;
            out->lit = out->pat;
            out->lit_len = len;
            return 0;
        }
        /* Split on '%' into non-empty literal segments. */
        size_t nseg = 0;
        for (size_t i = 0; i < len;) {
            while (i < len && pat[i] == '%') i++;
            if (i >= len) break;
            nseg++;
            while (i < len && pat[i] != '%') i++;
        }
        if (nseg == 0) {
            out->kind = BRW_LIKE_ALL;
            return 0;
        }
        if (nseg == 1 && !(!lead_pct && !trail_pct) && !(lead_pct && !trail_pct)) {
            size_t s = 0;
            while (s < len && pat[s] == '%') s++;
            size_t e = s;
            while (e < len && pat[e] != '%') e++;
            out->lit = out->pat + s;
            out->lit_len = e - s;
            out->kind = (!lead_pct && trail_pct) ? BRW_LIKE_PREFIX : BRW_LIKE_CONTAINS;
            return 0;
        }

        like_seg stack_segs[64];
        like_seg *segs = stack_segs;
        if (nseg > 64) {
            /* More than 64 non-empty segments always require > 64 DFA states. */
            out->kind = BRW_LIKE_FALLBACK;
            return 0;
        }
        size_t idx = 0;
        for (size_t i = 0; i < len;) {
            while (i < len && pat[i] == '%') i++;
            if (i >= len) break;
            size_t s = i;
            while (i < len && pat[i] != '%') i++;
            segs[idx++] = (like_seg){ out->pat + s, i - s };
        }
        return compile_kmp_dfa(segs, nseg, lead_pct, trail_pct, out, a);
    }

    return compile_wildcard_dfa(out->pat, len, is_utf8, trail_pct, out, a);
}

void brw_fsst_dfa_build(const brw_like_plan *plan, const brw_fsst *t, brw_fsst_dfa *out)
{
    out->byte_T = plan->byte_T;
    out->nstates = plan->nstates;
    out->start = plan->start;
    out->accept_state = plan->accept_state;
    out->dead_state = plan->dead_state;
    out->accept_mask = plan->accept_mask;

    const uint8_t *bt = plan->byte_T;
    for (unsigned s = 0; s < plan->nstates; s++) {
        for (unsigned c = 0; c < 255; c++) {
            unsigned k = t->len[c];
            if (k == 0) {
                out->T[s][c] = (uint8_t)s;
                continue;
            }
            uint8_t cur = (uint8_t)s;
            uint64_t sym = t->sym[c];
            for (unsigned j = 0; j < k; j++) {
                cur = bt[(size_t)cur * 256 + (uint8_t)(sym >> (8 * j))];
            }
            out->T[s][c] = cur;
        }
        out->T[s][FSST_ESC] = (uint8_t)s;
    }
}

bool brw_fsst_dfa_match_one(const brw_fsst_dfa *dfa, const uint8_t *p, const uint8_t *stop)
{
    uint8_t s = dfa->start;
    const uint8_t acc = dfa->accept_state, dead = dfa->dead_state;
    while (p < stop) {
        if (s == acc) return true;
        if (s == dead) return false;
        uint8_t c = *p++;
        if (__builtin_expect(c != FSST_ESC, 1)) {
            s = dfa->T[s][c];
        } else {
            if (p >= stop) break; /* lone trailing 0xFF stands for nothing */
            s = dfa->byte_T[(size_t)s * 256 + *p++];
        }
    }
    return ((dfa->accept_mask >> s) & 1) != 0;
}

void brw_fsst_dfa_mask_block(const brw_fsst_dfa *dfa, const uint8_t *data, const uint64_t *off,
                             size_t rows, const uint64_t *sel, uint64_t *words)
{
    size_t nw = brw_words(rows);
    memset(words, 0, nw * 8);
    if (rows == 0) return;

    if (!sel) {
        for (size_t i = 0; i < rows; i++) {
            if (brw_fsst_dfa_match_one(dfa, data + off[i], data + off[i + 1])) {
                words[i >> 6] |= UINT64_C(1) << (i & 63);
            }
        }
        return;
    }
    for (size_t w = 0; w < nw; w++) {
        uint64_t left = sel[w];
        while (left) {
            unsigned bit = (unsigned)__builtin_ctzll(left);
            size_t i = (w << 6) + bit;
            if (i >= rows) break;
            if (brw_fsst_dfa_match_one(dfa, data + off[i], data + off[i + 1])) {
                words[w] |= UINT64_C(1) << bit;
            }
            left &= left - 1;
        }
    }
}

void brw_fsst_dfa_mask_sparse(const brw_fsst_dfa *dfa, const uint8_t *data, const uint64_t *off,
                              size_t rows, const uint64_t *sel, uint64_t *words)
{
    brw_fsst_dfa_mask_block(dfa, data, off, rows, sel, words);
}
