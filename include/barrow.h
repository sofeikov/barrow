/* barrow: a small columnar file format and query engine on SIMD blocks of 1,024 values.
 *
 * This is the whole public interface. Python calls it through ctypes, so every struct here has a
 * plain C layout and every function takes plain arguments.
 *
 * Functions that return int return 0 on success and -1 on error; functions that return a pointer
 * return NULL on error. `brw_last_error()` then holds the message for the calling thread. There is one
 * exception: when no memory is left to decompress strings, the process ends with a message.
 */
#ifndef BARROW_H
#define BARROW_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Arrow C data interface (https://arrow.apache.org/docs/format/CDataInterface.html) ---- */

#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
#define ARROW_FLAG_DICTIONARY_ORDERED 1
#define ARROW_FLAG_NULLABLE 2
#define ARROW_FLAG_MAP_KEYS_SORTED 4
struct ArrowSchema {
    const char *format;
    const char *name;
    const char *metadata;
    int64_t flags;
    int64_t n_children;
    struct ArrowSchema **children;
    struct ArrowSchema *dictionary;
    void (*release)(struct ArrowSchema *);
    void *private_data;
};
struct ArrowArray {
    int64_t length;
    int64_t null_count;
    int64_t offset;
    int64_t n_buffers;
    int64_t n_children;
    const void **buffers;
    struct ArrowArray **children;
    struct ArrowArray *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};
#endif
#ifndef ARROW_C_STREAM_INTERFACE
#define ARROW_C_STREAM_INTERFACE
struct ArrowArrayStream {
    int (*get_schema)(struct ArrowArrayStream *, struct ArrowSchema *out);
    int (*get_next)(struct ArrowArrayStream *, struct ArrowArray *out);
    const char *(*get_last_error)(struct ArrowArrayStream *);
    void (*release)(struct ArrowArrayStream *);
    void *private_data;
};
#endif

const char *brw_last_error(void);

/* ---- encodings ---- */

enum {
    BRW_ENC_CONST = 0,    /* one value for every row */
    BRW_ENC_RAW = 1,      /* i64: offsets of 0, 1, 2, 4 or 8 bytes from one base; f64: 8 bytes */
    BRW_ENC_BITPACK = 2,  /* i64 only: FOR or DELTA blocks with patches (_bitpacked.h) */
    BRW_ENC_DECIMAL = 3,  /* f64 only: scaled integers with exceptions (_decimal.h) */
    BRW_ENC_DICT = 4,     /* kid 0: codes (i64), kid 1: sorted distinct values */
    BRW_ENC_RLE = 5,      /* kid 0: run ends (i64), kid 1: run values */
    BRW_ENC_SPARSE = 6,   /* one frequent value; kid 0: positions (i64) of the others, kid 1: them */
    BRW_ENC_STR_RAW = 7,  /* strings: kid 0: n + 1 offsets (i64), then the bytes */
    BRW_ENC_FSST = 8,     /* strings: symbol table, kid 0: n + 1 offsets into the compressed bytes */
    BRW_ENC_SCALE = 9,    /* i64: base + factor * the values of kid 0, which is RAW or BITPACK */
    BRW_ENC_FRONT = 10,   /* not a node: the shared prefixes in a DICT of strings, for `disable` */
    BRW_ENC_ZSTD = 11,    /* strings: frames of zstd, kid 0: n + 1 offsets into the text */
    BRW_ENC_COUNT = 12
};

/* ---- writing ---- */

typedef struct brw_file brw_file;          /* an open file, or a table in memory */
typedef struct brw_writer brw_writer;

typedef struct {
    uint32_t rg_rows;     /* rows in a row group, a multiple of 1,024; 0 = 131,072 */
    int32_t max_depth;    /* levels below the root an encoding may cascade; -1 = 2 */
    uint32_t disable;     /* bit (1 << BRW_ENC_x) forbids an encoding; RAW and STR_RAW stay allowed */
    int32_t nthreads;     /* threads that encode the columns of a row group; 0 = all cores */
    int32_t text;         /* BRW_TEXT_*: where text is compressed with zstd */
    const int32_t *col_text;   /* a BRW_TEXT_* for each column of the schema, in place of `text`; NULL = `text` for all.
                                * It has no effect on columns without strings. brw_writer_open copies them. */
} brw_write_opts;

/* zstd makes text smaller than FSST does, and takes 2 to 4 times as long to decompress. A file with
 * zstd needs a library that knows version 2 of the format. */
