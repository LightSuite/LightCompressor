# Full pipeline test (one shot, no Explorer): folder-of-5 and loose-5 sets
# x {lcp, zip} write x {extract here, extract to folder} x recompress
# (zip/lcp in zip/lcp) x rar-in-zip, plus tar/tar.gz reads. Every stage
# verifies SHA256 against the originals. Uses build\LightCompressor-cli.exe
# (identical run_cli to the GUI/shell verbs) + system tar + WinRAR rar.exe
# for fixtures only. Sources: Pictures\Screenshots (first 5, repo-root
# fallback) and the 5 smallest MP3s under $env:LC_MP3_DIR (synthetic
# deterministic fallback when unset/empty).
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$env:TEMP\lc-pipeline"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$work\src\carpeta", "$work\loose" | Out-Null
$fail = 0; $pass = 0
function Check($label, $ok) {
    if ($ok) { $script:pass++; "PASS $label" } else { $script:fail++; "FAIL $label" }
}
function HashOf($p) { if ($p -and (Test-Path $p)) { (Get-FileHash $p).Hash } else { "" } }

# ---- Fixtures ---------------------------------------------------------------
$shotsDir = Join-Path $env:USERPROFILE "Pictures\Screenshots"
$shots = Get-ChildItem $shotsDir -File -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -First 5
if (-not $shots) { $shots = Get-ChildItem (Join-Path $PSScriptRoot "..") -File | Select-Object -First 5 }
foreach ($f in $shots) { Copy-Item $f.FullName "$work\src\carpeta\$($f.Name)" }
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
foreach ($f in $mp3s) { Copy-Item $f.FullName "$work\loose\$($f.Name)" }

$sets = @{
    carpeta = @{ Dir = "$work\src\carpeta"; Files = $shots | ForEach-Object { "carpeta\$($_.Name)" }; Input = "$work\src\carpeta" }
    loose   = @{ Dir = "$work\loose";       Files = $mp3s  | ForEach-Object { $_.Name };          Input = $null }
}
# loose input = the 5 files themselves
$sets.loose.Input = @($mp3s | ForEach-Object { "$work\loose\$($_.Name)" })

