/* What the files of the query engine share.
 *
 *   exec.c        checks a query, runs its row groups, sorts and writes the result
 *   exec_scan.c   which rows of a row group pass, and the values of these rows
 *   exec_calc.c   values that are calculated from these, such as x + 1 or the minute of a time
 *   exec_test.c   conditions that compare such values: a < b
 *   exec_join.c   the other tables of a join
 *   exec_agg.c    aggregates
 *   exec_group.c  group keys, groups, and the merge of what the workers found
 *   exec_distinct.c  the different values of a column in each group
 *
 * One worker takes one row group at a time. It finds the rows that satisfy the predicates and walks
 * over them in vectors of up to 1,024. For each vector it finds the group of every row, a small
 * number, and then updates one aggregate after the other. When no row group is left to take, other
 * workers help with pieces of this walk (brw_x_walk). */
#ifndef BRW_EXEC_H
#define BRW_EXEC_H

#include "arrow_out.h"

#include <pthread.h>

#define VEC BRW_BLOCK           /* rows handled at a time */
#define NONE UINT32_MAX         /* no group, no row, or not looked up yet */
#define BRW_X_MAX_DEPTH 64      /* values that an expression may keep at once */
#define PARTS 256               /* groups are cut by their hash into so many parts */
/* A worker with so many groups sets them aside, unless each has had GAIN rows or more. If they had
 * less than 5/4 rows, the next rows of the row group become groups without a look: see LOOSE_RUNS.
 * The same holds for pairs of a group and a value. */
#define MANY_GROUPS 32768
#define GAIN 4
/* Of values that are drawn from C different ones, about n * n / 2C came back when n were seen. With
 * count(distinct), a table stays while that says that C is at most this many, though it saves little yet. */
#define SMALL_ENOUGH 262144
/* Of so many runs, one looks for equal groups or pairs, and the others do not while nearly all of them are new. A large
 * row group may change in the middle. */
#define LOOSE_RUNS 4
/* Up to so many groups, floats are added up in several banks: see exec_agg.c. */
#define MOST_BANKED 256
/* With fewer than one row in so many left, rows are read one by one and not by the block. Measured:
 * the two cost the same at 3% of the rows for SPARSE nodes and at 10% to 15% for the others. */
#define SPARSE_SHARE 10
/* Prefetch from this many places in a hash table on: 2 MB. */
#define LARGE_TABLE (1u << 18)
/* Runs with so few groups in all are merged at once. */
#define FEW_GROUPS 8192

/* ---- a query, checked and made ready ---- */

/* A step of a calculated value, in postfix order. */
enum { X_I64, X_F64, X_STR };
typedef struct {
    int op;                     /* BRW_X_* */
    int col;                    /* of COL, and of BYTES and CHARS when they read a column, or else -1: the index of an x_col;
                                 * the scale of DEC; of IF: which x_cond, or when `joined`, which x_joined has the conditions;
                                 * of IDIV and MOD: how they round */
    bool joined;                /* of IF: the conditions are on columns of a joined table */
    uint8_t form;               /* of its result. X_I64: int64, X_F64: doubles, X_STR: views */
    bool to_double;             /* it is calculated as X_I64, and becomes X_F64 at the end */
    bool check;                 /* it may leave int64, or its type, as far as the zone maps tell */
    int table;                  /* of BYTES and CHARS: which of the worker's tables */
    int way;                    /* of CMP: what it compares, CMP_* in exec_calc.c */
    uint8_t large;              /* of CMP: 1 when the first side is a uint64 column with numbers beyond int64, and 2 for the second one */
    double value;               /* of a constant, in float64 */
    int64_t i64;                /* of DEC, IDIV and MOD; of IF: 1 when the second value is for the rows that satisfy the conditions */
    /* These bring the two sides of an exact +, - or IF to one scale: 1.5 + 0.25 is 15 * 10 + 25 * 1, with two
     * digits behind the point. Elsewhere they are 1. */
    int64_t up_a, up_b;
    uint64_t low, magic;        /* of IDIV and MOD: see divide() in exec_calc.c */
    int shift;
    int64_t min, max;           /* what TYPE, MONTHS and MONTH_START allow */
    brw_sv str;
} x_step;

/* Flags of a calculated value. */
#define NULL_ROW 1
/* What is wrong with a row. Only the first thing is kept: later steps go on with a value that is wrong already. */
#define BAD_ROW 2               /* it left int64 */
#define BAD_TYPE 4              /* it left the type that TYPE asks for */
#define BAD_DATE 8              /* it is too far away for the calendar */

typedef struct {
    x_step *step;
    int n;
    int unary_col;              /* >= 0: single plain fact x_col index; -1 otherwise */
    int64_t min, max;           /* X_I64: no value is outside */
    const char *what;           /* the type that a value may leave, or NULL when there is none or more than one */
} x_calc;

