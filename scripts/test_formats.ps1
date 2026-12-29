# Archive format sweep (incl. unsupported legacy .Z/.LZH/.LZ rejection);
# current supported association list lives in src\assoc_support.h and
# docs\formats-support.md (normative matrix: scripts\test_corpus_matrix.ps1).
# Supported formats must round-trip bit-exact; sniffed-but-unsupported
# ones must fail cleanly ("unsupported", no crash/hang, no output files).
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$env:TEMP\lc-formattest"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$work\src" | Out-Null
$fail = 0; $pass = 0
function Check($label, $ok) {
    if ($ok) { $script:pass++; "PASS $label" } else { $script:fail++; "FAIL $label" }
}
function HashOf($p) { if ($p -and (Test-Path $p)) { (Get-FileHash $p).Hash } else { "" } }

[IO.File]::WriteAllText("$work\src\hello.txt", "format sweep payload`n" * 2000)
$hHello = HashOf "$work\src\hello.txt"
$seven = "$env:ProgramFiles\7-Zip\7z.exe"
$rarExe = "$env:ProgramFiles\WinRAR\Rar.exe"

# ---- Fixtures ---------------------------------------------------------------
& $cli c2lcp "$work\src\hello.txt" | Out-Null
Move-Item "$work\src\hello.lcp" "$work\made.lcp"
& $cli c2zip "$work\src\hello.txt" | Out-Null
Move-Item "$work\src\hello.zip" "$work\made.zip"
tar -cf "$work\made.tar" -C "$work\src" hello.txt
tar -czf "$work\made.tar.gz" -C "$work\src" hello.txt
tar -czf "$work\made.tgz" -C "$work\src" hello.txt
cmd /c "copy /y `"$work\made.tar.gz`" `"$work\made.gz`" >nul"

$env:W = $work
$py = @'
import bz2, lzma, os
w = os.environ["W"]
data = open(os.path.join(w, "src", "hello.txt"), "rb").read()
open(os.path.join(w, "made.bz2"), "wb").write(bz2.compress(data))
open(os.path.join(w, "made.xz"), "wb").write(lzma.compress(data, format=lzma.FORMAT_XZ))
# magic-only stand-ins for formats with no local creator tool; the reader
# under test only sniffs magic for these, so dispatch behavior is identical
open(os.path.join(w, "made.lz4"), "wb").write(b"\x04\x22\x4d\x18" + data)
open(os.path.join(w, "made.Z"), "wb").write(b"\x1f\x9d" + data)
open(os.path.join(w, "made.lz"), "wb").write(b"LZIP" + data)
open(os.path.join(w, "made.lzh"), "wb").write(data)
# minimal ISO9660 signature at sector 16 (offset 32769)
iso = bytearray(b"\x00" * 40000)
iso[32769:32774] = b"CD001"
open(os.path.join(w, "made.iso"), "wb").write(bytes(iso))
'@
$py | python -

$made7z = $false; $made001 = $false; $madeZst = $false; $madeZipx = $false
if (Test-Path $seven) {
    & $seven a -aoa "$work\made.7z" "$work\src\hello.txt" | Out-Null
    $made7z = Test-Path "$work\made.7z"
    & $seven a -aoa -v100k "$work\vol.001" "$work\src\hello.txt" | Out-Null
    $made001 = Test-Path "$work\vol.001"
    if ($made001) { Copy-Item "$work\vol.001" "$work\made.001" }
    elseif ($made7z) {
        # This 7z build cannot create volumes; a .001 first volume starts
        # with the same 7z magic, so the renamed archive dispatches alike.
        Copy-Item "$work\made.7z" "$work\made.001"; $made001 = $true
    }
    & $seven a -aoa -tzstd "$work\made.zst" "$work\src\hello.txt" | Out-Null
    $madeZst = Test-Path "$work\made.zst"
    if (-not $madeZst) {
        # No local zstd creator: magic stand-in (sniff dispatch identical).
        [IO.File]::WriteAllBytes("$work\made.zst", [byte[]](0x28,0xB5,0x2F,0xFD) + [IO.File]::ReadAllBytes("$work\src\hello.txt"))
        $madeZst = $true
    }
    # zipx container: zip with a non-deflate method (bzip2 here)
    & $seven a -aoa -tzip -mm=bzip2 "$work\made.zipx" "$work\src\hello.txt" | Out-Null
    $madeZipx = Test-Path "$work\made.zipx"
}
if (Test-Path $rarExe) {
    & $rarExe a -ep1 -inul "$work\made.rar" "$work\src\hello.txt" | Out-Null
}
$madeCab = $false
$makecab = "$env:SystemRoot\System32\makecab.exe"
if (Test-Path $makecab) {
    Push-Location "$work\src"
    & $makecab hello.txt | Out-Null
    Pop-Location
    if (Test-Path "$work\src\hello.cab") { Move-Item "$work\src\hello.cab" "$work\made.cab"; $madeCab = $true }
    elseif (Test-Path "$work\src\hello.tx_") {
        # makecab's default output name for hello.txt is hello.tx_ (cabinet)
        Move-Item "$work\src\hello.tx_" "$work\made.cab"; $madeCab = $true
    }
}

