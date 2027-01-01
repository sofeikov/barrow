/* The fixed records of a file, as docs/FORMAT.md lists them: writer.c fills them, file.c reads them. */
#ifndef BRW_FORMAT_H
#define BRW_FORMAT_H

#include "internal.h"

#define MAGIC UINT32_C(0x31575242)   /* "BRW1" */
#define VERSION 4                    /* the newest: a file with an FP_SPLIT node. 3: decimal or null column, 2: ZSTD node, 1: all others */
#define FILE_HEAD 64                 /* bytes before the first chunk */
#define CHUNK_ALIGN 64

typedef struct { uint64_t footer_at, footer_len, footer_sum; uint32_t version, magic; } rec_tail;
typedef struct { uint64_t rows; uint32_t cols, rgs, rg_rows, zero; uint64_t strings; uint64_t zero2; } rec_head;
typedef struct { uint32_t name, name_len, format, format_len; } rec_col;
typedef struct { uint64_t at, len, sum; brw_zone zone; uint64_t zero[2]; } rec_chunk;
typedef struct { uint32_t n, nulls, validity, zero; } rec_chunk_head;
_Static_assert(sizeof(rec_tail) == 32 && sizeof(rec_head) == 40 && sizeof(rec_col) == 16 && sizeof(rec_chunk) == 64
               && sizeof(rec_chunk_head) == 16, "records as in FORMAT.md");
enum { VALIDITY_NONE = 0, VALIDITY_ALL_NULL = 1, VALIDITY_MIXED = 2 };

#endif