/* Per-worker reusable storage for lifted dictionary tables (indexed by x_col). */
typedef struct {
    size_t cap;                 /* allocated entries (0 or >= D + 1) */
    uint64_t *val;              /* capacity `cap` for X_I64 / X_F64 */
    brw_sv *str;                /* capacity `cap` for X_STR */
    uint8_t *flag;              /* capacity `cap` (NULL_ROW | BAD_*) */
} x_lifted_room;

/* Active read-only view of a lifted dictionary table for the current RG (indexed by x_col).
 * Helpers copy this struct from the owner in brw_x_calc_help() without touching lifted_room. */
typedef struct {
    uint32_t rg_tag;            /* w->rg + 1 when valid for current RG; 0 otherwise */
    uint32_t size;              /* source D (entries 0..D-1, sentinel at index D); 0 = not lifted */
    int src_col;                /* index of plain fact x_col in x->col */
    bool has_flag;              /* true if any flag[0..D] != 0 */
    bool has_err;               /* true if any flag[0..D] has non-NULL error bit without NULL_ROW */
    const uint64_t *val;        /* points into owner's lifted_room[c].val */
    const brw_sv *str;          /* points into owner's lifted_room[c].str */
    const uint8_t *flag;        /* points into owner's lifted_room[c].flag */
} x_lifted;

/* A column of the fact table or of a joined one, or one that is calculated from these. */
typedef struct {
    uint32_t col;
    int joined;                 /* 0, or for a column of a joined table its place in x->joined + 1 */
    const brw_col *type;
    x_calc *calc;               /* NULL: a column of a file */
    bool nullable;              /* a row group that is read has nulls in it, or a value may leave its type */
    bool values;                /* read after the filter */
    bool codes;                 /* read after the filter, as codes where a chunk has a dictionary */
} x_col;

/* The conditions of an IF. */
typedef struct {
    const brw_pred *in;
    int n;
    brw_filter filter;
    int *test_col;              /* as in x_query */
} x_cond;

/* A value as `factor` * a column + `offset`. So x + 1 needs no calculation for each row: its sum is that of x plus
 * the number of rows, and groups by x + 1 are those by x. For all others these are 1 and 0. */
typedef struct {
    int col;                    /* index of an x_col */
    int64_t factor, offset;
    const brw_col *type;        /* of the value */
} x_value;

/* A column that aggregates read. Those that read the same share it. */
typedef struct {
    int col;                    /* index of an x_col */
    uint8_t form;               /* X_I64: int64 as nodes hold them */
    int64_t min, max;           /* X_I64: no value is outside */
    bool nullable;
    int slot, slots;            /* what is kept of it */
} x_input;

/* What is kept for each group. Several aggregates may use one slot. */
enum { S_ROWS, S_COUNT, S_SUM64, S_SUM128, S_SUMF, S_MIN, S_MAX, S_MINS, S_MAXS, S_DISTINCT };
typedef struct {
    uint8_t op;
    uint8_t size;               /* 8 or 16 bytes */
    int input;                  /* -1 for S_ROWS and S_DISTINCT */
} x_slot;

typedef struct {
    int kind;                   /* BRW_AGG_* */
    int value, count;           /* slots; without a count (-1) there always is a value */
    const brw_col *type;        /* of the output */
    int64_t factor, offset;     /* as in x_value */
    uint8_t scale;              /* of the values, when they are decimals */
    bool biased;                /* the values were uint64 ^ 2^63 */
    bool wide;                  /* a sum of decimals: its value has 128 bits */
} x_agg;

/* A group key. Numbers are packed into tokens of 64 bits as `value - base`, with one more bit for
 * null. Every string key has a token of its own: a number that the worker gave to the string. */
typedef struct {
    int col;                    /* index of an x_col */
    int joined;                 /* as in this x_col. Then the numbers of the rows in the joined table are codes for a reader */
    const brw_col *type;        /* of this column */
    const brw_col *out;         /* of the output, which is factor * the column + offset */
    int64_t factor, offset;
    bool nullable;
    int str;                    /* which string key it is, or -1 */
    int64_t base;
    uint8_t bits, shift, null_shift;
    int tok, null_tok;
} x_key;

/* A column of a joined table that keys, aggregates or expressions read. The conditions of an IF on such a table are here
 * too: they are tested once for each row of that table, and not for each row of facts. */
typedef struct {
    int table;                  /* which x_dim has it */
    int top;                    /* and which one has it for the rows of facts: see x_dim */
    uint32_t col;               /* NONE for conditions */
    const brw_col *type;
    const brw_pred *in;         /* the conditions */
    int nin;
    brw_filter cond;
    bool any;                   /* it has a number, and these are the smallest and the largest */
    int64_t min, max;
} x_joined;

