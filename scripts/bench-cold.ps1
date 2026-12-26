# Cold-cache benchmark (honest numbers): purges the Windows standby list
# and flushes modified pages before EVERY timed phase, so no case reads
# its source (or archive) from page cache and no extraction hides its
# writes in dirty RAM. Case order rotates between rounds to cancel
# order/thermal bias. Report medians of the rounds.
#
# Requires elevation (for purge-standby.exe):
#   Start-Process pwsh -Verb RunAs -ArgumentList `
#     "-ExecutionPolicy Bypass -File scripts\bench-cold.ps1 -File <path>"
#
# Build the purge helper once:
#   g++ -O2 -o purge-standby.exe scripts\purge-standby.cpp -ladvapi32 -lntdll
#
#   scripts\bench-cold.ps1 [-File <path>] [-OutDir <path>] [-Rounds 2]
#                          [-PurgeExe <path>] [-Cases z13,z19,max,rar5,7z9]
param(
    [string]$File = "",
    [string]$OutDir = (Join-Path $env:TEMP "LightCompressorBenchCold"),
    [int]$Rounds = 2,
    [string]$PurgeExe = (Join-Path $env:TEMP "purge-standby.exe"),
    [string]$Cases = "z13,z19,max,rar5,7z9"
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $File) { $File = Join-Path $OutDir "corpus-250mb.bin" }
if (-not (Test-Path $File)) { throw "file not found: $File (generate it first; see bench.ps1 docs)" }
if (-not (Test-Path $PurgeExe)) { throw "purge helper missing: $PurgeExe (build scripts\purge-standby.cpp)" }

$lcCli = Join-Path $root "build\LightCompressor-cli.exe"
$sevenZip = "$env:ProgramFiles\7-Zip\7z.exe"
$winrar = "$env:ProgramFiles\WinRAR\WinRAR.exe"
$srcItem = Get-Item $File
$srcBytes = if ($srcItem.PSIsContainer) {
    (Get-ChildItem $File -Recurse -File | Measure-Object Length -Sum).Sum
} else { $srcItem.Length }
$srcMiB = $srcBytes / 1MB
$srcName = Split-Path $File -Leaf
$srcDir = Split-Path $File -Parent

New-Item -ItemType Directory -Force $OutDir | Out-Null
$csv = Join-Path $OutDir "bench-cold-$(Get-Date -Format 'yyyyMMdd-HHmmss').csv"
"timestamp,round,case,file_bytes,archive_bytes,ratio_pct,compress_s,compress_MiBps,extract_s,extract_MiBps,verified" |
    Set-Content $csv
Write-Host "COLD bench: $File ($([math]::Round($srcMiB)) MiB) rounds=$Rounds cases=$Cases"
Write-Host "cache purged before every timed phase; order rotates per round."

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

function Purge-Cache {
    & $PurgeExe | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "purge failed ($LASTEXITCODE)" }
}

