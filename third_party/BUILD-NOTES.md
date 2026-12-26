# Build notes for the core (parent integration)

Verified 2026-12-26 with MinGW-w64 GCC 16.2.0 (UCRT, posix-seh) by
compiling a standalone self-test/CLI exe in a TEMP directory. Safe
testing only: no app was launched against the live session.

## What the parent must add to `scripts/build.bat`

1. **Core C++ sources** (the existing `src/core/*.cpp` glob already
   picks these up; `selftest_main.cpp` is guarded by
   `LC_SELFTEST_MAIN` and compiles to an empty TU without it, so it is
   harmless in the glob):

   - `src/core/container.cpp` — `.lcp` container + `lc_api` dispatch.
   - `src/core/cli.cpp` — `lc::run_cli`.
   - `src/core/selftest_main.cpp` — only with `-DLC_SELFTEST_MAIN`
     (standalone test exe; see below).

   `src/platform/thread_pool.h` and `src/platform/fileio.h` are
   header-only: no `.cpp` to add.

2. **Formats**: `src/formats/formats.cpp` (formats agent). The core
   calls `lc::formats::sniff_format / zip_write / any_extract /
   any_list / any_test` from `src/formats/formats.h`. Without it the
   link fails with undefined `lc::formats::*` symbols — expected until
   both land. (Standalone tests used a TEMP stub with the same API.)

3. **Vendored C sources** — compile as **C99 with `gcc`**, never with
   `g++` (the LZMA SDK headers conflict under C++). Suggested flags:
   `-O3 -std=c99 -DZSTD_LEGACY_SUPPORT=0 -D_WIN32_WINNT=0x0A00`.
   Our C++ TUs use `-O2 -std=c++17` plus `-DZSTD_LEGACY_SUPPORT=0`;
   includes are relative (`../../third_party/...`), so no extra `-I`
   is required for zstd/lzma/xxhash headers (zlib is the formats
   agent's concern). Link with `-lpthread`.

   zstd v1.5.7 (`third_party/zstd/lib`):

   ```
   common/debug.c common/entropy_common.c common/error_private.c
   common/fse_decompress.c common/pool.c common/threading.c
   common/xxhash.c common/zstd_common.c
   compress/fse_compress.c compress/hist.c compress/huf_compress.c
   compress/zstd_compress_literals.c compress/zstd_compress_sequences.c
   compress/zstd_compress_superblock.c compress/zstd_compress.c
   compress/zstd_double_fast.c compress/zstd_fast.c compress/zstd_lazy.c
   compress/zstd_ldm.c compress/zstd_opt.c compress/zstd_preSplit.c
   compress/zstdmt_compress.c
   decompress/huf_decompress.c decompress/zstd_ddict.c
   decompress/zstd_decompress_block.c decompress/zstd_decompress.c
   decompress/huf_decompress_amd64.S
   ```

   LZMA SDK 25.01 (`third_party/lzma-sdk/C`) — the MtCoder/LzFindMt/
   Threads/MtDec/7zStream files are required by `Lzma2Enc.c` /
   `LzmaEnc.c` even at 1 thread (link-time references):

   ```
   Alloc.c Lzma2Dec.c Lzma2Enc.c LzmaDec.c LzmaEnc.c LzFind.c
   LzFindOpt.c LzFindMt.c CpuArch.c MtCoder.c MtDec.c Threads.c 7zStream.c
   ```

   xxHash 0.8.3: compile `third_party/xxhash/xxhash.c` for the plain
   `XXH64*` symbols. Keep zstd's `lib/common/xxhash.c` too: it exports
   the namespaced `ZSTD_XXH*` symbols zstd itself uses, so there is no
   collision.

   Not needed by the core: zlib (formats only), zstd
   `deprecated/`+`legacy/`+`dictBuilder/`, LZMA SDK `7z*`/`Xz*`/
   `Util/` sources, xxhash `xxh_x86dispatch.c`.

4. **Standalone self-test exe** (optional, parent may wire as a second
   test target): compile `src/core/selftest_main.cpp` with
   `-DLC_SELFTEST_MAIN` plus `container.cpp` + `cli.cpp` + formats +
   the vendored objects above, console subsystem (`-municode`, no
   `-mwindows`). Prints `SELFTEST_OK <n> checks`.

## Notes

- `huf_decompress_amd64.S` is x86_64 GAS asm; `gcc` assembles it
  directly. Guard with an arch check if a 32-bit target ever appears.
- The core uses `std::thread` (posix MinGW). `-lpthread` is required
  on this toolchain for the vendored `pool.c`/`threading.c` too.
- LZMA2 encode uses the SDK in-memory stream interface with
  `numThreads=1` per chunk; parallelism comes from our chunk pool.
  Concurrent LZMA2 encoders are capped by the profile memory budget
  (`LzmaGate` in `container.cpp`, ~10x dict per worker estimate).
