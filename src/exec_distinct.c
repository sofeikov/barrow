/* count(distinct x): how many different values a column has in each group.
 *
 * Beside its groups, a worker keeps a set of pairs: the number of a group, and a value. When the set grows
 * large without saving work, it is set aside as a run. A run is cut into parts by a hash of the group's keys
 * and of the value, which is the same for every worker. In the end the groups of all workers are merged and
 * get their last numbers. Then each part of the pairs is merged on its own, and each different pair adds one
 * to the count of its group.
 *
 * Example: rows (a, 5), (b, 5), (a, 5), (a, 7) have groups 0, 1, 0, 0 and the pairs (0, 5), (1, 5) and
 * (0, 7). So `a` has two values, and `b` has one. */
#include "exec.h"

/* The runs of one worker are merged when they have so many pairs, or half as many of strings, and again when they
 * have twice as many as were left then. So a worker keeps at most two or three times as many pairs as there are
 * different ones, or this number if that is more. The first SAMPLE parts show whether it is worth it: equal pairs are in the same part. */
#define MANY_ASIDE (UINT64_C(1) << 22)
#define SAMPLE 4
/* With so many groups or fewer, each worker has counts of its own. */
#define OWN_COUNTS 16384

typedef struct {
    uint64_t x;                 /* the value; for a string its number, and in the merge where its view is */
    uint32_t group;             /* its number + 1; 0 is a free place */
    uint32_t tag;               /* in the merge of strings: the high half of the hash */
} pair;

/* Pairs in the order of their parts. */
typedef struct pair_run pair_run;
struct pair_run {
    uint32_t n;
    bool loose;                 /* a pair may be there more than once */
    const x_run *of;            /* what `group` counts in; NULL for the groups that the worker has now, or without keys */
    uint64_t *x;                /* of strings the numbers in `s`, or when the worker forgot these, the hashes */
    const x_strings *s;
    brw_sv *sv;                 /* the strings that go with the hashes */
    uint32_t *group;
    pair_run *next;
    uint32_t at[PARTS + 1];
};

struct x_pairs {
    pair *set;                  /* a hash table, or when `loose` a list */
    uint64_t mask;
    uint32_t n;
    x_use use;
    bool loose;
    uint32_t nloose;            /* runs like that, one after the other */
    x_strings s;                /* the strings that were seen */
    x_use text;                 /* of `s` */
    pair_run *runs;
    uint64_t aside, most;       /* pairs in the runs without `of`, and how many there may be */
};

static int out_of_memory(void) { return brw_fail("out of memory for the different values of a query"); }

/* Doubles such as 5.0 differ only in their high bits, and the place in a table comes from the low bits of the hash. */
static inline uint64_t hash_pair(uint64_t x, uint32_t group)
{
    return brw_x_fold(x ^ group * UINT64_C(0x9e3779b97f4a7c15), UINT64_C(0xd6e8feb86659fd93));
}

/* ---- the set of a worker ---- */

static int reserve(x_pairs *p, size_t more)
{
    size_t want = p->loose ? p->n + more : 2 * (p->n + more);
    if (p->set && want <= p->mask + 1) return 0;
    if (p->n + more >= NONE) return brw_fail("a query with more than 4 billion different values");
    uint64_t size = brw_x_table_size(p->n + more), mask = size - 1;
    pair *set = calloc(size, sizeof *set);
    if (!set) return out_of_memory();
    if (p->loose && p->n) memcpy(set, p->set, p->n * sizeof *set);
    for (uint64_t i = 0; p->set && !p->loose && i <= p->mask; i++) {
        const pair *e = &p->set[i];
        if (e->group == 0) continue;
        uint64_t at = hash_pair(e->x, e->group - 1) & mask;
        while (set[at].group) at = (at + 1) & mask;
        set[at] = *e;
    }
    free(p->set);
    p->set = set;
    p->mask = mask;
    return 0;
}

