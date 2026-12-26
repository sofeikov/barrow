/* Text in zstd frames: compressing it, and decompressing a frame when it is needed. */
#include "frames.h"
#include "zstd/zstd.h"

#include <pthread.h>

/* Text may be so many times larger than the frames, and this much more. A small file cannot ask for
 * more memory than that. */
#define TEXT_MOST 256
#define TEXT_FREE ((uint64_t)1 << 20)

/* ---- contexts for decompression ---- */

/* One for each thread, freed when it ends. Where the process has no key left for that, each use
 * makes its own. */
static pthread_once_t once = PTHREAD_ONCE_INIT;
static pthread_key_t key;
static bool have_key;

/* Whoever decompresses a frame of a chunk has one of these, picked by its address. A child that is
 * forked meanwhile has no thread that would give it back. */
#define LOCKS 16
static pthread_mutex_t lock[LOCKS] = { [0 ... LOCKS - 1] = PTHREAD_MUTEX_INITIALIZER };

static void free_context(void *d) { ZSTD_freeDCtx(d); }
static void make_key(void) { have_key = pthread_key_create(&key, free_context) == 0; }

/* When a fork comes while a thread is inside of pthread_once, macOS kills the child at its next call of
 * it. So the key is there before any fork. */
static void before_fork(void) { pthread_once(&once, make_key); }
static void after_fork(void) { for (int i = 0; i < LOCKS; i++) lock[i] = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER; }
__attribute__((constructor)) static void at_load(void) { pthread_atfork(before_fork, NULL, after_fork); }

static ZSTD_DCtx *get_context(void)
{
    pthread_once(&once, make_key);
    ZSTD_DCtx *d = have_key ? pthread_getspecific(key) : NULL;
    if (d) return d;
    if (!(d = ZSTD_createDCtx())) brw_fail("out of memory for decompression");
    else if (have_key) pthread_setspecific(key, d);        /* put_context sees whether it worked */
    return d;
}

static void put_context(ZSTD_DCtx *d) { if (!have_key || pthread_getspecific(key) != d) ZSTD_freeDCtx(d); }

/* ---- reading ---- */

int brw_frames_open(brw_in *in, size_t strings, brw_arena *a, brw_frames **out)
{
    uint64_t n;
    brw_narrow last, end;
    const uint8_t *p = brw_take_bytes(in, 8);
    if (!p) return -1;
    memcpy(&n, p, 8);
    if (n < 1 || n > strings) return brw_fail("corrupt node: %llu frames for %zu strings", (unsigned long long)n, strings);
    if (brw_get_narrow(in, n, &last) || brw_get_narrow(in, n, &end)) return -1;
    /* Numbers that rise take some bytes each. So once this is known, the memory below is in proportion
     * to the file. */
    int64_t row = 0, at = 0;
    for (size_t i = 0; i < n; i++) {
        int64_t r = brw_narrow_at(&last, i), e = brw_narrow_at(&end, i);
        if (r <= row || e <= at) return brw_fail("corrupt node: frames out of order");
        row = r;
        at = e;
    }
    if (row != (int64_t)strings) return brw_fail("corrupt node: frames for %lld of %zu strings", (long long)row, strings);
    if (!(p = brw_take_bytes(in, (size_t)at))) return -1;
    size_t blocks = brw_blocks(strings), b = 0;
    brw_frames *fr = brw_alloc(a, sizeof *fr + n * sizeof *fr->f);
    uint32_t *of = brw_alloc_raw(a, blocks * sizeof *of);
    if (!fr || !of) return -1;
    row = at = 0;
    for (size_t i = 0; i < n; i++) {
        brw_frame *f = &fr->f[i];
        f->row = (uint32_t)row;
        f->end = (uint32_t)(row = brw_narrow_at(&last, i));
        f->packed = p + at;
        f->size = (size_t)(brw_narrow_at(&end, i) - at);
        at += (int64_t)f->size;
        for (; b < blocks && b * BRW_BLOCK < f->end; b++) of[b] = (uint32_t)i;
    }
    fr->n = (uint32_t)n;
    fr->of = of;
    *out = fr;
    return 0;
}

