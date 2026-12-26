# Round-trip hammer on REAL user files: compress -> extract -> recompress
# -> extract (2 generations), every profile x {lcp, zip}, with SHA256 of
# every file checked at every stage and originals re-hashed after each
# compress (catches delete/corrupt-source bugs). Includes a mixed folder
# containing png + mp3 + zip + rar + tar.gz as payload files.
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$env:TEMP\lc-roundtrip"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$work\mixed" | Out-Null
$fail = 0; $pass = 0
function Check($label, $ok) {
    if ($ok) { $script:pass++; "PASS $label" } else { $script:fail++; "FAIL $label" }
}
function HashOf($p) { if ($p -and (Test-Path $p) -and -not (Test-Path $p -PathType Container)) { (Get-FileHash $p).Hash } else { "" } }
function TreeHashes($dir) {
    $m = @{}
    Get-ChildItem $dir -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring($dir.Length).TrimStart('\')
        $m[$rel] = HashOf $_.FullName
    }
    $m
}
function TreeMatches($label, $expected, $actualDir) {
    $actual = TreeHashes $actualDir
    $ok = $true
    foreach ($k in $expected.Keys) {
        # extracted tree may nest under one extra prefix folder; match by suffix
        $hit = $actual.Keys | Where-Object { $_ -eq $k -or $_.EndsWith("\$k") -or $_.EndsWith("/$k") } | Select-Object -First 1
        if (-not $hit -or $actual[$hit] -ne $expected[$k]) {
            $ok = $false
            "  mismatch: $k (hit=$hit)"
        }
    }
    if ($actual.Count -lt $expected.Count) { $ok = $false; "  count: got $($actual.Count) want $($expected.Count)" }
    Check $label $ok
}

# ---- Real-file fixtures -----------------------------------------------------
$shotsDir = Join-Path $env:USERPROFILE "Pictures\Screenshots"
$shots = Get-ChildItem $shotsDir -File -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -First 5
if (-not $shots) { $shots = Get-ChildItem (Join-Path $PSScriptRoot "..") -File | Select-Object -First 5 }
$mp3s = @()
if ($env:LC_MP3_DIR) {
    $mp3s = Get-ChildItem $env:LC_MP3_DIR -Recurse -File -Filter *.mp3 -ErrorAction SilentlyContinue |
        Sort-Object Length | Select-Object -First 5
}
if (-not $mp3s -or $mp3s.Count -eq 0) {
    New-Item -ItemType Directory -Force "$work\corpus-src" | Out-Null
    1..5 | ForEach-Object {
        $bytes = [byte[]](0..999 | ForEach-Object { ($_ * 31 + $_) % 256 })
        [IO.File]::WriteAllBytes("$work\corpus-src\synth$_.bin", $bytes)
    }
    $mp3s = Get-ChildItem "$work\corpus-src" -File | Sort-Object Name
}
foreach ($f in $shots) { Copy-Item $f.FullName "$work\mixed\$($f.Name)" }
foreach ($f in $mp3s) { Copy-Item $f.FullName "$work\mixed\$($f.Name)" }
New-Item -ItemType Directory -Force "$work\innerbuild" | Out-Null
[IO.File]::WriteAllText("$work\innerbuild\hello.txt", "deep payload`n" * 5000)
& $cli c2zip "$work\innerbuild\hello.txt" | Out-Null
Move-Item "$work\innerbuild\hello.zip" "$work\mixed\inner.zip"
& $cli c2lcp "$work\innerbuild\hello.txt" | Out-Null
Move-Item "$work\innerbuild\hello.lcp" "$work\mixed\inner.lcp"
tar -czf "$work\mixed\inner.tar.gz" -C "$work\innerbuild" hello.txt
$rarExe = "$env:ProgramFiles\WinRAR\Rar.exe"
if (Test-Path $rarExe) { & $rarExe a -ep1 -inul "$work\mixed\inner.rar" "$work\innerbuild\hello.txt" | Out-Null }

$origHashes = TreeHashes "$work\mixed"
$hHello = HashOf "$work\innerbuild\hello.txt"
"mixed folder: $($origHashes.Count) files"