static int add(x_pairs *p, const uint64_t *x, const uint32_t *group, size_t n)
{
    uint64_t at[VEC];
    if (reserve(p, n)) return -1;
    p->use.asked += n;
    if (p->loose) {
        for (size_t i = 0; i < n; i++) p->set[p->n + i] = (pair){ x[i], group[i] + 1, 0 };
        p->n += (uint32_t)n;
        return 0;
    }
    pair *set = p->set;
    uint64_t mask = p->mask;
    uint32_t have = p->n;
    for (size_t i = 0; i < n; i++) at[i] = hash_pair(x[i], group[i]) & mask;
    if (2 * mask >= LARGE_TABLE) for (size_t i = 0; i < n; i++) __builtin_prefetch(&set[at[i]]);
    for (size_t i = 0; i < n; i++) {
        uint32_t g = group[i] + 1;
        uint64_t k = at[i];
        while (set[k].group && (set[k].x != x[i] || set[k].group != g)) k = (k + 1) & mask;
        have += set[k].group == 0;
        set[k] = (pair){ x[i], g, 0 };
    }
    p->n = have;
    return 0;
}

/* ---- setting pairs aside ---- */

static void free_run(pair_run *r)
{
    free(r->x);
    free(r->sv);
    free(r->group);
    free(r);
}

static pair_run *new_run(size_t n, bool strings)
{
    pair_run *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    n = brw_max(n, 1);
    r->x = malloc(n * sizeof *r->x);
    r->sv = strings ? malloc(n * sizeof *r->sv) : NULL;
    r->group = malloc(n * sizeof *r->group);
    if (r->x && r->group && (r->sv || !strings)) return r;
    free_run(r);
    return NULL;
}

/* The part of each pair in `list`. */
static void find_parts(const x_worker *w, const x_pairs *p, bool text, const pair *list, uint32_t n, const uint64_t *of_group, uint8_t *part)
{
    for (uint32_t i = 0; i < n; i++) {
        uint32_t g = list[i].group - 1;
        uint64_t h = of_group ? of_group[g] : w->x->nkeys ? brw_x_hash_group(w, g) : 0;
        h = brw_x_hash_end(brw_x_hash_step(h, text ? p->s.hash[list[i].x] : list[i].x));
        part[i] = (uint8_t)(h >> 56);
    }
}

static int compact(const x_worker *w, x_pairs *p);

/* The set is empty now. Forget the strings if there are many that seldom come back, so the runs need them instead of
 * their numbers. But a worker copies each string at most once, so it does not forget those that it had to copy. */
static int forget_strings(x_worker *w, int d)
{
    x_pairs *p = &w->pairs[d];
    const x_reader *reader = &w->reader[w->x->nkeys + d];
    if (p->s.copied || !brw_x_seldom(&p->text, p->s.n)) return 0;
    for (pair_run *r = p->runs; r; r = r->next) {
        if (!r->s) continue;
        if (!(r->sv = malloc(brw_max(r->n, 1) * sizeof *r->sv))) return out_of_memory();
        for (uint32_t i = 0; i < r->n; i++) { r->sv[i] = r->s->sv[r->x[i]]; r->x[i] = r->s->hash[r->x[i]]; }
        r->s = NULL;
    }
    brw_x_strings_clear(&p->s);
    p->text = (x_use){ 0 };
    if (reader->size) memset(reader->map, 0xff, ((size_t)reader->size + 1) * sizeof *reader->map);
    return 0;
}

