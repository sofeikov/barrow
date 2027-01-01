/* Errors, buffers, arenas, narrow arrays, the checksum and the thread pool. */
#include "internal.h"
#include "kernels/_lut4.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

/* ---- errors ---- */

static _Thread_local char last_error[1024];

const char *brw_last_error(void) { return last_error; }

/* The second or a later byte of a UTF-8 character. */
static bool inside_char(char c) { return (c & 0xC0) == 0x80; }

void brw_copy_text(char *out, size_t cap, const char *text)
{
    size_t n = strlen(text);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && inside_char(text[n])) n--;
    }
    memmove(out, text, n);
    out[n] = 0;
}

void brw_copy_path(char out[BRW_PATH_SHOWN], const char *path)
{
    size_t len = strlen(path), most = BRW_PATH_SHOWN - 4;
    bool cut = len > most;
    if (cut) path += len - most;
    while (cut && inside_char(*path)) path++;
    snprintf(out, BRW_PATH_SHOWN, "%s%s", cut ? "..." : "", path);
}

/* Take out what is not a whole UTF-8 character: a format such as %.80s may have cut one. */
static void whole_chars(char *s)
{
    char *out = s;
    while (*s) {
        uint8_t c = (uint8_t)*s;
        int want = c < 0x80 ? 1 : c < 0xC0 || c >= 0xF8 ? 0 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4, have = 1;
        while (have < want && inside_char(s[have])) have++;
        for (int i = 0; have == want && i < want; i++) out[i] = s[i];
        if (have == want) out += want;
        s += have;
    }
    *out = 0;
}

int brw_fail(const char *fmt, ...)
{
    char all[sizeof last_error + 8];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(all, sizeof all, fmt, ap);
    va_end(ap);
    whole_chars(all);
    brw_copy_text(last_error, sizeof last_error, all);
    return -1;
}

/* ---- buffer ---- */

uint8_t *brw_buf_grow(brw_buf *b, size_t n)
{
    if (b->oom) return NULL;
    if (n > b->cap - b->len) {
        size_t cap = brw_max(brw_max(b->cap * 2, b->len + n), 4096);
        uint8_t *p = realloc(b->p, cap);
        if (!p) {
            b->oom = 1;
            brw_fail("out of memory for %zu bytes", cap);
            return NULL;
        }
        b->p = p;
        b->cap = cap;
    }
    uint8_t *at = b->p + b->len;
    b->len += n;
    return at;
}

void brw_buf_put(brw_buf *b, const void *src, size_t n)
{
    if (n == 0) return;
    uint8_t *at = brw_buf_grow(b, n);
    if (at) memcpy(at, src, n);
}

void brw_buf_pad8(brw_buf *b)
{
    static const uint8_t zero[8];
    brw_buf_put(b, zero, brw_align8(b->len) - b->len);
}