int brw_frames_place(brw_frames *fr, const brw_node *offsets, brw_arena *a)
{
    uint32_t *row = brw_alloc_raw(a, (fr->n + 1) * sizeof *row);
    uint64_t *at = brw_alloc_raw(a, (fr->n + 1) * sizeof *at), packed = 0;
    if (!row || !at) return -1;
    for (size_t i = 0; i < fr->n; i++) {
        row[i] = fr->f[i].row;
        packed += fr->f[i].size;
    }
    row[fr->n] = offsets->n - 1;
    brw_num_gather(offsets, row, fr->n + 1, at);
    if (at[0] != 0) return brw_fail("corrupt node: offsets that do not start at 0");
    for (size_t i = 0; i < fr->n; i++) {
        brw_frame *f = &fr->f[i];
        if (at[i + 1] < at[i] || ZSTD_getFrameContentSize(f->packed, f->size) != at[i + 1] - at[i])
            return brw_fail("corrupt node: a frame that does not fit its strings");
        f->from = at[i];
        f->to = at[i + 1];
    }
    if (at[fr->n] > TEXT_FREE + TEXT_MOST * packed)
        return brw_fail("corrupt node: %llu bytes of text in %llu", (unsigned long long)at[fr->n], (unsigned long long)packed);
    return 0;
}

int brw_frames_reserve(brw_frames *fr, brw_arena *a)
{
    fr->text = brw_alloc_raw(a, fr->f[fr->n - 1].to + (size_t)fr->n * FRAME_GAP);
    return fr->text ? 0 : -1;
}

/* False, with zeros in `to`, when the frame does not hold what it should. */
static bool unpack(ZSTD_DCtx *d, const brw_frame *f, uint8_t *to)
{
    size_t len = f->to - f->from;
    if (ZSTD_decompressDCtx(d, to, len, f->packed, f->size) == len) return true;      /* error codes are larger */
    memset(to, 0, len);
    return false;
}

const uint8_t *brw_frames_text(brw_frames *fr, size_t i)
{
    brw_frame *f = &fr->f[i];
    uint8_t *text = fr->text + i * FRAME_GAP;
    if (atomic_load_explicit(&f->done, memory_order_acquire)) return text;
    ZSTD_DCtx *d = get_context();
    if (!d) return NULL;
    pthread_mutex_t *mine = &lock[(uintptr_t)f / sizeof *f % LOCKS];
    pthread_mutex_lock(mine);
    if (!atomic_load_explicit(&f->done, memory_order_relaxed)) {
        if (!unpack(d, f, text + f->from)) atomic_store_explicit(&fr->damaged, true, memory_order_relaxed);
        memset(text + f->to, 0, FRAME_GAP);
        atomic_store_explicit(&f->done, true, memory_order_release);
    }
    pthread_mutex_unlock(mine);
    put_context(d);
    return text;
}

typedef struct {
    brw_frames *fr;
    const uint32_t *which;
    uint8_t *out;
    atomic_bool failed;
} frames_job;

static void ahead_task(void *ctx, size_t i, int worker)
{
    const frames_job *j = ctx;
    brw_frames_text(j->fr, j->which[i]);        /* without memory, whoever reads the frame finds out */
}

void brw_frames_ahead(brw_frames *fr, const uint32_t *which, size_t n)
{
    frames_job j = { .fr = fr, .which = which };
    if (n > 1) brw_share(n, ahead_task, &j);
}

static void unpack_task(void *ctx, size_t i, int worker)
{
    frames_job *j = ctx;
    const brw_frame *f = &j->fr->f[i];
    if (atomic_load_explicit(&f->done, memory_order_acquire)) {
        memcpy(j->out + f->from, j->fr->text + i * FRAME_GAP + f->from, f->to - f->from);
        return;
    }
    ZSTD_DCtx *d = get_context();
    if (!d) { atomic_store_explicit(&j->failed, true, memory_order_relaxed); return; }
    if (!unpack(d, f, j->out + f->from)) atomic_store_explicit(&j->fr->damaged, true, memory_order_relaxed);
    put_context(d);
}