function Verify-Tree($label, $extractRoot, $files, $hashMap) {
    $all = $true
    foreach ($rel in $files) {
        $hit = $null
        foreach ($cand in @("$extractRoot\$rel", "$extractRoot\carpeta\$(Split-Path $rel -Leaf)")) {
            if (Test-Path $cand) { $hit = $cand; break }
        }
        if (-not $hit) {
            $hit = Get-ChildItem $extractRoot -Recurse -File -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName.Replace('\', '/').EndsWith($rel.Replace('\', '/')) } |
                Select-Object -First 1 | ForEach-Object FullName
        }
        $ok = $hit -and ((HashOf $hit) -eq $hashMap[$rel])
        if (-not $ok) { $all = $false; "  missing/mismatch: $rel (found=$hit)" }
    }
    Check $label $all
}

foreach ($setName in @("carpeta", "loose")) {
    $set = $sets[$setName]
    $hashMap = @{}
    foreach ($rel in $set.Files) { $hashMap[$rel] = HashOf "$($set.Dir)\$(Split-Path $rel -Leaf)" }

    foreach ($fmt in @("lcp", "zip")) {
        $tag = "${setName}-${fmt}"
        $caseDir = "$work\$tag"
        New-Item -ItemType Directory -Force $caseDir | Out-Null

        # --- Compress (shell verbs c2lcp/c2zip) ---
        $inputs = @($set.Input)
        if ($fmt -eq "lcp") { & $cli c2lcp @inputs | Out-Null } else { & $cli c2zip @inputs | Out-Null }
        $arcName = if ($setName -eq "carpeta") { "carpeta.$fmt" } else { "Archive.$fmt" }
        $arcDir = if ($setName -eq "carpeta") { "$work\src" } else { "$work\loose" }
        $arc = "$arcDir\$arcName"
        Check "${tag}: compressed archive exists" (Test-Path $arc)
        if (-not (Test-Path $arc)) { continue }
        $listOut = & $cli list $arc 2>&1 | Out-String
        Check "${tag}: list works (exit=$LASTEXITCODE)" ($LASTEXITCODE -eq 0)

        # --- Extract Here ---
        Copy-Item $arc "$caseDir\$arcName" -Force
        & $cli extract "$caseDir\$arcName" --here | Out-Null
        Verify-Tree "${tag}: extract here round-trip" $caseDir $set.Files $hashMap

        # --- Extract in folder (--to) ---
        $destDir = "$caseDir\to"
        & $cli extract --to $destDir "$caseDir\$arcName" | Out-Null
        Verify-Tree "${tag}: extract to folder round-trip" $destDir $set.Files $hashMap

        # --- Recompress: archive inside zip and inside lcp ---
        foreach ($outerFmt in @("zip", "lcp")) {
            $mid = "$caseDir\re_$outerFmt"
            New-Item -ItemType Directory -Force $mid | Out-Null
            $outer = "$mid\outer.$outerFmt"
            & $cli compress -o $outer "$caseDir\$arcName" | Out-Null
            & $cli extract --to "$mid\mid" $outer | Out-Null
            Check "${tag} in ${outerFmt}: outer extracted, inner intact" `
                ((HashOf "$mid\mid\$arcName") -eq (HashOf $arc))
            & $cli extract --to "$mid\out" "$mid\mid\$arcName" | Out-Null
            Verify-Tree "${tag} in ${outerFmt}: deepest round-trip" "$mid\out" $set.Files $hashMap
        }

        # --- RAR inside ZIP ---
        $rarExe = "$env:ProgramFiles\WinRAR\Rar.exe"
        if (Test-Path $rarExe) {
            $rd = "$caseDir\rar"
            New-Item -ItemType Directory -Force $rd | Out-Null
            & $rarExe a -ep1 -inul "$rd\inner.rar" "$arc" | Out-Null
            & $cli compress -o "$rd\outer.zip" "$rd\inner.rar" | Out-Null
            & $cli extract --to "$rd\mid" "$rd\outer.zip" | Out-Null
            Check "${tag}: rar-in-zip outer intact" ((HashOf "$rd\mid\inner.rar") -eq (HashOf "$rd\inner.rar"))
            $err = & $cli extract --to "$rd\out" "$rd\mid\inner.rar" 2>&1 | Out-String
            Check "${tag}: inner rar clean unsupported (no crash)" ($LASTEXITCODE -ne 0 -and $err -match "unsupported")
        }
    }

    # --- TAR / TAR.GZ reads of the same set ---
    foreach ($kind in @("tar", "tar.gz")) {
        $td = "$work\${setName}-read-$kind"
        New-Item -ItemType Directory -Force $td | Out-Null
        if ($setName -eq "carpeta") {
            if ($kind -eq "tar") { tar -cf "$td\set.tar" -C "$work\src" carpeta }
            else { tar -czf "$td\set.tar.gz" -C "$work\src" carpeta }
            $arcPath = "$td\set.$kind"
        } else {
            $names = $mp3s | ForEach-Object { $_.Name }
            if ($kind -eq "tar") { tar -cf "$td\set.tar" -C "$work\loose" @names }
            else { tar -czf "$td\set.tar.gz" -C "$work\loose" @names }
            $arcPath = "$td\set.$kind"
        }
        & $cli extract --to "$td\out" $arcPath | Out-Null
        Verify-Tree "${setName}: ${kind} read round-trip" "$td\out" $set.Files $hashMap
    }
}

""
"PIPELINE pass=$pass fail=$fail"
if ($fail -eq 0) { "PIPELINE_OK" } else { "PIPELINE_FAIL" }
exit $fail