foreach ($fmt in @("lcp", "zip")) {
    foreach ($profile in @("Store", "Fast", "Default", "Maximum", "Ultra")) {
        $tag = "${fmt}-${profile}"
        # Generation 1: compress mixed folder
        $arc1 = "$work\g1-$tag.$fmt"
        & $cli compress -P $profile -o $arc1 "$work\mixed" | Out-Null
        $c1 = $LASTEXITCODE
        Check "${tag} g1: compress exit ok + archive exists" ($c1 -eq 0 -and (Test-Path $arc1))
        Check "${tag} g1: originals untouched by compress" ($null -eq (Compare-Object ($origHashes.GetEnumerator() | Sort-Object Name) ((TreeHashes "$work\mixed").GetEnumerator() | Sort-Object Name) -Property Key,Value -SyncWindow 0))
        if (-not (Test-Path $arc1)) { continue }
        $arc1Hash = HashOf $arc1

        # Extract generation 1
        & $cli extract --to "$work\g1-$tag-out" $arc1 | Out-Null
        Check "${tag} g1: extract exit ok" ($LASTEXITCODE -eq 0)
        TreeMatches "${tag} g1: extracted tree identical" $origHashes "$work\g1-$tag-out"

        # Generation 2: recompress the EXTRACTED tree (ida y vuelta)
        $arc2 = "$work\g2-$tag.$fmt"
        & $cli compress -P $profile -o $arc2 "$work\g1-$tag-out\mixed" | Out-Null
        Check "${tag} g2: recompress exit ok" ($LASTEXITCODE -eq 0 -and (Test-Path $arc2))
        & $cli extract --to "$work\g2-$tag-out" $arc2 | Out-Null
        TreeMatches "${tag} g2: second-generation tree identical" $origHashes "$work\g2-$tag-out"

        # Nested payloads inside the extracted tree: inner zip/lcp/tar.gz open fine;
        # inner rar stays byte-intact (we refuse it cleanly, never mangle it)
        $midZip = Get-ChildItem "$work\g2-$tag-out" -Recurse -File -Filter inner.zip | Select-Object -First 1
        $midLcp = Get-ChildItem "$work\g2-$tag-out" -Recurse -File -Filter inner.lcp | Select-Object -First 1
        $midTgz = Get-ChildItem "$work\g2-$tag-out" -Recurse -File -Filter inner.tar.gz | Select-Object -First 1
        $midRar = Get-ChildItem "$work\g2-$tag-out" -Recurse -File -Filter inner.rar | Select-Object -First 1
        Check "${tag}: nested payloads present (zip/lcp/tgz)" ($midZip -and $midLcp -and $midTgz)
        if ($midZip) {
            & $cli extract --to "$work\g2-$tag-deep" $midZip.FullName | Out-Null
            $deep = Get-ChildItem "$work\g2-$tag-deep" -Recurse -File -Filter hello.txt | Select-Object -First 1
            Check "${tag}: zip-in-archive extracts, hello hash ok" ($deep -and ((HashOf $deep.FullName) -eq $hHello))
        }
        if ($midLcp) {
            & $cli extract --to "$work\g2-$tag-deep2" $midLcp.FullName | Out-Null
            $deep = Get-ChildItem "$work\g2-$tag-deep2" -Recurse -File -Filter hello.txt | Select-Object -First 1
            Check "${tag}: lcp-in-archive extracts, hello hash ok" ($deep -and ((HashOf $deep.FullName) -eq $hHello))
        }
        if ($midTgz) {
            & $cli extract --to "$work\g2-$tag-deep3" $midTgz.FullName | Out-Null
            $deep = Get-ChildItem "$work\g2-$tag-deep3" -Recurse -File -Filter hello.txt | Select-Object -First 1
            Check "${tag}: tar.gz-in-archive extracts, hello hash ok" ($deep -and ((HashOf $deep.FullName) -eq $hHello))
        }
        if ($midRar) {
            $rarBefore = HashOf $midRar.FullName
            $err = & $cli extract --to "$work\g2-$tag-deep4" $midRar.FullName 2>&1 | Out-String
            Check "${tag}: rar-in-archive refused cleanly" ($LASTEXITCODE -ne 0 -and $err -match "unsupported")
            Check "${tag}: rar payload byte-intact after refuse" ((HashOf $midRar.FullName) -eq $rarBefore)
        }
        # archive integrity at rest
        & $cli test $arc1 | Out-Null
        Check "${tag}: archive integrity (test)" ($LASTEXITCODE -eq 0)
    }
}

# Final: originals still intact after the whole hammer
Check "final: source folder untouched after all cycles" ($null -eq (Compare-Object ($origHashes.GetEnumerator() | Sort-Object Name) ((TreeHashes "$work\mixed").GetEnumerator() | Sort-Object Name) -Property Key,Value -SyncWindow 0))

""
"ROUNDTRIP pass=$pass fail=$fail"
if ($fail -eq 0) { "ROUNDTRIP_OK" } else { "ROUNDTRIP_FAIL" }
exit $fail
