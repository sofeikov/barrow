/* What the files on numeric nodes share. */
#ifndef BRW_NUM_H
#define BRW_NUM_H

#include "internal.h"

/* Flags of a BITPACK node: the parts that are present (FORMAT.md). */
#define BP_FLAG_MODES 1
#define BP_FLAG_BASES 2
#define BP_FLAG_PATCHES 4

/* Flags of a BITPLANE node (docs/BIT_PLANES.md). */
#define VP_FLAG_TAGS 1

#endif