/* Move the pairs of the worker to a new run, part by part. */
static int set_aside(x_worker *w, int d)
{
    x_pairs *p = &w->pairs[d];
    const x_query *x = w->x;
    uint32_t n = 0, groups = x->nkeys ? w->g.n : 0, next[PARTS];
    if (p->n == 0) return 0;
    bool text = x->key[x->nkeys + d].str >= 0;
    pair_run *r = new_run(p->n, false);
    uint8_t *part = malloc(p->n);
    uint64_t *of_group = groups && groups <= p->n ? malloc((size_t)groups * 8) : NULL;     /* or each is computed when it is needed */
    if (!r || !part) {
        if (r) free_run(r);
        free(part);
        free(of_group);
        return out_of_memory();
    }
    pair *list = p->set;
    if (p->loose) n = p->n;
    else for (uint64_t i = 0; i <= p->mask; i++) { list[n] = list[i]; n += list[i].group != 0; }        /* n <= i */
    for (uint32_t g = 0; of_group && g < groups; g++) of_group[g] = brw_x_hash_group(w, g);
    find_parts(w, p, text, list, n, of_group, part);
    for (uint32_t i = 0; i < n; i++) r->at[part[i] + 1]++;
    for (int k = 0; k < PARTS; k++) { next[k] = r->at[k]; r->at[k + 1] += r->at[k]; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t to = next[part[i]]++;
        r->x[to] = list[i].x;
        r->group[to] = list[i].group - 1;
    }
    free(part);
    free(of_group);
    r->n = n;
    r->s = text ? &p->s : NULL;
    r->loose = p->loose || w->g.loose;
    r->next = p->runs;
    p->runs = r;
    p->aside += n;
    if (p->loose) memset(p->set, 0, n * sizeof *p->set);
    else if (brw_x_too_wide(p->mask + 1, n)) { free(p->set); p->set = NULL; }
    else memset(p->set, 0, (p->mask + 1) * sizeof *p->set);
    p->n = 0;
    p->use = (x_use){ 0 };
    if (text && forget_strings(w, d)) return -1;
    return p->aside >= brw_max(p->most, p->runs->sv ? MANY_ASIDE / 2 : MANY_ASIDE) ? compact(w, p) : 0;
}

static int set_aside_if_large(x_worker *w, int d)
{
    x_pairs *p = &w->pairs[d];
    if (!brw_x_seldom(&p->use, p->n)) return 0;
    p->nloose = brw_x_all_new(&p->use, p->n) ? p->nloose + 1 : 0;
    if (set_aside(w, d)) return -1;
    p->loose = p->nloose % LOOSE_RUNS != 0;
    return 0;
}

int brw_x_distinct_aside(x_worker *w, const x_run *r)
{
    for (int d = 0; d < w->x->ndistinct; d++) {
        x_pairs *p = &w->pairs[d];
        if (set_aside(w, d)) return -1;
        for (pair_run *q = p->runs; r && q && !q->of; q = q->next) q->of = r;
        p->aside = p->most = 0;
    }
    return 0;
}

size_t brw_x_distinct_pairs(const x_worker *w)
{
    size_t n = 0;
    for (int d = 0; d < w->x->ndistinct; d++) n += w->pairs[d].n;
    return n;
}

/* ---- merging runs ---- */

/* Put pairs [from, from + n) of a run into a set, and note in `fresh` which of them were not there. `number` has the
 * last numbers of the groups, or is NULL when they stay as they are. Strings are compared, unless all runs have
 * numbers of the same ones: then `s` is NULL. */
static size_t add_run(pair *set, uint64_t mask, const pair_run *r, size_t from, size_t n, const uint32_t *number, const x_strings *s, uint16_t *fresh)
{
    const uint64_t *x = r->x + from;
    const brw_sv *sv = r->sv ? r->sv + from : NULL;
    const uint32_t *group = r->group + from;
    uint64_t h[VEC];
    uint32_t to[VEC];
    size_t m = 0;
    for (size_t i = 0; i < n; i++) to[i] = number ? number[group[i]] : group[i];
    if (s) for (size_t i = 0; i < n; i++) { __builtin_prefetch(&s->hash[x[i]]); __builtin_prefetch(&s->sv[x[i]]); }
    for (size_t i = 0; i < n; i++) h[i] = hash_pair(s ? s->hash[x[i]] : x[i], to[i]);
    if (2 * mask >= LARGE_TABLE) for (size_t i = 0; i < n; i++) __builtin_prefetch(&set[h[i] & mask]);
    for (size_t i = 0; i < n; i++) {
        const brw_sv *v = s ? &s->sv[x[i]] : sv ? &sv[i] : NULL;
        const pair e = { v ? (uint64_t)(uintptr_t)v : x[i], to[i] + 1, v ? (uint32_t)(h[i] >> 32) : 0 };
        uint64_t at = h[i] & mask;
        for (; set[at].group; at = (at + 1) & mask) {
            const pair *have = &set[at];
            if (have->group != e.group || have->tag != e.tag) continue;
            if (v ? brw_sv_eq((const brw_sv *)(uintptr_t)have->x, v) : have->x == e.x) break;
        }
        if (set[at].group) continue;
        set[at] = e;
        fresh[m++] = (uint16_t)i;
    }
    return m;
}

