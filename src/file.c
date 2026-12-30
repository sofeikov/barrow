/* The reader: footer, column chunks and their validity; predicates, zone maps and masks. */
#include "format.h"
#include "frames.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- types ---- */

/* A decimal is "d:", its digits, a comma, and how many of them are behind the point. Another comma and number are
 * the bits of a value in memory, which are 128 without them. */
static int parse_decimal(const char *format, brw_col *out)
{
    static const struct { char suffix[5]; uint8_t width, digits; } SIZES[] = { { "", 16, 38 }, { ",32", 4, 9 }, { ",64", 8, 18 }, { ",128", 16, 38 }, { ",256", 32, 76 } };
    unsigned v[2] = { 0, 0 };
    const char *p = format + 1;
    for (int i = 0; i < 2; i++) {
        if (*p++ != (i ? ',' : ':') || *p < '0' || *p > '9') return -1;
        for (; *p >= '0' && *p <= '9'; p++) if ((v[i] = v[i] * 10 + (unsigned)(*p - '0')) > 99) return -1;
    }
    for (size_t i = 0; i < sizeof SIZES / sizeof *SIZES; i++) {
        if (strcmp(p, SIZES[i].suffix) != 0) continue;
        if (v[0] < 1 || v[0] > SIZES[i].digits || v[1] > BRW_MAX_SCALE) return -1;
        out->cls = BRW_CLS_I64;
        out->width = SIZES[i].width;
        out->is_signed = out->is_dec = 1;
        out->scale = (uint8_t)v[1];
        return 0;
    }
    return -1;
}

int brw_col_parse(const char *format, brw_col *out)
{
    static const struct { char format[4]; uint8_t cls, xform, width, is_signed; } TYPES[] = {
        { "c", BRW_CLS_I64, BRW_XF_NONE, 1, 1 },   { "C", BRW_CLS_I64, BRW_XF_NONE, 1, 0 },
        { "s", BRW_CLS_I64, BRW_XF_NONE, 2, 1 },   { "S", BRW_CLS_I64, BRW_XF_NONE, 2, 0 },
        { "i", BRW_CLS_I64, BRW_XF_NONE, 4, 1 },   { "I", BRW_CLS_I64, BRW_XF_NONE, 4, 0 },
        { "l", BRW_CLS_I64, BRW_XF_NONE, 8, 1 },   { "L", BRW_CLS_I64, BRW_XF_U64, 8, 0 },
        { "f", BRW_CLS_I64, BRW_XF_F32, 4, 0 },    { "g", BRW_CLS_F64, BRW_XF_NONE, 8, 0 },
        { "b", BRW_CLS_I64, BRW_XF_NONE, 0, 0 },   { "u", BRW_CLS_STR, BRW_XF_NONE, 0, 0 },
        { "z", BRW_CLS_STR, BRW_XF_NONE, 0, 0 },   { "tdD", BRW_CLS_I64, BRW_XF_NONE, 4, 1 },
        { "tdm", BRW_CLS_I64, BRW_XF_NONE, 8, 1 }, { "tts", BRW_CLS_I64, BRW_XF_NONE, 4, 1 },
        { "ttm", BRW_CLS_I64, BRW_XF_NONE, 4, 1 }, { "ttu", BRW_CLS_I64, BRW_XF_NONE, 8, 1 },
        { "ttn", BRW_CLS_I64, BRW_XF_NONE, 8, 1 }, { "tDs", BRW_CLS_I64, BRW_XF_NONE, 8, 1 },
        { "tDm", BRW_CLS_I64, BRW_XF_NONE, 8, 1 }, { "tDu", BRW_CLS_I64, BRW_XF_NONE, 8, 1 },
        { "tDn", BRW_CLS_I64, BRW_XF_NONE, 8, 1 }, { "n", BRW_CLS_I64, BRW_XF_NONE, 0, 0 },
    };
    memset(out, 0, sizeof *out);
    out->format = format;
    /* A timestamp is "ts", its unit, a colon and any time zone. */
    if (format[0] == 't' && format[1] == 's' && format[2] && strchr("smun", format[2]) && format[3] == ':') {
        out->cls = BRW_CLS_I64;
        out->width = 8;
        out->is_signed = 1;
        return 0;
    }
    if (format[0] == 'd') return parse_decimal(format, out) ? brw_fail("the Arrow type '%s' is not supported", format) : 0;
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++) {
        if (strcmp(format, TYPES[i].format) != 0) continue;
        out->cls = TYPES[i].cls;
        out->xform = TYPES[i].xform;
        out->width = TYPES[i].width;
        out->is_signed = TYPES[i].is_signed;
        out->is_bool = format[0] == 'b';
        out->is_null = format[0] == 'n';
        out->is_utf8 = format[0] == 'u';
        return 0;
    }
    return brw_fail("the Arrow type '%s' is not supported", format);
}

/* ---- the file ---- */

typedef struct opened opened;
struct opened {
    brw_chunk c;               /* first, so that a pointer to it is one to this */
    atomic_int refs;           /* the file has one to each chunk in its lists */
    _Atomic(opened *) *slot;
    opened *next;              /* in brw_file.list */
};

/* The columns are parsed at their first use, so that opening does not depend on their number. */
typedef struct {
    brw_col col;
    bool bad;
} parsed_col;

