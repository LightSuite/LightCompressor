# LightCompressor benchmark platform: compress ONE reference file with
# LightCompressor / 7-Zip / WinRAR, then extract it back, reporting archive
# size, ratio, compress s + MB/s and extract s + MB/s per case. Extraction
# is verified by exact size match (all three tools also validate CRC/hash
# during extraction). Results stream line-by-line and append to a CSV.
#
#   scripts\bench.ps1 [-File <path>] [-Matrix Quick|Full] [-OutDir <path>]
#                     [-KeepExtracted] [-Only <name1,name2>]
#
# Quick = LC Fast/Default, 7z -mx=5, WinRAR -m3  (pipeline smoke, minutes)
# Full  = + LC Store/Maximum/Ultra, 7z -mx=0/-mx=9, WinRAR -m0/-m5
param(
    [string]$File = "",
    [ValidateSet("Quick", "Full")]
    [string]$Matrix = "Quick",
    [string]$OutDir = (Join-Path $env:TEMP "LightCompressorBench"),
    [string]$Only = "",
    [switch]$KeepExtracted
)

if (-not $File) {
    $cand = Get-ChildItem (Join-Path $env:USERPROFILE "Downloads") -File -ErrorAction SilentlyContinue |
        Sort-Object Length -Descending | Select-Object -First 1
    if (-not $cand) { throw "pass -File <path>: no default corpus file exists on this machine" }
    $File = $cand.FullName
}

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

$lcCli = Join-Path $root "build\LightCompressor-cli.exe"
$sevenZip = "$env:ProgramFiles\7-Zip\7z.exe"
$winrar = "$env:ProgramFiles\WinRAR\WinRAR.exe"
foreach ($t in @(@($lcCli, "LightCompressor-cli (run scripts\build.bat)"),
                 @($sevenZip, "7-Zip"), @($winrar, "WinRAR"))) {
    if (-not (Test-Path $t[0])) { throw "missing tool: $($t[1]) at $($t[0])" }
}
if (-not (Test-Path $File)) { throw "reference file not found: $File" }
$srcItem = Get-Item $File
$srcBytes = if ($srcItem.PSIsContainer) {
    (Get-ChildItem $File -Recurse -File | Measure-Object Length -Sum).Sum
} else { $srcItem.Length }
$srcName = Split-Path $File -Leaf
$srcMiB = $srcBytes / 1MB

New-Item -ItemType Directory -Force $OutDir | Out-Null
$csv = Join-Path $OutDir "bench-$(Get-Date -Format 'yyyyMMdd-HHmmss').csv"
"timestamp,tool,case,file,file_bytes,archive_bytes,ratio_pct,compress_s,compress_MiBps,extract_s,extract_MiBps,extract_verified" |
    Set-Content $csv
Write-Host "bench file: $File ($([math]::Round($srcMiB)) MiB) matrix=$Matrix out=$OutDir"
Write-Host "note: sequential runs, default thread counts; first case may read the source cold."

function Invoke-Timed {
    param([string]$Exe, [string[]]$Arguments, [string]$WorkingDirectory = "")
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $spArgs = @{ ArgumentList = $Arguments; Wait = $true; PassThru = $true; NoNewWindow = $true }
    if ($WorkingDirectory) { $spArgs.WorkingDirectory = $WorkingDirectory }
    $p = Start-Process $Exe @spArgs
    $sw.Stop()
    if ($p.ExitCode -ne 0) { throw "exit $($p.ExitCode): $Exe $Arguments" }
    return $sw.Elapsed.TotalSeconds
}

