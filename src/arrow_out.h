/* Results as Arrow arrays (arrow_out.c). Used by scan.c and exec.c.
 *
 * Everything a result points to belongs to one `brw_own`: numbers and views in its arena, string
 * bytes in its heap, and views into a mapped file or an opened chunk by its reference to them.
 * The struct array made last takes it over and frees it when it is released. */
#ifndef BRW_ARROW_OUT_H
#define BRW_ARROW_OUT_H

#include "internal.h"

typedef struct brw_kept brw_kept;
typedef struct {
    brw_arena arena;
    brw_heap heap;
    brw_file *file[2];      /* retained by whoever sets them (brw_file_retain); NULL when unused */
    brw_kept *kept;         /* chunks (brw_own_keep) */
} brw_own;

brw_own *brw_own_new(void);                /* NULL when out of memory */
void brw_own_free(brw_own *o);             /* drops the files too; NULL is allowed */

/* Child arrays. `valid` may be NULL (no nulls) and is copied or used in place only if it lies in o's arena.
 * Numbers: 8-byte patterns as nodes hold them, turned back into the column's Arrow type. */
int brw_out_num(brw_own *o, const brw_col *c, const uint64_t *v, const uint64_t *valid, size_t n, struct ArrowArray *out);
/* Decimals of 128 bits, whose values may need all of them: two words each, the low one first. */
int brw_out_i128(brw_own *o, const uint64_t *v, const uint64_t *valid, size_t n, struct ArrowArray *out);
/* `strings` is BRW_STR_VIEW or BRW_STR_UTF8. The bytes that long views point to must live as long as `o`. */
int brw_out_str(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t n, int strings, int nthreads,
                struct ArrowArray *out);

/* A struct array of the children, which are moved. On success `out` owns `o`; on failure the caller still does. */
int brw_out_struct(brw_own *o, struct ArrowArray *kids, int nkids, size_t n, struct ArrowArray *out);
/* "+s" with one nullable child for each column. `strings` has the layout of each, but not AUTO. NULL: all are UTF8. */
int brw_out_schema(const brw_col *const *cols, const char *const *names, int ncols, const uint8_t *strings, struct ArrowSchema *out);

#endif