enum {
    BRW_TEXT_FAST = 0,    /* nowhere, the default */
    BRW_TEXT_AUTO = 1,    /* in dictionaries, where it saves 15% of the text or more against FSST */
    BRW_TEXT_SMALL = 2    /* wherever the strings take 10% less than otherwise, at a higher level of zstd */
};

/* `schema` is a struct ("+s"). Column types: ints and uints of 8 to 64 bits, float, double, decimal,
 * bool, utf8, binary, date32, date64, time, timestamp, duration and null. Others are refused. `opts`
 * may be NULL. The caller keeps `schema` and releases it.
 *
 * A decimal is stored as an integer, the value times 10^scale: 12.50 with two digits behind the point is
 * 1250. This integer must fit into int64, whatever the precision of the type is. Up to 18 digits always
 * do. brw_writer_write refuses larger ones. The scale is 0 to 38. A file with decimals or a column of
 * type null needs a library that knows version 3 of the format.
 *
 * `w` gets the writer, or NULL after an error. It is not the result, so that a caller who is interrupted in this call still has it. */
int brw_writer_open(brw_writer **w, const char *path, const struct ArrowSchema *schema, const brw_write_opts *opts);

/* The same without a file: with `path` NULL, brw_writer_open keeps all in memory, and this ends the writing in place of brw_writer_close.
 * It frees `w`, also after an error. `f` gets the table, or NULL. It can do all that a file can, and brw_close frees its memory.
 * Example: the groups of one query become a table, and the next query joins with it. */
int brw_writer_table(brw_writer *w, brw_file **f);

/* Continue the file at `path`: it gets the rows that are written now behind its own. `schema` must have the columns of
 * the file, in the same order and of the same types, and opts->rg_rows must be 0 or that of the file.
 *
 * Every row group but the last is full, so a last one that is not full has to be written anew. `tail` gets its rows and
 * `tail_schema` its columns, and the caller writes them first, together with the new rows. Without such rows, `tail` has the
 * length 0. Example: a file of 300,000 rows with groups of 131,072 gives the last 37,856 in `tail`. The caller then writes groups
 * of 131,072 from these and the new rows. brw_writer_close refuses to make a file that has fewer rows than before.
 * Text in `tail` always has the layout of views, "vu" or "vz". So give a `schema` with views, or change the layout before you write it.
 *
 * As with a new file, all is written next to `path`, and takes its place in brw_writer_close. Until then, and after
 * brw_writer_abort, the old file is there as it was. Whoever has it open keeps the old rows. Its full row groups are not read or
 * encoded again. Their bytes are copied, or shared with the old file where the file system can do that, as APFS, XFS and Btrfs can.
 *
 * Two of these for one path go one after the other: the second one waits here until the first is closed. So a thread that has
 * one must not open another one for the same path. A signal can end this waiting with an error (EINTR). brw_writer_close gives an error if
 * the file at `path` is another one by then.
 *
 * The new file is written in a folder that only this user may enter. It keeps the owner, the group, the mode and the access list
 * of the old one, as far as this process may set them. Where it may not, others get fewer rights and never more. */
int brw_writer_append(brw_writer **w, const char *path, const struct ArrowSchema *schema, const brw_write_opts *opts,
                      struct ArrowArray *tail, struct ArrowSchema *tail_schema);

uint32_t brw_writer_rg_size(const brw_writer *w);              /* rows in every group but the last */

/* Write one row group: a struct array of 1 to rg_rows rows. Every group but the last must have
 * exactly rg_rows rows, so that a row number names its group by division. The caller keeps `batch`
 * and releases it. */
int brw_writer_write(brw_writer *w, const struct ArrowArray *batch);

/* Write the footer, close the file and free `w`, also after an error. The file appears at `path`
 * only now. Until then it is next to it, under a name of its own that ends in ".tmp", and what was
 * at `path` stays as it was. With two writers of brw_writer_open for one path, the last to close wins. The data is
 * not forced to the disk: after a loss of power the file may be damaged. */
int brw_writer_close(brw_writer *w);

/* Give up: remove the unfinished file and free `w`. For a caller whose data ended with an error. */
void brw_writer_abort(brw_writer *w);

/* ---- reading ---- */

/* With flags = 0, a column chunk is compared with its checksum before its first use, so before any of
 * its values goes out. When it matched, it is not compared again until brw_drop_cache. brw_open always
 * checks the footer, with the zone maps and names in it. */