void brw_buf_free(brw_buf *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* ---- arena ---- */

struct brw_arena_block {
    brw_arena_block *next;
    size_t used, cap;
};
#define ARENA_HEAD 64          /* the block's own fields, padded so that the memory after it is aligned */
#define ARENA_BLOCK 65536      /* the size that blocks grow to */
#define ARENA_FIRST 1024       /* A table of many small files has very many small chunks, and each has an arena */
#ifndef __has_feature
#define __has_feature(x) 0
#endif
#if defined(__SANITIZE_ADDRESS__) || __has_feature(address_sanitizer)
#define ARENA_SEPARATE true    /* each piece is a block of its own, so that the sanitizer sees who leaves it */
#else
#define ARENA_SEPARATE false
#endif

void *brw_alloc_raw(brw_arena *a, size_t bytes)
{
    if (bytes > SIZE_MAX / 2) {
        brw_fail("out of memory for %zu bytes", bytes);
        return NULL;
    }
    size_t need = (bytes + 63) & ~(size_t)63;
    brw_arena_block *b = a->head;
    if (!b || b->cap - b->used < need || ARENA_SEPARATE) {
        size_t cap = brw_min(brw_max(b ? 2 * b->cap : ARENA_FIRST, 2 * need), ARENA_BLOCK);
        if (need > ARENA_BLOCK / 4 || ARENA_SEPARATE) cap = need;
        void *mem;
        if (posix_memalign(&mem, 64, ARENA_HEAD + cap) != 0) {
            brw_fail("out of memory for %zu bytes", cap);
            return NULL;
        }
        brw_arena_block *fresh = mem;
        fresh->used = 0;
        fresh->cap = cap;
        if (b && cap == need) {      /* a large block goes behind the current one, which keeps its space */
            fresh->next = b->next;
            b->next = fresh;
        } else {
            fresh->next = b;
            a->head = fresh;
        }
        b = fresh;
    }
    void *p = (uint8_t *)b + ARENA_HEAD + b->used;
    b->used += need;
    return p;
}

void *brw_alloc(brw_arena *a, size_t bytes)
{
    void *p = brw_alloc_raw(a, bytes);
    if (p) memset(p, 0, bytes);
    return p;
}

void brw_arena_free(brw_arena *a)
{
    for (brw_arena_block *b = a->head; b;) {
        brw_arena_block *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
}

/* ---- reading ---- */

const uint8_t *brw_take_bytes(brw_in *in, size_t n)
{
    size_t left = (size_t)(in->end - in->p);
    if (n > left || brw_align8(n) > left) {
        brw_fail("corrupt node: %zu bytes wanted, %zu left", n, left);
        return NULL;
    }
    const uint8_t *p = in->p;
    in->p += brw_align8(n);
    return p;
}

/* ---- narrow arrays ---- */

static unsigned narrow_width(const int64_t *v, size_t n, int64_t *base)
{
    int64_t mn = n ? v[0] : 0, mx = mn;
    for (size_t i = 1; i < n; i++) {
        mn = v[i] < mn ? v[i] : mn;
        mx = v[i] > mx ? v[i] : mx;
    }
    uint64_t span = (uint64_t)mx - (uint64_t)mn;
    unsigned w = span == 0 ? 0 : span <= UINT8_MAX ? 1 : span <= UINT16_MAX ? 2 : span <= UINT32_MAX ? 4 : 8;
    *base = w == 8 ? 0 : mn;     /* at 8 bytes the values are stored as they are */
    return w;
}

size_t brw_narrow_bytes(const int64_t *v, size_t n)
{
    int64_t base;
    return 16 + brw_align8(n * narrow_width(v, n, &base));
}

void brw_put_narrow(brw_buf *out, const int64_t *v, size_t n)
{
    int64_t base;
    uint64_t w = narrow_width(v, n, &base);
    brw_buf_put(out, &base, 8);
    brw_buf_put(out, &w, 8);
    uint8_t *to = brw_buf_grow(out, brw_align8(n * w));
    if (!to || w == 0) return;
    if (n * w % 8) memset(to + (n * w & ~(size_t)7), 0, 8);
    uint64_t b = (uint64_t)base;
    switch (w) {
    case 1: for (size_t i = 0; i < n; i++) to[i] = (uint8_t)((uint64_t)v[i] - b); break;
    case 2: for (size_t i = 0; i < n; i++) { uint16_t t = (uint16_t)((uint64_t)v[i] - b); memcpy(to + 2 * i, &t, 2); } break;
    case 4: for (size_t i = 0; i < n; i++) { uint32_t t = (uint32_t)((uint64_t)v[i] - b); memcpy(to + 4 * i, &t, 4); } break;
    default: memcpy(to, v, n * 8); break;
    }
}

int brw_get_narrow(brw_in *in, size_t n, brw_narrow *out)
{
    const uint8_t *head = brw_take_bytes(in, 16);
    if (!head) return -1;
    uint64_t w;
    memcpy(&out->base, head, 8);
    memcpy(&w, head + 8, 8);
    if (w > 8 || (w & (w - 1))) return brw_fail("corrupt node: a narrow array of %llu bytes", (unsigned long long)w);
    out->width = (uint32_t)w;
    out->data = brw_take_bytes(in, n * w);
    return out->data ? 0 : -1;
}

void brw_narrow_copy(const brw_narrow *v, size_t from, size_t count, int64_t *restrict out)
{
    const uint8_t *restrict s = v->data + from * v->width;
    uint64_t b = (uint64_t)v->base;
    switch (v->width) {
    case 1: for (size_t i = 0; i < count; i++) out[i] = (int64_t)(b + s[i]); break;
    case 2: for (size_t i = 0; i < count; i++) { uint16_t t; memcpy(&t, s + 2 * i, 2); out[i] = (int64_t)(b + t); } break;
    case 4: for (size_t i = 0; i < count; i++) { uint32_t t; memcpy(&t, s + 4 * i, 4); out[i] = (int64_t)(b + t); } break;
    case 8:
        memcpy(out, s, count * 8);
        if (b) for (size_t i = 0; i < count; i++) out[i] = (int64_t)((uint64_t)out[i] + b);
        break;
    default: for (size_t i = 0; i < count; i++) out[i] = v->base; break;
    }
}

int64_t *brw_get_narrow_i64(brw_in *in, size_t n, brw_arena *a)
{
    brw_narrow v;
    if (brw_get_narrow(in, n, &v)) return NULL;
    int64_t *out = brw_alloc_raw(a, n * 8);
    if (out) brw_narrow_copy(&v, 0, n, out);
    return out;
}

const double brw_pow10[BRW_MAX_SCALE + 1] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19,
    1e20, 1e21, 1e22, 1e23, 1e24, 1e25, 1e26, 1e27, 1e28, 1e29, 1e30, 1e31, 1e32, 1e33, 1e34, 1e35, 1e36, 1e37, 1e38,
};

/* ---- XXH64 (https://github.com/Cyan4973/xxHash, the published algorithm) ---- */

#define P1 UINT64_C(0x9E3779B185EBCA87)
#define P2 UINT64_C(0xC2B2AE3D27D4EB4F)
#define P3 UINT64_C(0x165667B19E3779F9)
#define P4 UINT64_C(0x85EBCA77C2B2AE63)
#define P5 UINT64_C(0x27D4EB2F165667C5)

static inline uint64_t rotl(uint64_t x, unsigned r) { return x << r | x >> (64 - r); }
static inline uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t xround(uint64_t acc, uint64_t in)
{
    uint64_t x = in * P2;
    __asm__("" : "+r"(x));     /* as one instruction with the sum below, it can use only one of the two multipliers of an M1: 14 GB/s, not 17 */
    return rotl(acc + x, 31) * P1;
}
static inline uint64_t xmerge(uint64_t h, uint64_t v) { return (h ^ xround(0, v)) * P1 + P4; }

uint64_t brw_xxh64(const void *data, size_t len, uint64_t seed)
{
    const uint8_t *p = data, *end = p + len;
    uint64_t h;
    if (len >= 32) {
        uint64_t a = seed + P1 + P2, b = seed + P2, c = seed, d = seed - P1;
        for (; end - p >= 32; p += 32) {
            a = xround(a, get64(p));
            b = xround(b, get64(p + 8));
            c = xround(c, get64(p + 16));
            d = xround(d, get64(p + 24));
        }
        h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18);
        h = xmerge(xmerge(xmerge(xmerge(h, a), b), c), d);
    } else {
        h = seed + P5;
    }
    h += len;
    for (; end - p >= 8; p += 8) h = rotl(h ^ xround(0, get64(p)), 27) * P1 + P4;
    if (end - p >= 4) { h = rotl(h ^ get32(p) * P1, 23) * P2 + P3; p += 4; }
    for (; p < end; p++) h = rotl(h ^ *p * P5, 11) * P1;
    h = (h ^ h >> 33) * P2;
    h = (h ^ h >> 29) * P3;
    return h ^ h >> 32;
}