/* A joined table: its rows that satisfy the predicates and have a join key. When other tables are joined to it, it has their
 * columns too, and a row for each match. So the rows of facts need to look only at the tables that are joined to them. */
typedef struct {
    const brw_join *join;
    int up;                     /* the x_dim that it is joined to, or -1 for the facts */
    int npairs;                 /* of columns that must be equal. Several become one int64, which is the join key then */
    uint32_t *other, *own;      /* these columns: of the table that it is joined to, and of its own */
    int *cols;                  /* when it is joined to the facts: the x_cols of `other` */
    uint64_t *unit, base[2];    /* several: the key is base + the sum of unit * value, for the values of `other` [0] and of `own` [1] */
    bool hashed;                /* or it is a hash of all values. Then rows with equal keys may differ, and all pairs are compared after the joins */
    brw_filter filter;
    uint32_t *use;              /* columns that are read: of its predicates, the join key, those of the tables joined to it, and values */
    int nuses;
    uint8_t *used;              /* those of them that were opened, for each of its row groups */
    int key_use;                /* where the columns of the join key begin in `use` */

    uint32_t n, nheaps;
    brw_heap *heap;             /* strings of each of its row groups */
    uint64_t **num;             /* values of each x_joined, one of the two, or none when it does not have it */
    brw_sv **str;
    uint8_t **null;             /* NULL when there are none. After a LEFT join, row n is null */
    uint8_t **holds;            /* 1 for the rows that satisfy the conditions of an x_joined, and 0 for others */
    int64_t min, max;           /* of the join key, when it is a number */
    uint32_t nkeys;             /* different join keys */
    uint32_t *direct;           /* join key - min -> number of the key, or NONE */
    uint64_t *bits;             /* join key - min -> whether it is there, when there is not too much between min and max. Only for a filter */
    uint64_t *maybe, maybe_mask;    /* high part of brw_mix(join key) -> whether it may be there, when there are neither `direct` nor `bits` */
    bool dense;                 /* all bits are set */
    struct { uint64_t *key; uint32_t *id; uint64_t mask; } ints;
    struct { uint64_t *table, mask; brw_sv *key; } strs;     /* `table` as in x_groups, and the keys by number */
    bool unique;                /* then the number of a key is its row */
    uint32_t most;              /* rows with the same key, at most */
    uint32_t *start, *list;     /* rows of key k: list[start[k] .. start[k + 1]) */
    bool no_rows, null_key;     /* of the rows that satisfy the predicates: there are none, or one has no join key */
    double share;               /* about how many of the rows that are joined to it have a match */
    bool filters, walks;        /* see brw_x_join_filter and brw_x_join_next */
} x_dim;

typedef struct { uint64_t bytes; uint32_t task; } x_turn;

/* Which rows of a row group of facts satisfy the predicates, when a join had to know it first. */
typedef struct {
    uint64_t *mask;             /* whole blocks; not set when `all` pass */
    bool *used;                 /* which of the first x->npre x_cols were opened for it */
    const brw_chunk **chunk;    /* those of them that the file keeps */
    uint32_t left, passed;      /* rows that pass all filters, and those that satisfy the predicates */
    bool all, known;
} x_pre;

typedef struct x_worker x_worker;
typedef struct x_pairs x_pairs;

typedef struct {
    const brw_query *q;
    brw_file *f;
    brw_arena arena;
    int nthreads;
    uint32_t *rgs, nrgs;        /* row groups to read */
    x_turn *turn;               /* the order in which threads take them; NULL: as in the file */
    uint64_t rows;              /* in these */

    x_col *col;
    int ncols, most_cols;       /* and for how many there is room */
    brw_filter filter;
    int *test_col;              /* index of an x_col for each column of its tests: filter.col */
    x_cond *cond;
    int nconds;
    struct { const brw_expr *expr; int n; } *where;     /* what must hold after the joins */
    int *check;                 /* the x_col of each of them, which is 1 where it does */
    int nchecks;
    int depth;                  /* most values an expression keeps at once */
    int ntables;                /* of lengths */
    x_input *input;
    int ninputs;
    x_slot *slot;
    int nslots;                 /* behind them are those of count(distinct), which are known after the merge */
    bool count_rows;            /* slot 0 is S_ROWS */
    x_agg *agg;
    x_key *key;                 /* and behind them the columns whose different values are counted, which are read
                                 * in the same way. Numbers have tokens of their own there */
    int nkeys, ndistinct, naggs;
    int ntok, nstr;             /* tokens for numbers, and for strings */
    uint8_t tok_bits;           /* bits in use, when there is one token */
    bool direct;                /* the only token is small enough to index an array */
    bool ordered;               /* there are float sums, which depend on the order of additions */
    x_dim *dim;                 /* for each join */
    int ndims;
    x_joined *joined;
    int njoined;
    x_dim **filters;            /* those of `dim` that leave out rows of facts, in this order */
    int nfilters;
    x_dim **walks;              /* those whose matches are looked up for the rows that are left */
    int nwalks;
    x_pre *pre;                 /* for each of `rgs`, or NULL */
    int npre, npre_filters;     /* columns and filters that were there then */

    void **total;               /* without keys: as the state of x_groups, with a group for each worker, or when
                                 * `ordered`, for each of `rgs` */
    size_t ntotals;
    x_worker **worker;
    int nworkers;

    atomic_int failed;
    pthread_mutex_t lock;
    char error[512];
} x_query;

