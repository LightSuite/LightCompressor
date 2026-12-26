# Shell-extension harness driver: builds fixtures in TEMP, compiles
# scripts\shell_harness.cpp against build\lcshellext.dll and runs it.
# The harness drives the COM cascade directly (no Explorer). Exit 0 = pass.
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $root
$work = "$env:TEMP\lc-shellharness"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$work\here", "$work\to" | Out-Null
Set-Location $work

$sb = New-Object Text.StringBuilder
for ($i = 0; $i -lt 5000; $i++) { [void]$sb.AppendLine("harness payload line $i") }
[IO.File]::WriteAllText("$work\hello.txt", $sb.ToString())
[IO.File]::WriteAllText("$work\note.txt", "note payload`r`n" * 300)

$cli = "$root\build\LightCompressor-cli.exe"
if (-not (Test-Path $cli)) { throw "build LightCompressor-cli.exe first (scripts\build.bat)" }
Copy-Item "$work\hello.txt" "$work\demo.txt"
& $cli c2lcp "$work\demo.txt" | Out-Null
Move-Item "$work\demo.lcp" "$work\demo.lcp" -Force
& $cli c2zip "$work\demo.txt" | Out-Null
Move-Item "$work\demo.zip" "$work\demo.zip" -Force
# demo archives must contain hello.txt as the entry name for the harness;
# rebuild via a staging folder named hello.txt instead:
Remove-Item "$work\demo.lcp", "$work\demo.zip" -Force -ErrorAction SilentlyContinue
& $cli c2lcp "$work\hello.txt" | Out-Null
Move-Item "$work\hello.lcp" "$work\demo.lcp"
& $cli c2zip "$work\hello.txt" | Out-Null
Move-Item "$work\hello.zip" "$work\demo.zip"
tar -cf "$work\hello.tar" -C $work hello.txt
tar -czf "$work\hello.tar.gz" -C $work hello.txt
Copy-Item "$work\demo.zip" "$work\here\demo.zip"
Copy-Item "$work\demo.lcp" "$work\to\demo.lcp"

$harness = "$root\build\lc-shell-harness.exe"
g++ -O2 -std=c++17 -o $harness "$root\scripts\shell_harness.cpp" -lole32 -luuid -lshell32
if ($LASTEXITCODE -ne 0) { throw "harness compile failed" }

# The GUI exe carries an embedded MSIX identity and refuses to launch from
# a non-packaged parent (0x80073D54); Explorer has identity, this harness
# does not. Point the DLL at a host dir whose LightCompressor.exe is the
# console CLI (identical run_cli verbs) so Invoke can launch it.
$dllhost = "$work\dllhost"
New-Item -ItemType Directory -Force $dllhost | Out-Null
Copy-Item "$root\build\lcshellext.dll" "$dllhost\lcshellext.dll" -Force
Copy-Item $cli "$dllhost\LightCompressor.exe" -Force

& $harness "$dllhost\lcshellext.dll" $work
exit $LASTEXITCODE
