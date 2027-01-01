# Installs and uninstalls the built setup into a temporary folder (sandbox
# mode, --no-system: no registry writes, no sparse-package registration, no
# elevation) and checks payload hashes, manifest deployment, shortcuts and
# cleanup. Parent session runs this; Safe testing does not.
$ErrorActionPreference = "Stop"

$Root = Split-Path $PSScriptRoot -Parent
$Setup = Join-Path $Root "build\LightCompressorSetup.exe"
$BuiltExe = Join-Path $Root "build\LightCompressor.exe"
$BuiltDll = Join-Path $Root "build\lcshellext.dll"
if (-not (Test-Path $Setup)) { throw "Missing $Setup; run scripts\build.bat first" }
if (-not (Test-Path $BuiltExe)) { throw "Missing $BuiltExe; run scripts\build.bat first" }
if (-not (Test-Path $BuiltDll)) { throw "Missing $BuiltDll; run scripts\build.bat first" }

$VersionHeader = Get-Content (Join-Path $Root "src\app_version.h") -Raw
if ($VersionHeader -notmatch 'LIGHTCOMPRESSOR_VERSION_ANSI\s+"([^"]+)"') {
    throw "Could not read LIGHTCOMPRESSOR_VERSION_ANSI from app_version.h"
}
$Version = $Matches[1]

