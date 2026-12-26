# ZIP benchmark harness: LightCompressor vs 7-Zip vs WinRAR.
# For every cell it (1) compresses a deterministic mixed corpus with the
# exact CLI/settings recorded in the report, (2) times compress (median of
# -Runs after one warmup), (3) extracts the produced archive with 7-Zip
# (common extractor) and SHA256-compares every extracted file against the
# corpus. Any hash mismatch = FAIL row and exit code 1. Nothing in this
# script is a claim until the integrity column says PASS.
#
#   scripts\bench_zip.ps1 [-Tier medium|large] [-Runs 3] [-SkipWinRAR]
#                         [-ZipOnly] [-WorkDir <path>] [-DataDrive <letter>]
#
# Corpus and archives live on one volume per run so results are honest
# per-disk numbers: default is the repo volume (C:, NVMe here); pass
# -DataDrive E (SATA SSD) or F (HDD) to generate the corpus and write
# archives on that drive instead. CPU-bound cells barely move; I/O-bound
# ones (extract, store, huge random files) show the disk difference.
#
# Corpus (seeded, regenerated only when missing):
#   text/  word-salad documents + logs + csv/json (highly compressible)
#   wav/   PCM sine/square/noise (delta-friendly)
#   img/   BMP gradients+noise, PNG/JPG roundtrips of generated bitmaps
#   exe/   copies of a few Windows system binaries (BCJ-friendly)
#   rand/  cryptographic-random files named .jpg/.zip/.mp3 (incompressible)
#   misc/  empty file, 1-byte file, highly repetitive file
param(
    [ValidateSet("medium", "large")]
    [string]$Tier = "medium",
    [int]$Runs = 3,
    [switch]$SkipWinRAR,
    [switch]$SkipZpaq,
    [switch]$ZipOnly,
    [string]$WorkDir = "",
    [string]$DataDrive = ""
)
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
$seven = "$env:ProgramFiles\7-Zip\7z.exe"
$rarExe = "$env:ProgramFiles\WinRAR\Rar.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
if (-not (Test-Path $seven)) { throw "7-Zip not found at $seven" }
if (-not $SkipWinRAR -and -not (Test-Path $rarExe)) {
    Write-Warning "WinRAR console (Rar.exe) not found; WinRAR cells will be skipped."
    $SkipWinRAR = $true
}
if (-not $WorkDir) {
    if ($DataDrive) {
        $WorkDir = "${DataDrive}:\LightCompressorBench-$Tier"
    } else {
        $WorkDir = "$root\build\qa\bench-zip-$Tier"
    }
}
Write-Host "bench volume: $WorkDir"
$src = "$workDir-corpus"
$cellDir = "$WorkDir\cells"
New-Item -ItemType Directory -Force $cellDir | Out-Null