/* ---- strings ---- */

int brw_sv_cmp(const brw_sv *a, const brw_sv *b)
{
    int c = memcmp(a->prefix, b->prefix, 4);   /* zeros after a short string sort it first */
    if (c) return c;
    size_t n = a->len < b->len ? a->len : b->len;
    c = n ? memcmp(brw_sv_data(a), brw_sv_data(b), n) : 0;
    return c ? c : (a->len > b->len) - (a->len < b->len);
}

uint64_t brw_sv_hash(const brw_sv *v)
{
    if (v->len > 12) return brw_xxh64(v->ptr, v->len, 0);
    uint64_t w[2];
    memcpy(w, v, 16);
    return brw_mix(w[0] ^ brw_mix(w[1] + P3));
}

/* ---- bits ---- */

void brw_set_bits(uint64_t *words, size_t from, size_t to)
{
    if (from >= to) return;
    size_t a = from / 64, b = (to - 1) / 64;
    uint64_t first = ~UINT64_C(0) << (from % 64), last = ~UINT64_C(0) >> (63 - (to - 1) % 64);
    if (a == b) { words[a] |= first & last; return; }
    words[a] |= first;
    for (size_t i = a + 1; i < b; i++) words[i] = ~UINT64_C(0);
    words[b] |= last;
}