/* ---- groups ---- */

/* How often the entries of a table come back. */
typedef struct {
    uint64_t asked;             /* entries looked up since the table was empty */
    uint64_t first, back;       /* see brw_x_seldom: how many entries there were then, and how often one had come back */
} x_use;

/* Groups by number. Tokens lie side by side for each group; each slot has an array of its own. */
typedef struct {
    uint32_t n, cap;
    uint64_t *tok;              /* ntok + nstr for each */
    void **state;
    uint64_t *table, mask;      /* high half of the hash, and the group's number + 1; 0 is free */
    uint32_t *direct;           /* token -> group */
    x_use use;
    bool loose;                 /* several groups may have the same key, and `table` is empty */
    uint32_t nloose;            /* runs like that, one after the other */
    /* Groups that stay when a row group ends, although floats are added up: see end_row_group. How floats are added
     * depends on the number of groups, so it must be the number in this row group, whatever the worker had before. */
    bool stay;
    uint32_t nlocal, *local;    /* groups with rows in this row group, and the number of each among them, or NONE */
    uint32_t group[MOST_BANKED];        /* the first of these groups */
} x_groups;

/* The strings that a worker has seen as keys, or as values of a count(distinct). */
typedef struct {
    uint32_t n, cap;
    bool copied;                /* some of them, because their bytes fade */
    brw_sv *sv;
    uint64_t *hash;
    uint64_t *table, mask;      /* as in x_groups */
} x_strings;

/* Groups with their keys as values, so that they mean the same to every worker. */
typedef struct {
    uint32_t n;
    uint64_t *tok;              /* ntok for each */
    brw_sv *str;                /* nstr for each */
    void **state;
} x_part;

/* What a worker sets aside: groups in the order of their parts. */
typedef struct x_run x_run;
struct x_run {
    x_part p;
    uint64_t *hash;
    uint64_t order;             /* row group, then its runs one after the other */
    bool loose;                 /* as in x_groups */
    brw_heap best;              /* as in x_worker */
    /* Only for count(distinct): where each group of the worker is in the run, and where each group of the run is
     * in its merged part. In the end, `number` has the numbers that groups have in the result of the merge. */
    uint32_t *number, *merged;
    x_run *next;
    uint32_t at[PARTS + 1];
};

/* How a key is read in the current row group. */
typedef struct {
    const brw_node *codes;      /* NULL: one entry for all rows */
    uint32_t size;              /* entries of the dictionary; 0: read values */
    int src_col;                /* >= 0: lifted unary calc reading codes from x->col[src_col]; -1: plain */
    const uint64_t *val;
    const brw_sv *sv;
    const uint8_t *null;        /* entries that stand for null, or NULL */
    const uint8_t *flag;        /* lifted: flags for entries 0..size (NULL_ROW | BAD_*), or NULL */
    bool has_err;               /* lifted: true if any flag[0..size] has non-NULL error bit without NULL_ROW */
    uint32_t *map;              /* entry -> group, or string, or NONE; at `size`: of null */
} x_reader;

/* Entries to find groups for: rows, or runs of rows with the same keys. One of the first three. */
typedef struct {
    const uint32_t *code;
    const uint64_t *val;
    const brw_sv *sv;
    const uint16_t *null;       /* those that are null. Codes for a map and views say so themselves. */
    size_t nnull;
} x_raw;

/* Give the array that `array` points to room for n elements. */
bool brw_x_resize(void *array, size_t n, size_t size);
/* The places of a hash table for n entries. */
static inline uint64_t brw_x_table_size(size_t n)
{
    uint64_t size = 1024;
    while (size < 2 * n) size *= 2;
    return size;
}