# ---------------------------------------------------------------- corpus
$targetBytes = if ($Tier -eq "large") { 500MB } else { 150MB }
$manifest = "$src.manifest.csv"
if (-not (Test-Path $manifest)) {
    Remove-Item $src -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force "$src\text", "$src\wav", "$src\img", "$src\exe", "$src\rand", "$src\misc\" | Out-Null
    Write-Host "generating $Tier corpus (~$([math]::Round($targetBytes/1MB)) MiB) in $src ..."
    $rng = [System.Random]::new(20261226)
    $words = "lorem ipsum dolor amet consectetur adipiscing elit sed do eiusmod tempor incididunt labore dolore magna aliqua enim minim veniam quis nostrud exercitation ullamco laboris nisi aliquip ex ea commodo consequat the quick brown fox jumps over lazy dog".Split()
    # --- text: seeded line pool tiled into documents (~30% of target).
    # Pool lines are generated once (fast); tiling with a per-file salt
    # line every 128 lines mimics log/template repetition realistically.
    $pool = @()
    for ($k = 0; $k -lt 512; $k++) {
        $pool +=, (((1..14 | ForEach-Object { $words[$rng.Next(0, $words.Count)] }) -join ' '))
        $pool +=, "$($rng.Next(0,1000000)),item$($rng.Next(0,9999)),$($words[$rng.Next(0,$words.Count)]),$($rng.NextDouble())"
        $pool +=, "{`"id`":$($rng.Next(0,1000000)),`"tag`":`"$($words[$rng.Next(0,$words.Count)])`",`"v`":$($rng.NextDouble())}"
    }
    $textTarget = [long]($targetBytes * 0.30)
    $written = 0; $idx = 0
    while ($written -lt $textTarget) {
        $idx++
        $ext = @("txt", "log", "md", "csv", "json")[$idx % 5]
        $path = "$src\text\doc{0:D3}.{1}" -f $idx, $ext
        $fileTarget = 2MB + $rng.Next(0, 3MB)
        $writer = New-Object IO.StreamWriter($path, $false, [Text.Encoding]::ASCII)
        $fileWritten = 0; $ln = 0
        $chunk = New-Object System.Text.StringBuilder
        while ($fileWritten -lt $fileTarget) {
            if ($ln % 128 -eq 0) { [void]$chunk.AppendLine("seed=$idx line=$ln") }
            [void]$chunk.AppendLine($pool[$rng.Next(0, $pool.Count)])
            $ln++
            if ($chunk.Length -ge 262144) {
                $writer.Write($chunk.ToString())
                $fileWritten += $chunk.Length
                [void]$chunk.Clear()
            }
        }
        $writer.Write($chunk.ToString())
        $writer.Dispose()
        $written += $fileWritten
    }
    # --- wav: PCM sine/noise. A 2-second chunk per file is generated once
    # (fast int16[] block writes) and tiled to the file length with a
    # per-tile phase shift so blocks are similar but not identical.
    for ($i = 1; $i -le 10; $i++) {
        $fileBytes = [long]($targetBytes * 0.20 / 10)
        $freq = 200 + $rng.Next(0, 1800)
        $chunkSamples = 44100 * 2 * 2  # 2 seconds stereo int16 frames *2ch
        $chunk = New-Object 'int16[]' $chunkSamples
        for ($s = 0; $s -lt $chunkSamples; $s += 2) {
            $t = ($s / 2) / 44100.0
            if ($i % 3 -eq 0) {
                $v = $rng.NextDouble() * 2 - 1
            } else {
                $v = [Math]::Sin(2 * [Math]::PI * $freq * $t) * 0.8
            }
            $sample = [int16]($v * 12000)
            $chunk[$s] = $sample
            $chunk[$s + 1] = $sample
        }
        $chunkBytes = [byte[]]::new($chunkSamples * 2)
        [Buffer]::BlockCopy($chunk, 0, $chunkBytes, 0, $chunkBytes.Length)
        $fs = [IO.File]::Create("$src\wav\tone{0:D2}.wav" -f $i)
        $bw = New-Object IO.BinaryWriter $fs
        $dataBytes = $fileBytes - 44
        $bw.Write([Text.Encoding]::ASCII.GetBytes("RIFF")); $bw.Write([uint32](36 + $dataBytes))
        $bw.Write([Text.Encoding]::ASCII.GetBytes("WAVEfmt ")); $bw.Write([uint32]16)
        $bw.Write([uint16]1); $bw.Write([uint16]2); $bw.Write([uint32]44100)
        $bw.Write([uint32](44100 * 4)); $bw.Write([uint16]4); $bw.Write([uint16]16)
        $bw.Write([Text.Encoding]::ASCII.GetBytes("data")); $bw.Write([uint32]$dataBytes)
        $left = $dataBytes; $tile = 0
        while ($left -gt 0) {
            $n = [int][Math]::Min($left, $chunkBytes.Length)
            if ($tile -gt 0 -and $n -eq $chunkBytes.Length) {
                # Phase-shifted tile: rotate the chunk by a few samples.
                $shift = ($tile * 997) % $chunkSamples
                $tmp = New-Object byte[] $chunkBytes.Length
                [Buffer]::BlockCopy($chunkBytes, ($shift * 2) % $chunkBytes.Length, $tmp, 0, $chunkBytes.Length - (($shift * 2) % $chunkBytes.Length))
                [Buffer]::BlockCopy($chunkBytes, 0, $tmp, $chunkBytes.Length - (($shift * 2) % $chunkBytes.Length), (($shift * 2) % $chunkBytes.Length))
                $bw.Write($tmp)
            } else {
                $bw.Write($chunkBytes, 0, $n)
            }
            $left -= $n; $tile++
        }
        $bw.Dispose(); $fs.Dispose()
    }
    # --- img: BMP gradients+noise + a couple of PNG/JPG, ~15%
    Add-Type -AssemblyName System.Drawing
    $imgTarget = [long]($targetBytes * 0.15); $imgWritten = 0; $ii = 0
    while ($imgWritten -lt $imgTarget) {
        $ii++
        $w = 1024 + $rng.Next(0, 1024); $h = 768 + $rng.Next(0, 768)
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        for ($y = 0; $y -lt $h; $y += 16) {
            $c = [System.Drawing.Color]::FromArgb(255, ($y * 255 / $h), (($y * 7) % 256), 128)
            $br = New-Object System.Drawing.SolidBrush $c
            $g.FillRectangle($br, 0, $y, $w, 16); $br.Dispose()
        }
        for ($k = 0; $k -lt 200; $k++) {
            $br = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb($rng.Next(256), $rng.Next(256), $rng.Next(256), $rng.Next(256)))
            $g.FillRectangle($br, $rng.Next(0, $w), $rng.Next(0, $h), $rng.Next(4, 200), $rng.Next(4, 200))
            $br.Dispose()
        }
        $g.Dispose()
        $ext = @("bmp", "png", "jpg")[$ii % 3]
        $fmt = switch ($ext) { "png" { [System.Drawing.Imaging.ImageFormat]::Png } "jpg" { [System.Drawing.Imaging.ImageFormat]::Jpeg } default { [System.Drawing.Imaging.ImageFormat]::Bmp } }
        $p = "$src\img\pic{0:D3}.{1}" -f $ii, $ext
        $bmp.Save($p, $fmt); $bmp.Dispose()
        $imgWritten += (Get-Item $p).Length
    }
    # --- exe: copies of system binaries (read-only inputs), ~15%
    $exeTarget = [long]($targetBytes * 0.15); $exeWritten = 0; $ei = 0
    $firstExe = $null
    $exeNames = @("kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll", "ntdll.dll", "msvcrt.dll", "powershell.exe")
    foreach ($n in $exeNames) {
        $cand = "$env:SystemRoot\System32\$n"
        if (Test-Path $cand) {
            $ei++
            $dstExe = "$src\exe\sys$($ei.ToString('D2'))-$n"
            Copy-Item $cand $dstExe -Force
            if (-not $firstExe) { $firstExe = $dstExe }
            $exeWritten += (Get-Item $dstExe).Length
            if ($exeWritten -ge $exeTarget) { break }
        }
    }
    while ($exeWritten -lt $exeTarget -and $firstExe) {
        $ei++
        $dup = "$src\exe\dup$($ei.ToString('D2')).dll"
        Copy-Item $firstExe $dup -Force
        $exeWritten += (Get-Item $firstExe).Length
    }
    # --- rand: incompressible random bytes, ~18%
    $randTarget = [long]($targetBytes * 0.18); $randWritten = 0; $ri = 0
    $buf = New-Object byte[] (1MB)
    while ($randWritten -lt $randTarget) {
        $ri++
        $ext = @("jpg", "zip", "mp3", "bin")[$ri % 4]
        $p = "$src\rand\rnd{0:D3}.{1}" -f $ri, $ext
        $fileTarget = [long](1MB + $rng.Next(0, 4MB))
        $fs = [IO.File]::Create($p)
        $left = $fileTarget
        while ($left -gt 0) {
            $n = [int][Math]::Min($left, $buf.Length)
            $rng.NextBytes($buf)
            $fs.Write($buf, 0, $n)
            $left -= $n; $randWritten += $n
        }
        $fs.Dispose()
    }
    # --- misc: edge cases
    [IO.File]::WriteAllBytes("$src\misc\empty.txt", [byte[]]@())
    [IO.File]::WriteAllBytes("$src\misc\one.bin", [byte[]]@(42))
    $rep = New-Object byte[] (2MB)
    for ($k = 0; $k -lt $rep.Length; $k++) { $rep[$k] = [byte]($k % 251) }
    [IO.File]::WriteAllBytes("$src\misc\repetitive.bin", $rep)
    # manifest: relative path -> sha256 (leaf names are unique per subdir set)
    $rows = @()
    foreach ($f in (Get-ChildItem $src -Recurse -File)) {
        $rel = $f.FullName.Substring($src.Length).TrimStart('\') -replace '\\', '/'
        $rows += "$rel,$((Get-FileHash $f.FullName -Algorithm SHA256).Hash),$($f.Length)"
    }
    $rows | Set-Content $manifest
    Write-Host "corpus ready: $(($rows | Measure-Object).Count) files"
}
$corpusHash = @{}
$corpusSize = 0L
foreach ($line in (Get-Content $manifest)) {
    $parts = $line -split ','
    if ($parts.Count -ge 3) { $corpusHash[$parts[0]] = $parts[1]; $corpusSize += [long]$parts[2] }
}
Write-Host "corpus: $($corpusHash.Count) files, $([math]::Round($corpusSize/1MB,1)) MiB (tier=$Tier)"

# ---------------------------------------------------------------- helpers
function Invoke-Timed([string]$Exe, [string[]]$ArgsArr) {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $o = & $Exe @ArgsArr 2>&1 | Out-String
    $code = $LASTEXITCODE
    $sw.Stop()
    return @{ Code = $code; Sec = $sw.Elapsed.TotalSeconds; Out = $o }
}
function Verify-Extract([string]$Archive, [string]$Tag) {
    $dest = "$cellDir\verify-$Tag"
    Remove-Item $dest -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $dest | Out-Null
    if ($Archive -like "*.zpaq") {
        # zpaq journals into the archive; extraction via the producing
        # tool itself (7-Zip cannot read .zpaq), then the same SHA256
        # tree compare as the .lcp branch below.
        $r = Invoke-Timed $zpaqExe @("x", $Archive, "-to", $dest, "-force")
        if ($r.Code -ne 0) { return @{ Pass = $false; Sec = $r.Sec; Why = "zpaq extract exit $($r.Code)" } }
        $files = Get-ChildItem $dest -Recurse -File
        $seenZ = @{}
        foreach ($f in $files) {
            $rel = $f.FullName.Substring($dest.Length).TrimStart('\') -replace '\\', '/'
            $check = $rel
            $firstSeg = ($rel -split '/')[0]
            if ($corpusHash.ContainsKey($rel) -eq $false -and $rel.Contains('/')) {
                $stripped = $rel.Substring($firstSeg.Length + 1)
                if ($corpusHash.ContainsKey($stripped)) { $check = $stripped }
            }
            $seenZ[$check] = $true
            if (-not $corpusHash.ContainsKey($check)) { return @{ Pass = $false; Sec = $r.Sec; Why = "unexpected file $rel" } }
            if ((Get-FileHash $f.FullName -Algorithm SHA256).Hash -ne $corpusHash[$check]) { return @{ Pass = $false; Sec = $r.Sec; Why = "hash mismatch $rel" } }
        }
        foreach ($k in $corpusHash.Keys) {
            if (-not $seenZ.ContainsKey($k)) { return @{ Pass = $false; Sec = $r.Sec; Why = "missing $k" } }
        }
        return @{ Pass = $true; Sec = $r.Sec; Why = "" }
    }
    if ($Archive -like "*.lcp") {
        # Native format: 7-Zip cannot read it (by design); verify with the
        # app's own extractor + SHA256 tree compare below.
        $r = Invoke-Timed $cli @("extract", "--to", $dest, $Archive)
        if ($r.Code -ne 0) { return @{ Pass = $false; Sec = $r.Sec; Why = "LC extract exit $($r.Code)" } }
        $files = Get-ChildItem $dest -Recurse -File
        $seenL = @{}
        foreach ($f in $files) {
            $rel = $f.FullName.Substring($dest.Length).TrimStart('\') -replace '\\', '/'
            $check = $rel
            $firstSeg = ($rel -split '/')[0]
            if ($corpusHash.ContainsKey($rel) -eq $false -and $rel.Contains('/')) {
                $stripped = $rel.Substring($firstSeg.Length + 1)
                if ($corpusHash.ContainsKey($stripped)) { $check = $stripped }
            }
            $seenL[$check] = $true
            if (-not $corpusHash.ContainsKey($check)) { return @{ Pass = $false; Sec = $r.Sec; Why = "unexpected file $rel" } }
            if ((Get-FileHash $f.FullName -Algorithm SHA256).Hash -ne $corpusHash[$check]) { return @{ Pass = $false; Sec = $r.Sec; Why = "hash mismatch $rel" } }
        }
        foreach ($k in $corpusHash.Keys) {
            if (-not $seenL.ContainsKey($k)) { return @{ Pass = $false; Sec = $r.Sec; Why = "missing $k" } }
        }
        return @{ Pass = $true; Sec = $r.Sec; Why = "" }
    }
    $r = Invoke-Timed $seven @("x", "-y", "-o$dest", $Archive)
    if ($r.Code -ne 0) { return @{ Pass = $false; Sec = $r.Sec; Why = "7z extract exit $($r.Code)" } }
    # 7z may wrap a .tar inside .tar.* containers: if a single .tar file was
    # extracted, unpack it too so the tree matches the corpus.
    $tarFiles = Get-ChildItem $dest -Recurse -File -Filter *.tar
    foreach ($tf in $tarFiles) {
        $tdest = Join-Path $dest ($tf.BaseName + "-unwrapped")
        New-Item -ItemType Directory -Force $tdest | Out-Null
        & $seven x -y -o"$tdest" $tf.FullName 2>&1 | Out-Null
        Remove-Item $tf.FullName -Force
        # Move unwrapped contents up (7z keeps corpus\ prefix inside tar).
        foreach ($inner in (Get-ChildItem $tdest -Recurse -File)) {
            $relInner = $inner.FullName.Substring($tdest.Length).TrimStart('\')
            $target = Join-Path $dest $relInner
            New-Item -ItemType Directory -Force (Split-Path $target) | Out-Null
            Move-Item $inner.FullName $target -Force
        }
    }
    $files = Get-ChildItem $dest -Recurse -File
    $seen = @{}
    foreach ($f in $files) {
        $rel = $f.FullName.Substring($dest.Length).TrimStart('\') -replace '\\', '/'
        # Archives store the corpus dir name as the top folder for folder
        # inputs (LC/WinRAR with -ep1 differ): strip a leading corpus
        # segment when present so both layouts compare equal.
        $check = $rel
        $firstSeg = ($rel -split '/')[0]
        if ($corpusHash.ContainsKey($rel) -eq $false -and $rel.Contains('/')) {
            $stripped = $rel.Substring($firstSeg.Length + 1)
            if ($corpusHash.ContainsKey($stripped)) { $check = $stripped }
        }
        $seen[$check] = $true
        if (-not $corpusHash.ContainsKey($check)) { return @{ Pass = $false; Sec = $r.Sec; Why = "unexpected file $rel" } }
        $h = (Get-FileHash $f.FullName -Algorithm SHA256).Hash
        if ($h -ne $corpusHash[$check]) { return @{ Pass = $false; Sec = $r.Sec; Why = "hash mismatch $rel" } }
    }
    foreach ($k in $corpusHash.Keys) {
        if (-not $seen.ContainsKey($k)) { return @{ Pass = $false; Sec = $r.Sec; Why = "missing $k" } }
    }
    return @{ Pass = $true; Sec = $r.Sec; Why = "" }
}
function Median([double[]]$xs) {
    $s = @($xs | Sort-Object)
    return $s[[int][Math]::Floor($s.Count / 2)]
}

# ---------------------------------------------------------------- cells
$cells = @(
    @{ Tool = "LightCompressor"; Case = "zip Fast (libdeflate1)";      Make = { param($out) & $cli compress -P Fast    -o $out $src }; Ext = "zip" },
    @{ Tool = "LightCompressor"; Case = "zip Default (libdeflate6)";  Make = { param($out) & $cli compress -P Default  -o $out $src }; Ext = "zip" },
    @{ Tool = "LightCompressor"; Case = "zip Maximum (libdeflate12)"; Make = { param($out) & $cli compress -P Maximum  -o $out $src }; Ext = "zip" },
    @{ Tool = "LightCompressor"; Case = "zip Ultra (libdeflate12)";   Make = { param($out) & $cli compress -P Ultra    -o $out $src }; Ext = "zip" },
    @{ Tool = "LightCompressor"; Case = "zipx Ultra (zstd-22)";       Make = { param($out) & $cli compress -P Ultra    -o "$out.zipx" $src }; Ext = "zipx" },
    @{ Tool = "LightCompressor"; Case = "lcp Ultra (native)";         Make = { param($out) & $cli compress -P Ultra    -o "$out.lcp" $src }; Ext = "lcp" },
    @{ Tool = "7-Zip";           Case = "zip -mx=5";                  Make = { param($out) & $seven a -tzip -mx=5  $out "$src\*" }; Ext = "zip" },
    @{ Tool = "7-Zip";           Case = "zip -mx=9";                  Make = { param($out) & $seven a -tzip -mx=9  $out "$src\*" }; Ext = "zip" }
)
if (-not $ZipOnly) {
    $cells += @{ Tool = "7-Zip"; Case = "7z -mx=9 (reference)"; Make = { param($out) & $seven a -t7z -mx=9 $out "$src\*" }; Ext = "7z" }
}
if (-not $SkipWinRAR) {
    # NOTE: Rar.exe does not expand "<dir>\*" wildcards itself; pass the
    # directory with -r. It also exits 6 after a successful run on this
    # build ("The system cannot find the file specified" after Done),
    # so timed-run success below is file-existence based for WinRAR.
    # Rar.exe on this build CANNOT write ZIP at all: every "-zip" attempt
    # silently produced a RAR5 archive (verified by magic bytes; the
    # resulting rows were byte-identical to the RAR reference). WinRAR's
    # ZIP writer is GUI-only (and ZIP deflate there is 32 KiB-window
    # Deflate per WinRAR docs), so WinRAR appears only as the RAR
    # reference below; the honest ZIP-format peers are LC and 7-Zip.
    if (-not $ZipOnly) {
        $cells += @{ Tool = "WinRAR"; Case = "rar -m5 -md256m (reference)"; Make = { param($out) & $rarExe a -ep1 -r -m5 -md256m $out $src }; Ext = "rar" }
    }
}

# Optional external competitors, presence-guarded (never bundled):
# zpaqfranz (PeaZip's bundled zpaq; ratio-ceiling reference), NanaZip
# (modern 7-Zip fork), Bandizip bz.exe (commercial ZIP writer).
function Find-ToolExe([string[]]$Names, [string[]]$Paths) {
    foreach ($n in $Names) {
        $c = Get-Command $n -ErrorAction SilentlyContinue
        if ($c) { return $c.Source }
    }
    foreach ($p in $Paths) {
        if ($p -and (Test-Path $p)) { return $p }
    }
    return $null
}
$zpaqExe = Find-ToolExe @("zpaqfranz.exe", "zpaq.exe") @(
    "$env:ProgramFiles\PeaZip\res\bin\zpaq\zpaq.exe",
    "$env:LOCALAPPDATA\Programs\PeaZip\res\bin\zpaq\zpaq.exe")
if (-not $zpaqExe) {
    $found = Get-ChildItem "$env:USERPROFILE\Tools" -Recurse -Filter "zpaq*.exe" -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($found) { $zpaqExe = $found.FullName }
}
if ($zpaqExe -and -not $SkipZpaq) {
    Write-Host "zpaq competitor: $zpaqExe"
    # zpaqfranz (PeaZip-bundled) default config: syntax is `a <arc> <dir>`
    # (no -m switch in franz mode; -715 -m5 after the inputs gives the
    # upstream max config at ~100x the time — reference-probed at
    # 23.03% in 188s on this corpus, see docs/progress.md).
    $cells += @{ Tool = "zpaqfranz"; Case = "zpaq default (ceiling ref)"; Make = { param($out) & $zpaqExe a $out $src }; Ext = "zpaq" }
}
$nanaC = Find-ToolExe @("NanaZipC.exe") @("$env:LOCALAPPDATA\Microsoft\WindowsApps\NanaZipC.exe")
if ($nanaC) {
    Write-Host "NanaZip competitor: $nanaC"
    $cells += @{ Tool = "NanaZip"; Case = "zip -mx=9"; Make = { param($out) & $nanaC a -tzip -mx=9 $out "$src\*" }; Ext = "zip" }
    if (-not $ZipOnly) {
        $cells += @{ Tool = "NanaZip"; Case = "7z -mx=9"; Make = { param($out) & $nanaC a -t7z -mx=9 $out "$src\*" }; Ext = "7z" }
    }
}
$bzExe = Find-ToolExe @("bz.exe") @("$env:ProgramFiles\Bandizip\bz.exe")
if ($bzExe) {
    Write-Host "Bandizip competitor: $bzExe"
    $cells += @{ Tool = "Bandizip"; Case = "zip -l:9"; Make = { param($out) & $bzExe c -fmt:zip -l:9 -r -y $out "$src\*" }; Ext = "zip" }
}

$csv = "$WorkDir\bench-zip-$Tier.csv"
"tool,case,archive_bytes,ratio_pct,compress_s_median,compress_MiBps,extract_s,extract_MiBps,integrity" | Set-Content $csv
$anyFail = $false
foreach ($cell in $cells) {
    $tag = ($cell.Tool + "-" + $cell.Case) -replace '[^A-Za-z0-9]+', '_'
    $archive = "$cellDir\$tag.$($cell.Ext)"
    # Path the Make block actually writes (.zipx/.lcp cases replace it).
    $written = $archive
    if ($cell.Ext -eq "zipx") { $written = "$archive.zipx" }
    if ($cell.Ext -eq "lcp") { $written = "$archive.lcp" }
    Write-Host "== $($cell.Tool) :: $($cell.Case)"
    # Warmup (also produces the archive integrity-checked below on rerun).
    Remove-Item $written -Force -ErrorAction SilentlyContinue
    & $cell.Make $archive 2>&1 | Out-Null
    if (-not (Test-Path $written)) {
        Write-Host "   CREATE FAILED (no archive produced)"
        "$($cell.Tool),`"$($cell.Case)`",0,0,0,0,0,0,FAIL-no-output" | Add-Content $csv
        $anyFail = $true
        continue
    }
    $times = @()
    for ($run = 1; $run -le $Runs; $run++) {
        Remove-Item $written -Force -ErrorAction SilentlyContinue
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        & $cell.Make $archive 2>&1 | Out-Null
        $code = $LASTEXITCODE
        $sw.Stop()
        if (($code -ne 0 -and $cell.Tool -ne "WinRAR") -or -not (Test-Path $written)) {
            Write-Host "   RUN $run FAILED exit=$code"
            $times += $sw.Elapsed.TotalSeconds
            continue
        }
        $times += $sw.Elapsed.TotalSeconds
    }
    $med = Median $times
    $size = (Get-Item $written).Length
    $ratio = [math]::Round(100.0 * $size / $corpusSize, 2)
    $mbps = if ($med -gt 0) { [math]::Round(($corpusSize / 1MB) / $med, 1) } else { 0 }
    $v = Verify-Extract $written $tag
    $extSec = $v.Sec
    $extMbps = if ($extSec -gt 0) { [math]::Round(($corpusSize / 1MB) / $extSec, 1) } else { 0 }
    $integrity = if ($v.Pass) { "PASS" } else { "FAIL: $($v.Why)"; $anyFail = $true }
    Write-Host ("   size={0:N0} ratio={1}% compress={2}s ({3} MiB/s) extract={4}s ({5} MiB/s) integrity={6}" -f $size, $ratio, [math]::Round($med, 2), $mbps, [math]::Round($extSec, 2), $extMbps, $integrity)
    "$($cell.Tool),`"$($cell.Case)`",$size,$ratio,$([math]::Round($med,3)),$mbps,$([math]::Round($extSec,3)),$extMbps,$integrity" | Add-Content $csv
}
Write-Host "report: $csv"
if ($anyFail) { Write-Host "BENCH_ZIP_FAIL (integrity)"; exit 1 }
Write-Host "BENCH_ZIP_OK"