/* ---- thread pool ---- */

#define MAX_THREADS 64

int brw_cores(void)
{
    static atomic_int cached;
    int n = atomic_load(&cached);
    if (n) return n;
#if defined(__APPLE__)
    size_t size = sizeof n;
    if (sysctlbyname("hw.perflevel0.physicalcpu", &n, &size, NULL, 0) != 0) n = 0;
#endif
    if (n < 1) n = (int)sysconf(_SC_NPROCESSORS_ONLN);
    n = n < 1 ? 1 : n > MAX_THREADS ? MAX_THREADS : n;
    atomic_store(&cached, n);
    return n;
}

int brw_workers(int nthreads)
{
    return nthreads <= 0 ? brw_cores() : nthreads > MAX_THREADS ? MAX_THREADS : nthreads;
}

/* A call of brw_parallel, or of brw_share in one of its tasks. */
typedef struct job job;
struct job {
    void (*fn)(void *, size_t, int);
    void *ctx;
    size_t ntasks;
    size_t cost;            /* a thread may join while more than so many tasks are left for each that works already */
    atomic_size_t next;
    int workers;            /* most threads that may join, the caller included */
    int joined, running;    /* under the pool's lock, as `numbers` */
    job *root;              /* the call of brw_parallel that this belongs to: itself, or the one it was made in */
    int most;               /* of a root: threads that it and the jobs in it may use */
    uint64_t numbers;       /* of a root: a bit for each number of a worker that no thread has now */
    job *link;
};

static struct {
    pthread_mutex_t lock;
    pthread_cond_t work, done;
    job *jobs;              /* those that threads may still join */
    int threads;
} pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, 0 };

/* What this thread does. */
typedef struct {
    job *root;              /* of the task it runs, or NULL */
    int worker;             /* its number there */
    int allowed;            /* in a call of brw_parallel that needed no job: how many threads that call may use */
} place;
static _Thread_local place self;

/* A forked child has none of the threads, and the lock may belong to one of them. The library asks for
 * this when it is loaded, here and in other files: a fork does not see handlers that come while it runs. */