struct brw_file {
    atomic_int refs;
    int flags;
    char path[204];            /* for messages: of a long one the end */
    const uint8_t *map;
    size_t size;
    uint64_t rows, footer_at, strings_len;
    uint32_t ncols, nrgs, rg_rows;
    const rec_col *cols;       /* these three point into the footer */
    const rec_chunk *chunks;
    const char *strings;
    _Atomic(opened *) *slots;  /* nrgs * ncols */
    atomic_uchar *checked;     /* as many: the chunk matched its checksum */
    _Atomic(opened *) list;    /* those that are not NULL */
    opened *dropped;           /* by brw_drop_cache, while results may still point into them */
    _Atomic(uint64_t) text;    /* bytes of text in the frames of kept chunks, and of those in `dropped` */
    uint64_t most_text;        /* see brw_file_keep_text */
    _Atomic(parsed_col *) *parsed;
    brw_arena arena;           /* what `parsed` points to, under parse_lock */
};

/* One lock for all files, so that a forked child can get it back: it waits for fork, and fork for it. */
static pthread_mutex_t parse_lock = PTHREAD_MUTEX_INITIALIZER;
static void before_fork(void) { pthread_mutex_lock(&parse_lock); }
static void after_fork(void) { pthread_mutex_unlock(&parse_lock); }
__attribute__((constructor)) static void at_load(void) { pthread_atfork(before_fork, after_fork, after_fork); }

/* A chunk with text in frames keeps all that it decompressed, and rows can have any amount of text. So
 * a file keeps such chunks up to this much text. Dictionaries have no limit: they have at most 65,536
 * entries in a chunk. */
#define KEEP_TEXT ((uint64_t)256 << 20)

/* The second or a later byte of a UTF-8 character. Messages are not cut in front of one: DuckDB drops a
 * message that is not UTF-8, and its user does not learn what happened. */
static bool inside_char(char c) { return (c & 0xC0) == 0x80; }

static void keep_path(brw_file *f, const char *path)
{
    size_t len = strlen(path), most = sizeof f->path - 4;
    bool cut = len > most;
    if (cut) path += len - most;
    while (cut && inside_char(*path)) path++;
    snprintf(f->path, sizeof f->path, "%s%s", cut ? "..." : "", path);
}

/* What no chunk holds: both ends of the file, and the footer. */
static int check_ends(const brw_file *f, rec_tail *t)
{
    uint32_t start[2];
    if (f->size < FILE_HEAD + sizeof(rec_head) + sizeof *t) return brw_fail("%s: too short for a barrow file", f->path);
    memcpy(start, f->map, sizeof start);
    memcpy(t, f->map + f->size - sizeof *t, sizeof *t);
    if (start[0] != MAGIC) return brw_fail("%s: not a barrow file", f->path);
    if (t->magic != MAGIC) return brw_fail("%s: the end is missing, the file was cut or not finished", f->path);
    if (t->version < 1 || t->version > VERSION)
        return brw_fail("%s: format version %u, this library reads versions 1 to %d", f->path, t->version, VERSION);
    if (start[1] != t->version) return brw_fail("%s: corrupt, the format version is %u in front and %u at the end", f->path, start[1], t->version);
    size_t end = f->size - sizeof *t;
    if (t->footer_at < FILE_HEAD || t->footer_at % 8 || t->footer_at > end || t->footer_len != end - t->footer_at
        || t->footer_len < sizeof(rec_head))
        return brw_fail("%s: corrupt tail", f->path);
    if (brw_xxh64(f->map + t->footer_at, t->footer_len, 0) != t->footer_sum)
        return brw_fail("%s: the footer does not match its checksum", f->path);
    return 0;
}

static int check_file(brw_file *f)
{
    rec_tail t;
    rec_head h;
    if (check_ends(f, &t)) return -1;
    const uint8_t *footer = f->map + t.footer_at;
    memcpy(&h, footer, sizeof h);
    unsigned __int128 want = sizeof h + (unsigned __int128)h.cols * sizeof(rec_col)
                           + (unsigned __int128)h.cols * h.rgs * sizeof(rec_chunk) + h.strings;
    if (want != t.footer_len || h.rg_rows == 0 || h.rg_rows % BRW_BLOCK || h.rg_rows > BRW_MAX_RG
        || h.rows / h.rg_rows + (h.rows % h.rg_rows != 0) != h.rgs)
        return brw_fail("%s: corrupt footer", f->path);
    f->rows = h.rows;
    f->ncols = h.cols;
    f->nrgs = h.rgs;
    f->rg_rows = h.rg_rows;
    f->footer_at = t.footer_at;
    f->cols = (const rec_col *)(footer + sizeof h);
    f->chunks = (const rec_chunk *)(f->cols + h.cols);
    f->strings = (const char *)(f->chunks + (size_t)h.rgs * h.cols);
    f->strings_len = h.strings;
    return 0;
}

void brw_chunk_retain(const brw_chunk *c) { atomic_fetch_add_explicit(&((opened *)c)->refs, 1, memory_order_relaxed); }

void brw_chunk_release(const brw_chunk *c)
{
    opened *o = (opened *)c;
    if (atomic_fetch_sub_explicit(&o->refs, 1, memory_order_acq_rel) != 1) return;
    brw_arena_free(&o->c.arena);
    free(o);
}

static void free_list(opened *o)
{
    while (o) {
        opened *next = o->next;
        brw_chunk_release(&o->c);
        o = next;
    }
}

static void file_free(brw_file *f)
{
    free_list(atomic_load_explicit(&f->list, memory_order_acquire));
    free_list(f->dropped);
    if (f->map) munmap((void *)f->map, f->size);
    free(f->slots);
    free(f->checked);
    free(f->parsed);
    brw_arena_free(&f->arena);
    free(f);
}