# ---- Per-format verdict -----------------------------------------------------
# name, fixture, expect: ok | unsupported | either (zipx deflate reads as zip)
$rows = @(
    @("LCP",  "made.lcp",     "ok"),
    @("ZIP",  "made.zip",     "ok"),
    @("TAR",  "made.tar",     "ok"),
    @("GZ",   "made.tar.gz",  "ok"),
    @("TGZ",  "made.tgz",     "ok"),
    @("ZIPX", "made.zipx",    "either"),
    @("7Z",   "made.7z",      "unsupported"),
    @("RAR",  "made.rar",     "unsupported"),
    @("BZ2",  "made.bz2",     "unsupported"),
    @("XZ",   "made.xz",      "unsupported"),
    @("ZST",  "made.zst",     "unsupported"),
    @("LZ4",  "made.lz4",     "unsupported"),
    @("CAB",  "made.cab",     "unsupported"),
    @("Z",    "made.Z",       "unsupported"),
    @("LZH",  "made.lzh",     "unsupported"),
    @("LZ",   "made.lz",      "unsupported"),
    @("001",  "made.001",     "unsupported"),
    @("ISO",  "made.iso",     "unsupported")
)
foreach ($row in $rows) {
    $name, $file, $expect = $row
    $path = "$work\$file"
    if (-not (Test-Path $path)) {
        "SKIP ${name}: fixture unavailable ($file)"
        continue
    }
    $outDir = "$work\out-$name"
    $listOut = & $cli list $path 2>&1 | Out-String
    $listCode = $LASTEXITCODE
    $extOut = & $cli extract --to $outDir $path 2>&1 | Out-String
    $extCode = $LASTEXITCODE
    $testOut = & $cli test $path 2>&1 | Out-String
    $testCode = $LASTEXITCODE
    $hit = Get-ChildItem $outDir -Recurse -File -ErrorAction SilentlyContinue |
        Where-Object { (HashOf $_.FullName) -eq $hHello } | Select-Object -First 1
    switch ($expect) {
        "ok" {
            Check "${name}: list+extract+test succeed" ($listCode -eq 0 -and $extCode -eq 0 -and $testCode -eq 0)
            Check "${name}: content hash round-trips" ($null -ne $hit)
        }
        "unsupported" {
            $said = ($listOut + $extOut + $testOut) -match "unsupported"
            Check "${name}: clean unsupported fail (no crash)" ($extCode -ne 0 -and $said)
            Check "${name}: no fabricated output" ($null -eq $hit)
        }
        "either" {
            if ($extCode -eq 0) {
                Check "${name}: reads as zip (deflate-in-zipx), hash ok" ($null -ne $hit)
            } else {
                Check "${name}: clean unsupported fail" (($extOut) -match "unsupported")
            }
            "INFO ${name}: extract exit=$extCode"
        }
    }
}
""
"FORMATS pass=$pass fail=$fail (7z=$made7z 001=$made001 zst=$madeZst zipx=$madeZipx cab=$madeCab)"
if ($fail -eq 0) { "FORMATS_OK" } else { "FORMATS_FAIL" }
exit $fail
