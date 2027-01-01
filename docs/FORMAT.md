# The barrow file format

A barrow file stores one table. Each column is cut into row groups, and each piece is stored as a tree of encodings that kernels can scan without decoding it first.

All numbers are little-endian. "Padded" means zero bytes up to the next multiple of 8. Offsets are from the start of the file unless the text says otherwise.

## File

```
magic "BRW1", uint32 version, zeros up to byte 64
row group 0:  column chunk 0, column chunk 1, ...
row group 1:  ...
footer
tail (32 bytes)
```

Each column chunk starts at a multiple of 64 bytes. The bytes in between are zero.

The tail is the last 32 bytes of the file:

| Bytes | Field |
|---|---|
| 0 to 7 | offset of the footer |
| 8 to 15 | length of the footer |
| 16 to 23 | XXH64 of the footer, seed 0 |
| 24 to 27 | version |
| 28 to 31 | magic `BRW1` |

A reader maps the file, reads the tail, checks the footer, and then touches only the chunks it needs. It compares each of them with its checksum before it uses a value of it.

Every byte is covered. The footer and the chunks have checksums. The magic number, the version and the tail are compared with what they must be. The other bytes are the zeros before the first chunk and between chunks. No reader needs them, and a check of the whole file can test that they are zero.

The version of a new file is the lowest one that has all it needs. It never gets lower when rows are added to the file.

| Version | The file has |
|---|---|
| 4 | a BITPLANE node |
| 3 | a column of decimals or of the type null |
| 2 | a ZSTD node |
| 1 | none of the above |

It is the same in the head and in the tail. Everything else is equal in all versions. So an old reader says that a file is too new for it, instead of that it is damaged. And a new file that needs nothing new stays readable for it.

## Footer

The footer has fixed-size records, so a reader finds the record of any chunk by arithmetic. It does not parse the records of other columns. Example: in a table of 10,000 columns, the records of one column are one column record and one chunk record for each row group. Two things still touch more of the footer. When a file is opened, the checksum of the whole footer is compared. And a column that is asked for by its name is searched in the column records, one after the other.

| Part | Content |
|---|---|
| head, 40 bytes | uint64 rows, uint32 columns, uint32 row groups, uint32 rows in a full group, uint32 zero, uint64 length of the string area, uint64 zero |
| columns, 16 bytes each | uint32 offset and uint32 length of the name, uint32 offset and uint32 length of the Arrow format string, in the string area |
| chunks, 64 bytes each | row group by row group, and column by column inside one |
| string area | names and format strings, each ended by a zero byte, padded |

One chunk record:

| Bytes | Field |
|---|---|
| 0 to 7 | offset of the chunk |
| 8 to 15 | length of the chunk |
| 16 to 23 | XXH64 of the chunk, seed 0 |
| 24 to 31 | zone minimum |
| 32 to 39 | zone maximum |
| 40 to 43 | nulls |
| 44 to 47 | zone flags: 1 bounds are valid, 2 there are NaNs, 4 sorted without nulls |
| 48 to 63 | zero |

Zone bounds cover the values that are not null:

- **Integers:** the smallest and largest value as int64. A uint64 is stored as `value ^ 2^63`, which keeps the order.
- **Floats:** the bits of a float64. NaNs are left out and set flag 2.
- **Strings:** the first 8 bytes as a big-endian number, padded with zeros. The maximum stands for every string that starts with it. Example: for `["apple", "watermelon"]` the maximum is `"watermel"`, so a search for `"watermelons"` must still read the chunk.

## Adding rows

A file never changes in place. To add rows, a writer makes a new file from the old one:

1. It copies the bytes of all full row groups, from the start of the file to the end of the last chunk that belongs to one of them. The chunks keep their offsets and checksums.
2. It writes the rows of the last row group again if that one is not full, together with the new rows.
3. It writes a footer, with the old records for the chunks that it kept, and the tail.
4. It renames the new file to the name of the old one.