/* Whether a table has many entries, and saves little work. */
static inline bool brw_x_many(const x_use *u, uint64_t n) { return n >= MANY_GROUPS && u->asked < GAIN * n; }
/* Whether its values may be drawn from few: see SMALL_ENOUGH. */
static inline bool brw_x_from_few(const x_use *u, uint64_t n) { return n < SMALL_ENOUGH && u->asked - n >= n * n / (2 * SMALL_ENOUGH); }
/* Whether a table of pairs or strings is set aside. Of values that are drawn from few, twice as many entries make it four
 * times as many that came back. When it is only twice as many, they come back soon or never, and to wait does not pay. */
static inline bool brw_x_seldom(x_use *u, uint64_t n)
{
    if (!brw_x_many(u, n)) return false;
    if (!brw_x_from_few(u, n)) return true;
    uint64_t back = u->asked - n;
    if (u->first == 0) { u->first = n; u->back = back; }
    return n >= 2 * u->first && 2 * back * u->first < 3 * u->back * n;
}
/* Whether nearly every entry was new. */
static inline bool brw_x_all_new(const x_use *u, uint64_t n) { return u->asked < n + n / 4; }
/* Whether a table of so many places is far too large for n entries. To clear it for each run would take longer than the rest. */
static inline bool brw_x_too_wide(uint64_t places, size_t n) { return places > 4 * brw_x_table_size(n); }

/* Both halves of the product of 128 bits. Every bit of a and b changes the low bits as well as the high ones. */
static inline uint64_t brw_x_fold(uint64_t a, uint64_t b)
{
    unsigned __int128 m = (unsigned __int128)a * b;
    return (uint64_t)m ^ (uint64_t)(m >> 64);
}
static inline uint64_t brw_x_hash_step(uint64_t h, uint64_t x)
{
    h = (h ^ x) * UINT64_C(0x9e3779b97f4a7c15);
    return h ^ h >> 32;
}
static inline uint64_t brw_x_hash_end(uint64_t h)
{
    h *= UINT64_C(0xd6e8feb86659fd93);
    return h ^ h >> 32;
}

#define NULL_VIEW ((brw_sv){ .len = UINT32_MAX })        /* marks null, or that there was no value yet */
static inline bool brw_x_is_null(const brw_sv *v) { return v->len == UINT32_MAX && !v->ptr; }

/* A hash of a string or a null, for tables that live no longer than a query. */
uint64_t brw_x_hash(const brw_sv *v);
/* An entry of a hash table: the high half of the hash, and a number + 1. */
static inline uint64_t brw_x_entry(uint64_t h, uint32_t number) { return (h & ~(uint64_t)UINT32_MAX) | (number + 1); }
/* The bytes of long strings are mostly not in the cache. */
static inline void brw_x_prefetch(const brw_sv *v)
{
    if (v->len <= 12 || brw_x_is_null(v)) return;
    __builtin_prefetch(v->ptr);
    if (v->len > 64) __builtin_prefetch(v->ptr + 64);
}

/* ---- workers ---- */

enum { NEED_NOTHING, NEED_COUNT, NEED_VALUES };

/* Some of the rows that are left. */
typedef struct {
    uint32_t n;                 /* 1 to VEC */
    uint32_t block;             /* the block they are in, unless `sparse` */
    const uint32_t *idx;        /* rows of the row group, rising, with repeats after a join; NULL: the whole block */
    bool sparse;                /* few rows of many blocks */
} x_vec;

typedef struct {
    uint64_t *num;
    uint32_t *code;
    brw_sv *str;
} x_full;

/* Which of the rows that pass satisfy the conditions of an IF. */
typedef struct {
    const uint64_t *mask;       /* not set when all or none do */
    bool all, none;
} x_choice;

/* Where the look for matches in a joined table is. */
typedef struct {
    x_vec in;                   /* rows that come from the table before */
    const uint32_t **before;    /* and the rows of the tables before for them */
    uint32_t id[VEC];           /* the number of the join key of each, or NONE */
    uint32_t at, k;             /* where it goes on: a row, and one of its matches */
    uint32_t idx[VEC], row[VEC];        /* rows that go on to the next table, and the row of this one for each */
    uint32_t (*others)[VEC];    /* and those of the tables before */
} x_level;

struct x_worker {
    x_query *x;
    int number;                 /* its place in x->worker */
    brw_arena arena;            /* lives until the query ends, as `keep` does */
    brw_heap keep;
    brw_heap best;              /* the smallest and largest strings of the groups, where they had to be copied */
    uint64_t best_bytes, best_stale;    /* in it, and those of them that a better one replaced */
    uint64_t bytes, passed;

    uint32_t rg, rows, blocks;  /* the row group */
    size_t task;
    const brw_chunk **chunk;    /* of each x_col, once it is used */
    bool all;                   /* every row passes, and `mask` is not set */
    uint32_t left;              /* rows that pass */
    uint64_t *mask;
    brw_fwork filter;

