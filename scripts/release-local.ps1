# LightCompressor local release: full build + tests, then package the
# portable zip and the self-contained setup into dist\ with SHA-256
# sidecars. Local only: no GitHub, no tag, no upload, no install.
#   scripts\release-local.ps1 [-BackupDir <dir>]
param([string]$BackupDir = "")

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $root

$version = $null
foreach ($line in Get-Content "src\app_version.h") {
    if ($line -match 'LIGHTCOMPRESSOR_VERSION_ANSI\s+"([^"]+)"') { $version = $Matches[1] }
}
if (-not $version) { throw "version not found in src\app_version.h" }
Write-Host "LightCompressor v$version local release"

cmd /c scripts\build.bat
if ($LASTEXITCODE -ne 0) { throw "build failed" }

$dist = Join-Path $root "dist"
New-Item -ItemType Directory -Force $dist | Out-Null
$stage = Join-Path $dist "_stage"
Remove-Item -Recurse -Force $stage -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $stage | Out-Null
foreach ($f in @("build\LightCompressor.exe", "build\LightCompressor-cli.exe",
                "README.md", "LICENSE")) {
    Copy-Item $f $stage
}
$zipName = "LightCompressor-v$version-win64.zip"
$zipPath = Join-Path $dist $zipName
Remove-Item -Force $zipPath -ErrorAction SilentlyContinue
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zipPath
Remove-Item -Recurse -Force $stage

$setupName = "LightCompressor-v$version-Setup-win64.exe"
Copy-Item "build\LightCompressorSetup.exe" (Join-Path $dist $setupName) -Force

foreach ($name in @($zipName, $setupName)) {
    $hash = (Get-FileHash (Join-Path $dist $name) -Algorithm SHA256).Hash.ToLower()
    "$hash  $name" | Set-Content (Join-Path $dist "$name.sha256") -Encoding ascii
    Write-Host "$name  sha256=$hash"
}

if ($BackupDir) {
    New-Item -ItemType Directory -Force $BackupDir | Out-Null
    foreach ($name in @($zipName, "$zipName.sha256", $setupName, "$setupName.sha256")) {
        Copy-Item (Join-Path $dist $name) (Join-Path $BackupDir $name) -Force
    }
    Write-Host "backup copy synced to $BackupDir"
}
Write-Host "RELEASE_LOCAL_OK dist contains:"
Get-ChildItem $dist | Select-Object Name, Length
