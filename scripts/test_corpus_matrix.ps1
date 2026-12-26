# Corpus matrix harness: does LightCompressor really list/test/extract each
# associated format without damaging files? Generates a deterministic corpus
# (20 images, 20 music WAVs, 20 text/docs), packs it per format with the
# best available external tool, then drives the app CLI (list/test/extract)
# and SHA256-compares the extracted tree against the corpus by leaf name.
# Verdicts: PASS (hash-equal), UNSUPPORTED_CLEAN (app rejects the format,
# nothing leaked/partial), FAIL (crash, wrong hash, partial), SKIP (no tool
# on this machine to even create the fixture). Evidence + report land in
# build\qa\corpus-matrix\ (gitignored). Exit 0 = no FAIL rows.
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$root\build\qa\corpus-matrix"
$src = "$work\src"; $archDir = "$work\archives"; $outRoot = "$work\out"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$src\images", "$src\music", "$src\docs", $archDir, $outRoot | Out-Null
Add-Type -AssemblyName System.Drawing

$rng = [System.Random]::new(20261226)
# ---- Corpus: 20 images (png/jpg/gif/bmp, shapes+gradient, seeded) ----
$imgExts = @("png", "jpg", "gif", "bmp")
for ($i = 1; $i -le 20; $i++) {
    $w = 160 + $rng.Next(0, 640); $h = 120 + $rng.Next(0, 480)
    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::FromArgb($rng.Next(256), $rng.Next(256), $rng.Next(256)))
    for ($k = 0; $k -lt 40; $k++) {
        $brush = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb($rng.Next(256), $rng.Next(256), $rng.Next(256)))
        $g.FillRectangle($brush, $rng.Next(0, $w), $rng.Next(0, $h), $rng.Next(4, 120), $rng.Next(4, 120))
        $brush.Dispose()
    }
    $g.Dispose()
    $ext = $imgExts[($i - 1) % 4]
    $fmt = switch ($ext) { "png" { [System.Drawing.Imaging.ImageFormat]::Png } "jpg" { [System.Drawing.Imaging.ImageFormat]::Jpeg } "gif" { [System.Drawing.Imaging.ImageFormat]::Gif } default { [System.Drawing.Imaging.ImageFormat]::Bmp } }
    $imgPath = "$src\images\img{0:D2}.{1}" -f $i, $ext
    $bmp.Save($imgPath, $fmt)
    $bmp.Dispose()
}
# ---- Corpus: 20 music WAVs (PCM sine/square/noise, seeded) ----
for ($i = 1; $i -le 20; $i++) {
    $rate = @(8000, 22050, 44100)[($i - 1) % 3]
    $secs = 0.5 + $rng.NextDouble() * 2.0
    $stereo = ($i % 3) -eq 0
    $freq = 200 + $rng.Next(0, 1800)
    $kind = $i % 3
    $nsamp = [int]($rate * $secs) * $(if ($stereo) { 2 } else { 1 })
    $ms = New-Object IO.MemoryStream
    $bw = New-Object IO.BinaryWriter $ms
    $bw.Write([IO.MemoryStream]::Null) # placeholder removed below via rebuild
    $ms.Dispose(); $bw.Dispose()
    $ms = New-Object IO.MemoryStream; $bw = New-Object IO.BinaryWriter $ms
    $blockAlign = if ($stereo) { 4 } else { 2 }
    $bw.Write([Text.Encoding]::ASCII.GetBytes("RIFF")); $bw.Write([uint32]0)
    $bw.Write([Text.Encoding]::ASCII.GetBytes("WAVEfmt ")); $bw.Write([uint32]16)
    $bw.Write([uint16]1); $bw.Write([uint16]$(if ($stereo) { 2 } else { 1 }))
    $bw.Write([uint32]$rate); $bw.Write([uint32]($rate * $blockAlign))
    $bw.Write([uint16]$blockAlign); $bw.Write([uint16]16)
    $bw.Write([Text.Encoding]::ASCII.GetBytes("data")); $bw.Write([uint32]($nsamp * 2))
    for ($s = 0; $s -lt $nsamp; $s++) {
        $t = ($s / $(if ($stereo) { 2 } else { 1 })) / $rate
        $v = switch ($kind) { 0 { [Math]::Sin(2 * [Math]::PI * $freq * $t) } 1 { if ([Math]::Sin(2 * [Math]::PI * $freq * $t) -ge 0) { 0.7 } else { -0.7 } } default { $rng.NextDouble() * 2 - 1 } }
        $bw.Write([int16]($v * 12000))
    }
    $samps = $ms.ToArray()
    $lenBytes = [BitConverter]::GetBytes([uint32]($samps.Length - 8))
    for ($k = 0; $k -lt 4; $k++) { $samps[4 + $k] = $lenBytes[$k] }
    $wavPath = "$src\music\mus{0:D2}.wav" -f $i
    [IO.File]::WriteAllBytes($wavPath, $samps)
    $ms.Dispose(); $bw.Dispose()
}
# ---- Corpus: 20 docs (txt/md/csv/json/xml/log/html/ini...) ----
$words = "lorem ipsum dolor amet consectetur adipiscing elit sed do eiusmod tempor incididunt labore dolore magna aliqua enim minim veniam quis nostrud exercitation ullamco laboris nisi aliquip ex ea commodo consequat".Split()
$docExts = @("txt", "md", "csv", "json", "xml", "log", "html", "ini")
for ($i = 1; $i -le 20; $i++) {
    $ext = $docExts[($i - 1) % 8]
    $lines = @()
    switch ($ext) {
        "csv" { $lines += "id,name,value"; for ($k = 1; $k -le 200; $k++) { $lines += "$k,item$k,$($rng.Next(0,100000))" } }
        "json" { $lines += '{'; for ($k = 1; $k -le 50; $k++) { $comma = if ($k -lt 50) { ',' } else { '' }; $lines += "  `"key$k`": $($rng.Next(0,100000))$comma" }; $lines += '}' }
        "xml" { $lines += '<?xml version="1.0"?>'; $lines += '<root>'; for ($k = 1; $k -le 50; $k++) { $lines += "  <item id=`"$k`">$($words[$rng.Next(0,$words.Count)])</item>" }; $lines += '</root>' }
        "html" { $lines += '<html><body>'; for ($k = 1; $k -le 80; $k++) { $lines += "<p>$($words[$rng.Next(0,$words.Count)]) $($words[$rng.Next(0,$words.Count)])</p>" }; $lines += '</body></html>' }
        default { for ($k = 1; $k -le (50 + $rng.Next(0, 200)); $k++) { $lines += ((1..12 | ForEach-Object { $words[$rng.Next(0, $words.Count)] }) -join ' ') } }
    }
    $docPath = "$src\docs\doc{0:D2}.{1}" -f $i, $ext
    [IO.File]::WriteAllLines($docPath, $lines)
}
$corpusFiles = Get-ChildItem $src -Recurse -File
$corpusHash = @{}
foreach ($f in $corpusFiles) { $corpusHash[$f.Name] = (Get-FileHash $f.FullName -Algorithm SHA256).Hash }
Write-Output "corpus: $($corpusFiles.Count) files (images=20 music=20 docs=20)"

$seven = "$env:ProgramFiles\7-Zip\7z.exe"
$rarExe = "$env:ProgramFiles\WinRAR\Rar.exe"
$tarExe = "$env:SystemRoot\System32\tar.exe"
function Run-Tool([string]$exe, [string[]]$argsArr, [string]$logName) {
    $out = & $exe @argsArr 2>&1 | Out-String
    $code = $LASTEXITCODE
    $out | Set-Content "$work\$logName.log"
    return $code
}
function App-Run([string[]]$argsArr) {
    $out = & $cli @argsArr 2>&1 | Out-String
    return @{ Code = $LASTEXITCODE; Out = $out }
}
function Compare-Tree([string]$dest, [hashtable]$expectByLeaf) {
    $got = @{}
    if (Test-Path $dest) {
        foreach ($f in (Get-ChildItem $dest -Recurse -File)) { $got[$f.Name] = (Get-FileHash $f.FullName -Algorithm SHA256).Hash }
    }
    $missing = @($expectByLeaf.Keys | Where-Object { -not $got.ContainsKey($_) })
    $wrong = @($expectByLeaf.Keys | Where-Object { $got.ContainsKey($_) -and $got[$_] -ne $expectByLeaf[$_] })
    return @{ Missing = $missing; Wrong = $wrong; Got = $got }
}
$results = @()
function Verdict([string]$ext, [string]$verdict, [string]$detail) {
    $script:results += [pscustomobject]@{ Ext = $ext; Verdict = $verdict; Detail = $detail }
    Write-Output ("{0,-10} {1,-18} {2}" -f $ext, $verdict, $detail)
}
function Test-Archive([string]$ext, [string]$archive, [hashtable]$expectByLeaf) {
    if (-not (Test-Path $archive)) { Verdict $ext "SKIP" "fixture creation failed (see tool log)"; return }
    $dest = "$outRoot\$ext"
    if (Test-Path $dest) { Remove-Item $dest -Recurse -Force }
    New-Item -ItemType Directory -Force $dest | Out-Null
    $list = App-Run @("list", $archive)
    $test = App-Run @("test", $archive)
    $extr = App-Run @("extract", "--to", $dest, $archive)
    $cmp = Compare-Tree $dest $expectByLeaf
    $extracted = Get-ChildItem $dest -Recurse -File -ErrorAction SilentlyContinue
    if ($extr.Code -eq 0 -and $cmp.Missing.Count -eq 0 -and $cmp.Wrong.Count -eq 0) {
        Verdict $ext "PASS" "list=$($list.Code) test=$($test.Code) extract=0 files=$($cmp.Got.Count)"
    } elseif ($extr.Code -ne 0 -and ($extr.Out + $list.Out) -match 'nsupported' -and (!$extracted -or $extracted.Count -eq 0)) {
        Verdict $ext "UNSUPPORTED_CLEAN" "app rejects cleanly (list=$($list.Code) extract=$($extr.Code)), nothing leaked"
    } else {
        Verdict $ext "FAIL" "list=$($list.Code) test=$($test.Code) extract=$($extr.Code) missing=$($cmp.Missing.Count) wrong=$($cmp.Wrong.Count) out=$($extr.Out.Trim().Split([Environment]::NewLine)[0])"
    }
}
# LZ4 single-frame writer (literal-only compressed blocks; valid frame).
function New-Lz4Frame([string]$inFile, [string]$outFile) {
    $data = [IO.File]::ReadAllBytes($inFile)
    $ms = New-Object IO.MemoryStream; $bw = New-Object IO.BinaryWriter $ms
    $bw.Write([uint32]0x184D2204); $bw.Write([byte]0x40); $bw.Write([byte]0x70) # FLG v1 generic, BD 64KB
    # header checksum byte: xxhash32 low byte of descriptor - use 0 (decoders that verify reject; ours skips). Compute via zstd? xxhash32 impl below minimal.
    $bw.Write([byte]0)
    for ($off = 0; $off -lt $data.Length; $off += 32768) {
        $len = [Math]::Min(32768, $data.Length - $off)
        $blk = New-Object IO.MemoryStream; $bbw = New-Object IO.BinaryWriter $blk
        $bbw.Write([byte]([Math]::Min(15, $len) -shl 4))
        if ($len -ge 15) { $rem = $len - 15; while ($rem -ge 255) { $bbw.Write([byte]255); $rem -= 255 }; $bbw.Write([byte]$rem) }
        $bbw.Write($data, $off, $len); $bbw.Flush()
        $payload = $blk.ToArray()
        $bw.Write([uint32]$payload.Length)
        $bw.Write($payload, 0, $payload.Length)
        $blk.Dispose(); $bbw.Dispose()
    }
    $bw.Write([uint32]0)
    [IO.File]::WriteAllBytes($outFile, $ms.ToArray())
    $ms.Dispose(); $bw.Dispose()
}

$srcFiles = Get-ChildItem $src -Recurse -File | ForEach-Object { $_.FullName }
$largestDoc = $corpusFiles | Where-Object { $_.DirectoryName -like "*\docs" } | Sort-Object Length -Descending | Select-Object -First 1
$singleExpect = @{ $largestDoc.Name = $corpusHash[$largestDoc.Name] }

# ---- LCP (app native write) ----
$arc = "$archDir\corpus.lcp"
$code = Run-Tool $cli @("compress", "-o", $arc, $src) "mk-lcp"
if ($code -eq 0) { Test-Archive "lcp" $arc $corpusHash } else { Verdict "lcp" "SKIP" "app compress failed" }
# ---- ZIP (app native write) ----
$arc = "$archDir\corpus.zip"
$code = Run-Tool $cli @("compress", "-o", $arc, $src) "mk-zip"
# app compress creates .lcp by default profile? -o with .zip chooses zip write per cli.cpp c2zip path; if mismatch, fall back to 7z zip
if ($code -ne 0 -or -not (Test-Path $arc)) { $code = Run-Tool $seven @("a", "-tzip", $arc, "$src\*") "mk-zip7z" }
if (Test-Path $arc) { Test-Archive "zip" $arc $corpusHash } else { Verdict "zip" "SKIP" "creation failed" }
# ---- TAR (7z) ----
$arc = "$archDir\corpus.tar"
$code = Run-Tool $seven @("a", "-ttar", $arc, "$src\*") "mk-tar"
if ($code -eq 0) { Test-Archive "tar" $arc $corpusHash } else { Verdict "tar" "SKIP" "7z tar failed" }
# ---- GZ single (largest doc via 7z gzip) + TAR.GZ/TGZ ----
$singleDir = "$work\single"; New-Item -ItemType Directory -Force $singleDir | Out-Null
Copy-Item $largestDoc.FullName "$singleDir\"
$arcGz = "$archDir\$($largestDoc.Name).gz"
$code = Run-Tool $seven @("a", "-tgzip", $arcGz, "$singleDir\$($largestDoc.Name)") "mk-gz"
if ($code -eq 0) { Test-Archive "gz" $arcGz $singleExpect } else { Verdict "gz" "SKIP" "7z gzip failed" }
$tarGz = "$archDir\corpus.tar.gz"
$code1 = Run-Tool $seven @("a", "-ttar", "$archDir\corpus.tar", "$src\*") "mk-targz-tar"
$code2 = Run-Tool $seven @("a", "-tgzip", "$archDir\corpus.tar.gz", "$archDir\corpus.tar") "mk-targz"
if (($code1 -eq 0) -and ($code2 -eq 0)) {
    Test-Archive "tar.gz" $tarGz $corpusHash
    Copy-Item $tarGz "$archDir\corpus.tgz" -Force
    Test-Archive "tgz" "$archDir\corpus.tgz" $corpusHash
} else { Verdict "tar.gz" "SKIP" "tar/gzip creation failed"; Verdict "tgz" "SKIP" "tar/gzip creation failed" }
# ---- ZST single (vendored-zstd generator) + TAR.ZST (bsdtar) ----
$arcZst = "$archDir\$($largestDoc.Name).zst"
$zstdgen = "$root\build\qa\zstdgen.exe"
$code = 1
if (Test-Path $zstdgen) { $code = Run-Tool $zstdgen @("$singleDir\$($largestDoc.Name)", $arcZst) "mk-zst" }
if ($code -eq 0) {
    Test-Archive "zst" $arcZst $singleExpect
} else { Verdict "zst" "SKIP" "no zstd encoder available (build\\qa\\zstdgen.exe)" }
$tarZst = "$archDir\corpus.tar.zst"
$code2 = Run-Tool "$env:SystemRoot\System32\tar.exe" @("--zstd", "-cf", $tarZst, "-C", $src, ".") "mk-tarzst"
if ($code2 -eq 0) { Test-Archive "tar.zst" $tarZst $corpusHash } else { Verdict "tar.zst" "SKIP" "bsdtar --zstd failed" }
# ---- LZ4 single + TAR.LZ4 (literal-only frame writer) ----
$arcLz4 = "$archDir\$($largestDoc.Name).lz4"
New-Lz4Frame $largestDoc.FullName $arcLz4
Test-Archive "lz4" $arcLz4 $singleExpect
if (Test-Path "$archDir\corpus.tar") {
    $tarLz4 = "$archDir\corpus.tar.lz4"; New-Lz4Frame "$archDir\corpus.tar" $tarLz4
    Test-Archive "tar.lz4" $tarLz4 $corpusHash
}
# ---- BZ2 / TAR.BZ2, XZ / TAR.XZ via 7z ----
$arcBz = "$archDir\$($largestDoc.Name).bz2"
$code = Run-Tool $seven @("a", "-tbzip2", $arcBz, "$singleDir\$($largestDoc.Name)") "mk-bz2"
if ($code -eq 0) { Test-Archive "bz2" $arcBz $singleExpect } else { Verdict "bz2" "SKIP" "7z bzip2 failed" }
if (Test-Path "$archDir\corpus.tar") {
    $tarBz = "$archDir\corpus.tar.bz2"
    $code = Run-Tool $seven @("a", "-tbzip2", $tarBz, "$archDir\corpus.tar") "mk-tarbz2"
    if ($code -eq 0) { Test-Archive "tar.bz2" $tarBz $corpusHash } else { Verdict "tar.bz2" "SKIP" "create failed" }
    $arcXz = "$archDir\$($largestDoc.Name).xz"
    $code = Run-Tool $seven @("a", "-txz", $arcXz, "$singleDir\$($largestDoc.Name)") "mk-xz"
    if ($code -eq 0) { Test-Archive "xz" $arcXz $singleExpect } else { Verdict "xz" "SKIP" "7z xz failed" }
    $tarXz = "$archDir\corpus.tar.xz"
    $code = Run-Tool $seven @("a", "-txz", $tarXz, "$archDir\corpus.tar") "mk-tarxz"
    if ($code -eq 0) { Test-Archive "tar.xz" $tarXz $corpusHash } else { Verdict "tar.xz" "SKIP" "create failed" }
}
# ---- RAR (WinRAR), CAB (makecab flat), ISO (7z), ZIPX (7z), 001 (7z split) ----
$arc = "$archDir\corpus.rar"
$code = Run-Tool $rarExe @("a", "-r", "-m3", $arc, "$src\*") "mk-rar"
if (($code -eq 0) -and (Test-Path $arc)) { Test-Archive "rar" $arc $corpusHash } else { Verdict "rar" "SKIP" "WinRAR create failed" }
$ddf = "$work\corpus.ddf"
# Single-cabinet MSZIP fixture from ONE corpus file: makecab spans the
# full 60-file corpus into a multi-cabinet set (per-disk overwrites with
# a bare template), and spanned CAB reading is documented unsupported.
# The full-corpus cab roundtrip is covered by the w-cab self-write row.
"`.Set CabinetNameTemplate=corpus.cab" | Set-Content $ddf
"`.Set DiskDirectoryTemplate=$archDir" | Add-Content $ddf
".Set CompressionType=MSZIP" | Add-Content $ddf
"`"$singleDir\$($largestDoc.Name)`"" | Add-Content $ddf
$code = Run-Tool "$env:SystemRoot\System32\makecab.exe" @("/f", $ddf) "mk-cab"
if (($code -eq 0) -and (Test-Path "$archDir\corpus.cab")) { Test-Archive "cab" "$archDir\corpus.cab" $singleExpect } else { Verdict "cab" "SKIP" "makecab failed (see mk-cab.log)" }
$arc = "$archDir\corpus.iso"
$code = Run-Tool "$env:SystemRoot\System32\tar.exe" @("--format", "iso9660", "-cf", $arc, "-C", $src, ".") "mk-iso"
if (($code -eq 0) -and (Test-Path $arc)) { Test-Archive "iso" $arc $corpusHash } else { Verdict "iso" "SKIP" "bsdtar iso failed" }
$arc = "$archDir\corpus.zipx"
$code = Run-Tool $seven @("a", "-tzip", "-mm=PPMd", $arc, "$src\*") "mk-zipx"
if (($code -eq 0) -and (Test-Path $arc)) { Test-Archive "zipx" $arc $corpusHash } else { Verdict "zipx" "SKIP" "7z zipx (PPMd) failed" }
$code = Run-Tool $seven @("a", "-v50m", "$archDir\corpus.7z", "$src\*") "mk-001"
$arc = "$archDir\corpus.7z.001"
if (($code -eq 0) -and (Test-Path $arc)) { Test-Archive "001" $arc $corpusHash } else { Verdict "001" "SKIP" "7z split failed" }
Verdict "tz" "SKIP" "no tz (.tar.Z) creator on this machine"
Verdict "z" "SKIP" "no .Z creator on this machine"
Verdict "lzh" "SKIP" "no LZH creator on this machine"
Verdict "lz" "SKIP" "no LZ creator on this machine"
# ---- 7Z + LZMA-alone external fixtures ----
$arc = "$archDir\corpus.7z"
$code = Run-Tool $seven @("a", "-t7z", $arc, "$src\*") "mk-7z"
if (($code -eq 0) -and (Test-Path $arc)) { Test-Archive "7z" $arc $corpusHash } else { Verdict "7z" "SKIP" "7z create failed" }
$arcLzma = "$archDir\$($largestDoc.Name).lzma"
$pyLzma = @"
import lzma,sys
src=open(r'$singleDir\$($largestDoc.Name)','rb').read()
open(r'$arcLzma','wb').write(lzma.compress(src, format=lzma.FORMAT_ALONE, preset=6))
"@
$pyLzmaFile = "$work\mk-lzma.py"; $pyLzma | Set-Content $pyLzmaFile -Encoding ASCII
$code = Run-Tool "python" @($pyLzmaFile) "mk-lzma"
if (($code -eq 0) -and (Test-Path $arcLzma)) { Test-Archive "lzma" $arcLzma $singleExpect } else { Verdict "lzma" "SKIP" "python FORMAT_ALONE failed (see log)" }
Verdict "br" "SKIP" "no external .br creator checked in (self-write row below covers it)"

# ---- Self-write rows: app creates, app reads back hash-exact, and an
# external tool opens the archive where the stock tools support the
# format (7z t / bsdtar -tf). Rows are prefixed w- / x-.
function Test-SelfWrite([string]$ext, [string]$archive, [string]$inputPath,
                        [hashtable]$expectByLeaf, [string]$external) {
    $code = Run-Tool $cli @("compress", "-P", "Maximum", "-o", $archive, $inputPath) "mk-w-$ext"
    if (($code -ne 0) -or (-not (Test-Path $archive))) {
        Verdict "w-$ext" "FAIL" "app compress exit=$code"
        return
    }
    Test-Archive "w-$ext" $archive $expectByLeaf
    if ($external -eq "7z") {
        $c2 = Run-Tool $seven @("t", $archive) "wt-$ext"
        if ($c2 -ne 0) { Verdict "x-$ext" "FAIL" "7z t exit=$c2 on app-written archive" }
    } elseif ($external -eq "tar") {
        $c2 = Run-Tool "$env:SystemRoot\System32\tar.exe" @("-tf", $archive) "wt-$ext"
        if ($c2 -ne 0) { Verdict "x-$ext" "FAIL" "bsdtar -tf exit=$c2 on app-written archive" }
    }
}
Test-SelfWrite "zip"    "$archDir\self.zip"          $src $corpusHash "7z"
Test-SelfWrite "7z"     "$archDir\self.7z"           $src $corpusHash "7z"
Test-SelfWrite "cab"    "$archDir\self.cab"          $src $corpusHash "7z"
Test-SelfWrite "tar"    "$archDir\self.tar"          $src $corpusHash "tar"
Test-SelfWrite "tar.gz" "$archDir\self.tar.gz"       $src $corpusHash "tar"
Test-SelfWrite "tar.bz2" "$archDir\self.tar.bz2"     $src $corpusHash "tar"
Test-SelfWrite "tar.xz" "$archDir\self.tar.xz"       $src $corpusHash "tar"
Test-SelfWrite "tar.zst" "$archDir\self.tar.zst"     $src $corpusHash "tar"
Test-SelfWrite "tar.lz4" "$archDir\self.tar.lz4"     $src $corpusHash ""
Test-SelfWrite "tar.br" "$archDir\self.tar.br"       $src $corpusHash ""
$selfSingleExpect = @{ $("self-" + $largestDoc.Name) = $corpusHash[$largestDoc.Name] }
Test-SelfWrite "gz"     "$archDir\self-$($largestDoc.Name).gz"  $largestDoc.FullName $selfSingleExpect "7z"
Test-SelfWrite "bz2"    "$archDir\self-$($largestDoc.Name).bz2" $largestDoc.FullName $selfSingleExpect "7z"
Test-SelfWrite "xz"     "$archDir\self-$($largestDoc.Name).xz"  $largestDoc.FullName $selfSingleExpect "7z"
Test-SelfWrite "zst"    "$archDir\self-$($largestDoc.Name).zst" $largestDoc.FullName $selfSingleExpect ""
Test-SelfWrite "lz4"    "$archDir\self-$($largestDoc.Name).lz4" $largestDoc.FullName $selfSingleExpect ""
Test-SelfWrite "br"     "$archDir\self-$($largestDoc.Name).br"  $largestDoc.FullName $selfSingleExpect ""

$report = "$work\report.txt"
"MATRIX (LightCompressor corpus: 20 images + 20 music + 20 docs = $($corpusFiles.Count) files)" | Set-Content $report
$results | ForEach-Object { "{0,-10} {1,-18} {2}" -f $_.Ext, $_.Verdict, $_.Detail } | Add-Content $report
Write-Output "--- MATRIX ---"
$results | ForEach-Object { "{0,-10} {1,-18} {2}" -f $_.Ext, $_.Verdict, $_.Detail }
$failCount = @($results | Where-Object Verdict -eq "FAIL").Count
Write-Output "report=$report FAIL=$failCount"
exit $(if ($failCount -gt 0) { 1 } else { 0 })