    size_t at, end;             /* where brw_x_next is, and where it stops: blocks, or places in `list` */
    bool sparse;
    const uint32_t *list;       /* when `sparse`: the rows that pass */
    uint32_t *idx;
    uint32_t now;               /* number of the vector */

    uint64_t **num;             /* values of the vector for each x_col, valid when `seen` is `now` */
    brw_sv **str;
    uint32_t *seen;
    x_full *full;               /* NO_LATE: whole columns, decoded before the filter */
    bool is_full;
    brw_heap heap;              /* strings of the vector */
    uint8_t *heap_at;
    size_t heap_cap;
    uint64_t *block_num;        /* a block, or a vector */
    uint32_t block_code[VEC];
    brw_sv block_str[VEC];
    uint64_t *stack;            /* for calculated values: two vectors for each value kept */
    uint8_t *stack_flag;        /* and one of flags */
    uint8_t **flag;             /* of each calculated x_col: its flags for the vector, or NULL when it has none */
    uint8_t **flag_room;
    double **as_double;         /* the same as `num` for expressions, and `as_double_seen` as `seen` */
    uint32_t *as_double_seen;
    x_choice *choice;           /* for each x_cond in this row group. A worker that helps has those of the other one, as with `length` */
    uint64_t **choice_room;
    brw_fwork *cond_work;
    uint32_t *cond_rg;          /* row group + 1 that `choice` is for */
    const uint32_t **length;    /* tables: the length of each entry of a dictionary, or NULL */
    uint32_t **length_room;
    uint32_t *length_rg;        /* as cond_rg */
    x_lifted *lifted;           /* length x->ncols (read-only view, copied into helpers) */
    x_lifted_room *lifted_room; /* length x->ncols (owned reusable allocations, freed in free_worker) */
    uint32_t **hist_buf;        /* reusable integer histogram buffers for 1D/2D deferral */
    size_t *hist_cap;           /* capacity in uint32_t elements of each hist_buf[i] */
    size_t hist_n;              /* length of hist_buf and hist_cap */
    size_t hist_task;           /* w->task + 1 for which hist_buf was last zeroed */
    bool *done;                 /* slots that are settled for this row group */
    uint8_t *need;              /* NEED_* of each input */

    uint64_t *match;            /* rows that have a match in the joined table that filters them now */
    uint32_t **join_map;        /* for each x_dim: dictionary entry -> join key, or NONE */
    uint32_t *join_rg;          /* row group + 1 that it is for */
    x_level *level;             /* for each of x->walks */
    const uint32_t **dim_row;   /* for each x_dim that is one of them: its rows for the rows of the vector */
    x_vec given;                /* without x->walks: the vector, until it is taken */
    uint32_t *kept;             /* after x->check: the rows that are left, and then those of each of x->walks for them */

    x_groups g;
    x_strings s;
    x_pairs *pairs;             /* for each count(distinct) */
    x_reader *reader;           /* this and the next three for each of x->key */
    x_raw *raw;
    uint32_t **code;
    uint16_t **null;
    uint64_t **tok;
    uint32_t gid[VEC];
    x_run *runs;
    uint32_t rg_runs;           /* of this row group */

    void *runs_of;              /* runs of rows with the same keys (exec_group.c) */
    uint32_t segs;
    uint32_t *rank_at;          /* rows that pass before each word of the mask */
    uint32_t *seg_rows, *seg_gid, **run_end;
    uint64_t **seg_val, **run_val;
    uint32_t seg_at, seg_left;
};

/* ---- exec.c ---- */

/* Keep the error of this thread for the caller of the query, and stop the others. */
void brw_x_fail(x_query *x);
/* The index of a column in x->col, or -1. `table` as in brw_key. */
int brw_x_use_column(x_query *x, int32_t table, int32_t col, const char *what);
/* The place of conditions on a joined table in x->joined, or -1. */
int brw_x_find_conditions(const x_query *x, int32_t table, const brw_pred *in, int n);
/* The smallest and the largest int64 of an x_col in the row groups that are read. False when there is none. */
bool brw_x_int_range(const x_query *x, int c, int64_t *min, int64_t *max);
/* int64 and float64, and decimal(38, scale), or NULL. */
const brw_col *brw_x_type(x_query *x, const char *format);
const brw_col *brw_x_decimal(x_query *x, int scale);
static inline bool brw_x_is_float(const brw_col *c) { return c->cls == BRW_CLS_F64 || c->xform == BRW_XF_F32; }
/* A type that arithmetic takes, and not a date or a time. */
static inline bool brw_x_is_number(const brw_col *c) { return c->is_dec || (c->format[1] == 0 && strchr("cCsSiIlLfgbn", c->format[0])); }
/* Return worker `number` prepared for pieces of the row group of `w`, calling `begin` if non-NULL
 * when switching to a new task. NULL on error. */
