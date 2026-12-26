/* Text in zstd frames: the body of a ZSTD node (docs/FORMAT.md). Each frame holds whole strings and
 * is decompressed alone, when somebody reads one of them for the first time. */
#ifndef BRW_FRAMES_H
#define BRW_FRAMES_H

#include "internal.h"

/* Bytes behind the text of each frame in memory. Reads that go past the end of a string end among
 * them, so they never meet a thread that decompresses the next frame. */
#define FRAME_GAP 32

typedef struct {
    const uint8_t *packed;
    size_t size;                 /* of `packed` */
    uint64_t from, to;           /* its part of the text */
    uint32_t row, end;           /* its strings */
    atomic_bool done;            /* its text is in memory */
} brw_frame;

struct brw_frames {
    uint32_t n;
    atomic_bool damaged;         /* a frame did not hold what it should */
    uint8_t *text;               /* room for all frames and their gaps, or NULL: brw_frames_unpack only */
    const uint32_t *of;          /* the frame of the first string of each block */
    brw_frame f[];
};

/* The frame of a string. */
static inline uint32_t brw_frame_of(const brw_frames *fr, size_t row)
{
    uint32_t i = fr->of[row / BRW_BLOCK];
    while (fr->f[i].end <= row) i++;
    return i;
}

/* Read the table of frames for so many strings, and find their bytes. */
int brw_frames_open(brw_in *in, size_t strings, brw_arena *a, brw_frames **out);
/* Find the text of each frame with the offsets of the strings, and check it so far that nothing
 * below writes outside its memory. */
int brw_frames_place(brw_frames *fr, const brw_node *offsets, brw_arena *a);
/* Set up `text`. Its pages are not touched before a frame needs them. */
int brw_frames_reserve(brw_frames *fr, brw_arena *a);

/* The text of frame i: byte x of the whole text is at [x], for x from `from` to `to`. Any thread
 * may call this. NULL when out of memory. A frame that does not decompress gives zeros and sets
 * `damaged`. */
const uint8_t *brw_frames_text(brw_frames *fr, size_t i);
/* Decompress these frames now, with the help of idle threads. */
void brw_frames_ahead(brw_frames *fr, const uint32_t *which, size_t n);
/* All of the text without gaps. An error when a frame does not decompress. */
int brw_frames_unpack(brw_frames *fr, uint8_t *out);
/* 0, or an error when a frame that was read is damaged. */
int brw_frames_check(const brw_frames *fr);

/* Compress the n strings text[off[i] .. off[i + 1]) in frames of a little more than `least` bytes. 1 when
 * done. 0, and nothing written, when the text is so much larger that brw_frames_place would refuse it. */
int brw_frames_put(const uint8_t *text, const uint64_t *off, size_t n, size_t least, int level, brw_buf *out, brw_arena *a);
/* Compressed bytes over plain ones for a sample of strings that have `bytes` > 0 bytes in all. Below 0
 * on error. */
double brw_frames_ratio(const brw_sv *v, size_t n, size_t bytes, brw_arena *a);

#endif
