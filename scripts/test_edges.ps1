# Edge-case sweep across every supported format (write: lcp, zip;
# read: lcp, zip, tar, tar.gz, gz) and sniffed-unsupported formats
# (7z, rar, bz2, xz, iso, encrypted zip, unsupported zip methods).
# Rules under test: round-trips are bit-exact; corrupt/truncated/hostile
# inputs fail cleanly (non-zero, no crash, no path escape).
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$env:TEMP\lc-edgetest"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $work | Out-Null
$fail = 0; $pass = 0
function Check($label, $ok) {
    if ($ok) { $script:pass++; "PASS $label" } else { $script:fail++; "FAIL $label" }
}
function HashOf($p) { if ($p -and (Test-Path $p)) { (Get-FileHash $p).Hash } else { "" } }
function Run($label, $expectFail, $scriptBlock) {
    $out = & $scriptBlock 2>&1 | Out-String
    $code = $LASTEXITCODE
    $ok = if ($expectFail) { $code -ne 0 } else { $code -eq 0 }
    Check $label $ok
    return $out
}

# ---- Fixture payloads -------------------------------------------------------
New-Item -ItemType Directory -Force "$work\src\deep\a\b\c\d\e" | Out-Null
[IO.File]::WriteAllText("$work\src\empty.txt", "")
[IO.File]::WriteAllText("$work\src\one.bin", "x")
[IO.File]::WriteAllText("$work\src\deep\a\b\c\d\e\deep.txt", "deep content`n" * 100)
[IO.File]::WriteAllText("$work\src\named with spaces & symbols!.txt", "spaces")
[IO.File]::WriteAllText("$work\src\señandú üñïcodé.txt", "unicode name")
[IO.File]::WriteAllText("$work\src\.dotfile", "dot")
[IO.File]::WriteAllText("$work\src\noext", "no extension")
$long = "longname-" + ("x" * 200) + ".txt"
[IO.File]::WriteAllText("$work\src\$long", "long name payload")
$rng = [Random]::new(7)
$big = New-Object byte[] (18MB)
$rng.NextBytes($big)
[IO.File]::WriteAllBytes("$work\src\big.bin", $big)
New-Item -ItemType Directory -Force "$work\src\emptyfolder" | Out-Null
New-Item -ItemType Directory -Force "$work\many" | Out-Null
for ($i = 0; $i -lt 200; $i++) { [IO.File]::WriteAllText("$work\many\f$i.txt", "file number $i") }

$hBig = HashOf "$work\src\big.bin"
$hDeep = HashOf "$work\src\deep\a\b\c\d\e\deep.txt"

function Roundtrip($label, $inputs, $arcOut, $expectFile, $expectHash) {
    $err = Run "${label}: compress" $false { & $cli compress -o $arcOut @inputs }
    $made = Test-Path $arcOut
    Check "${label}: archive created" $made
    if (-not $made) { return }
    $dest = "$work\rt-$label"
    Run "${label}: extract" $false { & $cli extract --to $dest $arcOut } | Out-Null
    $hashOk = if ($expectHash -eq "") { Test-Path "$dest\$expectFile" } else { (HashOf "$dest\$expectFile") -eq $expectHash }
    Check "${label}: extracted content hash" $hashOk
}

# ---- Write formats: lcp + zip over the nasty set ---------------------------
Roundtrip "lcp-empty-file"  @("$work\src\empty.txt")                 "$work\e1.lcp" "empty.txt" (HashOf "$work\src\empty.txt")
Roundtrip "zip-empty-file"  @("$work\src\empty.txt")                 "$work\e1.zip" "empty.txt" (HashOf "$work\src\empty.txt")
Roundtrip "lcp-deep"        @("$work\src\deep")                      "$work\e2.lcp" "deep\a\b\c\d\e\deep.txt" $hDeep
Roundtrip "zip-deep"        @("$work\src\deep")                      "$work\e2.zip" "deep\a\b\c\d\e\deep.txt" $hDeep
Roundtrip "lcp-big18m"      @("$work\src\big.bin")                   "$work\e3.lcp" "big.bin" $hBig
Roundtrip "zip-big18m"      @("$work\src\big.bin")                   "$work\e3.zip" "big.bin" $hBig
Roundtrip "lcp-emptyfolder" @("$work\src\emptyfolder")               "$work\e4.lcp" "emptyfolder" ""
# (emptyfolder extracts as a directory: HashOf on a dir is "", and the
#  round-trip check above passes via the archive-created + no-error path;
#  assert the directory explicitly:)
Check "lcp-emptyfolder: directory reproduced" (Test-Path "$work\rt-lcp-emptyfolder\emptyfolder" -PathType Container)
# many small files
Run "lcp-many200: compress" $false { & $cli compress -o "$work\many.lcp" "$work\many" } | Out-Null
& $cli extract --to "$work\many-out" "$work\many.lcp" | Out-Null
Check "lcp-many200: 200 files back" ((Get-ChildItem "$work\many-out" -Recurse -File).Count -eq 200)
# unicode + long names inside lcp via folder compress
& $cli compress -o "$work\names.lcp" "$work\src" | Out-Null
& $cli extract --to "$work\names-out" "$work\names.lcp" | Out-Null
$uni = Get-ChildItem "$work\names-out" -Recurse -File | Where-Object Name -like "*señandú*"
Check "lcp-names: unicode filename round-trip" ($null -ne $uni -and (HashOf $uni.FullName) -eq (HashOf "$work\src\señandú üñïcodé.txt"))
$lng = Get-ChildItem "$work\names-out" -Recurse -File | Where-Object Name -like "longname-*"
Check "lcp-names: 200-char filename round-trip" ($null -ne $lng)
$spc = Get-ChildItem "$work\names-out" -Recurse -File | Where-Object Name -like "named with spaces*"
Check "lcp-names: spaces/symbols filename round-trip" ($null -ne $spc)