# Generic runner taking exe+arg arrays directly (avoids scriptblock quoting).
function Run-Case2 {
    param([string]$Tool, [string]$Case,
          [string]$CExe, [string[]]$CArgs,
          [string]$EExe, [string[]]$EArgs,
          [string]$Archive)
    $work = Join-Path $OutDir "work-$Case"
    $dest = Join-Path $work "extracted"
    Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
    Remove-Item -Force $Archive -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $dest | Out-Null
    Write-Host "[$Case] compress..."
    $cs = Invoke-Timed $CExe $CArgs -WorkingDirectory (Split-Path $File -Parent)
    $bytes = (Get-Item $Archive).Length
    Write-Host "[$Case] extracting..."
    $es = Invoke-Timed $EExe $EArgs
    # WinRAR can return before the last bytes flush; poll briefly so the
    # verification below measures the real tree, not a mid-write snapshot.
    $extractedBytes = 0
    for ($i = 0; $i -lt 30; $i++) {
        $extractedBytes = (Get-ChildItem $dest -Recurse -File -ErrorAction SilentlyContinue |
            Measure-Object Length -Sum).Sum
        if ($extractedBytes -eq $srcBytes) { break }
        Start-Sleep -Seconds 1
    }
    if ($null -eq $extractedBytes) { $extractedBytes = 0 }
    $verified = ($extractedBytes -eq $srcBytes)
    $ratio = [math]::Round(100.0 * $bytes / $srcBytes, 3)
    $cRate = [math]::Round($srcMiB / $cs, 1)
    $eRate = [math]::Round($srcMiB / $es, 1)
    $line = "{0} {1,-14} archive={2,12} ratio={3,7}% compress={4,7}s ({5} MiB/s) extract={6,7}s ({7} MiB/s) verified={8}" -f `
        $Case, $Tool, $bytes, $ratio, [math]::Round($cs, 2), $cRate, [math]::Round($es, 2), $eRate, $verified
    Write-Host $line
    $ts = Get-Date -Format "yyyy-MM-ddTHH:mm:ss"
    "$ts,$Tool,$Case,$srcName,$srcBytes,$bytes,$ratio,$([math]::Round($cs,3)),$cRate,$([math]::Round($es,3)),$eRate,$verified" |
        Out-File $csv -Append -Encoding ascii
    if (-not $KeepExtracted) { Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue }
    return $line
}

$cases = @()
$lc = $lcCli
$sz = $sevenZip
$wr = $winrar
$base = [IO.Path]::GetFileNameWithoutExtension($srcName)

function Add-LC([string]$Name, [string]$Profile) {
    $a = Join-Path $OutDir "lc-$Name.lcp"
    $d = Join-Path $OutDir "work-lc-$Name\extracted"
    $script:cases += @{ Name = "LC-$Name"; Tool = "LightCompressor";
        CExe = $lc; CArgs = @("compress", "-P", $Profile, "-o", $a, $srcName);
        EExe = $lc; EArgs = @("extract", "-o", $d, $a); Archive = $a }
}
function Add-7z([string]$Name, [string]$Mx) {
    $a = Join-Path $OutDir "7z-$Name.7z"
    $d = Join-Path $OutDir "work-7z-$Name\extracted"
    $script:cases += @{ Name = "7z-$Name"; Tool = "7-Zip";
        CExe = $sz; CArgs = @("a", "-mx=$Mx", $a, $srcName);
        EExe = $sz; EArgs = @("x", "-y", "-o$d", $a); Archive = $a }
}
function Add-WinRAR([string]$Name, [string]$M) {
    $a = Join-Path $OutDir "rar-$Name.rar"
    $d = Join-Path $OutDir "work-WinRAR-$Name\extracted"
    $script:cases += @{ Name = "WinRAR-$Name"; Tool = "WinRAR";
        CExe = $wr; CArgs = @("a", "-m$M", "-inul", $a, $srcName);
        EExe = $wr; EArgs = @("x", "-inul", "-o+", $a, $d); Archive = $a }
}

Add-LC "Fast" "Fast"
Add-LC "Default" "Default"
Add-7z "mx5" "5"
Add-WinRAR "m3" "3"
if ($Matrix -eq "Full") {
    Add-LC "Store" "Store"
    Add-LC "Maximum" "Maximum"
    Add-LC "Ultra" "Ultra"
    Add-7z "mx0" "0"
    Add-7z "mx9" "9"
    Add-WinRAR "m0" "0"
    Add-WinRAR "m5" "5"
}
if ($Only) {
    $keep = $Only -split ","
    $cases = @($cases | Where-Object { $keep -contains $_.Name })
}

$results = @()
foreach ($c in $cases) {
    $results += Run-Case2 -Tool $c.Tool -Case $c.Name -CExe $c.CExe -CArgs $c.CArgs `
        -EExe $c.EExe -EArgs $c.EArgs -Archive $c.Archive
}
Write-Host ""
Write-Host "=== SUMMARY ($Matrix) $srcName $([math]::Round($srcMiB)) MiB ==="
$results | ForEach-Object { Write-Host $_ }
Write-Host "csv: $csv"
Write-Host "BENCH_OK"