static int map_file(brw_file *f, const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return brw_fail("%s: %s", f->path, strerror(errno));
    struct stat st;
    int bad = 0;
    if (fstat(fd, &st) != 0) bad = brw_fail("%s: %s", f->path, strerror(errno));
    else if (!S_ISREG(st.st_mode)) bad = brw_fail("%s: not a regular file", f->path);
    else if (st.st_size == 0) bad = brw_fail("%s: too short for a barrow file", f->path);
    else {
        /* For a file that was just written, macOS takes 80 us for a private mapping and 1 us for this. */
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) bad = brw_fail("%s: %s", f->path, strerror(errno));
        else { f->map = map; f->size = (size_t)st.st_size; }
    }
    close(fd);
    return bad;
}

brw_file *brw_open(const char *path, int flags)
{
    brw_file *f = calloc(1, sizeof *f);
    if (!f) { brw_fail("out of memory"); return NULL; }
    atomic_init(&f->refs, 1);
    f->flags = flags;
    f->most_text = KEEP_TEXT;
    keep_path(f, path);
    if (map_file(f, path) || check_file(f)) { file_free(f); return NULL; }
    /* calloc takes large arrays as fresh pages, which cost nothing until they are used. */
    f->slots = calloc(brw_max((size_t)f->nrgs * f->ncols, 1), sizeof *f->slots);
    f->checked = calloc(brw_max((size_t)f->nrgs * f->ncols, 1), sizeof *f->checked);
    f->parsed = calloc(brw_max(f->ncols, 1), sizeof *f->parsed);
    if (!f->slots || !f->checked || !f->parsed) { brw_fail("out of memory"); file_free(f); return NULL; }
    return f;
}

void brw_file_retain(brw_file *f) { atomic_fetch_add_explicit(&f->refs, 1, memory_order_relaxed); }

void brw_close(brw_file *f)
{
    if (f && atomic_fetch_sub_explicit(&f->refs, 1, memory_order_acq_rel) == 1) file_free(f);
}

/* ---- columns ---- */

/* A string of the string area. NULL when the record is wrong. */
static const char *text_at(const brw_file *f, uint32_t at, uint32_t len)
{
    return (uint64_t)at + len < f->strings_len && f->strings[(uint64_t)at + len] == 0 ? f->strings + at : NULL;
}

static const parsed_col *column(const brw_file *cf, uint32_t col)
{
    static const parsed_col BROKEN = { { .name = "", .format = "" }, true };
    brw_file *f = (brw_file *)cf;     /* only what it caches changes */
    parsed_col *c = atomic_load_explicit(&f->parsed[col], memory_order_acquire);
    if (c) return c;
    pthread_mutex_lock(&parse_lock);
    c = atomic_load_explicit(&f->parsed[col], memory_order_relaxed);
    if (!c && (c = brw_alloc(&f->arena, sizeof *c))) {
        const char *name = text_at(f, f->cols[col].name, f->cols[col].name_len);
        const char *format = text_at(f, f->cols[col].format, f->cols[col].format_len);
        if (!name || !format || brw_col_parse(format, &c->col)) *c = BROKEN;
        if (name) c->col.name = name;
        atomic_store_explicit(&f->parsed[col], c, memory_order_release);
    }
    pthread_mutex_unlock(&parse_lock);
    return c ? c : &BROKEN;
}

/* For a column whose record is corrupt the format is "", and brw_file_chunk reports the error. */
const brw_col *brw_file_col(const brw_file *f, uint32_t col) { return &column(f, col)->col; }

uint64_t brw_num_rows(const brw_file *f) { return f->rows; }
uint32_t brw_num_cols(const brw_file *f) { return f->ncols; }
uint32_t brw_num_rgs(const brw_file *f) { return f->nrgs; }
uint32_t brw_rg_size(const brw_file *f) { return f->rg_rows; }

const char *brw_col_name(const brw_file *f, uint32_t col)
{
    if (col >= f->ncols) { brw_fail("column %u of %u", col, f->ncols); return NULL; }
    return brw_file_col(f, col)->name;
}

const char *brw_col_format(const brw_file *f, uint32_t col)
{
    if (col >= f->ncols) { brw_fail("column %u of %u", col, f->ncols); return NULL; }
    return brw_file_col(f, col)->format;
}

int brw_col_index(const brw_file *f, const char *name)
{
    size_t len = strlen(name);
    for (uint32_t c = 0; c < f->ncols; c++) {
        if (f->cols[c].name_len != len) continue;
        const char *s = text_at(f, f->cols[c].name, f->cols[c].name_len);
        if (s && memcmp(s, name, len) == 0) return (int)c;
    }
    return brw_fail("there is no column '%s'", name);
}

uint32_t brw_rg_rows(const brw_file *f, uint32_t rg)
{
    return rg + 1 < f->nrgs ? f->rg_rows : (uint32_t)(f->rows - (uint64_t)rg * f->rg_rows);
}

/* ---- chunks ---- */

static const rec_chunk *chunk_rec(const brw_file *f, uint32_t rg, uint32_t col)
{
    return &f->chunks[(size_t)rg * f->ncols + col];
}

const brw_zone *brw_file_zone(const brw_file *f, uint32_t rg, uint32_t col) { return &chunk_rec(f, rg, col)->zone; }

static int check_position(const brw_file *f, uint32_t rg, uint32_t col)
{
    if (rg >= f->nrgs || col >= f->ncols)
        return brw_fail("row group %u, column %u: the file has %u and %u", rg, col, f->nrgs, f->ncols);
    return 0;
}

