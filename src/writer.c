/* The writer: Arrow arrays in, encoded column chunks and the footer out. */
#include "format.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/acl.h>
#include <sys/clonefile.h>
#else
#include <sys/xattr.h>
#ifndef FICLONE
#define FICLONE _IOW(0x94, 9, int)
#endif
#endif

/* The deepest cascade: every leaf may need one more level, and node.c opens 8. */
#define MAX_DEPTH 6

/* How the Arrow buffers of a column are laid out. */
enum { SRC_FIXED, SRC_BOOL, SRC_OFFSETS32, SRC_OFFSETS64, SRC_VIEWS };

typedef struct {
    brw_col col;               /* its name and format are owned */
    int src;
    int text;                  /* BRW_TEXT_* */
    brw_buf buf;               /* the chunk of the row group being written */
    uint32_t version;          /* that the chunk needs */
    rec_chunk rec;
    bool failed;
    char error[300];
} wcol;

/* Memory of one worker, kept from one row group to the next. */
typedef struct {
    void *values;              /* uint64_t or brw_sv, for a full row group */
    uint64_t *valid;           /* whole blocks of words */
} scratch;

struct brw_writer {
    FILE *out;
    brw_buf memory;            /* without a path, all goes here */
    char *path;                /* or NULL */
    char name[BRW_PATH_SHOWN]; /* the path for messages */
    char *tmp;                 /* the file that is written, or NULL as long as there is none */
    char *folder;              /* that it is in, when an old file is continued */
    uint64_t at;               /* bytes written */
    uint64_t rows;
    uint32_t rg_rows, ncols, nrgs;
    uint32_t version;          /* that the types and the chunks so far need */
    uint32_t head_version;     /* the one that the file has in front now */
    int nthreads;
    brw_enc_opts enc;          /* without `text`, which each column has */
    wcol *cols;
    scratch *scratch;          /* one for each worker */
    int workers;
    brw_buf chunks;            /* rec_chunk of every chunk so far */
    int old;                   /* the file that is continued, open and locked, or -1 */
    uint64_t old_rows;
    bool failed;
    char error[400];           /* the first error: the file cannot be finished after it */
};

/* ---- opening ---- */

/* The type as it is stored: the variants of a string type differ in memory only. */
static const char *stored_format(const char *format, int *src)
{
    static const struct { char given[4], stored[2]; int src; } VARIANTS[] = {
        { "u", "u", SRC_OFFSETS32 }, { "z", "z", SRC_OFFSETS32 }, { "U", "u", SRC_OFFSETS64 },
        { "Z", "z", SRC_OFFSETS64 }, { "vu", "u", SRC_VIEWS },    { "vz", "z", SRC_VIEWS },
        { "b", "b", SRC_BOOL },
    };
    for (size_t i = 0; i < sizeof VARIANTS / sizeof *VARIANTS; i++) {
        if (strcmp(format, VARIANTS[i].given) != 0) continue;
        *src = VARIANTS[i].src;
        return VARIANTS[i].stored;
    }
    *src = SRC_FIXED;
    return format;
}

static int add_column(wcol *c, const struct ArrowSchema *s, uint32_t i)
{
    if (!s || !s->format) return brw_fail("column %u has no type", i);
    const char *name = s->name ? s->name : "";
    if (s->dictionary) return brw_fail("column '%.80s' is dictionary-encoded; decode it first", name);
    const char *format = stored_format(s->format, &c->src);
    brw_col parsed;            /* c->col owns its strings, so it must not see the caller's */
    if (brw_col_parse(format, &parsed)) return brw_fail("column '%.80s': the Arrow type '%.80s' is not supported", name, s->format);
    c->col = parsed;
    c->col.name = strdup(name);
    c->col.format = strdup(format);
    return c->col.name && c->col.format ? 0 : brw_fail("out of memory");
}

static bool known_text(int text) { return text >= BRW_TEXT_FAST && text <= BRW_TEXT_SMALL; }

static void writer_free(brw_writer *w)
{
    if (w->out) fclose(w->out);
    if (w->old >= 0) {
        flock(w->old, LOCK_UN);        /* a forked child may have it, too, and closing it here would not be enough */
        close(w->old);
    }
    for (uint32_t c = 0; w->cols && c < w->ncols; c++) {
        free((char *)w->cols[c].col.name);
        free((char *)w->cols[c].col.format);
        brw_buf_free(&w->cols[c].buf);
    }
    for (int i = 0; w->scratch && i < w->workers; i++) {
        free(w->scratch[i].values);
        free(w->scratch[i].valid);
    }
    free(w->cols);
    free(w->scratch);
    free(w->path);
    free(w->tmp);
    free(w->folder);
    brw_buf_free(&w->chunks);
    brw_buf_free(&w->memory);
    free(w);
}

static int put(brw_writer *w, const void *p, size_t n)
{
    if (!w->path) {
        brw_buf_put(&w->memory, p, n);
        if (w->memory.oom) return brw_fail("out of memory");
    } else if (n && fwrite(p, 1, n, w->out) != n) return brw_fail("%s: %s", w->name, strerror(errno));
    w->at += n;
    return 0;
}

/* `path` is kept as long as the writer lives. */
static int set_path(brw_writer *w, char *path, const char *given)
{
    w->path = path;
    brw_copy_path(w->name, path ? path : given);
    return path ? 0 : brw_fail("%s: %s", w->name, strerror(errno));
}