/* An empty set for n pairs in memory that is used again. */
static pair *empty_set(pair **set, size_t *cap, size_t n)
{
    uint64_t size = brw_x_table_size(n);
    if (size > *cap) {
        free(*set);
        *cap = 0;
        if (!(*set = malloc(size * sizeof **set))) { out_of_memory(); return NULL; }
        *cap = size;
    }
    return memset(*set, 0, size * sizeof **set);
}

/* Merge the runs of a worker whose groups are those it has now, unless that saves less than a quarter. */
static int compact(const x_worker *w, x_pairs *p)
{
    bool strings = false;               /* some runs have them, and others may have numbers */
    for (const pair_run *q = p->runs; q && !q->of; q = q->next) strings |= q->sv != NULL;
    pair_run *r = p->aside < NONE ? new_run(p->aside, strings) : NULL;
    pair *set = NULL;
    size_t cap = 0, seen = 0;
    if (!r) { p->most = 2 * p->aside; return 0; }           /* it only saves memory */
    for (int k = 0; k < PARTS; k++) {
        size_t total = 0;
        for (const pair_run *q = p->runs; q && !q->of; q = q->next) total += q->at[k + 1] - q->at[k];
        if (!empty_set(&set, &cap, total)) { free_run(r); return -1; }
        for (const pair_run *q = p->runs; q && !q->of; q = q->next) {
            for (size_t at = q->at[k], n; at < q->at[k + 1]; at += n) {
                uint16_t fresh[VEC];
                n = brw_min(VEC, q->at[k + 1] - at);
                size_t m = add_run(set, brw_x_table_size(total) - 1, q, at, n, NULL, strings ? q->s : NULL, fresh);
                for (size_t i = 0; i < m; i++, r->n++) {
                    uint64_t v = q->x[at + fresh[i]];
                    r->x[r->n] = strings && q->s ? q->s->hash[v] : v;
                    if (strings) r->sv[r->n] = q->s ? q->s->sv[v] : q->sv[at + fresh[i]];
                    r->group[r->n] = q->group[at + fresh[i]];
                }
            }
        }
        r->at[k + 1] = r->n;
        seen += total;
        if (k == SAMPLE - 1 && 4 * (uint64_t)r->n > 3 * (uint64_t)seen) { free(set); free_run(r); p->most = 2 * p->aside; return 0; }
    }
    free(set);
    r->s = strings ? NULL : p->runs->s;
    r->loose = w->g.loose;              /* two numbers may stand for one group */
    while (p->runs && !p->runs->of) {
        pair_run *q = p->runs;
        p->runs = q->next;
        free_run(q);
    }
    r->next = p->runs;
    p->runs = r;
    size_t n = brw_max(r->n, 1);
    if (!brw_x_resize(&r->x, n, sizeof *r->x) || !brw_x_resize(&r->group, n, sizeof *r->group) || (r->sv && !brw_x_resize(&r->sv, n, sizeof *r->sv)))
        return out_of_memory();
    p->aside = r->n;
    p->most = 2 * (uint64_t)r->n;
    return 0;
}

typedef struct {
    x_query *x;
    pair_run **run;
    size_t nruns, ntasks;
    uint32_t ngroups;
    uint64_t *count;            /* of each group */
    struct { pair *set; size_t cap; uint64_t *count; } *mem;     /* of each worker. `count`: with few groups */
} counting;

/* Counts that wait to be added to those of all threads. One group may have nearly all pairs, and threads that
 * add to the same place all the time wait for each other. */
enum { WAITING = 256 };
typedef struct { uint32_t group, n; } waiting;

static inline void add_waiting(uint64_t *count, const waiting *w) { if (w->n) __atomic_fetch_add(&count[w->group], w->n, __ATOMIC_RELAXED); }

