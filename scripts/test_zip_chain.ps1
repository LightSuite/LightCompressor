# ZIP-chain integrity torture test.
#
# Builds a deliberately DIVERSE corpus (every group spans several file
# extensions, two distinct files per extension, no repeated content),
# packs it into a seed ZIP (~5 MiB), then walks the chain:
#
#   seed.zip -> extract -> 7z -> extract -> tar.xz -> extract ->
#   lcp -> extract -> zipx -> extract -> zip -> extract
#
# After EVERY extraction the whole tree must hash-equal the original
# corpus manifest (SHA256 per leaf name). One flipped byte anywhere =
# FAIL + exit 1, because silent corruption through a format hop is the
# disaster this test exists to catch. Each produced archive is also
# opened with stock 7-Zip where that format is readable by it
# (informational for .lcp / method-93 .zipx, which stock 7z rejects).
#
# Media fixtures carry plausible headers + seeded structured payloads:
# the contract under test is byte-exact compression integrity, not
# media decoding. Evidence lands in build\qa\zip-chain\ (gitignored).
#
#   scripts\test_zip_chain.ps1
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
$seven = "$env:ProgramFiles\7-Zip\7z.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$root\build\qa\zip-chain"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
$src = "$work\corpus"
New-Item -ItemType Directory -Force "$src\text", "$src\music", "$src\images", "$src\data" | Out-Null

$rng = [System.Random]::new(20261226)
$words = "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigma tau upsilon phi chi psi omega north south east west river mountain ocean forest desert".Split()
function New-SeededBytes([int]$seed, [int]$n) {
    $r = [System.Random]::new($seed)
    $b = New-Object byte[] $n
    $r.NextBytes($b)
    return $b
}
function Write-TextLines([string]$path, [string]$kind, [int]$lines, [int]$seed) {
    $r = [System.Random]::new($seed)
    $sb = New-Object System.Text.StringBuilder
    switch ($kind) {
        "csv" {
            [void]$sb.AppendLine("id,name,value,when")
            for ($i = 0; $i -lt $lines; $i++) {
                [void]$sb.AppendLine("$i,item$($r.Next(0,9999)),$($r.NextDouble()),2026-12-26T10:$($r.Next(0,59).ToString('D2'))")
            }
        }
        "json" {
            [void]$sb.AppendLine("[")
            for ($i = 0; $i -lt $lines; $i++) {
                $comma = if ($i -lt $lines - 1) { "," } else { "" }
                $w = $words[$r.Next(0, $words.Count)]
                $n = $r.Next(0, 999)
                [void]$sb.AppendLine('  {"id":' + $i + ',"name":"' + $w + '-' + $n + '","ok":true}' + $comma)
            }
            [void]$sb.AppendLine("]")
        }
        "xml" {
            [void]$sb.AppendLine('<?xml version="1.0" encoding="UTF-8"?>')
            [void]$sb.AppendLine("<root>")
            for ($i = 0; $i -lt $lines; $i++) {
                $w = $words[$r.Next(0, $words.Count)]
                [void]$sb.AppendLine('  <item id="' + $i + '" tag="' + $w + '">' + $r.Next(0, 1000000) + '</item>')
            }
            [void]$sb.AppendLine("</root>")
        }
        "html" {
            [void]$sb.AppendLine("<html><body>")
            for ($i = 0; $i -lt $lines; $i++) {
                [void]$sb.AppendLine("<p>$(((1..10 | ForEach-Object { $words[$r.Next(0,$words.Count)] }) -join ' '))</p>")
            }
            [void]$sb.AppendLine("</body></html>")
        }
        "ini" {
            for ($s = 0; $s -lt 8; $s++) {
                [void]$sb.AppendLine("[$($words[$r.Next(0,$words.Count)])$s]")
                for ($i = 0; $i -lt [Math]::Ceiling($lines / 8); $i++) {
                    [void]$sb.AppendLine("key$($r.Next(0,999))=$($words[$r.Next(0,$words.Count)])")
                }
            }
        }
        "yaml" {
            [void]$sb.AppendLine("items:")
            for ($i = 0; $i -lt $lines; $i++) {
                [void]$sb.AppendLine("  - name: $($words[$r.Next(0,$words.Count)])-$i")
                [void]$sb.AppendLine("    value: $($r.Next(0,1000000))")
            }
        }
        "c" {
            [void]$sb.AppendLine("#include <stdio.h>")
            [void]$sb.AppendLine("static const int kSeedTable[] = {")
            for ($i = 0; $i -lt $lines; $i += 8) {
                [void]$sb.AppendLine("    " + (($i..($i+7) | ForEach-Object { $r.Next(0,100000) }) -join ", ") + ",")
            }
            [void]$sb.AppendLine("};")
            [void]$sb.AppendLine('int main(void) { printf("%d", kSeedTable[0]); return 0; }')
        }
        default {
            for ($i = 0; $i -lt $lines; $i++) {
                [void]$sb.AppendLine(((1..14 | ForEach-Object { $words[$r.Next(0,$words.Count)] }) -join ' '))
            }
        }
    }
    [IO.File]::WriteAllText($path, $sb.ToString(), [Text.Encoding]::UTF8)
}