$Tmp = Join-Path ([IO.Path]::GetTempPath()) ("LightCompressor-install-test-" + [guid]::NewGuid().ToString("N"))
$DataDir = Join-Path $env:APPDATA "LightCompressor"
$Sentinel = Join-Path $DataDir "installer-test-sentinel.tmp"
$DesktopLink = Join-Path ([Environment]::GetFolderPath("Desktop")) "LightCompressor.lnk"
$StartGroup = Join-Path ([Environment]::GetFolderPath("Programs")) "LightCompressor"
$StartLink = Join-Path $StartGroup "LightCompressor.lnk"
$HklmUninstallKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\LightCompressor"
$TempUninstaller = Join-Path ([IO.Path]::GetTempPath()) "LightCompressorUninstall.exe"
$BackupDir = Join-Path ([IO.Path]::GetTempPath()) ("LightCompressor-link-backup-" + [guid]::NewGuid().ToString("N"))
$InstallArgs = "--dir `"$Tmp`""

$failed = 0
function Check([bool]$ok, [string]$name) {
    if (-not $ok) { $script:failed++ }
    Write-Output ("{0} {1}" -f $(if ($ok) { "PASS" } else { "FAIL" }), $name)
}
function Invoke-Setup([string]$Arguments) {
    $p = Start-Process -FilePath $Setup -ArgumentList $Arguments -Wait -PassThru
    return $p.ExitCode
}
function Wait-Until([scriptblock]$Condition, [int]$TimeoutMs = 15000) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $TimeoutMs) {
        if (& $Condition) { return $true }
        Start-Sleep -Milliseconds 100
    }
    return [bool](& $Condition)
}
function Get-Sha256([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLower()
}

$createdDataDir = $false
$hadDesktopLink = Test-Path $DesktopLink
$hadStartGroup = Test-Path $StartGroup
New-Item -ItemType Directory -Force -Path $BackupDir | Out-Null
try {
    if ($hadDesktopLink) { Copy-Item -LiteralPath $DesktopLink (Join-Path $BackupDir "desktop.lnk") -Force }
    if ($hadStartGroup) { Copy-Item -LiteralPath $StartGroup (Join-Path $BackupDir "startgroup") -Recurse -Force }
    if (-not (Test-Path $DataDir)) {
        New-Item -ItemType Directory -Force -Path $DataDir | Out-Null
        $createdDataDir = $true
    }
    Set-Content -Path $Sentinel -Value "sentinel" -Encoding ASCII
    $hadHklmUninstall = Test-Path $HklmUninstallKey
    $hklmLocationBefore = $null
    if ($hadHklmUninstall) {
        $hklmLocationBefore = (Get-ItemProperty -Path $HklmUninstallKey -ErrorAction SilentlyContinue).InstallLocation
    }

    # --- Sandboxed unattended install / uninstall (--no-system) --------------
    $rc = Invoke-Setup "--unattended $InstallArgs --no-system"
    Check ($rc -eq 0) "unattended install exits 0"
    $installedExe = Join-Path $Tmp "LightCompressor.exe"
    $installedDll = Join-Path $Tmp "lcshellext.dll"
    Check (Test-Path $installedExe) "LightCompressor.exe is installed"
    Check ((Test-Path $installedExe) -and ((Get-Sha256 $installedExe) -eq (Get-Sha256 $BuiltExe))) "installed payload matches build\LightCompressor.exe"
    Check (Test-Path $installedDll) "lcshellext.dll is installed"
    Check ((Test-Path $installedDll) -and ((Get-Sha256 $installedDll) -eq (Get-Sha256 $BuiltDll))) "installed shell DLL matches build\lcshellext.dll"
    Check (Test-Path (Join-Path $Tmp "Uninstall.exe")) "Uninstall.exe is installed"
    Check (Test-Path (Join-Path $Tmp "AppxManifest.xml")) "sparse package manifest is deployed"
    Check (Test-Path (Join-Path $Tmp "Assets\StoreLogo.png")) "sparse package assets are deployed"
    Check (Test-Path (Join-Path $Tmp "Assets\Square44x44Logo.targetsize-24_altform-unplated.png")) "unplated taskbar icon asset is deployed"
    Check (Test-Path (Join-Path $Tmp "LightCompressor.identity.msix")) "sparse identity msix is deployed"
    Write-Output "SKIP HKLM Uninstall/CLSID/associations/sparse registration (sandbox test uses --no-system)"
    $hklmUnchanged = (Test-Path $HklmUninstallKey) -eq $hadHklmUninstall
    if ($hklmUnchanged -and $hadHklmUninstall) {
        $hklmUnchanged = (Get-ItemProperty -Path $HklmUninstallKey -ErrorAction SilentlyContinue).InstallLocation -eq $hklmLocationBefore
    }
    Check $hklmUnchanged "sandbox install leaves any existing HKLM Uninstall entry untouched"
    Check (Test-Path $DesktopLink) "Desktop shortcut exists"
    Check (Test-Path $StartLink) "Start menu program group shortcut exists"
    Check (Test-Path $Sentinel) "sentinel survives install"

    # --- Flag pass: --no-shell skips package files; option flags accepted ----
    $Tmp2 = Join-Path ([IO.Path]::GetTempPath()) ("LightCompressor-flag-test-" + [guid]::NewGuid().ToString("N"))
    $rc = Invoke-Setup "--unattended --dir `"$Tmp2`" --no-system --no-shell --no-associations --no-desktop --no-startmenu --no-launch"
    Check ($rc -eq 0) "unattended install with option flags exits 0"
    Check (Test-Path (Join-Path $Tmp2 "LightCompressor.exe")) "flag install deploys the exe"
    Check (-not (Test-Path (Join-Path $Tmp2 "AppxManifest.xml"))) "--no-shell skips shell package files"
    $rc = Invoke-Setup "--uninstall --unattended --dir `"$Tmp2`" --no-system"
    Check ($rc -eq 0) "flag install uninstalls cleanly"
    Check (Wait-Until { -not (Test-Path $Tmp2) } 5000) "flag install folder is gone"
    if (Test-Path $Tmp2) { Remove-Item -LiteralPath $Tmp2 -Recurse -Force -ErrorAction SilentlyContinue }

    $rc = Invoke-Setup "--uninstall --unattended $InstallArgs --no-system"
    Check ($rc -eq 0) "unattended uninstall exits 0"
    Check (Wait-Until { -not (Test-Path $Tmp) }) "install folder is gone"
    Check (-not (Test-Path $DesktopLink)) "Desktop shortcut is gone"
    Check (-not (Test-Path $StartLink)) "Start menu shortcut is gone"
    Check (Test-Path $Sentinel) "sentinel survives uninstall without --remove-data"
    Check (Wait-Until { -not (Test-Path $TempUninstaller) } 6000) "temp uninstaller self-deleted"
    Check ($Version -match '^\d+\.\d+\.\d+$') "version read from app_version.h ($Version)"
} finally {
    if (Test-Path (Join-Path $Tmp "LightCompressor.exe")) {
        try { Invoke-Setup "--uninstall --unattended $InstallArgs --no-system" | Out-Null } catch {}
        Wait-Until { -not (Test-Path $Tmp) } 5000 | Out-Null
    }
    if (Test-Path $Tmp) { Remove-Item -LiteralPath $Tmp -Recurse -Force -ErrorAction SilentlyContinue }
    if ($Tmp2 -and (Test-Path $Tmp2)) { Remove-Item -LiteralPath $Tmp2 -Recurse -Force -ErrorAction SilentlyContinue }
    if ($hadDesktopLink) {
        Copy-Item -LiteralPath (Join-Path $BackupDir "desktop.lnk") $DesktopLink -Force -ErrorAction SilentlyContinue
    } elseif (Test-Path $DesktopLink) {
        Remove-Item -LiteralPath $DesktopLink -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $StartGroup) { Remove-Item -LiteralPath $StartGroup -Recurse -Force -ErrorAction SilentlyContinue }
    if ($hadStartGroup) {
        Copy-Item -LiteralPath (Join-Path $BackupDir "startgroup") $StartGroup -Recurse -Force -ErrorAction SilentlyContinue
    }
    Remove-Item -LiteralPath $BackupDir -Recurse -Force -ErrorAction SilentlyContinue
    if (Test-Path $Sentinel) { Remove-Item -LiteralPath $Sentinel -Force -ErrorAction SilentlyContinue }
    if ($createdDataDir -and (Test-Path $DataDir) -and -not (Get-ChildItem -LiteralPath $DataDir -Force)) {
        Remove-Item -LiteralPath $DataDir -Force -ErrorAction SilentlyContinue
    }
}
if ($failed) { exit 1 }
Write-Output "TEST_INSTALLER_OK"
