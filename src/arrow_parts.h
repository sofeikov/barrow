/* The parts of arrow_out.c that scan.c uses beside arrow_out.h: arrays from buffers that are ready.
 *
 * Buffers given to these functions, `valid` too, lie in `o`, or live as long as a file that `o`
 * retains. The kids of a struct may have other owners than the struct. Each kid holds a reference
 * to its own, so whoever made these others calls brw_own_free on them, also on success. */
#ifndef BRW_ARROW_PARTS_H
#define BRW_ARROW_PARTS_H

#include "arrow_out.h"

/* Have `o` retain `f`. Once is enough. */
void brw_own_pin(brw_own *o, brw_file *f);
/* Have `o` retain a chunk, for arrays that point into its arena. */
int brw_own_keep(brw_own *o, const brw_chunk *c);

/* An array of the validity bitmap and `ndata` more buffers. */
int brw_arr(brw_own *o, const uint64_t *valid, size_t nulls, size_t n, const void *const *data, size_t ndata, struct ArrowArray *out);

/* An array of the type null, which has no buffers. */
int brw_arr_null(brw_own *o, size_t n, struct ArrowArray *out);

/* Values of a numeric column from 8-byte patterns to their Arrow layout: `width` bytes each, or
 * bits, which need whole words of `out`. */
void brw_num_pack(const brw_col *c, const uint64_t *v, size_t n, void *out);

/* Memory that long strings lie in. A view has 31 bits for an offset, so a region stands for as many
 * buffers as it has started spans of 1 GB; each reaches to the end of the region. */
typedef struct {
    const uint8_t *p;
    size_t len;
} brw_region;
#define BRW_SPAN_BITS 30
static inline size_t brw_region_buffers(size_t len) { return len ? ((len - 1) >> BRW_SPAN_BITS) + 1 : 1; }
/* Arrow's view of a string of more than 12 bytes: this in place of the pointer. */
static inline uint64_t brw_view_ref(size_t first_buffer, uint64_t offset)
{
    return (first_buffer + (offset >> BRW_SPAN_BITS)) | (offset & ((UINT64_C(1) << BRW_SPAN_BITS) - 1)) << 32;
}
/* Views as Arrow has them. The long strings lie in the region that starts at `base`, whose first
 * buffer has this number. `out` may be `v`. */
void brw_views_translate(const brw_sv *v, size_t n, const uint8_t *base, size_t first_buffer, brw_sv *out);
/* An array of translated views. */
int brw_arr_views(brw_own *o, const brw_sv *views, const uint64_t *valid, size_t nulls, size_t n,
                  const brw_region *r, size_t nr, struct ArrowArray *out);

/* As brw_out_str, for all of BRW_STR_*. DICT gets a dictionary of the distinct
 * strings. */
int brw_arr_strings(brw_own *o, const brw_col *c, const brw_sv *v, const uint64_t *valid, size_t nulls, size_t n, int strings,
                    int nthreads, struct ArrowArray *out);
/* dictionary<uint32> of these codes, which are kept, and a copy of the strings of the dictionary. */
int brw_arr_dict(brw_own *o, const brw_col *c, const uint32_t *codes, const uint64_t *valid, size_t nulls, size_t n,
                 const brw_sv *dict, size_t size, struct ArrowArray *out);
/* A copy of a bitmap in `o`, and the number of zeros in it. NULL without an error when there are none. */
int brw_copy_valid(brw_own *o, const uint64_t *valid, size_t n, const uint64_t **out, size_t *nulls);

#endif