#define BRW_OPEN_NO_VERIFY 2   /* do not check the chunks: a damaged one may give wrong values without an error */
#define BRW_OPEN_VERIFY 0      /* the old name of the default. It was 1, which has no effect now */

brw_file *brw_open(const char *path, int flags);
/* Several files as one table: first the rows of paths[0], then those of paths[1], and so on. Every function takes it like a
 * single file. Its row groups are those of the files, one file after the other. A row group that is the last of its
 * file may be shorter than others that follow it. All files must have the same columns, in the same order and of
 * the same types. A path that is there twice gives its rows twice. */
brw_file *brw_open_many(const char *const *paths, uint32_t npaths, int flags);
void brw_close(brw_file *f);
/* Drop every opened chunk, so that the next use checks and parses it again. For benchmarks. No other call may
 * run on `f` meanwhile. Arrays and streams made from `f` stay valid: while there are any, the memory
 * of the chunks is kept, until a later call or until the file is closed. It also counts for the limit
 * of text that a file keeps. */
void brw_drop_cache(brw_file *f);

uint64_t brw_num_rows(const brw_file *f);
uint32_t brw_num_cols(const brw_file *f);
uint32_t brw_num_rgs(const brw_file *f);
uint32_t brw_rg_size(const brw_file *f);                      /* rows in every group but the last; with several files, no group has more */
uint32_t brw_rg_rows(const brw_file *f, uint32_t rg);         /* rows in this group; 0 when there is none with this number */
const char *brw_col_name(const brw_file *f, uint32_t col);
const char *brw_col_format(const brw_file *f, uint32_t col);  /* Arrow format string */
int brw_col_index(const brw_file *f, const char *name);       /* -1 when there is none */
uint64_t brw_chunk_bytes(const brw_file *f, uint32_t rg, uint32_t col);
/* The encoding tree of a chunk as text, such as "dict[23](bitpack, fsst)". Returns its length. */
int brw_describe(brw_file *f, uint32_t rg, uint32_t col, char *out, size_t cap);
/* Check all of the file as it is now: every checksum, and that the bytes without one are what they
 * should be. So a change of any single byte is an error. */
int brw_verify(brw_file *f);

/* ---- predicates ---- */

enum {
    BRW_OP_GT = 0, BRW_OP_GE = 1, BRW_OP_LT = 2, BRW_OP_LE = 3, BRW_OP_EQ = 4, BRW_OP_NE = 5,
    BRW_OP_BETWEEN = 6,      /* v[0] <= x <= v[1] */
    BRW_OP_IN = 7,           /* x is one of v[0 .. nvals) */
    BRW_OP_PREFIX = 8,       /* strings: x starts with v[0] */
    BRW_OP_CONTAINS = 9,     /* strings: v[0] is somewhere in x */
    BRW_OP_NOT_CONTAINS = 10,
    BRW_OP_IS_NULL = 11,
    BRW_OP_NOT_NULL = 12,
    /* These join conditions, and use only `op` and `nvals`. */
    BRW_OP_AND = 13,         /* the `nvals` conditions before it all hold */
    BRW_OP_OR = 14,          /* one or more of them hold */
    BRW_OP_NOT = 15,         /* the one before it does not hold; `nvals` is 1 */
    BRW_OP_TRUE = 16         /* a comparison of values that are calculated for each row: see `expr` */
};

typedef struct {
    const uint8_t *p;
    uint64_t len;
} brw_bytes;

#define BRW_MAX_NESTED 100

/* One condition on one column, or an operation that joins the conditions before it. An array of them is
 * in postfix order, and what is left at its end must all hold. Example: (a or b) and not c is a, b,
 * OR 2, c, NOT 1. AND and OR may be nested BRW_MAX_NESTED deep.
 *
 * A null value satisfies no comparison and not its opposite either: "not (x > 5)" leaves out the rows
 * where x is null, as "x > 5" does. So it is in SQL. Only IS_NULL and NOT_NULL speak of nulls, and each
 * is the opposite of the other. Floats compare as IEEE 754 does. Of the comparisons, a NaN satisfies only
 * NE, and so it satisfies the opposite of all others: "not (x > 5)" is true for a NaN.
 *
 * The constants are in the array of the column's class: i64 for integers, bool, date and time (uint64 as
 * its bit pattern) and decimals (times 10^scale), f64 for float and double, str for strings.
 *
 * TRUE compares two columns, or values that are calculated from columns of this table. It uses only `expr`, an expression whose
 * last step is a BRW_X_CMP. Example: shipped > promised + 7 is COL shipped, TYPE l, COL promised, TYPE l, DEC 7, ADD, CMP GT. No
 * step of it may name another table, or be AND or OR, and it may read 64 columns. When one of the two values is null, neither the
 * condition nor its opposite holds. An IF in it has conditions, and these may be TRUE again, up to 32 deep. */