static void after_fork(void)
{
    pool.lock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
    pool.work = pool.done = (pthread_cond_t)PTHREAD_COND_INITIALIZER;
    pool.jobs = NULL;
    pool.threads = 0;
}
__attribute__((constructor)) static void at_load(void)
{
    pthread_atfork(NULL, NULL, after_fork);
    /* On x86, the kernels find out at their first call what the CPU has, and note it without a lock. Threads
     * would note the same, but it is a race. So each file of them has a first call here. */
    const uint8_t zero = 0;
    uint64_t word;
    bm_pack(&zero, &word, 1);
    dict_cmp_bitmask_u8(&zero, &zero, 1, &word, 1);
    bp256_have_simd();
    lut4_have_simd();
}

static void work_on(job *j)
{
    job *was = self.root;
    self.root = j->root;
    for (size_t t; (t = atomic_fetch_add_explicit(&j->next, 1, memory_order_relaxed)) < j->ntasks;) j->fn(j->ctx, t, self.worker);
    self.root = was;
}

/* The rest is called with the lock. */

/* A job that one more thread may join: any, or only those made in `root`. Whole tasks go first, because
 * help with the parts of one costs extra work. */
static job *open_job(const job *root)
{
    job *part = NULL;
    for (job *j = pool.jobs; j; j = j->link) {
        size_t next = atomic_load_explicit(&j->next, memory_order_relaxed);
        if ((root && j->root != root) || j->joined >= j->workers || !j->root->numbers || next + j->cost * (size_t)j->joined >= j->ntasks) continue;
        if (j->root == j) return j;
        if (!part) part = j;
    }
    return part;
}

static void join(job *j)
{
    job *root = j->root;
    self.worker = __builtin_ctzll(root->numbers);      /* the lowest: few workers are made */
    root->numbers &= root->numbers - 1;
    j->joined++;
    j->running++;
    pthread_mutex_unlock(&pool.lock);
    work_on(j);
    pthread_mutex_lock(&pool.lock);
    root->numbers |= UINT64_C(1) << self.worker;
    if (--j->running == 0) pthread_cond_broadcast(&pool.done);
}

static void *pool_main(void *unused)
{
    (void)unused;
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
    pthread_mutex_lock(&pool.lock);
    for (;;) {
        job *j = open_job(NULL);
        if (j) join(j);
        else pthread_cond_wait(&pool.work, &pool.lock);
    }
    return NULL;
}

#define STACK ((size_t)4 << 20)        /* On macOS it would be 512 KB. Conditions in conditions, as deep as is allowed, need more. What is not used takes no memory */

/* Let others join, work, and wait until all tasks are done. */
static void run_job(job *j)
{
    job *root = j->root;
    pthread_mutex_lock(&pool.lock);
    /* A thread that wakes up and finds nothing costs about as much as a small task. So there are no more
     * than can join, and no more are woken. */
    pthread_attr_t attr;
    bool set = pthread_attr_init(&attr) == 0;
    if (set) pthread_attr_setstacksize(&attr, STACK);
    while (pool.threads < (j == root ? j->workers : root->most) - 1) {
        pthread_t t;
        if (pthread_create(&t, set ? &attr : NULL, pool_main, NULL) != 0) break;
        pthread_detach(t);
        pool.threads++;
    }
    if (set) pthread_attr_destroy(&attr);
    j->link = pool.jobs;
    pool.jobs = j;
    int help = __builtin_popcountll(root->numbers);
    if (help > j->workers - 1) help = j->workers - 1;
    if (help >= pool.threads) pthread_cond_broadcast(&pool.work);
    else for (int i = 0; i < help; i++) pthread_cond_signal(&pool.work);
    if (help > 0 && j != root) pthread_cond_broadcast(&pool.done);      /* the caller of the root may wait there */
    pthread_mutex_unlock(&pool.lock);

    work_on(j);

    pthread_mutex_lock(&pool.lock);
    for (job **at = &pool.jobs; *at; at = &(*at)->link) {
        if (*at == j) { *at = j->link; break; }
    }
    /* To help with parts, join takes a number again. In a task of another call this thread still needs its own. */
    if (root == j && !self.allowed) j->numbers |= 1;
    while (j->running > 0) {
        job *in = root == j ? open_job(j) : NULL;
        if (in) join(in);
        else pthread_cond_wait(&pool.done, &pool.lock);
    }
    pthread_mutex_unlock(&pool.lock);
}