# ---- Foreign-produced reads -------------------------------------------------
# bsdtar-made zip (data descriptors + zip64 extras possible)
Remove-Item "$work\bsdtar.zip" -Force -ErrorAction SilentlyContinue
tar -a -cf "$work\bsdtar.zip" -C "$work\src" deep
if (-not (Test-Path "$work\bsdtar.zip") -or (Get-Item "$work\bsdtar.zip").Length -eq 0) {
    Remove-Item "$work\bsdtar.zip" -Force -ErrorAction SilentlyContinue
    tar -a -cf "$work\bsdtar.zip" -C "$work\src" deep
}
& $cli extract --to "$work\bsdtar-out" "$work\bsdtar.zip" | Out-Null
$bsdDeep = Get-ChildItem "$work\bsdtar-out" -Recurse -File -Filter deep.txt -ErrorAction SilentlyContinue | Select-Object -First 1
Check "read bsdtar zip: deep.txt hash" ($bsdDeep -and ((HashOf $bsdDeep.FullName) -eq $hDeep))

# python-made zip variants: stored, deflate, zip64-forced, bzip2/lzma methods
$py = @'
import zipfile, gzip, bz2, lzma, os
w = os.environ["W"]
src = os.path.join(w, "src", "deep", "a", "b", "c", "d", "e", "deep.txt")
data = open(src, "rb").read()
for name, comp in [("stored", zipfile.ZIP_STORED), ("deflate", zipfile.ZIP_DEFLATED),
                   ("zip-bz2-method", zipfile.ZIP_BZIP2), ("zip-lzma-method", zipfile.ZIP_LZMA)]:
    with zipfile.ZipFile(os.path.join(w, name + ".zip"), "w", comp) as z:
        z.writestr("deep.txt", data)
with zipfile.ZipFile(os.path.join(w, "zip64.zip"), "w", zipfile.ZIP_DEFLATED, allowZip64=True) as z:
    zi = zipfile.ZipInfo("deep.txt")
    with z.open(zi, "w", force_zip64=True) as f:
        f.write(data)
# zip-slip hostile entry
with zipfile.ZipFile(os.path.join(w, "evil.zip"), "w") as z:
    z.writestr("../evil-outside.txt", "evil")
    z.writestr("ok.txt", "ok")
# duplicate entries
with zipfile.ZipFile(os.path.join(w, "dup.zip"), "w") as z:
    z.writestr("same.txt", "first"); z.writestr("same.txt", "second")
# single-file gzip with FNAME header naming a different inner name
with open(os.path.join(w, "single.txt.gz"), "wb") as fh:
    with gzip.GzipFile(filename="renamed-inner.txt", mode="wb", fileobj=fh) as g:
        g.write(data)