typedef struct {
    int32_t col;
    int32_t op;
    int32_t nvals;
    int32_t nexpr;
    const int64_t *i64;
    const double *f64;
    const brw_bytes *str;
    const struct brw_expr *expr;
} brw_pred;

/* ---- results as Arrow data ---- */

/* How string columns are exported. */
enum {
    BRW_STR_VIEW = 0,   /* utf8_view / binary_view: 16-byte views; dictionary values are not copied per row */
    BRW_STR_UTF8 = 1,   /* utf8 / binary: 32-bit offsets and bytes */
    BRW_STR_DICT = 2,   /* dictionary<uint32, utf8> where the chunk has a dictionary; same schema for all chunks */
    BRW_STR_AUTO = 3    /* for each column DICT or VIEW. DICT where the rows share few strings: at most 2 bytes of the file for
                         * each row, in all of the table and in each row group that is not much smaller than the largest one.
                         * With more than 4 MB in a row group it is VIEW */
};

/* A stream with one batch for each row group, of the columns `cols` (all when ncols < 0) of the
 * rows that satisfy the conditions. Row groups are pruned by their zone maps. The stream decodes
 * ahead on `nthreads` threads (0 = all cores, 1 = none) and delivers batches in file order. It
 * keeps its own reference to the file, so `f` may be closed before the stream is released. */
int brw_scan(brw_file *f, const int32_t *cols, int32_t ncols, const brw_pred *preds, int32_t npreds,
             int strings, int nthreads, struct ArrowArrayStream *out);

/* The rows numbered rows[0 .. nrows), in that order, as one struct array and its schema. Reads
 * only the blocks that hold them. */
int brw_take(brw_file *f, const int32_t *cols, int32_t ncols, const int64_t *rows, size_t nrows,
             int strings, int nthreads, struct ArrowArray *out, struct ArrowSchema *out_schema);

/* One column to sort by. Without flags, the smallest value comes first and nulls come last. */
#define BRW_ORDER_DESC 1          /* the largest value first; nulls still come last */
#define BRW_ORDER_NULLS_FIRST 2
typedef struct {
    int32_t col;
    int32_t flags;
} brw_order;

/* Of the rows that satisfy the conditions, sorted by order[0], then by order[1] and so on, the numbers of
 * the first n, for brw_take. Rows that are equal in all these columns keep their order in the file, so
 * without any column these are the first n in the file. Of floats, a NaN is the largest, and 0 equals
 * -0. Strings go by their bytes.
 *
 * Returns how many there are, n or fewer, or -1. `rows` has room for n numbers. Row groups and blocks whose
 * bounds show that they cannot be among the first n are not read. The rows that it keeps grow with n and not
 * with the file. The chunks that it opens stay open until brw_drop_cache, as with brw_query. */
int64_t brw_top(brw_file *f, const brw_pred *preds, int32_t npreds, const brw_order *order, int32_t norder,
                int64_t n, int nthreads, int64_t *rows);

/* ---- queries ---- */

enum {
    BRW_AGG_COUNT_STAR = 0, BRW_AGG_COUNT = 1, BRW_AGG_SUM = 2, BRW_AGG_MIN = 3, BRW_AGG_MAX = 4, BRW_AGG_AVG = 5,
    BRW_AGG_COUNT_DISTINCT = 6    /* how many different values a column has, without null. 0 and -0 are one, and all NaNs are one */
};

/* An aggregate or a group key reads one column, or a value that is calculated for each row: an expression in
 * postfix order. Example: price * (1 - discount) is COL price, DEC 1, COL discount, SUB, MUL.
 *
 * Arithmetic on integers and decimals is exact, in int64, unless a float takes part in it: a float column, a
 * CONST, or a DIV. Then + and - have the larger scale of their two sides, and * has the sum of both. It is an
 * error when a row needs more than int64 on the way, when the result has more than 38 digits behind the
 * point, or when the two sides of + or - differ by more than 18 of them. What a float takes part in is
 * computed in float64, down to its columns: in a * b + 0.5, the product too.
 *
 * A row is null when a value that it needs is null. IF needs only the value that it chooses. An error in the
 * other one, such as a product beyond int64, does not count. */