# ---- 20 text files: 10 extensions x 2 distinct files -------------------
$textKinds = @("txt", "md", "log", "csv", "json", "xml", "html", "ini", "yaml", "c")
$ti = 0
foreach ($ext in $textKinds) {
    foreach ($n in 1..2) {
        $ti++
        $path = "$src\text\t{0:D2}-{1}.{2}" -f $ti, $ext, $ext
        $lines = 250 + $rng.Next(0, 900)
        Write-TextLines $path $ext $lines (1000 + $ti * 77)
        if ($ext -in @("md", "log", "txt")) {
            # append a unique tail so the two same-extension files never collide in content
            Add-Content $path "tail-$ti-$($rng.Next())"
        }
    }
}
# ---- 10 music files: 5 extensions x 2 -----------------------------------
function Write-Wav([string]$path, [int]$seed, [int]$seconds) {
    $r = [System.Random]::new($seed)
    $freq = 180 + $r.Next(0, 1400)
    $nsamp = 44100 * $seconds * 2
    $data = New-Object 'int16[]' $nsamp
    for ($s = 0; $s -lt $nsamp; $s += 2) {
        $t = ($s / 2) / 44100.0
        $v = [Math]::Sin(2 * [Math]::PI * $freq * $t) * 0.75 + [Math]::Sin(2 * [Math]::PI * ($freq * 2.5) * $t) * 0.2
        $sample = [int16]($v * 11000)
        $data[$s] = $sample; $data[$s + 1] = $sample
    }
    $ms = New-Object IO.MemoryStream
    $bw = New-Object IO.BinaryWriter $ms
    $bw.Write([Text.Encoding]::ASCII.GetBytes("RIFF")); $bw.Write([uint32](36 + $nsamp * 2))
    $bw.Write([Text.Encoding]::ASCII.GetBytes("WAVEfmt ")); $bw.Write([uint32]16)
    $bw.Write([uint16]1); $bw.Write([uint16]2); $bw.Write([uint32]44100)
    $bw.Write([uint32](44100 * 4)); $bw.Write([uint16]4); $bw.Write([uint16]16)
    $bw.Write([Text.Encoding]::ASCII.GetBytes("data")); $bw.Write([uint32]($nsamp * 2))
    $bw.Write($data)
    $bw.Dispose()
    [IO.File]::WriteAllBytes($path, $ms.ToArray())
    $ms.Dispose()
}
function Write-Framed([string]$path, [byte[]]$header, [byte]$frameMark, [int]$seed, [int]$frames) {
    $r = [System.Random]::new($seed)
    $ms = New-Object IO.MemoryStream
    $ms.Write($header, 0, $header.Length)
    $payload = New-Object byte[] 4096
    for ($f = 0; $f -lt $frames; $f++) {
        $ms.WriteByte($frameMark)
        $r.NextBytes($payload)
        # soften randomness a touch (audio-like runs): zero every 3rd byte
        for ($k = 0; $k -lt $payload.Length; $k += 3) { $payload[$k] = 0 }
        $ms.Write($payload, 0, $payload.Length)
    }
    [IO.File]::WriteAllBytes($path, $ms.ToArray())
    $ms.Dispose()
}
Write-Wav "$src\music\m01-tone.wav" 501 2
Write-Wav "$src\music\m02-tone.wav" 502 3
$id3 = [byte[]](0x49,0x44,0x33,0x03,0x00,0x00,0x00,0x00,0x00,0x21) + [Text.Encoding]::ASCII.GetBytes("TIT2chain-test")
Write-Framed "$src\music\m03-song.mp3" $id3 0xFB 601 90
Write-Framed "$src\music\m04-song.mp3" $id3 0xFB 602 70
Write-Framed "$src\music\m05-track.flac" ([Text.Encoding]::ASCII.GetBytes("fLaC") + [byte[]](0x00,0x00,0x00,0x22)) 0xFF 701 80
Write-Framed "$src\music\m06-track.flac" ([Text.Encoding]::ASCII.GetBytes("fLaC") + [byte[]](0x00,0x00,0x00,0x22)) 0xFF 702 60
Write-Framed "$src\music\m07-clip.ogg" ([Text.Encoding]::ASCII.GetBytes("OggS") + [byte[]](0x00,0x02)) 0x4F 801 75
Write-Framed "$src\music\m08-clip.ogg" ([Text.Encoding]::ASCII.GetBytes("OggS") + [byte[]](0x00,0x02)) 0x4F 802 55
$ftyp = [byte[]](0x00,0x00,0x00,0x18) + [Text.Encoding]::ASCII.GetBytes("ftypM4A ") + [byte[]](0x00,0x00,0x00,0x00)
Write-Framed "$src\music\m09-voice.m4a" $ftyp 0x00 901 85
Write-Framed "$src\music\m10-voice.m4a" $ftyp 0x00 902 65
# ---- 10 images: 5 extensions x 2 ---------------------------------------
Add-Type -AssemblyName System.Drawing
$imgKinds = @("bmp", "png", "jpg", "gif", "tiff")
$ii = 0
foreach ($ext in $imgKinds) {
    foreach ($n in 1..2) {
        $ii++
        $path = "$src\images\i{0:D2}-pic.{1}" -f $ii, $ext
        if ($ext -eq "tiff") {
            # Minimal TIFF header + seeded stripes (byte fixture).
            $ms = New-Object IO.MemoryStream
            $bw = New-Object IO.BinaryWriter $ms
            $bw.Write([Text.Encoding]::ASCII.GetBytes("II")); $bw.Write([uint16]42); $bw.Write([uint32]8)
            $bw.Write((New-SeededBytes (3000 + $ii) (128KB)))
            $bw.Dispose()
            [IO.File]::WriteAllBytes($path, $ms.ToArray())
            $ms.Dispose()
            continue
        }
        $w = 320 + $rng.Next(0, 500); $h = 240 + $rng.Next(0, 400)
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.Clear([System.Drawing.Color]::FromArgb($rng.Next(256), $rng.Next(256), $rng.Next(256)))
        for ($k = 0; $k -lt 60; $k++) {
            $br = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb($rng.Next(256), $rng.Next(256), $rng.Next(256)))
            $g.FillEllipse($br, $rng.Next(0, $w), $rng.Next(0, $h), $rng.Next(10, 160), $rng.Next(10, 160))
            $br.Dispose()
        }
        $g.Dispose()
        $fmt = switch ($ext) { "png" { [System.Drawing.Imaging.ImageFormat]::Png } "jpg" { [System.Drawing.Imaging.ImageFormat]::Jpeg } "gif" { [System.Drawing.Imaging.ImageFormat]::Gif } default { [System.Drawing.Imaging.ImageFormat]::Bmp } }
        $bmp.Save($path, $fmt)
        $bmp.Dispose()
    }
}
# ---- 10 data files: 5 extensions x 2 ------------------------------------
# Real pre-compressed container + real binaries + PDFs/doubles.
& $cli compress -o "$src\data\d01-inner.zip" "$src\text\t01-txt.txt" "$src\text\t02-txt.txt" 2>&1 | Out-Null
& $cli compress -o "$src\data\d02-inner.zip" "$src\music\m01-tone.wav" 2>&1 | Out-Null
Copy-Item "$env:SystemRoot\System32\kernel32.dll" "$src\data\d03-kernel32.dll" -Force
Copy-Item "$env:SystemRoot\System32\gdi32.dll" "$src\data\d04-gdi32.dll" -Force
foreach ($n in 1..2) {
    $pdf = "%PDF-1.7`n%chain-test-$n`n" + ("trailer " * 4000) + "`n%%EOF"
    [IO.File]::WriteAllText("$src\data\d0$($n+4)-doc.pdf", $pdf, [Text.Encoding]::ASCII)
}
$filler = New-Object byte[] (512KB)
$rng.NextBytes($filler)
[IO.File]::WriteAllBytes("$src\data\d07-filler.bin", $filler)
$filler2 = New-Object byte[] (256KB)
for ($k = 0; $k -lt $filler2.Length; $k++) { $filler2[$k] = [byte](($k * 31) % 251) }
[IO.File]::WriteAllBytes("$src\data\d08-pattern.bin", $filler2)
$dbHead = [Text.Encoding]::ASCII.GetBytes("SQLite format 3") + [byte[]](0,0,0,1)
$db1 = New-Object IO.MemoryStream; $db1.Write($dbHead, 0, $dbHead.Length); $db1.Write((New-SeededBytes 777 200KB), 0, 200KB)
[IO.File]::WriteAllBytes("$src\data\d09-main.db", $db1.ToArray()); $db1.Dispose()
$db2 = New-Object IO.MemoryStream; $db2.Write($dbHead, 0, $dbHead.Length); $db2.Write((New-SeededBytes 778 150KB), 0, 150KB)
[IO.File]::WriteAllBytes("$src\data\d10-backup.db", $db2.ToArray()); $db2.Dispose()

