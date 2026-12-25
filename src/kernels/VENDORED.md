# Vendored kernels

These files are unmodified copies from `hotkernels/src/hotkernels/_fused/` in
[sofeikov/hotkernels](https://github.com/sofeikov/hotkernels) (local checkout `kernel-arena`), commit `dc6bb609`, MIT licence.

| File | What it does |
|---|---|
| `_bitmask` | 1-bit masks: compare, combine, count, nonzero, compress |
| `_bp256`, `_bp256_simd.h` | 256-bit row bit packing: pack, unpack, sum, compare on packed fields |
| `_bitpacked` | Integer blocks of 1,024 values: FOR or DELTA, patches, block minimum and maximum |
| `_dict_rle` | Dictionary gather, code-set masks, bincount, run expansion |
| `_decimal` | Decimal `float64` columns compared on packed integers |

Do not edit these files here. Fix a kernel in hotkernels, then copy it again.