Example: a file of 300,000 rows has three row groups. Two of them are full, and the third has 37,856 rows. With 1,000 new rows, the first two stay, and the third is written again with 38,856.

The version of the new file is not lower than that of the old one. A reader does not see that rows were added.

A table may also have several files with the same columns. The format does not know about that. The reader puts the row groups of the files one after the other. See "Several files as one table" in the [Python interface](PYTHON_API.md).

## Logical types

The type of a column is its Arrow format string, such as `l` for int64, `tsu:UTC` for a timestamp, or `u` for text. Three classes of values are stored:

| Class | Types | Value in a node |
|---|---|---|
| I64 | bool, all integers, date, time, timestamp, duration | the value as int64; uint64 as `value ^ 2^63` |
| I64 | decimal | `value * 10^scale` as int64 |
| I64 | null | none: every row is null, so no chunk has a node |
| I64 | float32 | the 32 bits, extended with zeros |
| F64 | float64 | the 64 bits |
| STR | utf8, binary | bytes |

A decimal has the format string `d:P,S`, with `P` digits in all and `S` of them behind the point. Example: `d:15,2` has 12.50 as 1250. The string may end in `,32`, `,64`, `,128` or `,256`, the number of bits of a value in Arrow. Without it, they are 128. The file always stores an int64, whatever `P` is. `S` is 0 to 38.

## Column chunk

| Part | Content |
|---|---|
| head, 16 bytes | uint32 rows, uint32 nulls, uint32 validity kind, uint32 zero |
| validity | see below |
| root node | absent when every value is null |

Validity kinds:

| Kind | Meaning | Bytes |
|---|---|---|
| 0 | no nulls | none |
| 1 | all null | none |
| 2 | mixed | one tag byte for each block, padded, then 128 bytes for each block with tag 2 |

A tag is 0 for a block without nulls, 1 for a block of nulls only, and 2 for a block with its own 1,024 bits. A set bit means "not null", as in Arrow. Bits above the last row are zero.

A row that is null still has a slot in the root node. The writer puts the previous value there, so a null does not widen a block or end a run. The text nodes STR_RAW, FSST and ZSTD are the exception: a null is an empty string in them, because a copy of the previous string would take its full length again. Readers must not use the slot of a null for anything. Zone bounds and block bounds stay those of real values.

## Narrow array

Metadata is stored as narrow arrays. A narrow array holds `n` int64 values as unsigned offsets from one base.

| Part | Content |
|---|---|
| base | int64 |
| width | uint64: 0, 1, 2, 4 or 8 bytes |
| offsets | `n * width` bytes, padded |

Value `i` is `base + offset[i]`, modulo 2^64. At width 0 every value is the base. At width 8 the base is 0.

Example: `[1000, 1003, 1001]` is base 1000, width 1, and the bytes `0, 3, 1`.

## Nodes

Every node starts with 16 bytes: uint8 encoding, uint8 class, uint16 flags, uint32 values `n`, uint64 length of the whole node. Flags are 0 where the encoding defines none, and a reader refuses flags that it does not know. The length includes the header and all kids, and is a multiple of 8. A block is 1,024 values.

Kids are nodes inside a node. An encoding that produces integers (codes, positions, run ends, offsets) stores them as a kid of class I64, and the kid picks its own encoding. This is the cascade. Example: a status column can be `dict(rle(raw, raw), str)`: string to code, codes to runs.

### CONST (0)

One value for every row. Body: the 8 bytes of the value. Strings: uint64 length, then the bytes, padded.

### RAW (1)

- **I64:** a narrow array of `n` values. At width 8 the base must be 0.
- **F64:** `n * 8` bytes.

### BITPACK (2), class I64

FOR and DELTA blocks as `src/kernels/_bitpacked.h` defines them. Let `B` be the number of blocks.

