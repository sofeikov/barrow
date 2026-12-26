# Vendored zstd

These files are unmodified copies from the official release [zstd 1.6.0](https://github.com/facebook/zstd/releases/tag/v1.6.0), file `zstd-1.6.0.tar.gz`, BSD licence (`LICENSE`).

Only the folders `common`, `compress` and `decompress` of `lib/` are here, without the assembly file. The Makefile builds them without assembly, without threads and without exported symbols.

Do not edit these files. To update them, copy them again from a release.