$caseDefs = @{
    "def" = @{ Label = "LC-Default"; CExe = $lcCli
              CArgs = @("compress", "-P", "Default", "-o", "{A}", $srcName)
              EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "z7" = @{ Label = "LC-zstd7"; CExe = $lcCli
              CArgs = @("compress", "-P", "Default", "--level", "7", "--no-lzma", "-o", "{A}", $srcName)
              EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "z9" = @{ Label = "LC-zstd9"; CExe = $lcCli
              CArgs = @("compress", "-P", "Default", "--level", "9", "--no-lzma", "-o", "{A}", $srcName)
              EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "z13d" = @{ Label = "LC-z13-def"; CExe = $lcCli
              CArgs = @("compress", "-P", "Default", "--level", "13", "--no-lzma", "-o", "{A}", $srcName)
              EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "z19d" = @{ Label = "LC-z19-def"; CExe = $lcCli
              CArgs = @("compress", "-P", "Default", "--level", "19", "--no-lzma", "-o", "{A}", $srcName)
              EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "z13" = @{ Label = "LC-zstd13"; CExe = $lcCli
               CArgs = @("compress", "-P", "Maximum", "--level", "13", "--no-lzma", "-o", "{A}", $srcName)
               EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "z19" = @{ Label = "LC-zstd19"; CExe = $lcCli
               CArgs = @("compress", "-P", "Maximum", "--level", "19", "--no-lzma", "-o", "{A}", $srcName)
               EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "max" = @{ Label = "LC-Maximum"; CExe = $lcCli
               CArgs = @("compress", "-P", "Maximum", "-o", "{A}", $srcName)
               EExe = $lcCli; EArgs = @("extract", "-o", "{D}", "{A}") }
    "rar5" = @{ Label = "WinRAR-m5"; CExe = $winrar
                CArgs = @("a", "-m5", "-inul", "{A}", $srcName)
                EExe = $winrar; EArgs = @("x", "-inul", "-o+", "{A}", "{D}") }
    "7z9" = @{ Label = "7z-mx9"; CExe = $sevenZip
               CArgs = @("a", "-mx=9", "{A}", $srcName)
               EExe = $sevenZip; EArgs = @("x", "-y", "-o{D}", "{A}") }
}

function Expand-Args([string[]]$ArgList, [string]$Archive, [string]$Dest) {
    return @($ArgList | ForEach-Object { $_ -replace '\{A\}', $Archive -replace '\{D\}', $Dest })
}

$order = $Cases -split ","
$allResults = @()
for ($r = 1; $r -le $Rounds; $r++) {
    $seq = $order
    if ($r % 2 -eq 0) {
        $seq = @($order)
        [array]::Reverse($seq)
    }
    foreach ($key in $seq) {
        $def = $caseDefs[$key]
        if (-not $def) { throw "unknown case: $key" }
        $ext = switch ($key) { "rar5" { "rar" } "7z9" { "7z" } default { "lcp" } }
        $archive = Join-Path $OutDir "cold-$key.$ext"
        $work = Join-Path $OutDir "work-$key"
        $dest = Join-Path $work "extracted"
        Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
        Remove-Item -Force $archive -ErrorAction SilentlyContinue
        New-Item -ItemType Directory -Force $dest | Out-Null

        Purge-Cache
        $cs = Invoke-Timed $def.CExe (Expand-Args $def.CArgs $archive $dest) -WorkingDirectory $srcDir
        $bytes = (Get-Item $archive).Length
        Purge-Cache
        $es = Invoke-Timed $def.EExe (Expand-Args $def.EArgs $archive $dest)
        $extracted = (Get-ChildItem $dest -Recurse -File -ErrorAction SilentlyContinue |
            Measure-Object Length -Sum).Sum
        if ($null -eq $extracted) { $extracted = 0 }
        $verified = ($extracted -eq $srcBytes)
        $ratio = [math]::Round(100.0 * $bytes / $srcBytes, 3)
        $cRate = [math]::Round($srcMiB / $cs, 1)
        $eRate = [math]::Round($srcMiB / $es, 1)
        $line = "r{0} {1,-12} archive={2,11} ratio={3,7}% compress={4,6}s ({5,6} MiB/s) extract={6,6}s ({7,6} MiB/s) verified={8}" -f `
            $r, $def.Label, $bytes, $ratio, [math]::Round($cs, 2), $cRate, [math]::Round($es, 2), $eRate, $verified
        Write-Host $line
        $ts = Get-Date -Format "yyyy-MM-ddTHH:mm:ss"
        "$ts,$r,$($def.Label),$srcBytes,$bytes,$ratio,$([math]::Round($cs,3)),$cRate,$([math]::Round($es,3)),$eRate,$verified" |
            Out-File $csv -Append -Encoding ascii
        $allResults += [pscustomobject]@{ Case = $def.Label; Ratio = $ratio; CRate = $cRate; ERate = $eRate }
        Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
        Remove-Item -Force $archive -ErrorAction SilentlyContinue
    }
}

Write-Host ""
Write-Host "=== MEDIANS (cold cache, $Rounds rounds) ==="
$allResults | Group-Object Case | ForEach-Object {
    $g = $_.Group
    $med = {
        param($vals)
        $s = @($vals | Sort-Object)
        if ($s.Count % 2 -eq 1) { $s[[int]($s.Count / 2)] }
        else { [math]::Round(($s[$s.Count/2 - 1] + $s[$s.Count/2]) / 2, 2) }
    }
    "{0,-12} ratio={1}% compress={2} MiB/s extract={3} MiB/s" -f `
        $_.Name, (& $med @($g.Ratio)), (& $med @($g.CRate)), (& $med @($g.ERate))
}
Write-Host "csv: $csv"
Write-Host "BENCH_COLD_OK"
