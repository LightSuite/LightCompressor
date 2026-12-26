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
$cflags = @("-O2", "-std=c99", "-DZSTD_LEGACY_SUPPORT=0", "-D_WIN32_WINNT=0x0A00",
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

# ---- App C++ TUs (linked into gui/cli/tests/selftest variants) ----
$cxxflags = @("-std=c++17", "-O2", "-Wall", "-Wextra", "-DUNICODE", "-D_UNICODE",
              "-D_WIN32_WINNT=0x0A00", "-DWINVER=0x0A00", "-DZSTD_LEGACY_SUPPORT=0",
              "-Isrc", "-Isrc\core", "-Isrc\platform", "-Isrc\ui", "-Isrc\formats",
              "-Ithird_party\zstd\lib", "-Ithird_party\lzma-sdk\C",
              "-Ithird_party\zlib", "-Ithird_party\xxhash")
$appDir = Join-Path $objDir "app"
New-Item -ItemType Directory -Force $appDir | Out-Null
$appSrcs = @("src\main.cpp", "src\cli_main.cpp", "src\formats\formats.cpp",
             "src\platform\shell_settings.cpp", "src\platform\assoc_hash.cpp",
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