uint64_t brw_chunk_bytes(const brw_file *f, uint32_t rg, uint32_t col)
{
    return check_position(f, rg, col) ? 0 : chunk_rec(f, rg, col)->len;
}

/* The bytes of a chunk, or NULL when its record points outside the file. */
static const uint8_t *chunk_bytes(const brw_file *f, const rec_chunk *r)
{
    if (r->at < FILE_HEAD || r->at % CHUNK_ALIGN || r->at > f->footer_at || r->len > f->footer_at - r->at
        || r->len < sizeof(rec_chunk_head)) {
        brw_fail("the footer points outside the file");
        return NULL;
    }
    return f->map + r->at;
}

/* The file remembers which chunks matched. */
static int check_sum(const brw_file *f, const rec_chunk *r)
{
    const uint8_t *p = chunk_bytes(f, r);
    bool good = p && brw_xxh64(p, r->len, 0) == r->sum;
    atomic_store_explicit(&f->checked[r - f->chunks], good, memory_order_relaxed);
    if (p && !good) brw_fail("the bytes do not match their checksum");
    return good ? 0 : -1;
}

/* Validity of kind MIXED: whole blocks of words, so that a reader may load the 16 words of any. */
static int open_validity(brw_chunk *c, brw_in *in)
{
    size_t nb = brw_blocks(c->n), own = 0, block_bytes = BRW_BLOCK / 8;
    const uint8_t *tags = brw_take_bytes(in, nb);
    if (!tags) return -1;
    unsigned worst = 0;
    for (size_t b = 0; b < nb; b++) { own += tags[b] == 2; worst |= tags[b]; }
    if (worst > 3 || memchr(tags, 3, nb)) return brw_fail("corrupt validity: a tag above 2");
    const uint8_t *bits = brw_take_bytes(in, own * block_bytes);
    if (!bits) return -1;
    if (own == nb) {
        c->valid = (const uint64_t *)bits;
    } else {
        uint64_t *to = brw_alloc(&c->arena, nb * block_bytes);
        if (!to) return -1;
        c->valid = to;
        for (size_t b = 0; b < nb; b++, to += BRW_BLOCK_WORDS) {
            if (tags[b] == 0) brw_set_bits(to, 0, brw_block_len(c->n, b));
            if (tags[b] == 2) { memcpy(to, bits, block_bytes); bits += block_bytes; }
        }
    }
    /* Readers trust the number of nulls, and that nothing is set above the last row. */
    size_t last = brw_words(c->n) - 1;
    uint64_t above = c->valid[last] & ~bm_tail_mask(c->n);
    for (size_t i = last + 1; i < nb * BRW_BLOCK_WORDS; i++) above |= c->valid[i];
    if (above || bm_count(c->valid, c->n) != c->n - c->nulls)
        return brw_fail("corrupt validity: its bits do not fit the numbers of rows and nulls");
    return 0;
}

/* Tell the system that all of a chunk is about to be read. Without this, each page that is not in the
 * page cache is a fault of its own, and the disk gets one small request after the other. */
#define READ_AHEAD_LEAST 65536
static void read_ahead(const brw_file *f, const uint8_t *p, size_t len)
{
    if (len < READ_AHEAD_LEAST) return;
    size_t page = (size_t)sysconf(_SC_PAGESIZE), before = (size_t)(p - f->map) % page;
    madvise((void *)(p - before), len + before, MADV_WILLNEED);         /* only a hint: errors do not matter */
}

static int open_chunk(const brw_file *f, uint32_t rg, uint32_t col, brw_chunk *c)
{
    const rec_chunk *r = chunk_rec(f, rg, col);
    const parsed_col *pc = column(f, col);
    if (pc->bad) return brw_fail("the footer describes the column wrongly");
    const uint8_t *p = chunk_bytes(f, r);
    if (!p) return -1;
    read_ahead(f, p, r->len);
    bool trusted = f->flags & BRW_OPEN_NO_VERIFY || atomic_load_explicit(&f->checked[r - f->chunks], memory_order_relaxed);
    if (!trusted && check_sum(f, r)) return -1;
    rec_chunk_head h;
    brw_in in = { p, p + r->len };
    memcpy(&h, brw_take_bytes(&in, sizeof h), sizeof h);
    c->n = h.n;
    c->nulls = h.nulls;
    bool fits = h.validity == VALIDITY_NONE ? h.nulls == 0
              : h.validity == VALIDITY_ALL_NULL ? h.nulls == h.n
              : h.validity == VALIDITY_MIXED && h.nulls > 0 && h.nulls < h.n;
    if (h.n != brw_rg_rows(f, rg) || h.nulls != r->zone.nulls || !fits) return brw_fail("corrupt chunk head");
    if (h.validity == VALIDITY_MIXED && open_validity(c, &in)) return -1;
    if (h.validity != VALIDITY_ALL_NULL) {
        c->root = brw_node_open(in.p, (size_t)(in.end - in.p), &c->arena);
        if (!c->root) return -1;
        in.p += c->root->bytes;
        if (c->root->n != h.n || c->root->cls != pc->col.cls || pc->col.is_null) return brw_fail("the values do not fit the column");
    }
    return in.p == in.end ? 0 : brw_fail("corrupt chunk: bytes after its end");
}

/* Say in the error where it happened. The number tells columns with the same name apart. */
#define NAME_SHOWN 80
static void locate_error(const brw_file *f, uint32_t rg, uint32_t col)
{
    char why[160];
    const char *name = brw_file_col(f, col)->name;
    size_t shown = brw_min(strlen(name), NAME_SHOWN);
    while (shown > 0 && inside_char(name[shown])) shown--;
    snprintf(why, sizeof why, "%s", brw_last_error());
    brw_fail("%s: column %u '%.*s', row group %u: %s", f->path, col, (int)shown, name, rg, why);
}