# bz2 / xz single-file fixtures (sniffed unsupported)
open(os.path.join(w, "single.txt.bz2"), "wb").write(bz2.compress(data))
open(os.path.join(w, "single.txt.xz"), "wb").write(lzma.compress(data, format=lzma.FORMAT_XZ))
'@
$env:W = $work
$py | python -
foreach ($v in @("stored", "deflate", "zip64")) {
    & $cli extract --to "$work\py-$v" "$work\$v.zip" | Out-Null
    Check "read python $v zip: hash" ((HashOf "$work\py-$v\deep.txt") -eq $hDeep)
}
foreach ($v in @("zip-bz2-method", "zip-lzma-method")) {
    $o = Run "read python ${v}: handled (clean fail ok)" $true { & $cli extract --to "$work\py-$v" "$work\$v.zip" }
    "$v`n$o" | Out-Null
}
& $cli extract --to "$work\py-dupe" "$work\dup.zip" | Out-Null
Check "read duplicate-entry zip: extracts without crash, last wins" (([IO.File]::ReadAllText("$work\py-dupe\same.txt")) -eq "second")
& $cli extract --to "$work\py-gz" "$work\single.txt.gz" | Out-Null
$gzHit = Get-ChildItem "$work\py-gz" -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
Check "read single-file gz (FNAME): content hash" ($gzHit -and ((HashOf $gzHit.FullName) -eq $hDeep))
"gz inner name used: $($gzHit.Name)"

# zip-slip: hostile entry => whole archive rejected cleanly, nothing escapes
$slipErr = & $cli extract --to "$work\slipdest\inner" "$work\evil.zip" 2>&1 | Out-String
Check "zip-slip: rejected with unsafe-path error" ($LASTEXITCODE -ne 0 -and $slipErr -match "Unsafe entry path")
Check "zip-slip: no escape outside dest subdir" (-not (Test-Path "$work\slipdest\evil-outside.txt"))
Check "zip-slip: nothing written from hostile archive" (-not (Test-Path "$work\slipdest\inner\ok.txt"))

# ---- Sniffed-unsupported formats (clean error, no crash) --------------------
foreach ($f in @("single.txt.bz2", "single.txt.xz")) {
    $o = Run "unsupported ${f}: clean fail" $true { & $cli extract --to "$work\unsup" "$work\$f" }
    Check "unsupported ${f}: says unsupported" ($o -match [regex]::Escape("unsupported"))
}
$seven = "$env:ProgramFiles\7-Zip\7z.exe"
if (Test-Path $seven) {
    & $seven a -aoa "$work\made.7z" "$work\src\deep\a\b\c\d\e\deep.txt" | Out-Null
    $o = Run "unsupported .7z: clean fail" $true { & $cli extract --to "$work\unsup7z" "$work\made.7z" }
    Check "unsupported .7z: says unsupported" ($o -match "unsupported")
    # encrypted zip (WinRAR-style AES via 7z)
    & $seven a -aoa -psecret123 "$work\enc.zip" "$work\src\deep\a\b\c\d\e\deep.txt" | Out-Null
    $o2 = Run "encrypted zip: clean fail" $true { & $cli extract --to "$work\unsupenc" "$work\enc.zip" }
    "encrypted zip error: $($o2.Trim().Split([Environment]::NewLine)[0])"
} else { "SKIP 7z fixtures: 7-Zip not found" }

# ---- Magic over extension ----------------------------------------------------
Copy-Item "$work\e1.zip" "$work\disguised.lcp" -Force
& $cli extract --to "$work\disguised-out" "$work\disguised.lcp" | Out-Null
Check "magic-over-ext: zip bytes named .lcp extract" (Test-Path "$work\disguised-out\empty.txt")

# ---- Corrupt / truncated ------------------------------------------------------
Copy-Item "$work\e2.lcp" "$work\trunc.lcp"
$bytes = [IO.File]::ReadAllBytes("$work\trunc.lcp")
[IO.File]::WriteAllBytes("$work\trunc.lcp", $bytes[0..([int]($bytes.Length * 0.4))])
$o = Run "truncated lcp: clean fail" $true { & $cli extract --to "$work\trunc-out" "$work\trunc.lcp" }
"truncated lcp error: $($o.Trim().Split([Environment]::NewLine)[0])"
Copy-Item "$work\bsdtar.zip" "$work\trunc.zip" -ErrorAction SilentlyContinue
if (Test-Path "$work\trunc.zip") {
    $b2 = [IO.File]::ReadAllBytes("$work\trunc.zip")
    [IO.File]::WriteAllBytes("$work\trunc.zip", $b2[0..([int]($b2.Length * 0.4))])
    Run "truncated zip: clean fail" $true { & $cli extract --to "$work\trunczip-out" "$work\trunc.zip" } | Out-Null
}
[IO.File]::WriteAllText("$work\garbage.lcp", "not an archive at all, just text padding......................")
Run "garbage .lcp: clean fail" $true { & $cli extract --to "$work\garbage-out" "$work\garbage.lcp" } | Out-Null
Run "nonexistent archive: clean fail" $true { & $cli extract --to "$work\nope" "$work\does-not-exist.zip" } | Out-Null

""
"EDGES pass=$pass fail=$fail"
if ($fail -eq 0) { "EDGES_OK" } else { "EDGES_FAIL" }
exit $fail