/* Create the file to write to, next to `path`. No other writer has it, and it was not there before. */
static int create_tmp(brw_writer *w)
{
    size_t cap = strlen(w->path) + 40;
    char *tmp = malloc(cap);
    if (!tmp) return brw_fail("out of memory");
    int fd;
    unsigned k = 0;
    do {
        snprintf(tmp, cap, "%s.%ld-%u.tmp", w->path, (long)getpid(), k++);
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    } while (fd < 0 && errno == EEXIST);
    if (fd >= 0) w->tmp = tmp;
    if (fd >= 0 && (w->out = fdopen(fd, "wb"))) return 0;
    brw_fail("%s: %s", w->name, strerror(errno));
    if (fd >= 0) close(fd);
    else free(tmp);
    return -1;
}

/* All but the file. */
static int writer_init(brw_writer *w, const struct ArrowSchema *schema, const brw_write_opts *o)
{
    if (!schema->format || strcmp(schema->format, "+s") != 0) return brw_fail("the schema of a table must be a struct");
    if (schema->n_children < 0 || schema->n_children > INT32_MAX) return brw_fail("%lld columns", (long long)schema->n_children);
    w->rg_rows = o && o->rg_rows ? o->rg_rows : BRW_DEFAULT_RG;
    if (w->rg_rows % BRW_BLOCK || w->rg_rows > BRW_MAX_RG)
        return brw_fail("a row group of %u rows; it must be a multiple of %d, up to %u", w->rg_rows, BRW_BLOCK, BRW_MAX_RG);
    w->enc.depth = !o || o->max_depth == -1 ? 2 : o->max_depth;
    if (w->enc.depth < 0 || w->enc.depth > MAX_DEPTH) return brw_fail("max_depth is %d; it must be 0 to %d, or -1", w->enc.depth, MAX_DEPTH);
    w->enc.disable = o ? o->disable & ((1u << BRW_ENC_COUNT) - 1) & ~(1u << BRW_ENC_RAW | 1u << BRW_ENC_STR_RAW) : 0;
    int text = o ? o->text : BRW_TEXT_FAST;
    if (!known_text(text)) return brw_fail("unknown profile %d for text", text);
    w->nthreads = o ? o->nthreads : 0;
    w->workers = brw_workers(w->nthreads);

    w->cols = calloc(brw_max((size_t)schema->n_children, 1), sizeof *w->cols);
    w->scratch = calloc((size_t)w->workers, sizeof *w->scratch);
    if (!w->cols || !w->scratch) return brw_fail("out of memory");
    w->ncols = (uint32_t)schema->n_children;
    w->version = 1;
    for (uint32_t c = 0; c < w->ncols; c++) {
        if (add_column(&w->cols[c], schema->children[c], c)) return -1;
        w->cols[c].text = o && o->col_text ? o->col_text[c] : text;
        if (!known_text(w->cols[c].text)) return brw_fail("column '%.80s': unknown profile %d for text", w->cols[c].col.name, w->cols[c].text);
        if (w->cols[c].col.is_dec || w->cols[c].col.is_null) w->version = 3;
    }
    return 0;
}

static int start_new(brw_writer *w, const char *path)
{
    if (!path) brw_copy_path(w->name, BRW_IN_MEMORY);
    else if (set_path(w, strdup(path), path) || create_tmp(w)) return -1;
    uint32_t head[FILE_HEAD / 4] = { MAGIC, w->version };       /* `finish` corrects the version */
    w->head_version = w->version;
    return put(w, head, sizeof head);
}

static brw_writer *writer_new(void)
{
    brw_writer *w = calloc(1, sizeof *w);
    if (w) w->old = -1;
    else brw_fail("out of memory");
    return w;
}

#ifdef __APPLE__
static bool no_lists(void) { return errno == ENOTSUP || errno == EOPNOTSUPP || errno == EINVAL; }      /* what the file system says that has none */

/* For a path, or for an open file when `path` is NULL. */
static int clear_list(const char *path, int fd)
{
    acl_t none = acl_init(1);
    if (!none) return -1;
    int bad = path ? acl_set_file(path, ACL_TYPE_EXTENDED, none) : acl_set_fd_np(fd, none, ACL_TYPE_EXTENDED);
    bad = bad && !no_lists() ? -1 : 0;
    acl_free(none);
    return bad;
}
#endif

/* Remove what was written so far. */
static void drop_tmp(brw_writer *w)
{
    if (w->out) fclose(w->out);        /* on NFS an open file stays in its folder */
    w->out = NULL;
#ifdef __APPLE__
    if (w->tmp) clear_list(w->tmp, -1);        /* it may say that nobody removes the file */
#endif
    if (w->tmp) unlink(w->tmp);
    if (w->folder) rmdir(w->folder);
}

static int writer_failed(brw_writer *w)
{
    drop_tmp(w);
    writer_free(w);
    return -1;
}

int brw_writer_open(brw_writer **out, const char *path, const struct ArrowSchema *schema, const brw_write_opts *opts)
{
    brw_writer *w = writer_new();
    *out = NULL;
    if (!w) return -1;
    if (writer_init(w, schema, opts) || start_new(w, path)) return writer_failed(w);
    *out = w;
    return 0;
}

/* ---- continuing a file ---- */