x_worker *brw_x_helper(const x_worker *w, int number, int (*begin)(x_worker *));
/* Walk over the rows of w that are left. `walk` calls brw_x_next until that returns false. It is called for
 * one piece of the rows after the other, and threads without a row group may take some of them. They have
 * workers of their own, which get the row group of w, and `begin` makes such a worker ready for it. */
int brw_x_walk(x_worker *w, int (*begin)(x_worker *w), int (*walk)(x_worker *w));

/* One bit for each of 1,024 bytes that are 0 or 1. */
static inline void brw_x_pack_bytes(const uint8_t *hit, uint64_t *out)
{
    for (size_t i = 0; i < BRW_BLOCK_WORDS; i++) {
        uint64_t word = 0;
        for (size_t k = 0; k < 8; k++) {
            uint64_t eight;
            memcpy(&eight, hit + i * 64 + k * 8, 8);
            word |= (eight * UINT64_C(0x0102040810204080) >> 56) << (k * 8);
        }
        out[i] = word;
    }
}

/* ---- exec_scan.c ---- */

int brw_x_scan_init(x_worker *w);
/* The rows that satisfy test number `test` of a filter whose columns are test_col: the core of a brw_test_rows. */
int brw_x_test_rows(x_worker *w, const brw_filter *f, const int *test_col, int test, const uint64_t *sel, uint64_t *out);
/* Begin a row group: find the rows that pass. 0 or -1. */
int brw_x_filter(x_worker *w);
const brw_chunk *brw_x_chunk(x_worker *w, int c);        /* NULL on error */
/* Begin another vector, whose rows are not those of the one before. */
void brw_x_turn(x_worker *w);
/* The rows of block b that are set in the mask. `out` is not set when all are. */
size_t brw_x_rows_in_block(const x_worker *w, size_t b, uint32_t *out);
/* End a row group, whether it worked or not: give its chunks back. */
void brw_x_done(x_worker *w);
/* 0, or an error when a chunk that was read is damaged. */
int brw_x_check(const x_worker *w);
/* Walk over the rows that are left. */
void brw_x_start(x_worker *w);
bool brw_x_next(x_worker *w, x_vec *v);
/* Values of the rows of a vector. The chunk is open and has a root. For a calculated column, brw_x_ready was called. */
const uint64_t *brw_x_num(x_worker *w, int c, const x_vec *v);
brw_sv *brw_x_str(x_worker *w, int c, const x_vec *v);
void brw_x_codes(x_worker *w, int c, const x_vec *v, uint32_t *out);
/* Which rows of the vector are null. */
size_t brw_x_nulls(x_worker *w, int c, const x_vec *v, uint16_t *out);
/* Whether views that brw_x_str returned may lose their bytes before the query ends. */
bool brw_x_str_fades(const x_worker *w, int c);

/* ---- exec_calc.c ---- */

/* Check an expression, and find what its value is made of. `what` names it in a message. 0 or -1. */
int brw_x_calc(x_query *x, const brw_expr *e, int n, const char *what, x_value *out);
/* Whether two lists of conditions on the same file are equal. Both were compiled. */
bool brw_x_same_conditions(const brw_file *f, const brw_pred *a, int na, const brw_pred *b, int nb);
/* The room that n steps need: for the columns that they read and the one that they become, and for the conditions of each IF. */
void brw_x_count_steps(const brw_expr *e, int n, size_t *cols, int *conds);
/* Mark what an x_col needs as columns whose values are read. */
void brw_x_use_values(x_query *x, int c);
int brw_x_calc_init(x_worker *w);
/* Open what an x_col reads in this row group. 0 or -1. */
int brw_x_open(x_worker *w, int c);
/* Calculate the x_col for the rows of v. Does nothing for a column of the file. 0 or -1. */
int brw_x_ready(x_worker *w, int c, const x_vec *v);
/* `h` helps with the row group of w. */
void brw_x_calc_help(x_worker *h, const x_worker *w);
/* Report the error for the first non-NULL error flag bit in `bad`. Always returns -1. */
int brw_x_report_flag(const x_calc *k, uint8_t bad);
/* Check `flag[0..n)` for non-NULL error flags. Returns 0 or -1. */
int brw_x_check_flags(const x_calc *k, const uint8_t *flag, size_t n);
/* Decimals, given without their point, as doubles. */
void brw_x_decimals(const uint64_t *v, size_t n, int scale, double *restrict out);

/* ---- exec_join.c ---- */