static _Atomic(opened *) *slot_of(brw_file *f, uint32_t rg, uint32_t col) { return &f->slots[(size_t)rg * f->ncols + col]; }

/* A new one with one reference. */
static opened *open_new(brw_file *f, uint32_t rg, uint32_t col)
{
    opened *o = calloc(1, sizeof *o);
    if (!o) { brw_fail("out of memory"); return NULL; }
    atomic_init(&o->refs, 1);
    if (open_chunk(f, rg, col, &o->c) == 0) return o;
    brw_chunk_release(&o->c);
    locate_error(f, rg, col);
    return NULL;
}

const brw_chunk *brw_file_chunk_once(brw_file *f, uint32_t rg, uint32_t col)
{
    if (check_position(f, rg, col)) return NULL;
    opened *o = atomic_load_explicit(slot_of(f, rg, col), memory_order_acquire);
    if (o) brw_chunk_retain(&o->c);
    else o = open_new(f, rg, col);
    return o ? &o->c : NULL;
}

const brw_chunk *brw_file_chunk(brw_file *f, uint32_t rg, uint32_t col)
{
    if (check_position(f, rg, col)) return NULL;
    _Atomic(opened *) *slot = slot_of(f, rg, col);
    opened *o = atomic_load_explicit(slot, memory_order_acquire), *first = NULL;
    if (o) return &o->c;
    if (!(o = open_new(f, rg, col))) return NULL;
    const brw_node *root = o->c.root;
    uint64_t text = root && root->enc == BRW_ENC_ZSTD ? root->u.str.len : 0;
    if (text && atomic_fetch_add_explicit(&f->text, text, memory_order_relaxed) + text > f->most_text) {
        atomic_fetch_sub_explicit(&f->text, text, memory_order_relaxed);
        return &o->c;
    }
    o->c.kept = true;
    if (!atomic_compare_exchange_strong_explicit(slot, &first, o, memory_order_acq_rel, memory_order_acquire)) {
        brw_chunk_release(&o->c);       /* another thread was faster */
        atomic_fetch_sub_explicit(&f->text, text, memory_order_relaxed);
        return &first->c;
    }
    o->slot = slot;
    o->next = atomic_load_explicit(&f->list, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&f->list, &o->next, o, memory_order_release, memory_order_relaxed)) {}
    return &o->c;
}

void brw_file_keep_text(brw_file *f, uint64_t most) { f->most_text = most; }

void brw_drop_cache(brw_file *f)
{
    opened *o = atomic_exchange_explicit(&f->list, NULL, memory_order_acquire);
    while (o) {
        opened *next = o->next;
        atomic_store_explicit(o->slot, NULL, memory_order_relaxed);
        o->next = f->dropped;
        f->dropped = o;
        o = next;
    }
    memset((void *)f->checked, 0, (size_t)f->nrgs * f->ncols);
    /* Streams and arrays have references of their own, and views may point into a chunk. */
    if (atomic_load_explicit(&f->refs, memory_order_acquire) > 1) return;
    free_list(f->dropped);
    f->dropped = NULL;
    atomic_store_explicit(&f->text, 0, memory_order_relaxed);
}

int brw_describe(brw_file *f, uint32_t rg, uint32_t col, char *out, size_t cap)
{
    const brw_chunk *c = brw_file_chunk(f, rg, col);
    if (!c) return -1;
    int len = c->root ? brw_node_describe(c->root, out, cap) : snprintf(out, cap, "null");
    brw_chunk_done(c);
    return len;
}

typedef struct {
    const brw_file *f;
    atomic_size_t bad, nbad;   /* the first wrong chunk, and how many there are */
} verify_job;

static void verify_task(void *ctx, size_t task, int worker)
{
    verify_job *j = ctx;
    if (check_sum(j->f, &j->f->chunks[task]) == 0) return;
    atomic_fetch_add(&j->nbad, 1);
    size_t bad = atomic_load(&j->bad);
    while (task < bad && !atomic_compare_exchange_weak(&j->bad, &bad, task)) {}
}

/* No checksum covers the bytes between the version and the first chunk, and those that align a chunk.
 * Nobody reads them, and they are zero. */
static int check_gaps(const brw_file *f)
{
    uint64_t at = 8;
    for (size_t i = 0, n = (size_t)f->nrgs * f->ncols; i <= n; i++) {
        const rec_chunk *r = &f->chunks[i];
        for (uint64_t to = i < n ? r->at : f->footer_at; at < to; at++)
            if (f->map[at]) return brw_fail("%s: byte %llu belongs to no chunk and is not zero", f->path, (unsigned long long)at);
        if (i < n) at = brw_max(at, r->at + r->len);
    }
    return 0;
}

int brw_verify(brw_file *f)
{
    rec_tail t;
    if (check_ends(f, &t)) return -1;
    size_t n = (size_t)f->nrgs * f->ncols;
    verify_job j = { .f = f };
    atomic_init(&j.bad, n);
    atomic_init(&j.nbad, 0);
    brw_parallel(0, n, verify_task, &j);
    size_t bad = atomic_load(&j.bad), nbad = atomic_load(&j.nbad);
    if (nbad == 0) return check_gaps(f);
    check_sum(f, &f->chunks[bad]);     /* again, for the message in this thread */
    if (nbad > 1) brw_fail("the bytes do not match their checksum (%zu of %zu chunks are damaged)", nbad, n);
    locate_error(f, (uint32_t)(bad / f->ncols), (uint32_t)(bad % f->ncols));
    return -1;
}