/* 1: `path` leads to this file, 0: to another one or to none, -1: that cannot be found out. */
static int same_file(int fd, const char *path)
{
    struct stat a, b;
    if (fstat(fd, &a)) return -1;
    if (stat(path, &b)) return errno == ENOENT ? 0 : -1;
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

/* Open the file and lock it. Who had it before may have put a new one at `path`. The lock would then be on a file that is gone. */
static int lock_old(brw_writer *w)
{
    for (int i = 0; i < 10000; i++) {      /* some file systems give a file another number each time */
        if ((w->old = open(w->path, O_RDWR | O_CLOEXEC)) < 0) return brw_fail("%s: %s", w->name, strerror(errno));
        if (flock(w->old, LOCK_EX)) return brw_fail("%s: it cannot be locked: %s", w->name, strerror(errno));
        int same = same_file(w->old, w->path);
        if (same) return same > 0 ? 0 : brw_fail("%s: %s", w->name, strerror(errno));
        flock(w->old, LOCK_UN);
        close(w->old);
        w->old = -1;
    }
    return brw_fail("%s: there is another file at this path each time", w->name);
}

static int check_schema(const brw_writer *w, const brw_file *f)
{
    if (w->ncols != brw_num_cols(f)) return brw_fail("%u columns, and %s has %u", w->ncols, w->name, brw_num_cols(f));
    for (uint32_t c = 0; c < w->ncols; c++) {
        const brw_col *a = &w->cols[c].col, *b = brw_file_col(f, c);
        if (brw_same_column(c, a->name, a->format, b->name, b->format, w->name)) return -1;
    }
    return 0;
}

/* The rows behind the last full row group. */
static int take_tail(const brw_writer *w, const brw_full *old, struct ArrowArray *tail, struct ArrowSchema *tail_schema)
{
    size_t n = (size_t)(w->old_rows - old->rows);
    int64_t *row = malloc(brw_max(n, 1) * sizeof *row);
    if (!row) return brw_fail("out of memory");
    for (size_t i = 0; i < n; i++) row[i] = (int64_t)(old->rows + i);
    int bad = brw_take(old->file, NULL, -1, row, n, BRW_STR_VIEW, w->nthreads, tail, tail_schema);
    free(row);
    return bad;
}

/* Create the file to write to, for a file that is continued. It gets a folder that only this user may enter. Without one, somebody
 * who may not read the old file could open the new one before it has the same rights, and read what is in it now and later.
 * It is empty, or a clone of the old file, which shares its bytes on the disk, where the file system can do that. */
static int create_private(brw_writer *w, bool *cloned)
{
    size_t cap = strlen(w->path) + 40;
    char *folder = malloc(cap);
    if (!folder) return brw_fail("out of memory");
    int bad;
    unsigned k = 0;
    do {
        snprintf(folder, cap, "%s.%ld-%u.tmp", w->path, (long)getpid(), k++);
        bad = mkdir(folder, 0700);
    } while (bad && errno == EEXIST);
    if (bad || chmod(folder, 0700)) {      /* the umask may take rights from this user, too */
        brw_fail("%s: %s", w->name, strerror(errno));
        if (!bad) rmdir(folder);
        free(folder);
        return -1;
    }
    w->folder = folder;
    if (!(w->tmp = malloc(cap + 4))) return brw_fail("out of memory");
    snprintf(w->tmp, cap + 4, "%s/new", folder);
#ifdef __APPLE__
    if (clear_list(folder, -1)) return brw_fail("%s: %s", w->name, strerror(errno));
    *cloned = fclonefileat(w->old, AT_FDCWD, w->tmp, CLONE_NOOWNERCOPY) == 0 && chmod(w->tmp, 0600) == 0;
#endif
    int fd = open(w->tmp, *cloned ? O_WRONLY | O_CLOEXEC : O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 || !(w->out = fdopen(fd, "wb"))) {
        brw_fail("%s: %s", w->name, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
#ifndef __APPLE__
    *cloned = ioctl(fd, FICLONE, w->old) == 0;
#endif
    return 0;
}

/* Give the new file the access list of the old one, which names single users and groups. 1: it has one, 0: it has none. */
static int same_list(int old, int new)
{
#ifdef __APPLE__
    acl_t list = acl_get_fd_np(old, ACL_TYPE_EXTENDED);
    if (!list) return errno == ENOENT || no_lists() ? clear_list(NULL, new) : -1;
    int bad = acl_set_fd_np(new, list, ACL_TYPE_EXTENDED);
    acl_free(list);
    return bad ? -1 : 1;
#else
    static const char NAME[] = "system.posix_acl_access";
    char list[4096];
    ssize_t n = fgetxattr(old, NAME, list, sizeof list);
    if (n >= 0) return fsetxattr(new, NAME, list, (size_t)n, 0) ? -1 : 1;
    if (errno != ENODATA && errno != ENOTSUP) return -1;
    return fremovexattr(new, NAME) && errno != ENODATA && errno != ENOTSUP ? -1 : 0;       /* it may have got one from its folder */
#endif
}

/* The new file gets the owner, the group, the access list and the mode of the old one. When this process may not give it to that
 * group, both this group and the others get only what both had before. Nobody may do more with the new file than with the old one. */
static int same_rights(int old, int new)
{
    struct stat a, b;
    if (fstat(old, &a)) return -1;
    if (fchown(new, a.st_uid, a.st_gid) && fchown(new, (uid_t)-1, a.st_gid)) errno = 0;     /* only the owner of the system may do all of this */
    if (fstat(new, &b)) return -1;
    int list = same_list(old, new);
    if (list < 0) return -1;
    mode_t mode = a.st_mode & 07777, both = list ? 0 : mode & mode >> 3 & 07;
    if (a.st_gid != b.st_gid) mode = (mode & 0700) | both << 3 | both;
    return fchmod(new, mode);
}

/* Start with the full row groups of the old file. */
static int keep_full(brw_writer *w, const brw_full *old)
{
    bool cloned = false;
    if (create_private(w, &cloned)) return -1;
    if (!cloned) {
        if (put(w, old->bytes, old->end)) return -1;
    } else if (ftruncate(fileno(w->out), (off_t)old->end) || fseeko(w->out, (off_t)old->end, SEEK_SET)) {
        return brw_fail("%s: %s", w->name, strerror(errno));
    }
    w->at = old->end;
    w->rows = old->rows;
    w->nrgs = old->rgs;
    w->head_version = old->version;
    w->version = brw_max(w->version, old->version);
    brw_buf_put(&w->chunks, old->chunks, (size_t)old->rgs * w->ncols * sizeof(rec_chunk));
    return w->chunks.oom ? brw_fail("out of memory") : 0;
}

static int start_old(brw_writer *w, const char *path, const brw_write_opts *o, struct ArrowArray *tail, struct ArrowSchema *tail_schema)
{
    brw_full old;
    /* What a link points to is continued, and not the link replaced by a file. */
    if (set_path(w, realpath(path, NULL), path) || lock_old(w) || brw_file_full(w->old, w->path, &old)) return -1;
    w->old_rows = brw_num_rows(old.file);
    int bad = check_schema(w, old.file);
    if (!bad && o && o->rg_rows && o->rg_rows != brw_rg_size(old.file))
        bad = brw_fail("row groups of %u rows, and %s has groups of %u", o->rg_rows, w->name, brw_rg_size(old.file));
    w->rg_rows = brw_rg_size(old.file);
    if (!bad && !(bad = keep_full(w, &old))) bad = take_tail(w, &old, tail, tail_schema);
    brw_close(old.file);
    return bad;
}

int brw_writer_append(brw_writer **out, const char *path, const struct ArrowSchema *schema, const brw_write_opts *opts,
                      struct ArrowArray *tail, struct ArrowSchema *tail_schema)
{
    *out = NULL;
    if (!path) return brw_fail("no path: a table in memory does not take more rows");
    brw_writer *w = writer_new();
    if (!w) return -1;
    if (writer_init(w, schema, opts) || start_old(w, path, opts, tail, tail_schema)) return writer_failed(w);
    *out = w;
    return 0;
}

/* ---- from Arrow to one array of values ---- */

/* The bits [from, from + n) of an Arrow bitmap, moved to bit 0, with zeros above n. Reads no byte
 * past the last bit. */
static void copy_bits(const uint8_t *src, size_t from, size_t n, uint64_t *out)
{
    src += from / 8;
    unsigned shift = from % 8;
    size_t bytes = (shift + n + 7) / 8, nw = brw_words(n);
    for (size_t i = 0; i < nw; i++) {
        uint64_t w = 0;
        size_t left = bytes - 8 * i;
        memcpy(&w, src + 8 * i, brw_min(left, 8));
        if (shift) w = w >> shift | (left > 8 ? (uint64_t)src[8 * i + 8] << (64 - shift) : 0);
        out[i] = w;
    }
    out[nw - 1] &= bm_tail_mask(n);
}

static inline bool bit_at(const uint64_t *words, size_t i) { return words[i / 64] >> (i % 64) & 1; }

/* The first set bit. There is one. */
static size_t first_bit(const uint64_t *words)
{
    size_t i = 0;
    while (words[i] == 0) i++;
    return i * 64 + (size_t)__builtin_ctzll(words[i]);
}

/* Give every null slot the value before it, and those before the first value that one. */
static void fill_nulls(uint64_t *v, const uint64_t *valid, size_t n)
{
    size_t first = first_bit(valid);
    for (size_t i = 0; i < first; i++) v[i] = v[first];
    for (size_t w = first / 64; w < brw_words(n); w++) {
        uint64_t null = ~valid[w];
        if (w == first / 64) null &= ~UINT64_C(0) << (first % 64);
        if (w == n / 64) null &= bm_tail_mask(n);
        for (; null; null &= null - 1) {
            size_t i = w * 64 + (size_t)__builtin_ctzll(null);
            v[i] = v[i - 1];
        }
    }
}

/* The low 8 bytes of n decimals that take `width` bytes each. The other bytes must repeat the sign, or else the
 * value needs more than int64. The slots of nulls may hold anything. `row` is the number of the first. */
static inline int narrow_decimals(const uint8_t *p, size_t width, size_t n, const uint64_t *valid, uint64_t row, uint64_t *restrict out)
{
    for (size_t at = 0; at < n; at += 64) {
        size_t m = brw_min(n - at, 64);
        uint64_t any = 0, wide = 0;
        for (size_t i = 0; i < m; i++) {
            uint64_t w[4] = { 0 }, sign;
            memcpy(w, p + (at + i) * width, width);
            sign = (uint64_t)((int64_t)w[0] >> 63);
            for (size_t k = 1; k < width / 8; k++) any |= w[k] ^ sign;
            out[at + i] = w[0];
        }
        if (any == 0) continue;
        for (size_t i = 0; i < m; i++) {
            uint64_t w[4] = { 0 };
            memcpy(w, p + (at + i) * width, width);
            for (size_t k = 1; k < width / 8; k++) wide |= (uint64_t)(w[k] != (uint64_t)((int64_t)w[0] >> 63)) << i;
        }
        if (valid) wide &= valid[at / 64];
        if (wide)
            return brw_fail("the decimal in row %llu is too large: it may have 18 digits in all, before and behind the point",
                            (unsigned long long)(row + at + (size_t)__builtin_ctzll(wide)));
    }
    return 0;
}

/* The n values from slot `from` on. Uses the Arrow buffer itself where it holds them already. `row` is the number
 * of the first in the file. NULL on error. */
static const uint64_t *gather_num(const wcol *c, const uint8_t *data, size_t from, size_t n, const uint64_t *valid, uint64_t row, uint64_t *out)
{
#define WIDEN(T, EXPR) do { \
        const uint8_t *p = data + from * sizeof(T); \
        for (size_t i = 0; i < n; i++) { T x; memcpy(&x, p + i * sizeof x, sizeof x); out[i] = (EXPR); } \
    } while (0)
    if (c->src == SRC_BOOL) {
        for (size_t i = 0; i < n; i++) out[i] = data[(from + i) / 8] >> ((from + i) % 8) & 1;
    } else if (c->col.width == 16) {
        if (narrow_decimals(data + from * 16, 16, n, valid, row, out)) return NULL;
    } else if (c->col.width == 32) {
        if (narrow_decimals(data + from * 32, 32, n, valid, row, out)) return NULL;
    } else if (c->col.width == 8) {
        const uint8_t *p = data + from * 8;
        if (c->col.xform == BRW_XF_U64) WIDEN(uint64_t, x ^ UINT64_C(1) << 63);
        else if (!valid && (uintptr_t)p % 8 == 0) return (const uint64_t *)p;
        else memcpy(out, p, n * 8);
    } else if (c->col.is_signed) {
        switch (c->col.width) {
        case 1: WIDEN(int8_t, (uint64_t)(int64_t)x); break;
        case 2: WIDEN(int16_t, (uint64_t)(int64_t)x); break;
        default: WIDEN(int32_t, (uint64_t)(int64_t)x); break;
        }
    } else {                   /* a float32 is its bits */
        switch (c->col.width) {
        case 1: WIDEN(uint8_t, x); break;
        case 2: WIDEN(uint16_t, x); break;
        default: WIDEN(uint32_t, x); break;
        }
    }
#undef WIDEN
    if (valid) fill_nulls(out, valid, n);
    return out;
}

static int string_at_offsets(const struct ArrowArray *a, size_t i, bool wide, brw_sv *out)
{
    int64_t start, end;
    const uint8_t *offsets = a->buffers[1], *data = a->buffers[2];
    if (wide) {
        memcpy(&start, offsets + 8 * i, 8);
        memcpy(&end, offsets + 8 * i + 8, 8);
    } else {
        int32_t o[2];
        memcpy(o, offsets + 4 * i, 8);
        start = o[0];
        end = o[1];
    }
    if (start < 0 || end < start || end - start > UINT32_MAX) return brw_fail("string %zu has offsets %lld and %lld", i, (long long)start, (long long)end);
    if (end > start && !data) return brw_fail("the buffer with the bytes is missing");
    *out = brw_sv_make(end > start ? data + start : NULL, (size_t)(end - start));
    return 0;
}

static int string_at_view(const struct ArrowArray *a, size_t i, brw_sv *out)
{
    struct { int32_t len; uint8_t prefix[4]; int32_t buffer, offset; } v;
    const uint8_t *at = (const uint8_t *)a->buffers[1] + 16 * i;
    memcpy(&v, at, 16);
    if (v.len < 0) return brw_fail("string %zu has the length %d", i, v.len);
    if (v.len <= 12) { *out = brw_sv_make(at + 4, (size_t)v.len); return 0; }
    /* Buffers: validity, views, any number with bytes, and the lengths of those. */
    int64_t nbytes = a->n_buffers - 3, len = 0;
    const uint8_t *lens = a->buffers[a->n_buffers - 1];
    if (v.buffer < 0 || v.buffer >= nbytes || v.offset < 0 || !a->buffers[2 + v.buffer] || !lens)
        return brw_fail("string %zu is in buffer %d of %lld", i, v.buffer, (long long)nbytes);
    memcpy(&len, lens + 8 * v.buffer, 8);
    if ((int64_t)v.offset + v.len > len) return brw_fail("string %zu ends after its buffer", i);
    *out = brw_sv_make((const uint8_t *)a->buffers[2 + v.buffer] + v.offset, (size_t)v.len);
    return 0;
}

/* The slots of nulls are not looked at: a view there may hold anything. */
static int gather_str(const wcol *c, const struct ArrowArray *a, size_t from, size_t n, const uint64_t *valid, brw_sv *out)
{
    size_t first = valid ? first_bit(valid) : 0;
    for (size_t i = first; i < n; i++) {
        if (valid && !bit_at(valid, i)) out[i] = out[i - 1];
        else if (c->src == SRC_VIEWS ? string_at_view(a, from + i, &out[i])
                                     : string_at_offsets(a, from + i, c->src == SRC_OFFSETS64, &out[i])) return -1;
    }
    for (size_t i = 0; i < first; i++) out[i] = out[first];
    return 0;
}

/* ---- zone maps ----
 *
 * The slot of a null repeats a value, so the bounds of all slots are the bounds of the values. */

static void zone_i64(const int64_t *v, size_t n, brw_zone *z)
{
    int64_t mn = v[0], mx = v[0];
    for (size_t i = 0; i < n; i++) {
        mn = v[i] < mn ? v[i] : mn;
        mx = v[i] > mx ? v[i] : mx;
    }
    unsigned falls = 0;
    for (size_t at = 1; at < n && !falls; at += BRW_BLOCK) {
        size_t end = brw_min(n, at + BRW_BLOCK);
        for (size_t i = at; i < end; i++) falls |= v[i] < v[i - 1];
    }
    z->min = (uint64_t)mn;
    z->max = (uint64_t)mx;
    z->flags = BRW_ZONE_VALID | (falls ? 0 : BRW_ZONE_SORTED);
}

#define LANES 8
static void zone_float(const uint64_t *v, size_t n, bool f32, brw_zone *z)
{
    double x[BRW_BLOCK], mn[LANES], mx[LANES], before = -INFINITY;
    size_t nans = 0;
    unsigned falls = 0;
    for (int j = 0; j < LANES; j++) { mn[j] = INFINITY; mx[j] = -INFINITY; }
    for (size_t at = 0; at < n; at += BRW_BLOCK) {
        size_t m = brw_min(n - at, BRW_BLOCK), i = 0;
        if (f32) for (size_t k = 0; k < m; k++) x[k] = brw_bits_f32(v[at + k]);
        else memcpy(x, v + at, m * 8);
        /* A NaN fails every comparison, so the bounds leave it out. */
        for (; i + LANES <= m; i += LANES)
            for (int j = 0; j < LANES; j++) {
                mn[j] = x[i + j] < mn[j] ? x[i + j] : mn[j];
                mx[j] = x[i + j] > mx[j] ? x[i + j] : mx[j];
            }
        for (; i < m; i++) {
            mn[0] = x[i] < mn[0] ? x[i] : mn[0];
            mx[0] = x[i] > mx[0] ? x[i] : mx[0];
        }
        for (i = 0; i < m; i++) nans += x[i] != x[i];
        falls |= x[0] < before;
        for (i = 1; i < m; i++) falls |= x[i] < x[i - 1];
        before = x[m - 1];
    }
    for (int j = 1; j < LANES; j++) {
        mn[0] = mn[j] < mn[0] ? mn[j] : mn[0];
        mx[0] = mx[j] > mx[0] ? mx[j] : mx[0];
    }
    if (nans < n) {
        z->min = brw_f64_bits(mn[0]);
        z->max = brw_f64_bits(mx[0]);
        z->flags = BRW_ZONE_VALID;
    }
    if (nans > 0) z->flags |= BRW_ZONE_NAN;
    else if (!falls) z->flags |= BRW_ZONE_SORTED;
}

static void zone_str(const brw_sv *v, size_t n, brw_zone *z)
{
    uint64_t mn = UINT64_MAX, mx = 0, before = 0;
    bool falls = false;
    for (size_t i = 0; i < n; i++) {
        uint64_t head;
        memcpy(&head, brw_sv_data(&v[i]), 8);      /* a short string has zeros behind it */
        head = __builtin_bswap64(head);
        mn = head < mn ? head : mn;
        mx = head > mx ? head : mx;
        if (!falls && i > 0) falls = head < before || (head == before && brw_sv_cmp(&v[i - 1], &v[i]) > 0);
        before = head;
    }
    z->min = mn;
    z->max = mx;
    z->flags = BRW_ZONE_VALID | (falls ? 0 : BRW_ZONE_SORTED);
}

/* ---- one column chunk ---- */

static void put_validity(brw_buf *out, const uint64_t *valid, size_t n)
{
    size_t nb = brw_blocks(n), at = out->len, own = 0;
    uint8_t *tags = brw_buf_grow(out, brw_align8(nb));
    if (!tags) return;
    memset(tags, 0, brw_align8(nb));
    for (size_t b = 0; b < nb; b++) {
        size_t len = brw_block_len(n, b), set = bm_count(valid + b * BRW_BLOCK_WORDS, len);
        tags[b] = set == len ? 0 : set == 0 ? 1 : 2;
        own += tags[b] == 2;
    }
    uint8_t *to = brw_buf_grow(out, own * BRW_BLOCK / 8);
    if (!to) return;
    tags = out->p + at;                            /* the buffer may have moved */
    for (size_t b = 0; b < nb; b++) {
        if (tags[b] != 2) continue;
        memcpy(to, valid + b * BRW_BLOCK_WORDS, BRW_BLOCK / 8);
        to += BRW_BLOCK / 8;
    }
}

static int check_child(const wcol *c, const struct ArrowArray *a, const struct ArrowArray *batch)
{
    if (!a || a->offset < 0 || a->length < batch->offset + batch->length)
        return brw_fail("the column is shorter than the batch");
    bool strings = c->col.cls == BRW_CLS_STR;
    if (c->col.is_null) return a->dictionary ? brw_fail("the array does not have the type of the schema") : 0;      /* it has no buffers */
    if (a->dictionary || !a->buffers || (c->src == SRC_VIEWS ? a->n_buffers < 3 : a->n_buffers != (strings ? 3 : 2)))
        return brw_fail("the array does not have the type of the schema");
    return 0;
}

/* Make sure that worker memory for a full row group exists. */
static int scratch_get(const brw_writer *w, scratch *s)
{
    size_t rows = brw_blocks(w->rg_rows) * BRW_BLOCK;
    if (!s->values) s->values = malloc(rows * sizeof(brw_sv));
    if (!s->valid) s->valid = malloc(rows / 8);
    return s->values && s->valid ? 0 : brw_fail("out of memory");
}

static int encode_chunk(const brw_writer *w, wcol *c, const struct ArrowArray *a, const struct ArrowArray *batch, scratch *s)
{
    if (check_child(c, a, batch) || scratch_get(w, s)) return -1;
    size_t n = (size_t)batch->length, from = (size_t)(batch->offset + a->offset);
    brw_buf *out = &c->buf;
    brw_zone *z = &c->rec.zone;
    memset(&c->rec, 0, sizeof c->rec);
    out->len = 0;

    const uint64_t *valid = NULL;
    size_t nulls = c->col.is_null ? n : 0;
    if (!c->col.is_null && a->buffers[0] && a->null_count != 0) {
        memset(s->valid + brw_words(n), 0, (brw_blocks(n) * BRW_BLOCK_WORDS - brw_words(n)) * 8);
        copy_bits(a->buffers[0], from, n, s->valid);
        nulls = n - bm_count(s->valid, n);
        if (nulls > 0) valid = s->valid;
    }
    rec_chunk_head h = { .n = (uint32_t)n, .nulls = (uint32_t)nulls };
    h.validity = nulls == 0 ? VALIDITY_NONE : nulls == n ? VALIDITY_ALL_NULL : VALIDITY_MIXED;
    brw_buf_put(out, &h, sizeof h);
    if (h.validity == VALIDITY_MIXED) put_validity(out, valid, n);
    size_t root = out->len;
    c->version = 1;

    if (nulls < n) {
        if (!a->buffers[1]) return brw_fail("the buffer with the values is missing");
        if (c->col.cls == BRW_CLS_STR) {
            brw_sv *v = s->values;
            if (gather_str(c, a, from, n, valid, v)) return -1;
            zone_str(v, n, z);
            brw_enc_opts enc = w->enc;
            enc.text = c->text;
            if (brw_enc_str((brw_strs){ v, n, valid }, &enc, out)) return -1;
        } else {
            const uint64_t *v = gather_num(c, a->buffers[1], from, n, valid, w->rows, s->values);
            if (!v) return -1;
            if (c->col.cls == BRW_CLS_F64 || c->col.xform == BRW_XF_F32) zone_float(v, n, c->col.xform == BRW_XF_F32, z);
            else zone_i64((const int64_t *)v, n, z);
            if (brw_enc_num(c->col.cls, v, n, &w->enc, out)) return -1;
        }
    }
    if (out->oom) return brw_fail("out of memory");
    if (nulls < n) c->version = brw_node_version(out->p + root);
    z->nulls = (uint32_t)nulls;
    if (nulls > 0) z->flags &= ~(uint32_t)BRW_ZONE_SORTED;
    c->rec.len = out->len;
    c->rec.sum = brw_xxh64(out->p, out->len, 0);
    return 0;
}

/* ---- row groups ---- */

typedef struct {
    brw_writer *w;
    const struct ArrowArray *batch;
    atomic_bool failed;
} write_job;

static void encode_task(void *ctx, size_t task, int worker)
{
    write_job *j = ctx;
    wcol *c = &j->w->cols[task];
    c->failed = false;
    if (atomic_load_explicit(&j->failed, memory_order_relaxed)) return;
    if (encode_chunk(j->w, c, j->batch->children[task], j->batch, &j->w->scratch[worker]) == 0) return;
    c->failed = true;
    brw_copy_text(c->error, sizeof c->error, brw_last_error());     /* errors belong to a thread */
    atomic_store_explicit(&j->failed, true, memory_order_relaxed);
}

static int check_batch(const brw_writer *w, const struct ArrowArray *a)
{
    if (a->n_children != w->ncols) return brw_fail("the batch has %lld columns, the schema %u", (long long)a->n_children, w->ncols);
    if (a->offset < 0 || a->length < 1 || a->length > w->rg_rows)
        return brw_fail("a row group of %lld rows; it must have 1 to %u", (long long)a->length, w->rg_rows);
    if (w->rows % w->rg_rows) return brw_fail("only the last row group may have fewer than %u rows", w->rg_rows);
    if (w->nrgs == UINT32_MAX) return brw_fail("too many row groups");
    if (a->null_count != 0 && a->n_buffers > 0 && a->buffers && a->buffers[0]) {
        const uint8_t *bits = a->buffers[0];
        for (int64_t i = a->offset; i < a->offset + a->length; i++)
            if (!(bits[i / 8] >> (i % 8) & 1)) return brw_fail("row %lld of the struct is null; only columns can have nulls", (long long)(i - a->offset));
    }
    return 0;
}

static int write_batch(brw_writer *w, const struct ArrowArray *batch)
{
    if (check_batch(w, batch)) return -1;
    write_job j = { .w = w, .batch = batch };
    atomic_init(&j.failed, false);
    brw_parallel(w->nthreads, w->ncols, encode_task, &j);
    for (uint32_t i = 0; i < w->ncols; i++) {
        const wcol *c = &w->cols[i];
        if (c->failed) return brw_fail("column '%.80s': %s", c->col.name, c->error);
    }
    static const uint8_t zeros[CHUNK_ALIGN];
    for (uint32_t i = 0; i < w->ncols; i++) {
        wcol *c = &w->cols[i];
        if (put(w, zeros, (size_t)(-w->at % CHUNK_ALIGN))) return -1;
        c->rec.at = w->at;
        if (put(w, c->buf.p, c->buf.len)) return -1;
        brw_buf_put(&w->chunks, &c->rec, sizeof c->rec);
        w->version = c->version > w->version ? c->version : w->version;
    }
    if (w->chunks.oom) return brw_fail("out of memory");
    w->rows += (uint64_t)batch->length;
    w->nrgs++;
    return 0;
}

uint32_t brw_writer_rg_size(const brw_writer *w) { return w->rg_rows; }

int brw_writer_write(brw_writer *w, const struct ArrowArray *batch)
{
    if (w->failed) return brw_fail("an earlier row group could not be written: %s", w->error);
    if (write_batch(w, batch) == 0) return 0;
    w->failed = true;
    brw_copy_text(w->error, sizeof w->error, brw_last_error());
    return -1;
}

/* ---- closing ---- */

static int put_text(brw_buf *strings, const char *s, uint32_t *at, uint32_t *len)
{
    size_t n = strlen(s);
    if (strings->len + n > UINT32_MAX) return brw_fail("the names of the columns are too long");
    *at = (uint32_t)strings->len;
    *len = (uint32_t)n;
    brw_buf_put(strings, s, n + 1);
    return 0;
}

static int build_footer(const brw_writer *w, brw_buf *out, brw_buf *strings)
{
    size_t cols_at = sizeof(rec_head);
    brw_buf_grow(out, cols_at + w->ncols * sizeof(rec_col));
    if (out->oom) return -1;
    for (uint32_t c = 0; c < w->ncols; c++) {
        rec_col r;
        if (put_text(strings, w->cols[c].col.name, &r.name, &r.name_len)
            || put_text(strings, w->cols[c].col.format, &r.format, &r.format_len)) return -1;
        memcpy(out->p + cols_at + c * sizeof r, &r, sizeof r);
    }
    brw_buf_pad8(strings);
    rec_head h = { .rows = w->rows, .cols = w->ncols, .rgs = w->nrgs, .rg_rows = w->rg_rows, .strings = strings->len };
    memcpy(out->p, &h, sizeof h);
    brw_buf_put(out, w->chunks.p, w->chunks.len);
    brw_buf_put(out, strings->p, strings->len);
    return out->oom || strings->oom ? -1 : 0;
}

/* The footer, and what comes after it. */
static int put_end(brw_writer *w)
{
    if (w->failed) return brw_fail("%s was not written: %s", w->name, w->error);
    if (w->rows < w->old_rows)
        return brw_fail("%s: it had %llu rows, and now it would have %llu: its last rows must be written again before the new ones", w->name,
                        (unsigned long long)w->old_rows, (unsigned long long)w->rows);
    brw_buf footer = { 0 }, strings = { 0 };
    int bad = build_footer(w, &footer, &strings);
    if (!bad) {
        rec_tail t = { w->at, footer.len, brw_xxh64(footer.p, footer.len, 0), w->version, MAGIC };
        bad = put(w, footer.p, footer.len) || put(w, &t, sizeof t) ? -1 : 0;
        if (!bad && !w->path) memcpy(w->memory.p + 4, &w->version, 4);
        else if (!bad && w->version != w->head_version) {
            bad = fseek(w->out, 4, SEEK_SET) ? brw_fail("%s: %s", w->name, strerror(errno)) : put(w, &w->version, 4);
        }
    }
    brw_buf_free(&footer);
    brw_buf_free(&strings);
    return bad;
}

static int finish(brw_writer *w)
{
    if (!w->path) return brw_fail("a table in memory has no file to close");
    if (put_end(w)) return -1;
    /* Not before: until then the file is in its folder, and somebody may take rights from the old one meanwhile. */
    if (w->old >= 0 && (fflush(w->out) || same_rights(w->old, fileno(w->out)))) return brw_fail("%s: %s", w->name, strerror(errno));
    int closed = fclose(w->out);
    w->out = NULL;
    if (closed != 0) return brw_fail("%s: %s", w->name, strerror(errno));
    int same = w->old < 0 ? 1 : same_file(w->old, w->path);
    if (!same) return brw_fail("%s: %s while rows were added to it", w->name, access(w->path, F_OK) ? "it was removed or renamed" : "another file took its place");
    if (same < 0 || rename(w->tmp, w->path) != 0) return brw_fail("%s: %s", w->name, strerror(errno));
    if (w->folder) rmdir(w->folder);
    return 0;
}

int brw_writer_close(brw_writer *w)
{
    if (!w) return 0;
    int bad = finish(w);
    if (bad) drop_tmp(w);
    writer_free(w);
    return bad;
}

int brw_writer_table(brw_writer *w, brw_file **f)
{
    *f = NULL;
    int bad = !w ? brw_fail("no writer") : w->path ? brw_fail("%s: this writer makes a file", w->name) : put_end(w);
    if (!bad) {
        uint8_t *fit = realloc(w->memory.p, w->memory.len);        /* it had room to grow */
        if (fit) w->memory.p = fit;
        bad = (*f = brw_open_memory(&w->memory)) ? 0 : -1;
    }
    if (w) brw_writer_abort(w);
    return bad;
}

void brw_writer_abort(brw_writer *w)
{
    if (!w) return;
    drop_tmp(w);
    writer_free(w);
}
