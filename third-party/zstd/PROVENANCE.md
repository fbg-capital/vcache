# zstd 1.5.7 (library subset)

Upstream: https://github.com/facebook/zstd, release `v1.5.7`, from the `lib/`
directory of `zstd-1.5.7.tar.gz` (SHA-256
`eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3`, as published
beside the tarball). Used to compress cache entries (`src/storage/chain.cc`).

## What is vendored

| File | Purpose |
| --- | --- |
| `zstd.h`, `zstd_errors.h` | public headers |
| `common/` | shared internals: entropy tables, error codes, xxhash |
| `compress/` | the compressor, every strategy (the level table names them all) |
| `decompress/` | the decompressor, C only |
| `LICENSE` | BSD 3-clause (upstream is dual BSD / GPLv2; vcache takes BSD) |

The Makefile builds every `.c` here with `-DZSTD_DISABLE_ASM -DZSTD_TRACE=0`,
single-threaded.

## What upstream ships that is not here

- **`decompress/huf_decompress_amd64.S`**: an x86-64 Huffman decoder in
  assembly. Its C equivalent is selected by `ZSTD_DISABLE_ASM` on every target,
  so one source list builds everywhere; entries are small enough that the
  difference does not show beside reading them.
- **`common/pool.*`, `common/threading.*`, `compress/zstdmt_compress.*`**:
  multithreaded compression, compiled only with `ZSTD_MULTITHREAD`. vcache
  compresses one entry per compile process, in that process.
- **`common/debug.c`**: defines the debug level, read only when `DEBUGLEVEL` is
  2 or more.
- **`dictBuilder/`, `legacy/`, `deprecated/`, `dll/`**: dictionary training,
  pre-1.0 formats and old APIs. Entries use none of them.

## Updating

Fetch the release tarball and its `.sha256`, check them, copy the files listed
above from `lib/`, then run `make test`: the `storage::Blob compression` unit
tests and the integration sections on entries cover both directions. A newer
zstd decodes every frame an older one wrote, so entries already stored stay
readable.
