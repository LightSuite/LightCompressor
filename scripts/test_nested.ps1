# Nested-archive test: archives inside archives (zip/lcp/tar.gz in
# zip/lcp) must round-trip; a RAR inside a ZIP must extract as a file from
# the outer archive and then fail cleanly (unsupported format) on its own.
# Uses build\LightCompressor-cli.exe (same run_cli the GUI/shell verbs use).
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$env:TEMP\lc-nestedtest"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$work\stage" | Out-Null
$fail = 0
function Check($label, $ok) { "$($(if ($ok) { 'PASS' } else { 'FAIL' })) $label"; if (-not $ok) { $script:fail++ } }
function HashOf($p) { if (Test-Path $p) { (Get-FileHash $p).Hash } else { "" } }

$sb = New-Object Text.StringBuilder
for ($i = 0; $i -lt 4000; $i++) { [void]$sb.AppendLine("nested payload line $i") }
[IO.File]::WriteAllText("$work\stage\hello.txt", $sb.ToString())
$hHello = HashOf "$work\stage\hello.txt"

# Inner fixtures, built ONCE in stage (each contains hello.txt)
& $cli c2zip "$work\stage\hello.txt" | Out-Null
Move-Item "$work\stage\hello.zip" "$work\stage\inner.zip"
& $cli c2lcp "$work\stage\hello.txt" | Out-Null
Move-Item "$work\stage\hello.lcp" "$work\stage\inner.lcp"
tar -czf "$work\stage\inner.tar.gz" -C "$work\stage" hello.txt

function Case($name, $inner, $outerExt) {
    $d = "$work\$name"
    New-Item -ItemType Directory -Force "$d\in" | Out-Null
    Copy-Item "$work\stage\$inner" "$d\in\$inner"
    $outer = "$d\in\outer$outerExt"
    & $cli compress -o $outer "$d\in\$inner" | Out-Null
    & $cli extract --to "$d\mid" $outer | Out-Null
    Check "${name}: outer extracted $inner intact" ((HashOf "$d\mid\$inner") -eq (HashOf "$work\stage\$inner"))
    & $cli extract --to "$d\out" "$d\mid\$inner" | Out-Null
    Check "${name}: inner extracted, hash matches" ((HashOf "$d\out\hello.txt") -eq $hHello)
}

Case "zip-in-lcp"   "inner.zip"    ".lcp"
Case "lcp-in-zip"   "inner.lcp"    ".zip"
Case "zip-in-zip"   "inner.zip"    ".zip"
Case "targz-in-zip" "inner.tar.gz" ".zip"
Case "lcp-in-lcp"   "inner.lcp"    ".lcp"

# Case 6: shell verb c2zip ON a .zip file must create a NEW zip, not
# overwrite/corrupt the source (regression: "Compress to inner.zip")
$d = "$work\zip-on-zip"
New-Item -ItemType Directory -Force $d | Out-Null
Copy-Item "$work\stage\inner.zip" "$d\inner.zip"
$hBefore = HashOf "$d\inner.zip"
& $cli c2zip "$d\inner.zip" | Out-Null
Check "zip-on-zip verb: source zip unchanged" ((HashOf "$d\inner.zip") -eq $hBefore)
Check "zip-on-zip verb: new 'inner (1).zip' created" (Test-Path "$d\inner (1).zip")
if (Test-Path "$d\inner (1).zip") {
    & $cli extract --to "$d\mid" "$d\inner (1).zip" | Out-Null
    Check "zip-on-zip verb: new zip contains intact inner.zip" ((HashOf "$d\mid\inner.zip") -eq $hBefore)
    & $cli extract --to "$d\out" "$d\mid\inner.zip" | Out-Null
    Check "zip-on-zip verb: deepest hello.txt hash matches" ((HashOf "$d\out\hello.txt") -eq $hHello)
}
# Core guard: explicit -o naming an input must fail cleanly, source intact
$err = & $cli compress -o "$d\inner.zip" "$d\inner.zip" 2>&1 | Out-String
Check "core guard: -o == input fails cleanly" ($LASTEXITCODE -ne 0 -and $err -match "overwrite")
Check "core guard: source still intact after refused compress" ((HashOf "$d\inner.zip") -eq $hBefore)

# RAR inside ZIP (needs WinRAR's rar.exe to build the fixture)
$rar = "$env:ProgramFiles\WinRAR\Rar.exe"
if (Test-Path $rar) {
    & $rar a -ep1 -inul "$work\stage\inner.rar" "$work\stage\hello.txt" | Out-Null
    $d = "$work\rar-in-zip"
    New-Item -ItemType Directory -Force "$d\in" | Out-Null
    Copy-Item "$work\stage\inner.rar" "$d\in\inner.rar"
    & $cli compress -o "$d\in\outer.zip" "$d\in\inner.rar" | Out-Null
    & $cli extract --to "$d\mid" "$d\in\outer.zip" | Out-Null
    Check "rar-in-zip: outer extracted inner.rar intact" ((HashOf "$d\mid\inner.rar") -eq (HashOf "$work\stage\inner.rar"))
    $err = & $cli extract --to "$d\out" "$d\mid\inner.rar" 2>&1 | Out-String
    $code = $LASTEXITCODE
    Check "rar-in-zip: inner rar fails cleanly (unsupported, no crash)" ($code -ne 0 -and $err -match "unsupported")
    "rar error text: $($err.Trim().Split([Environment]::NewLine)[0])"
} else {
    "SKIP rar-in-zip: WinRAR rar.exe not found"
}

if ($fail -eq 0) { "NESTEDTEST_OK" } else { "NESTEDTEST_FAIL $fail" }
exit $fail