/* ---- predicates ---- */

static void pred_all(brw_cpred *p, bool every)
{
    p->kind = BRW_P_ALL;
    p->invert = !every;
}

/* lo <= x <= hi, where the range may be empty or everything. */
static void pred_range(brw_cpred *p, int64_t lo, int64_t hi, bool invert)
{
    if (lo > hi || (lo == INT64_MIN && hi == INT64_MAX)) { pred_all(p, (lo <= hi) != invert); return; }
    p->kind = BRW_P_RANGE;
    p->invert = invert;
    p->lo = lo;
    p->hi = hi;
}

static int cmp_i64(const void *a, const void *b)
{
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}
static int cmp_sv(const void *a, const void *b) { return brw_sv_cmp(a, b); }

static int compile_i64(brw_cpred *p, const brw_pred *in, uint64_t bias, brw_arena *a)
{
#define CONST(i) ((int64_t)((uint64_t)in->i64[i] ^ bias))
    if (in->op != BRW_OP_IN) {
        int64_t c = CONST(0);
        switch (in->op) {
        case BRW_OP_GT: if (c == INT64_MAX) pred_all(p, false); else pred_range(p, c + 1, INT64_MAX, false); break;
        case BRW_OP_GE: pred_range(p, c, INT64_MAX, false); break;
        case BRW_OP_LT: if (c == INT64_MIN) pred_all(p, false); else pred_range(p, INT64_MIN, c - 1, false); break;
        case BRW_OP_LE: pred_range(p, INT64_MIN, c, false); break;
        case BRW_OP_BETWEEN: pred_range(p, c, CONST(1), false); break;
        default: pred_range(p, c, c, in->op == BRW_OP_NE); break;
        }
        return 0;
    }
    size_t n = (size_t)in->nvals, m = 0;
    int64_t *set = brw_alloc_raw(a, brw_max(n, 1) * 8);
    if (!set) return -1;
    for (size_t i = 0; i < n; i++) set[i] = CONST(i);
#undef CONST
    qsort(set, n, 8, cmp_i64);
    for (size_t i = 0; i < n; i++) if (m == 0 || set[i] != set[m - 1]) set[m++] = set[i];
    if (m == 0) { pred_all(p, false); return 0; }
    if ((uint64_t)set[m - 1] - (uint64_t)set[0] == m - 1) {     /* 3, 4, 5: a range is faster */
        pred_range(p, set[0], set[m - 1], false);
        return 0;
    }
    p->kind = BRW_P_SET;
    p->nset = (uint32_t)m;
    p->set = (const uint64_t *)set;
    return 0;
}

static int compile_f64(brw_cpred *p, const brw_pred *in, brw_arena *a)
{
    const double *c = in->f64;
    if (in->op == BRW_OP_IN) {
        size_t n = (size_t)in->nvals, m = 0;
        double *set = brw_alloc_raw(a, brw_max(n, 1) * 8);
        if (!set) return -1;
        for (size_t i = 0; i < n; i++) if (!isnan(c[i])) set[m++] = c[i];    /* a NaN equals nothing */
        if (m == 0) { pred_all(p, false); return 0; }
        p->kind = BRW_P_SET;
        p->nset = (uint32_t)m;
        p->set = (const uint64_t *)set;
        return 0;
    }
    /* Constants that are NaN are settled here: the kernels do not take them. */
    if (in->op == BRW_OP_BETWEEN) {
        if (!(c[0] <= c[1])) { pred_all(p, false); return 0; }
        p->kind = BRW_P_CMP2;
        p->op1 = BRW_OP_GE;
        p->op2 = BRW_OP_LE;
        p->c1 = c[0];
        p->c2 = c[1];
        return 0;
    }
    if (isnan(c[0])) { pred_all(p, in->op == BRW_OP_NE); return 0; }
    p->kind = BRW_P_CMP;
    p->op1 = (uint8_t)in->op;
    p->c1 = c[0];
    return 0;
}

static int compile_str(brw_cpred *p, const brw_pred *in, brw_arena *a)
{
    size_t n = (size_t)in->nvals, m = 0;
    brw_sv *s = brw_alloc_raw(a, brw_max(n, 1) * sizeof *s);
    if (!s) return -1;
    for (size_t i = 0; i < n; i++) {
        const brw_bytes *v = &in->str[i];
        if (v->len > UINT32_MAX) return brw_fail("a string constant of %llu bytes", (unsigned long long)v->len);
        if (v->len && !v->p) return brw_fail("a string constant without its bytes");
        uint8_t *copy = brw_alloc_raw(a, brw_max(v->len, 1));
        if (!copy) return -1;
        if (v->len) memcpy(copy, v->p, v->len);
        s[i] = brw_sv_make(copy, v->len);
    }
    p->str = s;
    p->kind = BRW_P_STR;
    p->op1 = (uint8_t)in->op;
    switch (in->op) {
    case BRW_OP_IN:
        qsort(s, n, sizeof *s, cmp_sv);
        for (size_t i = 0; i < n; i++) if (m == 0 || !brw_sv_eq(&s[i], &s[m - 1])) s[m++] = s[i];
        if (m == 0) { pred_all(p, false); break; }
        if (m == 1) { p->op1 = BRW_OP_EQ; break; }
        p->kind = BRW_P_SET;
        p->op1 = 0;
        p->nset = (uint32_t)m;
        break;
    case BRW_OP_GE: if (s[0].len == 0) pred_all(p, true); break;
    case BRW_OP_LT: if (s[0].len == 0) pred_all(p, false); break;
    case BRW_OP_BETWEEN: if (brw_sv_cmp(&s[0], &s[1]) > 0) pred_all(p, false); break;
    case BRW_OP_PREFIX: if (s[0].len == 0) pred_all(p, true); break;
    case BRW_OP_CONTAINS:
    case BRW_OP_NOT_CONTAINS:
        p->op1 = BRW_OP_CONTAINS;
        p->invert = in->op == BRW_OP_NOT_CONTAINS;
        if (s[0].len == 0) pred_all(p, !p->invert);
        break;
    default: break;
    }
    return 0;
}