static int count_part(const counting *j, size_t task, int worker)
{
    waiting wait[WAITING] = { { 0, 0 } };
    size_t p0 = task * PARTS / j->ntasks, p1 = (task + 1) * PARTS / j->ntasks, total = 0, filled = 0;
    bool loose = false, own = j->ngroups <= OWN_COUNTS;
    for (size_t r = 0; r < j->nruns; r++) {
        size_t n = j->run[r]->at[p1] - j->run[r]->at[p0];
        total += n;
        filled += n > 0;
        loose |= n > 0 && j->run[r]->loose;
    }
    if (total == 0) return 0;
    if (own && !j->mem[worker].count && !(j->mem[worker].count = calloc(j->ngroups, 8))) return out_of_memory();
    uint64_t *count = own ? j->mem[worker].count : j->count;
    bool merged = filled == 1 && !loose;                    /* all are different */
    pair *set = merged ? NULL : empty_set(&j->mem[worker].set, &j->mem[worker].cap, total);
    if (!merged && !set) return -1;
    for (size_t r = 0; r < j->nruns; r++) {
        const pair_run *run = j->run[r];
        const uint32_t *number = run->of ? run->of->number : NULL;
        for (size_t at = run->at[p0], end = run->at[p1], n; at < end; at += n) {
            uint16_t fresh[VEC];
            n = brw_min(VEC, end - at);
            size_t m = merged ? n : add_run(set, brw_x_table_size(total) - 1, run, at, n, number, run->s, fresh);
            for (size_t i = 0; i < m; i++) {
                uint32_t g = run->group[at + (merged ? i : fresh[i])];
                g = number ? number[g] : g;
                if (own) { count[g]++; continue; }
                waiting *k = &wait[g % WAITING];
                if (k->group != g) { add_waiting(count, k); *k = (waiting){ g, 0 }; }
                k->n++;
            }
        }
    }
    for (int k = 0; k < WAITING; k++) add_waiting(count, &wait[k]);
    return 0;
}

static void count_task(void *ctx, size_t task, int worker)
{
    const counting *j = ctx;
    if (atomic_load_explicit(&j->x->failed, memory_order_relaxed)) return;
    if (count_part(j, task, worker)) brw_x_fail(j->x);
}

static void end_worker(void *ctx, size_t i, int worker)
{
    x_query *x = ctx;
    if (x->worker[i] && brw_x_distinct_aside(x->worker[i], NULL)) brw_x_fail(x);
}

static int count_one(x_query *x, int d, uint32_t ngroups, uint64_t *count)
{
    counting j = { .x = x, .ntasks = 1, .ngroups = ngroups, .count = count };
    size_t pairs = 0, nworkers = (size_t)x->nworkers;
    for (size_t i = 0; i < nworkers; i++)
        for (pair_run *r = x->worker[i] ? x->worker[i]->pairs[d].runs : NULL; r; r = r->next) { j.nruns++; pairs += r->n; }
    while (j.ntasks < PARTS && pairs / j.ntasks > FEW_GROUPS / 2) j.ntasks *= 2;
    j.run = brw_alloc_raw(&x->arena, j.nruns * sizeof *j.run);
    j.mem = brw_alloc(&x->arena, nworkers * sizeof *j.mem);
    if (!j.run || !j.mem) return -1;
    size_t n = 0;
    for (size_t i = 0; i < nworkers; i++)
        for (pair_run *r = x->worker[i] ? x->worker[i]->pairs[d].runs : NULL; r; r = r->next) j.run[n++] = r;
    brw_parallel(x->nthreads, j.ntasks, count_task, &j);
    for (size_t i = 0; i < nworkers; i++) {
        for (uint32_t g = 0; j.mem[i].count && g < ngroups; g++) count[g] += j.mem[i].count[g];
        free(j.mem[i].count);
        free(j.mem[i].set);
    }
    for (size_t r = 0; r < n; r++) free_run(j.run[r]);
    for (size_t i = 0; i < nworkers; i++) if (x->worker[i]) x->worker[i]->pairs[d].runs = NULL;
    return atomic_load(&x->failed) ? -1 : 0;
}