enum {
    BRW_X_COL = 0, BRW_X_CONST = 1, BRW_X_ADD = 2, BRW_X_SUB = 3, BRW_X_MUL = 4, BRW_X_DIV = 5,
    BRW_X_DEC = 6,        /* a decimal constant: i64 divided by 10^col */
    BRW_X_NULL = 7,
    /* The integer before it, divided by i64 > 0, and what is left over. With col = 0 the quotient is rounded
     * down, and with col = 1 toward 0: -7 by 2 is -4 and leaves 1, or it is -3 and leaves -1. */
    BRW_X_IDIV = 8, BRW_X_MOD = 9,
    /* Days since 1970-01-01 to months since 1970-01, and such a month to its first day. With these, IDIV and
     * MOD, all parts of a date are arithmetic: the year is 1970 plus the months divided by 12. */
    BRW_X_MONTHS = 10, BRW_X_MONTH_START = 11,
    BRW_X_BYTES = 12, BRW_X_CHARS = 13,         /* the length of the string before it, in bytes or code points */
    /* Of the two values before it, the first where the conditions hold, or else the second. With col = 1 it is the other way round.
     * So a long CASE needs no more than two values at once: the last value, the one before it, IF, the one before that, IF.
     * When one of the two values is an IF again, that one goes first, for the same reason.
     * The conditions are tested for all rows that satisfy those on their own table. So a number in them that does not fit is an error
     * also when a join or `where` leaves the row out. */
    BRW_X_IF = 14,
    BRW_X_STR = 15,       /* the string constant `str` */
    /* The value before it as one of the type `type`, an Arrow format string. An integer can become any type that
     * is stored as one, but not a uint64. It is an error when it does not fit. A date or a time becomes the
     * integer that is stored, or the other way around. INT64_MAX and -INT64_MAX, or the same of int32 for a
     * date, are "infinity" to some databases, and an error here. "g" makes a number a float64. */
    BRW_X_TYPE = 16,
    /* Compare the two values before it, in the way that `col` names: BRW_OP_GT to BRW_OP_NE. The result is 1 or 0. Both are numbers,
     * strings, or values of the same type. Floats compare as IEEE 754 does, or if `i64` is 1, as in most databases: NaN is larger than all
     * other numbers and equal to itself. */
    BRW_X_CMP = 17,
    /* Whether both of the two values before it are other than 0, or one or more of them. A null counts as 0 here, so that the result
     * is never null. */
    BRW_X_AND = 18, BRW_X_OR = 19
};
typedef struct brw_expr {
    int32_t op;
    int32_t col;              /* of COL; the scale of DEC, 0 to 38; how IDIV and MOD round; which value IF takes; how CMP compares */
    double value;             /* of CONST */
    int64_t i64;              /* of DEC, IDIV and MOD; 1 for a CMP where NaN is the largest number */
    brw_bytes str;            /* of STR */
    const char *type;         /* of TYPE */
    const brw_pred *preds;    /* of IF: as in brw_query, on columns of one table */
    int32_t npreds;
    int32_t table;            /* of COL and IF: which table has the columns, as in brw_key */
} brw_expr;

typedef struct {
    int32_t kind;
    int32_t col;              /* -1 for COUNT_STAR, and when `expr` is used */
    const brw_expr *expr;     /* NULL when `col` is used */
    int32_t nexpr;
    int32_t table;            /* of `col`: as in brw_key */
} brw_agg;

/* A group key: a column, or a value that is calculated for each row. */
typedef struct {
    int32_t table;            /* of `col`: 0 for the fact table, which is `file` of the query, and i for joins[i - 1] */
    int32_t col;              /* -1 when `expr` is used */
    const brw_expr *expr;     /* NULL when `col` is used */
    int32_t nexpr;
    int32_t pad;
} brw_key;

/* Another table that is joined to the fact table, or to one that was joined before. Its rows are those that satisfy `preds`.
 * Two rows match when `col` of that table equals `key` of this one. These are integers, booleans, decimals of the same scale, times
 * of the same kind and unit, both with a time zone or both without, or strings. A null matches nothing.
 *
 * With `nmore`, more pairs of columns must be equal: more[2 * i] is a column of that table, and more[2 * i + 1] one of this table. There
 * can be up to 16 pairs, in any order. Numbers are packed into one key of up to 62 bits. When there are strings, or numbers that do not
 * fit, the key is a hash of all pairs, and the pairs are compared for each match. This needs an INNER join that is not below a join of
 * another kind. NOT_IN takes only one pair.
 *
 * A table that is joined to a joined one is merged into it. The query fails when this repeats its rows so often
 * that they would need more than 256 MB.
 *
 * Example: orders have the number of a customer, and customers have that of a country. To group orders by the name of the country,
 * joins[0] has the customers with table = 0, and joins[1] the countries with table = 1. */