| Part | Present | Content |
|---|---|---|
| widths | always | `B` bytes, padded |
| minimums | always | narrow array of `B` |
| spans | always | narrow array of `B`: maximum - minimum |
| modes | flag 1 | `B` bytes, padded; without it every block is FOR |
| steps | flag 1 | narrow array of `B` |
| bases | flag 2 | narrow array of `B`: base - minimum; without it every base is the minimum |
| patch counts | flag 4 | narrow array of `B` |
| patch positions | flag 4 | uint16 for each patch, padded |
| patch values | flag 4 | narrow array, one for each patch |
| payload | always | `32 * width` bytes for each group of 256 values, block after block |

Payload offsets are not stored. They follow from the widths. The block minimum and maximum are the second level of zone maps: they decide most blocks of a comparison without reading the payload.

### DECIMAL (3), class F64

Scaled integers with exceptions as `src/kernels/_decimal.h` defines them.

| Part | Content |
|---|---|
| widths, modes, scales | `B` bytes each, each padded |
| bases | narrow array of `B` |
| spans | narrow array of `B`: largest scaled integer - base |
| exception counts | narrow array of `B` |
| exception positions | uint16 for each exception, padded |
| exception bits | uint64 for each exception |
| payload | block after block: 8 bytes a value for a raw block, otherwise as in BITPACK |

### DICT (4), all classes

Body: uint64 number of distinct values, 1 to 65,536. Kid 0 holds the codes, kid 1 the distinct values in rising order (integers as int64, floats by their bits as uint64, strings by bytes). A comparison on sorted values is a range of codes, so it runs on the packed codes and uses their block bounds as zone maps. For floats this holds only where the values that pass are neighbours in the order of their bits. That order puts negative numbers last, from the one nearest to zero to the smallest. Example: with values below zero, `x > 5` is one range, and `x > -5` is not. The codes may not be a SCALE node.

**Shared prefixes.** Sorted strings often start as the one before does. With flag 1, which only a dictionary of strings may have, each entry leaves out these bytes. Kid 1 then holds what is left of each string, as STR_RAW, FSST or ZSTD, and one uint8 for each entry follows it, padded: how many bytes the entry shares with the one before, 0 for the first. Example: `["http://a.com", "http://a.com/x", "http://b.com"]` is stored as the strings `"http://a.com", "/x", "b.com"` and the bytes `0, 12, 7`. A reader puts the entries together once, when it opens the chunk. So this costs nothing later. Opening takes about as long as without it, because there is less to decompress.

### RLE (5), classes I64 and F64

Body: uint64 number of runs. Kid 0 holds the run ends (rising, the last is `n`), kid 1 the value of each run.

### SPARSE (6), classes I64 and F64

One frequent value and a list of the others. Body: uint64 number of others, then the 8 bytes of the frequent value. Kid 0 holds the rising positions, kid 1 the values there. When there are no others the node is a CONST instead.

The entries of a dictionary, run ends and positions never repeat. The writer therefore stores them without kids of their own, except that a SCALE has one. Readers do not rely on this.

### STR_RAW (7), class STR

Body: uint64 length of the bytes, the bytes (padded), then kid 0: `n + 1` rising offsets, the first 0.

### FSST (8), class STR

Body: uint64 length of the symbol table, the table (padded), uint64 length of the compressed bytes, the bytes (padded), then kid 0: `n + 1` rising offsets into the compressed bytes.

The symbol table is one byte for the number of symbols `s`, 0 to 255, then `s` bytes of symbol lengths (1 to 8), then the symbols one after another. Code `c < s` stands for symbol `c`. Code 255 means that the next byte stands for itself. Strings are compressed one by one, so each can be decompressed alone.

Symbols are distinct. At each position the encoder must take the longest symbol that matches, and code 255 only where none does. Equal strings then have equal compressed bytes, and a reader relies on that: it answers `=` and `IN` by comparing compressed bytes.

### SCALE (9), class I64