int brw_frames_unpack(brw_frames *fr, uint8_t *out)
{
    frames_job j = { .fr = fr, .out = out };
    brw_share(fr->n, unpack_task, &j);
    return atomic_load(&j.failed) ? brw_fail("out of memory for decompression") : brw_frames_check(fr);
}

int brw_frames_check(const brw_frames *fr)
{
    return atomic_load_explicit(&fr->damaged, memory_order_relaxed) ? brw_fail("corrupt node: a frame of text that does not decompress") : 0;
}

/* ---- writing ---- */

/* Where the frame ends that starts with string `from`. It has more than `least` bytes, when there are
 * so many left. It ends with a block, so that a block mostly is in one frame. When that would be more
 * than twice as much, it ends with any string. A short rest joins it. */
static size_t frame_end(const uint64_t *off, size_t n, size_t from, size_t least)
{
    size_t end = from;
    do end = brw_min((end / BRW_BLOCK + 1) * BRW_BLOCK, n);
    while (end < n && off[end] - off[from] <= least);
    if (off[end] - off[from] > 2 * least) for (end = from + 1; off[end] - off[from] <= least;) end++;
    return off[n] - off[end] < least / 2 ? n : end;
}

int brw_frames_put(const uint8_t *text, const uint64_t *off, size_t n, size_t least, int level, brw_buf *out, brw_arena *a)
{
    size_t most = off[n] / least + 1, cap = ZSTD_compressBound(off[n]) + 64 * most, len = 0;
    int64_t *last = brw_alloc_raw(a, most * 8), *end = brw_alloc_raw(a, most * 8);
    uint8_t *packed = brw_alloc_raw(a, cap);
    if (!last || !end || !packed) return -1;
    ZSTD_CCtx *c = ZSTD_createCCtx();
    if (!c) return brw_fail("out of memory for compression");
    uint64_t count = 0;
    for (size_t i = 0, to; i < n; i = to) {
        to = frame_end(off, n, i, least);
        size_t got = ZSTD_compressCCtx(c, packed + len, cap - len, text + off[i], off[to] - off[i], level);
        if (ZSTD_isError(got)) {
            ZSTD_freeCCtx(c);
            return brw_fail("zstd: %s", ZSTD_getErrorName(got));
        }
        len += got;
        last[count] = (int64_t)to;
        end[count++] = (int64_t)len;
    }
    ZSTD_freeCCtx(c);
    if (off[n] > TEXT_FREE + TEXT_MOST * len) return 0;
    brw_buf_put(out, &count, 8);
    brw_put_narrow(out, last, count);
    brw_put_narrow(out, end, count);
    brw_buf_put(out, packed, len);
    brw_buf_pad8(out);
    return out->oom ? -1 : 1;
}

/* The sample: so many pieces of so many bytes, a little more than 256 KB in all, from where on
 * zstd has the settings that a frame gets as well. */
#define PIECES 4
#define PIECE 70000
#define SAMPLE_LEVEL 3

double brw_frames_ratio(const brw_sv *v, size_t n, size_t bytes, brw_arena *a)
{
    size_t most = brw_min(bytes, PIECES * PIECE), piece = bytes <= PIECES * PIECE ? bytes : PIECE, len = 0;
    size_t cap = ZSTD_compressBound(most);
    uint8_t *text = brw_alloc_raw(a, most), *packed = brw_alloc_raw(a, cap);
    if (!text || !packed) return -1;
    for (size_t k = 0, i = 0; k < PIECES; k++) {
        i = brw_max(i, k * n / PIECES);
        for (size_t end = brw_min(len + piece, most); i < n && len < end; i++) {
            size_t part = brw_min(v[i].len, end - len);
            memcpy(text + len, brw_sv_data(&v[i]), part);
            len += part;
        }
    }
    ZSTD_CCtx *c = ZSTD_createCCtx();
    size_t got = c ? ZSTD_compressCCtx(c, packed, cap, text, len, SAMPLE_LEVEL) : 0;
    ZSTD_freeCCtx(c);
    if (!c || ZSTD_isError(got)) return brw_fail("zstd: %s", c ? ZSTD_getErrorName(got) : "out of memory");
    return len ? (double)got / (double)len : 1;
}