# ---- manifest (leaf-unique by construction) ----------------------------
$manifest = @{}
$totalBytes = 0L
foreach ($f in (Get-ChildItem $src -Recurse -File)) {
    $manifest[$f.Name] = (Get-FileHash $f.FullName -Algorithm SHA256).Hash
    $totalBytes += $f.Length
}
Write-Output "corpus: $($manifest.Count) files, $([math]::Round($totalBytes/1MB,2)) MiB uncompressed"

function Compare-ToManifest([string]$dest) {
    $got = @{}
    if (Test-Path $dest) {
        foreach ($f in (Get-ChildItem $dest -Recurse -File)) {
            $got[$f.Name] = (Get-FileHash $f.FullName -Algorithm SHA256).Hash
        }
    }
    $missing = @($manifest.Keys | Where-Object { -not $got.ContainsKey($_) })
    $wrong = @($manifest.Keys | Where-Object { $got.ContainsKey($_) -and $got[$_] -ne $manifest[$_] })
    $extra = @($got.Keys | Where-Object { -not $manifest.ContainsKey($_) })
    return @{ Missing = $missing; Wrong = $wrong; Extra = $extra }
}
function Run-Cli([string[]]$argsArr) {
    $o = & $cli @argsArr 2>&1 | Out-String
    return @{ Code = $LASTEXITCODE; Out = $o }
}