int brw_x_distinct_count(x_query *x, uint32_t n, uint64_t **count)
{
    size_t left = 0;
    for (int i = 0; i < x->nworkers; i++) if (x->worker[i]) left += brw_x_distinct_pairs(x->worker[i]);
    if (left) brw_parallel(left >= FEW_GROUPS ? x->nthreads : 1, (size_t)x->nworkers, end_worker, x);       /* only without keys */
    if (atomic_load(&x->failed)) return -1;
    for (int d = 0; d < x->ndistinct; d++) {
        for (int i = 0; i < x->nworkers; i++) {
            if (!x->worker[i]) continue;
            free(x->worker[i]->pairs[d].set);
            x->worker[i]->pairs[d].set = NULL;
        }
        if (!(count[d] = brw_alloc(&x->arena, (size_t)n * sizeof **count)) || count_one(x, d, n, count[d])) return -1;
    }
    return 0;
}

/* ---- a vector ---- */

int brw_x_distinct_init(x_worker *w)
{
    w->pairs = brw_alloc(&w->arena, (size_t)w->x->ndistinct * sizeof *w->pairs);
    return w->pairs ? 0 : -1;
}

void brw_x_distinct_free(x_worker *w)
{
    for (int d = 0; w->pairs && d < w->x->ndistinct; d++) {
        x_pairs *p = &w->pairs[d];
        for (pair_run *r = p->runs, *next; r; r = next) { next = r->next; free_run(r); }
        free(p->set);
        brw_x_strings_free(&p->s);
    }
}

/* Look for equal pairs again. */
int brw_x_distinct_begin(x_worker *w)
{
    for (int d = 0; d < w->x->ndistinct; d++) {
        if (!w->pairs[d].loose) continue;
        if (set_aside(w, d)) return -1;
        w->pairs[d].loose = false;
    }
    return 0;
}

/* Leave out the rows that are null, and those that have the same pair as the row before. */
static size_t drop_rows(uint64_t *x, uint32_t *group, size_t n, const uint16_t *null, size_t nnull)
{
    if (nnull > 0) {
        size_t m = 0, h = 0;
        for (size_t i = 0; i < n; i++) {
            if (h < nnull && null[h] == i) { h++; continue; }
            x[m] = x[i];
            group[m++] = group[i];
        }
        n = m;
    }
    if (n == 0) return 0;
    size_t m = 1;
    uint64_t last = x[0];
    uint32_t in = group[0];
    for (size_t i = 1; i < n; i++) {
        uint64_t v = x[i];
        uint32_t g = group[i];
        x[m] = v;
        group[m] = g;
        m += (v != last) | (g != in);
        last = v;
        in = g;
    }
    return m;
}

int brw_x_distinct(x_worker *w, const x_vec *v, const uint32_t *gid)
{
    const x_query *x = w->x;
    for (int d = 0; d < x->ndistinct; d++) {
        const int k = x->nkeys + d;
        const x_key *key = &x->key[k];
        const x_reader *r = &w->reader[k];
        x_pairs *p = &w->pairs[d];
        x_raw raw;
        uint64_t val[VEC], num[VEC];
        uint32_t group[VEC], number[VEC];
        if (r->null && !key->joined) continue;              /* every value is */
        if (set_aside_if_large(w, d)) return -1;
        if (brw_x_read_key(w, k, v, &raw)) return -1;
        if (r->null) {                                      /* a column of a joined table */
            for (size_t i = 0; i < v->n; i++) { w->null[k][raw.nnull] = (uint16_t)i; raw.nnull += r->null[raw.code[i]]; }
            raw.null = w->null[k];
        }
        if (key->str >= 0) {
            p->text.asked += v->n;
            if (brw_x_number_strings(w, &p->s, k, &raw, v->n, number)) return -1;
            for (size_t i = 0; i < v->n; i++) val[i] = number[i];
        } else {
            for (size_t i = 0; raw.code && i < v->n; i++) num[i] = r->val[raw.code[i]];
            brw_x_same_numbers(key->type, raw.code ? num : raw.val, v->n, val);
        }
        if (gid) memcpy(group, gid, v->n * sizeof *group);
        else memset(group, 0, v->n * sizeof *group);
        size_t n = drop_rows(val, group, v->n, raw.null, raw.nnull);
        if (n && add(p, val, group, n)) return -1;
    }
    return 0;
}