/* How many threads can get to work on a job, the caller included. */
static size_t can_join(int most, size_t ntasks, size_t cost)
{
    size_t n = brw_min((size_t)most, ntasks);
    return cost ? brw_min(n, (ntasks - 1) / cost + 1) : n;
}

static void parallel(int nthreads, size_t ntasks, size_t cost, void (*fn)(void *, size_t, int), void *ctx)
{
    place was = self;
    int most = brw_workers(nthreads);
    if (was.root) most = 1;                 /* its numbers are its own, so no thread of the outer call may help */
    else if (was.allowed && most > was.allowed) most = was.allowed;
    size_t want = can_join(most, ntasks, cost);
    self.worker = 0;
    if (want <= 1) {
        self.root = NULL;
        self.allowed = most;
        for (size_t t = 0; t < ntasks; t++) fn(ctx, t, 0);
    } else {
        job j = { .fn = fn, .ctx = ctx, .ntasks = ntasks, .cost = cost, .workers = (int)want, .joined = 1, .root = &j, .most = most };
        j.numbers = ~UINT64_C(0) >> (64 - most) & ~UINT64_C(1);
        run_job(&j);
    }
    self = was;
}

void brw_parallel(int nthreads, size_t ntasks, void (*fn)(void *, size_t, int), void *ctx) { parallel(nthreads, ntasks, 0, fn, ctx); }

static void share(size_t ntasks, size_t cost, void (*fn)(void *, size_t, int), void *ctx)
{
    int most = self.root ? self.root->most : self.allowed ? self.allowed : 1;
    size_t want = can_join(most, ntasks, cost);
    if (want <= 1) { for (size_t t = 0; t < ntasks; t++) fn(ctx, t, self.worker); return; }
    if (!self.root) { parallel(most, ntasks, cost, fn, ctx); return; }
    job j = { .fn = fn, .ctx = ctx, .ntasks = ntasks, .cost = cost, .workers = (int)want, .joined = 1, .root = self.root };
    run_job(&j);
}

void brw_share(size_t ntasks, void (*fn)(void *, size_t, int), void *ctx) { share(ntasks, 0, fn, ctx); }

typedef struct {
    void (*fn)(void *, size_t, int);
    void *ctx;
    size_t skip;            /* tasks that are done */
} rest_job;

static void rest_task(void *ctx, size_t task, int worker)
{
    const rest_job *j = ctx;
    j->fn(j->ctx, j->skip + task, worker);
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

uint64_t brw_help_ns = 100000;
size_t brw_piece = 16;

/* What a thread finds to do must be so many times what it does again. The groups that it makes are also
 * set aside and merged in the end, and its time is lost for other queries. */
#define WORTH 4

void brw_share_late(size_t ntasks, bool again, void (*fn)(void *, size_t, int), void *ctx)
{
    rest_job rest = { fn, ctx, 0 };
    uint64_t start = now_ns(), first = 0;
    size_t cost = 0;
    while (rest.skip < ntasks) {
        fn(ctx, rest.skip++, self.worker);
        uint64_t took = now_ns() - start;
        size_t n = rest.skip, left = ntasks - n;
        if (again && brw_help_ns > 0) {         /* the others show what the first took longer for */
            if (n == 1) { first = took; continue; }
            took -= first;
            uint64_t each = took / --n + 1;
            cost = first > each ? WORTH * (first - each) / each : 0;
        }
        if (took * left / n >= brw_help_ns && left > cost) break;
    }
    share(ntasks - rest.skip, cost, rest_task, &rest);
}