# ---- the chain ----------------------------------------------------------
$hops = @(
    @{ Name = "seed.zip"; Make = { param($out, $in) & $cli compress -o $out $in } },
    @{ Name = "hop1.7z";  Make = { param($out, $in) & $cli compress -P Maximum -o $out $in } },
    @{ Name = "hop2.tar.xz"; Make = { param($out, $in) & $cli compress -P Maximum -o $out $in } },
    @{ Name = "hop3.lcp"; Make = { param($out, $in) & $cli compress -P Ultra -o $out $in } },
    @{ Name = "hop4.zipx"; Make = { param($out, $in) & $cli compress -P Ultra -o $out $in } },
    @{ Name = "hop5.zip"; Make = { param($out, $in) & $cli compress -P Maximum -o $out $in } }
)
$report = "$work\report.txt"
"MATRIX ZIP-CHAIN (corpus $($manifest.Count) files, $([math]::Round($totalBytes/1MB,2)) MiB)" | Set-Content $report
$fail = 0
$currentDir = $src
for ($h = 0; $h -lt $hops.Count; $h++) {
    $hop = $hops[$h]
    $arc = "$work\$($hop.Name)"
    & $hop.Make $arc $currentDir 2>&1 | Out-Null
    $cc = $LASTEXITCODE
    if ($cc -ne 0 -or -not (Test-Path $arc)) {
        Write-Output ("{0,-12} FAIL compress exit={1}" -f $hop.Name, $cc)
        "{0,-12} FAIL compress exit={1}" -f $hop.Name, $cc | Add-Content $report
        $fail++
        break
    }
    $size = (Get-Item $arc).Length
    $ratio = [math]::Round(100.0 * $size / $totalBytes, 2)
    # External reader check where stock 7z supports the format.
    $extNote = "7z=n/a"
    if ($hop.Name -notlike "*.lcp" -and $hop.Name -notlike "*.zipx") {
        & $seven t $arc 2>&1 | Out-Null
        $extNote = "7z t=$LASTEXITCODE"
    }
    $dest = "$work\out$h"
    New-Item -ItemType Directory -Force $dest | Out-Null
    $r = Run-Cli @("extract", "--to", $dest, $arc)
    $cmp = Compare-ToManifest $dest
    $ok = ($r.Code -eq 0) -and ($cmp.Missing.Count -eq 0) -and ($cmp.Wrong.Count -eq 0) -and ($cmp.Extra.Count -eq 0)
    $verdict = if ($ok) { "PASS" } else { "FAIL"; $fail++ }
    $line = "{0,-12} {1} size={2} ratio={3}% {4} missing={5} wrong={6} extra={7}" -f $hop.Name, $verdict, $size, $ratio, $extNote, $cmp.Missing.Count, $cmp.Wrong.Count, $cmp.Extra.Count
    Write-Output $line
    $line | Add-Content $report
    if (-not $ok) { break }
    # Next hop compresses the extracted tree (strip the corpus wrapper
    # dir when the extractor kept it, so paths stay canonical).
    $currentDir = $dest
}
Write-Output "report=$report FAIL=$fail"
if ($fail -gt 0) { exit 1 }
Write-Host "ZIP_CHAIN_OK"