int brw_pred_compile(const brw_file *f, const brw_pred *in, brw_fpred *out, brw_arena *a)
{
    if (in->col < 0 || (uint32_t)in->col >= f->ncols)
        return brw_fail("a predicate on column %d; the file has %u columns", in->col, f->ncols);
    const brw_col *c = brw_file_col(f, (uint32_t)in->col);
    if (c->format[0] == 0) return brw_fail("column %d: the footer describes the column wrongly", in->col);
    memset(out, 0, sizeof *out);
    out->col = in->col;
    out->op = in->op;
    brw_cpred *p = &out->p;
    p->dom = c->cls == BRW_CLS_STR ? BRW_DOM_STR : c->cls == BRW_CLS_F64 ? BRW_DOM_F64
           : c->xform == BRW_XF_F32 ? BRW_DOM_F32 : BRW_DOM_I64;
    if (in->op == BRW_OP_IS_NULL || in->op == BRW_OP_NOT_NULL) {
        pred_all(p, in->op == BRW_OP_NOT_NULL);
        return 0;
    }
    if (in->op < 0 || in->op > BRW_OP_NOT_NULL) return brw_fail("column '%s': unknown operation %d", c->name, in->op);
    if (in->op >= BRW_OP_PREFIX && p->dom != BRW_DOM_STR)
        return brw_fail("column '%s': PREFIX and CONTAINS need strings, its type is '%s'", c->name, c->format);
    if (in->op == BRW_OP_IN ? in->nvals < 0 : in->nvals != (in->op == BRW_OP_BETWEEN ? 2 : 1))
        return brw_fail("column '%s': %d constants do not fit operation %d", c->name, in->nvals, in->op);
    const void *given = p->dom == BRW_DOM_STR ? (const void *)in->str : p->dom == BRW_DOM_I64 ? (const void *)in->i64 : in->f64;
    if (in->nvals > 0 && !given)
        return brw_fail("column '%s' of type '%s' needs %s constants, and there are none", c->name, c->format,
                        p->dom == BRW_DOM_STR ? "string" : p->dom == BRW_DOM_I64 ? "integer" : "float");
    if (p->dom == BRW_DOM_STR) return compile_str(p, in, a);
    if (p->dom == BRW_DOM_I64) return compile_i64(p, in, c->xform == BRW_XF_U64 ? UINT64_C(1) << 63 : 0, a);
    return compile_f64(p, in, a);
}

/* ---- zone maps ----
 *
 * Below, 0 stands for "no value satisfies it", 2 for "every value does" and 1 for "not known". So
 * the answer for "not p" is 2 - r, and for "p and q" the smaller of the two. */

static int zone_i64(const brw_cpred *p, int64_t mn, int64_t mx)
{
    if (p->kind == BRW_P_RANGE) return p->hi < mn || p->lo > mx ? 0 : p->lo <= mn && mx <= p->hi ? 2 : 1;
    const int64_t *set = (const int64_t *)p->set;
    size_t lo = 0, hi = p->nset;        /* the first element that is not below mn */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (set[mid] < mn) lo = mid + 1; else hi = mid;
    }
    if (lo == p->nset || set[lo] > mx) return 0;
    uint64_t span = (uint64_t)mx - (uint64_t)mn;
    /* The set has every integer from mn to mx when the one `span` places on is mx. */
    return set[lo] == mn && span < p->nset - lo && set[lo + span] == mx ? 2 : 1;
}

/* x op c for x in [mn, mx], none of them NaN. */
static int zone_cmp(int op, double c, double mn, double mx)
{
    switch (op) {
    case BRW_OP_GT: return mn > c ? 2 : mx > c;
    case BRW_OP_GE: return mn >= c ? 2 : mx >= c;
    case BRW_OP_LT: return mx < c ? 2 : mn < c;
    case BRW_OP_LE: return mx <= c ? 2 : mn <= c;
    case BRW_OP_EQ: return mn == c && mx == c ? 2 : mn <= c && c <= mx;
    default: return 2 - zone_cmp(BRW_OP_EQ, c, mn, mx);
    }
}

static int zone_f64(const brw_cpred *p, const brw_zone *z)
{
    double mn = brw_bits_f64(z->min), mx = brw_bits_f64(z->max);
    int r = 0;
    bool nan_ok = false;       /* whether a NaN satisfies p */
    if (p->kind == BRW_P_SET) {
        const double *set = (const double *)p->set;
        for (uint32_t i = 0; i < p->nset && r < 2; i++) r = (int)brw_max((size_t)r, (size_t)zone_cmp(BRW_OP_EQ, set[i], mn, mx));
        r = p->invert ? 2 - r : r;
        nan_ok = p->invert;
    } else {
        r = zone_cmp(p->op1, p->c1, mn, mx);
        nan_ok = p->op1 == BRW_OP_NE;
        if (p->kind == BRW_P_CMP2) {
            r = (int)brw_min((size_t)r, (size_t)zone_cmp(p->op2, p->c2, mn, mx));
            nan_ok = nan_ok && p->op2 == BRW_OP_NE;
        }
    }
    if (!(z->flags & BRW_ZONE_NAN)) return z->flags & BRW_ZONE_VALID ? r : 1;
    if (!(z->flags & BRW_ZONE_VALID)) return nan_ok ? 2 : 0;    /* NaNs only */
    return r == (nan_ok ? 2 : 0) ? r : 1;
}

