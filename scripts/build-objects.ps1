# Parallel + cached object compilation for scripts\build.bat.
# Compiles vendored C sources (gcc C99) and app C++ TUs (g++) into
# build\obj\, skipping any object newer than its source (and, for C++
# TUs, newer than every header under src\). Missing objects compile in
# parallel (ForEach-Object -Parallel). Delete build\obj to force cold.
# Keep the source lists in sync with third_party\BUILD-NOTES.md.
param([switch]$Force)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$objDir = Join-Path $root "build\obj"
New-Item -ItemType Directory -Force $objDir | Out-Null

$jobs = [System.Collections.Generic.List[object]]::new()
function Add-Job([string]$Out, [string]$Src, [string[]]$Prefix, [bool]$CXX, [string]$HdrScope) {
    $jobs.Add([pscustomobject]@{ Out = $Out; Src = $Src; Prefix = $Prefix; CXX = $CXX; HdrScope = $HdrScope })
}

# ---- Vendored C (third_party\BUILD-NOTES.md is canonical) ----
$cflags = @("-O2", "-std=c99", "-DZSTD_LEGACY_SUPPORT=0", "-DZSTD_MULTITHREAD", "-D_WIN32_WINNT=0x0A00",
            "-DWINVER=0x0A00", "-Ithird_party\zstd\lib", "-Ithird_party\zstd\lib\common",
            "-Ithird_party\lzma-sdk\C", "-Ithird_party\zlib", "-Ithird_party\xxhash")
$zs = "third_party\zstd\lib"
$zstdSrcs = @(
    "common\debug.c", "common\entropy_common.c", "common\error_private.c",
    "common\fse_decompress.c", "common\pool.c", "common\threading.c",
    "common\xxhash.c", "common\zstd_common.c",
    "compress\fse_compress.c", "compress\hist.c", "compress\huf_compress.c",
    "compress\zstd_compress_literals.c", "compress\zstd_compress_sequences.c",
    "compress\zstd_compress_superblock.c", "compress\zstd_compress.c",
    "compress\zstd_double_fast.c", "compress\zstd_fast.c", "compress\zstd_lazy.c",
    "compress\zstd_ldm.c", "compress\zstd_opt.c", "compress\zstd_preSplit.c",
    "compress\zstdmt_compress.c",
    "decompress\huf_decompress.c", "decompress\zstd_ddict.c",
    "decompress\zstd_decompress_block.c", "decompress\zstd_decompress.c")