Integers with a common divisor. Body: int64 base, uint64 factor, at least 2. Kid 0 holds the quotients and is a RAW, BITPACK or BITPLANE node. A value is `base + factor * quotient`. No quotient is negative, and no value wraps around. Example: timestamps in milliseconds that all fall on full seconds have the factor 1,000 and take 10 bits less each. A comparison divides its constants once, and then runs on the packed quotients.

### ZSTD (11), class STR

The text of all strings, one after another, cut into frames of [zstd](https://github.com/facebook/zstd). Each frame can be decompressed alone. Body:

| Part | Content |
|---|---|
| frames | uint64 `F`, 1 to `n` |
| rows | narrow array of `F`: for each frame, the number of the string after its last one |
| ends | narrow array of `F`: for each frame, where it ends in the compressed bytes |
| compressed bytes | the frames one after another, padded |
| kid 0 | `n + 1` rising offsets into the text before compression, the first 0 |

A frame holds one string or more, and a string never lies in two frames. The first frame starts at string 0. Both arrays rise strictly, and the last of the "rows" is `n`. The text of a frame goes from the offset of its first string to the offset after its last one. The length of the whole text is the last offset.

Example: 5,000 strings of 100 bytes are 500,000 bytes of text. Two frames with the rows `[3072, 5000]` hold the strings 0 to 3,071 and 3,072 to 4,999. To read string 4,000, a reader decompresses the second frame only.

Each frame is one zstd frame without a dictionary, and its header states the size of its content. A reader refuses the node when that size is not the length of the text that the offsets give. It also refuses a node whose text is longer than 256 times the compressed bytes plus 1 MB. So a small file cannot make it take much memory. A writer must keep to this limit, and use another text node where it cannot.

The writer ends a frame with the first block of 1,024 strings that brings it above 256 KB. If the frame would then have more than 512 KB, it ends with the first string that brings it above 256 KB instead. A rest below 128 KB joins the frame before. Example: a block of web pages with 5 KB each is cut into about 20 frames. As kid 1 of a DICT, the node has frames of twice this size, or a single one with `text="small"`: a reader needs all entries when it opens the chunk. Readers do not rely on any of this.

Equal strings do not have equal compressed bytes here. For `=` and `IN`, a reader first compares the lengths, which the offsets give, and decompresses a frame only when a length in it matches.

### BITPLANE (12), class I64

Vertical bit-planes for blocks of 1,024 rows (`src/kernels/_bitplane.h`). Each block stores non-negative residuals `x - min[b]` transposed into `widths[b]` contiguous planes, MSB-first (`p = 0` is bit `widths[b] - 1`).

Flags: bit 0 (`VP_FLAG_TAGS = 1`) says the node stores per-plane tags; all other bits must be 0.

| Part | Present | Content |
|---|---|---|
| widths | always | `B` bytes (`0` to `64`), padded |
| mins | always | narrow array of `B` int64 values |
| spans | always | narrow array of `B` int64 values: `(uint64_t)max[b] - (uint64_t)min[b]` |
| tags | flag 1 | `sum_b ceil(widths[b] / 4)` bytes, padded |
| payload | always | block after block, raw planes MSB-first (`ceil(count_b / 64) * 8` bytes each) |

When flag 1 is set, each block stores four 2-bit tags per byte (LSB-first): `0` means all bits in the plane are 0 (no payload bytes), `1` means all bits are 1 (no payload bytes), `2` means a raw plane follows in the payload, and `3` is invalid. Unused high bits in a block's final tag byte must be 0. In the final block when `count_b` is not a multiple of 64, unused high bits in the last word of every raw plane must be 0. A reader checks `widths[b] <= 64`, `max[b] >= mins[b]`, `spans[b] <= mask(widths[b])`, valid tags, exact payload length, and zero tail bits.

The encoding number 10 is not a node. It names the shared prefixes in the option that forbids encodings.