enum {
    BRW_JOIN_INNER = 0,       /* a row is repeated for each match, and goes when there is none */
    BRW_JOIN_LEFT = 1,        /* the same, but without a match it stays, and the columns of this table are null */
    BRW_JOIN_SEMI = 2,        /* a row stays once when it has a match. The columns of this table cannot be used, as in the two below */
    BRW_JOIN_ANTI = 3,        /* a row stays when it has no match */
    BRW_JOIN_NOT_IN = 4       /* the same as SQL has it for NOT IN (SELECT ...): if this table has a null, no row stays. Otherwise
                               * a null of `col` goes, unless this table has no rows at all */
};
typedef struct {
    brw_file *file;
    const brw_pred *preds;
    int32_t npreds;
    int32_t kind;             /* BRW_JOIN_* */
    int32_t table;            /* 0 for the fact table, or i for joins[i - 1], which must come before this one */
    int32_t col;              /* a column of that table */
    int32_t key;              /* a column of `file` */
    int32_t nmore;
    const int32_t *more;
} brw_join;

/* Switches that turn off one idea each, to measure what it is worth. */
#define BRW_Q_NO_ZONEMAP 1    /* do not skip row groups by minimum and maximum; bounds of blocks stay in use */
#define BRW_Q_NO_PUSHDOWN 2   /* decode a column before comparing it */
#define BRW_Q_NO_LATE 4       /* decode every needed column for all rows before filtering */
#define BRW_Q_NO_DICT_GROUP 8 /* hash decoded values instead of using dictionary codes as groups */

/* SELECT keys, aggs FROM file [JOIN ...] WHERE preds AND where GROUP BY keys ORDER BY order LIMIT limit.
 *
 * The rows of `file` are read one after the other, and what is needed of the joined tables stays in memory. So `file` is best the
 * largest one.
 *
 * `where` is for conditions that need several tables: an expression whose last step is a CMP, an AND, an OR, or an IF between 1 and 0. What
 * an AND or an OR joins is such an expression again. It is tested for the rows that the joins leave, and those stay for which it is 1.
 * Example: (a.x = 1 and b.y = 2) or a.z < b.w is IF with the condition a.x = 1 between DEC 1 and DEC 0, the same with b.y = 2, AND,
 * COL a.z, COL b.w, CMP LT, OR. What needs only one table is better in `preds`, or in those of its join: there it leaves out rows before
 * they are read. */
typedef struct {
    brw_file *file;
    const brw_pred *preds;
    int32_t npreds;
    int32_t nkeys;
    const brw_key *keys;
    const brw_agg *aggs;
    int32_t naggs;
    int32_t norder;
    const brw_order *order;     /* `col` is an output column: the keys come first, then the aggregates. Groups that are equal go by their keys */
    int64_t limit;        /* -1 = all */
    const brw_join *joins;
    int32_t njoins;
    int32_t nthreads;     /* 0 = all cores */
    uint32_t flags;       /* BRW_Q_* */
    int32_t nwhere;
    const brw_expr *where;
} brw_query;

/* What a query touched. */
typedef struct {
    uint64_t rows_scanned;     /* rows of the row groups that were not pruned */
    uint64_t rows_passed;      /* rows that satisfied the predicates (before the joins) */
    uint64_t rgs_total;
    uint64_t rgs_pruned;       /* by the zone maps in the footer: no byte of them is read */
    uint64_t bytes_touched;    /* file size of the column chunks that were used */
} brw_query_stats;

/* The result as one struct array: keys k0, k1, ... in their column's type, then aggregates a0,
 * a1, ...: COUNT and COUNT_DISTINCT int64; SUM int64 for integers (an overflow is an error), decimal(38, scale) for
 * decimals, and float64 for floats; MIN and MAX the column's type; AVG float64. A calculated value has the type
 * that TYPE gave it, or that of the column when IF chose it. Otherwise it is an int64, a decimal(38, scale), a
 * float64 or a string. `stats` may be NULL. */
int brw_query_run(const brw_query *q, struct ArrowArray *out, struct ArrowSchema *out_schema, brw_query_stats *stats);

#ifdef __cplusplus
}
#endif
#endif