/* The first 8 bytes as a number, padded with zeros. A string that is not above another never has a
 * larger number, so numbers that differ decide a comparison, and equal ones do not. */
static uint64_t head8(const brw_sv *s)
{
    uint64_t x;
    memcpy(&x, brw_sv_data(s), 8);     /* a short one has zeros behind it */
    return __builtin_bswap64(x);
}

static int zone_str_cmp(int op, const brw_sv *s, uint64_t mn, uint64_t mx)
{
    uint64_t h = head8(s);
    switch (op) {
    case BRW_OP_GT: case BRW_OP_GE: return mn > h ? 2 : mx >= h;
    case BRW_OP_LT: case BRW_OP_LE: return mx < h ? 2 : mn <= h;
    case BRW_OP_EQ: return mn <= h && h <= mx;
    default: return 2 - (mn <= h && h <= mx);
    }
}

static int zone_str(const brw_cpred *p, uint64_t mn, uint64_t mx)
{
    if (p->kind == BRW_P_SET) {
        for (uint32_t i = 0; i < p->nset; i++) if (zone_str_cmp(BRW_OP_EQ, &p->str[i], mn, mx)) return 1;
        return 0;
    }
    const brw_sv *s = p->str;
    if (p->op1 == BRW_OP_CONTAINS) return 1;
    if (p->op1 == BRW_OP_BETWEEN) {
        int a = zone_str_cmp(BRW_OP_GE, &s[0], mn, mx), b = zone_str_cmp(BRW_OP_LE, &s[1], mn, mx);
        return a < b ? a : b;
    }
    if (p->op1 == BRW_OP_PREFIX) {
        uint64_t lo = head8(s), hi = s->len >= 8 ? lo : lo | ~UINT64_C(0) >> (8 * s->len);
        if (mx < lo || mn > hi) return 0;
        /* A zero at the end of s may be the padding of a shorter string. */
        bool sure = s->len <= 8 && brw_sv_data(s)[s->len - 1] != 0;
        return sure && lo <= mn && mx <= hi ? 2 : 1;
    }
    return zone_str_cmp(p->op1, s, mn, mx);
}

int brw_zone_test(const brw_file *f, uint32_t rg, const brw_fpred *fp)
{
    const brw_zone *z = brw_file_zone(f, rg, (uint32_t)fp->col);
    const brw_cpred *p = &fp->p;
    uint32_t n = brw_rg_rows(f, rg);
    if (fp->op == BRW_OP_IS_NULL) return z->nulls == n ? 2 : z->nulls > 0;
    if (z->nulls == n) return 0;
    int r = 1;
    if (p->kind == BRW_P_ALL) r = p->invert ? 0 : 2;
    else if (p->dom == BRW_DOM_F64 || p->dom == BRW_DOM_F32) r = zone_f64(p, z);
    else if (z->flags & BRW_ZONE_VALID) {
        r = p->dom == BRW_DOM_STR ? zone_str(p, z->min, z->max) : zone_i64(p, (int64_t)z->min, (int64_t)z->max);
        if (p->invert) r = 2 - r;
    }
    return r == 2 && z->nulls > 0 ? 1 : r;
}

/* ---- masks ---- */

int brw_chunk_check(const brw_file *f, uint32_t rg, uint32_t col, const brw_chunk *c)
{
    if (!c->root || c->root->enc != BRW_ENC_ZSTD || brw_frames_check(c->root->u.str.frames) == 0) return 0;
    locate_error(f, rg, col);
    return -1;
}

void brw_chunk_mask(const brw_chunk *c, const brw_fpred *fp, size_t b0, size_t nb, const uint64_t *sel, uint64_t *words)
{
    size_t rows = brw_min(c->n - b0 * BRW_BLOCK, nb * BRW_BLOCK), nw = brw_words(rows);
    const uint64_t *valid = c->valid ? c->valid + b0 * BRW_BLOCK_WORDS : NULL;
    const brw_cpred *p = &fp->p;
    if (fp->op == BRW_OP_IS_NULL || p->kind == BRW_P_ALL || !c->root) {     /* the values do not matter */
        bool nulls = fp->op == BRW_OP_IS_NULL;       /* whether the rows that are null pass, */
        bool values = !nulls && !p->invert;          /* and the others */
        memset(words, 0, nw * 8);
        if (c->root ? values : nulls) brw_set_bits(words, 0, rows);
        if (valid && nulls) for (size_t i = 0; i < nw; i++) words[i] = ~valid[i];
        if (valid && values) for (size_t i = 0; i < nw; i++) words[i] = valid[i];
        words[nw - 1] &= bm_tail_mask(rows);
        return;
    }
    if (!sel) sel = valid;     /* skips blocks that are all null */
    if (c->root->cls == BRW_CLS_STR) brw_str_mask(c->root, p, b0, nb, sel, words);
    else brw_num_mask(c->root, p, b0, nb, sel, words);
    if (valid) for (size_t i = 0; i < nw; i++) words[i] &= valid[i];
}