/* Plan the join keys of x->dim[i], before any table is read. Pairs of columns that are not part of the key go to x->where. */
int brw_x_join_plan(x_query *x, int i);
/* Read the joined tables. The columns of x->joined are known. */
int brw_x_join_load(x_query *x);
uint64_t brw_x_join_bytes(const x_query *x);
void brw_x_join_free(x_query *x);
int brw_x_join_init(x_worker *w);
/* Leave out the rows of a row group that have no match, or for ANTI those that have one, with x->filters[from] and those after it.
 * 0 or -1. */
int brw_x_join_filter(x_worker *w, int from);
/* Whether the vectors of brw_x_next go through the three functions below. */
static inline bool brw_x_is_staged(const x_query *x) { return x->nwalks > 0 || x->nchecks > 0; }
int brw_x_join_begin(x_worker *w);                       /* a row group */
void brw_x_join_start(x_worker *w, const x_vec *v);      /* a vector */
/* The next rows of facts with a match in each of x->walks that pass x->check, and w->dim_row for them. 1, or 0 when there are no more,
 * or -1 on error. */
int brw_x_join_next(x_worker *w, x_vec *out);

/* ---- exec_agg.c ---- */

/* Doubles as integers in the same order, with every NaN above all others; and back. */
static inline uint64_t brw_x_order(uint64_t bits)
{
    if ((bits & INT64_MAX) > UINT64_C(0x7ff0000000000000)) return UINT64_C(0x7ff8000000000000);
    return bits ^ (uint64_t)((int64_t)bits >> 63) >> 1;
}
static inline uint64_t brw_x_unorder(uint64_t key) { return key ^ (uint64_t)((int64_t)key >> 63) >> 1; }

int brw_x_agg_init(x_worker *w);

void brw_x_state_init(const x_query *x, void **state, size_t from, size_t to);
/* Add the values of src[from .. from + n) to the groups gid[0 .. n) of dst. */
void brw_x_state_merge(const x_query *x, void **dst, const uint32_t *gid, void *const *src, size_t from, size_t n);
/* Open what the slots that are not `done` read, and say whether there is `any` such input. */
int brw_x_agg_open(x_worker *w, bool *any);
/* Update the slots that are not `done` with the rows of v. gid[i] is the group of row i; NULL
 * without keys. */
int brw_x_update(x_worker *w, const x_vec *v, const uint32_t *gid);
/* Free the copies in `best` that a better string replaced, once they are most of all and more than
 * `least` bytes. In a column that rises, each row is a new maximum. */
int brw_x_tidy(x_worker *w, uint64_t least);
/* A row group without keys. */
int brw_x_scalar(x_worker *w);

/* ---- exec_group.c ---- */

int brw_x_group_init(x_worker *w);
void brw_x_group_free(x_worker *w);
int brw_x_group(x_worker *w);                            /* a row group */
/* Merge what the workers found. `take` gets the groups of one task, which lie in memory that is
 * used again. The number of tasks is known before the first call. */
int brw_x_merge(x_query *x, int (*begin)(x_query *x, size_t ntasks, void *ctx),
                int (*take)(x_query *x, size_t task, const x_part *p, void *ctx), void *ctx);

/* How to read each of x->key in this row group. */
int brw_x_open_keys(x_worker *w);
int brw_x_read_key(x_worker *w, int k, const x_vec *v, x_raw *raw);
/* The numbers of n strings of key k in the table `s`, which gets those that are new. */
int brw_x_number_strings(x_worker *w, x_strings *s, int k, const x_raw *raw, size_t n, uint32_t *out);
/* Numbers that are equal exactly when the values are the same: 0 and -0 are, and so are all NaNs. */
void brw_x_same_numbers(const brw_col *type, const uint64_t *restrict v, size_t n, uint64_t *restrict out);
/* A hash of the keys of a group, which is the same for every worker. */
uint64_t brw_x_hash_group(const x_worker *w, uint32_t g);
void brw_x_strings_clear(x_strings *s);
void brw_x_strings_free(x_strings *s);

/* ---- exec_distinct.c ---- */

int brw_x_distinct_init(x_worker *w);
void brw_x_distinct_free(x_worker *w);
int brw_x_distinct_begin(x_worker *w);                   /* a row group */
/* Note the values of the rows of v. gid as for brw_x_update. */
int brw_x_distinct(x_worker *w, const x_vec *v, const uint32_t *gid);
/* The groups of the worker become the run r, or end without keys: then r is NULL. */
int brw_x_distinct_aside(x_worker *w, const x_run *r);
/* How many pairs of a group and a value the worker did not set aside yet. */
size_t brw_x_distinct_pairs(const x_worker *w);
/* After every worker set aside what it has, and the groups have their last numbers, of which there are n: how many
 * different values each group has. count[d] is the array for the count(distinct) with number d. */
int brw_x_distinct_count(x_query *x, uint32_t n, uint64_t **count);

#endif