foreach ($s in $zstdSrcs) {
    Add-Job (Join-Path $objDir ("zs_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "$zs\$s") $cflags $false ""
}
Add-Job (Join-Path $objDir "zs_huf_amd64.o") (Join-Path $root "$zs\decompress\huf_decompress_amd64.S") $cflags $false ""
foreach ($s in @("Alloc.c", "Lzma2Dec.c", "Lzma2Enc.c", "LzmaDec.c", "LzmaEnc.c",
                "LzFind.c", "LzFindOpt.c", "LzFindMt.c", "CpuArch.c", "MtCoder.c",
                "MtDec.c", "Threads.c", "7zStream.c")) {
    Add-Job (Join-Path $objDir ("lz_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\lzma-sdk\C\$s") $cflags $false ""
}
Add-Job (Join-Path $objDir "xxh.o") (Join-Path $root "third_party\xxhash\xxhash.c") $cflags $false ""
foreach ($s in @("adler32.c", "crc32.c", "deflate.c", "inflate.c", "inffast.c",
                "inftrees.c", "trees.c", "zutil.c")) {
    Add-Job (Join-Path $objDir ("zl_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\zlib\$s") $cflags $false ""
}
# ---- LZMA SDK XZ/7z coders for foreign formats (read .xz/.7z, write .xz) ----
foreach ($s in @("Xz.c", "XzEnc.c", "XzDec.c", "XzIn.c", "XzCrc64.c", "XzCrc64Opt.c",
                "Sha256.c", "Sha256Opt.c", "Bra.c", "Bra86.c", "BraIA64.c", "Delta.c",
                "Ppmd8.c", "Ppmd8Dec.c", "Ppmd8Enc.c", "Ppmd7.c", "Ppmd7Dec.c",
                "Ppmd7Enc.c", "Bcj2.c",
                "7zAlloc.c", "7zArcIn.c", "7zBuf.c", "7zBuf2.c", "7zCrc.c",
                "7zCrcOpt.c", "7zDec.c")) {
    Add-Job (Join-Path $objDir ("lz_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\lzma-sdk\C\$s") $cflags $false ""
}
# ---- bzip2 1.0.8 (third_party\bzip2, BZ_NO_STDIO: streaming API only) ----
$bzflags = $cflags + @("-DBZ_NO_STDIO", "-Ithird_party\bzip2")
foreach ($s in @("blocksort.c", "bzlib.c", "compress.c", "crctable.c",
                "decompress.c", "huffman.c", "randtable.c")) {
    Add-Job (Join-Path $objDir ("bz_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\bzip2\$s") $bzflags $false ""
}
# ---- LZ4 frame encoder 1.9.4 (third_party\lz4; XXH32 from vendored xxhash) ----
$l4flags = $cflags + @("-Ithird_party\lz4")
foreach ($s in @("lz4.c", "lz4hc.c", "lz4frame.c")) {
    Add-Job (Join-Path $objDir ("l4_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\lz4\$s") $l4flags $false ""
}
# ---- libdeflate 1.24 (third_party\libdeflate: deflate compress only) ----
$dlflags = $cflags + @("-Ithird_party\libdeflate", "-Ithird_party\libdeflate\lib")
foreach ($s in @("deflate_compress.c", "utils.c")) {
    Add-Job (Join-Path $objDir ("dl_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\libdeflate\lib\$s") $dlflags $false ""
}
# CRC32 (PCLMULQDQ/VPCLMULQDQ): GCC 16 removed the evex512 target attribute
# libdeflate 1.24 emits for GCC>=14; defining __EVEX512__ makes both macros
# empty, which is exactly the GCC>=16 semantics. Verified compiling locally.
Add-Job (Join-Path $objDir "dl_crc32.o") `
    (Join-Path $root "third_party\libdeflate\lib\crc32.c") ($dlflags + @("-D__EVEX512__=1")) $false ""
foreach ($s in @("x86\cpu_features.c")) {
    Add-Job (Join-Path $objDir ("dl_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\libdeflate\lib\$s") $dlflags $false ""
}
# ---- FAST-LZMA2 (third_party\fast-lzma2, encoder path for .lcp) ----
# NO_XXHASH: FL2's bundled xxhash is excluded; its hash-bit stream prop
# would make output unreadable by the SDK decoder (see container.cpp).
$flflags = $cflags + @("-DNO_XXHASH", "-Ithird_party\fast-lzma2")
foreach ($s in @("dict_buffer.c", "fl2_common.c", "fl2_compress.c", "fl2_decompress.c",
                 "fl2_pool.c", "fl2_threading.c", "lzma2_dec.c", "lzma2_enc.c",
                 "radix_bitpack.c", "radix_mf.c", "radix_struct.c", "range_enc.c",
                 "util.c")) {
    Add-Job (Join-Path $objDir ("fl_" + [IO.Path]::GetFileNameWithoutExtension($s) + ".o")) `
        (Join-Path $root "third_party\fast-lzma2\$s") $flflags $false ""
}
# ---- Brotli 1.1.0 (third_party\brotli\c: common + dec + enc) ----
$brflags = $cflags + @("-Ithird_party\brotli\c\include")
foreach ($d in @("common", "dec", "enc")) {
    foreach ($f in Get-ChildItem (Join-Path $root "third_party\brotli\c\$d\*.c")) {
        Add-Job (Join-Path $objDir ("br_" + $d + "_" + [IO.Path]::GetFileNameWithoutExtension($f.Name) + ".o")) `
            $f.FullName $brflags $false ""
    }
}

# ---- UnRAR 7.3.3 RARDLL (third_party\unrar; read-only RAR decoding) ----
# File list mirrors upstream makefile OBJECTS + LIB_OBJ (RARDLL mode).
$urflags = @("-O2", "-std=c++17", "-DUNICODE", "-D_UNICODE", "-DRARDLL",
             "-DRAR_SMP", "-D_FILE_OFFSET_BITS=64", "-D_LARGEFILE_SOURCE",
             "-D_WIN32_WINNT=0x0A00", "-DWINVER=0x0A00", "-Ithird_party\unrar")
foreach ($s in @("rar", "strlist", "strfn", "pathfn", "smallfn", "global", "file",
                 "filefn", "filcreat", "archive", "arcread", "unicode", "system",
                 "crypt", "crc", "rawread", "encname", "resource", "match",
                 "timefn", "rdwrfn", "consio", "options", "errhnd", "rarvm",
                 "secpassword", "rijndael", "getbits", "sha1", "sha256",
                 "blake2s", "hash", "extinfo", "extract", "volume", "list",
                 "find", "unpack", "headers", "threadpool", "rs16", "cmddata",
                 "ui", "largepage", "filestr", "scantree", "dll", "qopen",
                 "isnt", "motw", "rarpch", "rs")) {
    Add-Job (Join-Path $objDir ("ur_" + $s + ".o")) `
        (Join-Path $root "third_party\unrar\$s.cpp") $urflags $true ""
}

# ---- App C++ TUs (linked into gui/cli/tests/selftest variants) ----
$cxxflags = @("-std=c++17", "-O2", "-Wall", "-Wextra", "-DUNICODE", "-D_UNICODE",
              "-D_WIN32_WINNT=0x0A00", "-DWINVER=0x0A00", "-DZSTD_LEGACY_SUPPORT=0",
              "-Isrc", "-Isrc\core", "-Isrc\platform", "-Isrc\ui", "-Isrc\formats",
              "-Ithird_party\zstd\lib", "-Ithird_party\lzma-sdk\C",
              "-Ithird_party\zlib", "-Ithird_party\xxhash", "-Ithird_party\bzip2",
              "-Ithird_party\lz4", "-Ithird_party\brotli\c\include")
$appDir = Join-Path $objDir "app"
New-Item -ItemType Directory -Force $appDir | Out-Null
$appSrcs = @("src\main.cpp", "src\cli_main.cpp", "src\formats\formats.cpp", "src\formats\rar_reader.cpp",
             "src\platform\shell_settings.cpp", "src\platform\assoc_registry.cpp",
             "src\ui\theme.cpp", "src\ui\text.cpp", "src\ui\gfx.cpp",
             "src\ui\main_window.cpp", "src\ui\options_window.cpp",
             "src\tests\test_main.cpp")
foreach ($f in Get-ChildItem (Join-Path $root "src\core\*.cpp")) {
    $appSrcs += ("src\core\" + $f.Name)
}
foreach ($s in $appSrcs) {
    $name = $s -replace '[\\]','_' -replace '\.cpp$',''
    Add-Job (Join-Path $appDir ($name + ".o")) (Join-Path $root $s) $cxxflags $true (Join-Path $root "src")
}
# selftest variant needs -DLC_SELFTEST_MAIN on its TU only
Add-Job (Join-Path $appDir "src_core_selftest_main_st.o") `
    (Join-Path $root "src\core\selftest_main.cpp") ($cxxflags + @("-DLC_SELFTEST_MAIN")) $true (Join-Path $root "src")

$newestHeader = (Get-ChildItem (Join-Path $root "src") -Recurse -Include *.h,*.hpp |
    Measure-Object LastWriteTime -Maximum).Maximum

$todo = @()
foreach ($j in $jobs) {
    $fresh = $false
    if ((Test-Path $j.Out) -and -not $Force) {
        $o = (Get-Item $j.Out).LastWriteTime
        $fresh = ($o -ge (Get-Item $j.Src).LastWriteTime)
        if ($fresh -and $j.CXX -and $newestHeader) { $fresh = ($o -ge $newestHeader) }
    }
    if (-not $fresh) { $todo += $j }
}

if ($todo.Count -gt 0) {
    Write-Host "build-objects: compiling $($todo.Count) of $($jobs.Count) objects..."
    $parallel = [Environment]::ProcessorCount
    $results = $todo | ForEach-Object -Parallel {
        $j = $_
        $compiler = if ($j.CXX) { "g++" } else { "gcc" }
        $prefix = $j.Prefix
        if ($j.CXX) { $prefix = $prefix + @("-c") } else { $prefix = $prefix + @("-c") }
        $err = & $compiler @prefix $j.Src -o $j.Out 2>&1
        [pscustomobject]@{ Src = $j.Src; Code = $LASTEXITCODE; Err = ($err -join "`n") }
    } -ThrottleLimit $parallel
    $failed = @($results | Where-Object Code -ne 0)
    foreach ($f in $failed) {
        Write-Host "FAILED $($f.Src)`n$($f.Err)"
    }
    if ($failed.Count -gt 0) { exit 1 }
    Write-Host "build-objects: done in parallelism $parallel"
} else {
    Write-Host "build-objects: all $($jobs.Count) objects fresh (cached)"
}
