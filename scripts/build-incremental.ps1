param(
    [string]$Mode = 'full'
)

# Incremental orchestration for LightCompressor (invoked by scripts\build.bat).
# Objects are still compiled by scripts\build-objects.ps1 (cached/parallel);
# here every link, resource, copy, shell DLL, identity package and setup exe
# is rebuilt only when one of its inputs changed. Tests still run every time.
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root
$Build = Join-Path $Root 'build'
New-Item -ItemType Directory -Force -Path (Join-Path $Build 'obj\app') | Out-Null
$skipTests = ($Mode -eq 'skip-tests')
$force = ($Mode -eq 'clean-objects')

function Newer-Any([string]$exe, [string[]]$inputs) {
    if (-not (Test-Path $exe)) { return $true }
    $t = (Get-Item $exe).LastWriteTime
    foreach ($i in $inputs) {
        if ((Test-Path $i) -and ((Get-Item $i).LastWriteTime -gt $t)) { return $true }
    }
    return $false
}

function Res-IfNeeded([string]$out, [string[]]$inputs, [string]$rc, [string]$cwd) {
    if (-not (Newer-Any $out $inputs)) { return }
    Write-Host "  RC $rc"
    Push-Location $cwd
    try {
        & windres -I (Join-Path $Root 'src') $rc -O coff -o $out
        if ($LASTEXITCODE -ne 0) { throw "windres $rc failed" }
    } finally { Pop-Location }
}

function Run-Gpp([string[]]$argList) {
    & g++ @argList
    if ($LASTEXITCODE -ne 0) { throw 'g++ failed' }
}

# ---- 1. Objects (cached, parallel; build-objects.ps1 owns source lists) ----
$objArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $Root 'scripts\build-objects.ps1'))
if ($force) { $objArgs += '-Force' }
& pwsh @objArgs
if ($LASTEXITCODE -ne 0) { throw 'build-objects failed' }

$cxxflags = @('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
    '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
    '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
    '-Ithird_party\xxhash','-Wl,--no-insert-timestamp')
$appLibs = @('-lgdiplus','-ldwrite','-lgdi32','-luser32','-lshell32','-ladvapi32','-lbcrypt',
    '-lpowrprof','-lole32','-loleaut32','-luuid','-lcomdlg32','-lcomctl32','-ldwmapi',
    '-lwindowscodecs')
$linkStatic = @('-std=c++17','-O2','-municode','-mwindows','-static')

$vendor = @()
foreach ($pat in 'zs_*.o','lz_*.o','zl_*.o','bz_*.o','l4_*.o','br_*.o','dl_*.o','fl_*.o','ur_*.o','xxh.o') {
    $vendor += @(Get-ChildItem (Join-Path $Build 'obj') -Filter $pat -File | ForEach-Object { $_.FullName })
}
function App-Obj([string]$name) { return Join-Path $Build ("obj\app\" + $name) }
$coreObjs = @((App-Obj 'src_core_container.o'), (App-Obj 'src_core_cli.o'), (App-Obj 'src_core_ui_scale.o'))
$formatsObjs = @((App-Obj 'src_formats_formats.o'), (App-Obj 'src_formats_rar_reader.o'))
$allObjStamp = @($vendor) + @(Get-ChildItem (Join-Path $Build 'obj\app') -Filter *.o -File | ForEach-Object { $_.FullName })

# ---- 2. Resources ----
$res = Join-Path $Build 'LightCompressor.res'
Res-IfNeeded $res @('resources\LightCompressor.rc', 'resources\lightcompressor.ico', 'src\app_version.h', 'resources\app.manifest') 'LightCompressor.rc' (Join-Path $Root 'resources')
$cliRes = Join-Path $Build 'cli.res'
Res-IfNeeded $cliRes @('resources\cli.rc', 'src\app_version.h', 'resources\cli.manifest') 'cli.rc' (Join-Path $Root 'resources')

# ---- 3. App exe ----
$appExe = Join-Path $Build 'LightCompressor.exe'
$appObjs = @((App-Obj 'src_main.o')) + $coreObjs + $formatsObjs + @(
    (App-Obj 'src_ui_theme.o'), (App-Obj 'src_ui_text.o'), (App-Obj 'src_ui_gfx.o'),
    (App-Obj 'src_ui_main_window.o'), (App-Obj 'src_ui_options_window.o'),
    (App-Obj 'src_platform_shell_settings.o'), (App-Obj 'src_platform_assoc_registry.o')) + $vendor
if (Newer-Any $appExe ($appObjs + @($res))) {
    Write-Host '  LINK build\LightCompressor.exe'
    Run-Gpp (@('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
        '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
        '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
        '-Ithird_party\xxhash','-Wl,--no-insert-timestamp') + @('-municode','-mwindows','-static',
        '-specs=src\setup\no-default-manifest.specs','-o',$appExe) + $appObjs + @($res) + $appLibs)
} else { Write-Host 'app up to date' }

try { Copy-Item -LiteralPath $appExe -Destination (Join-Path $Build 'LightCompressor-DEV.exe') -Force -ErrorAction Stop }
catch { Write-Host 'WARN: could not refresh build\LightCompressor-DEV.exe (locked by a running DEV instance?)' }

$cliExe = Join-Path $Build 'LightCompressor-cli.exe'
$cliObjs = @((App-Obj 'src_cli_main.o')) + $coreObjs + $formatsObjs + $vendor
if (Newer-Any $cliExe ($cliObjs + @($cliRes))) {
    Write-Host '  LINK build\LightCompressor-cli.exe'
    Run-Gpp (@('-std=c++17','-O2','-municode','-static','-o',$cliExe) + $cliObjs + @($cliRes,'-ladvapi32','-lbcrypt','-lpowrprof'))
}

# ---- 4. Tests + selftest + render ----
$testExe = Join-Path $Build 'LightCompressor-tests.exe'
if (-not $skipTests) {
    $testObjs = @((App-Obj 'src_tests_test_main.o')) + $coreObjs + $formatsObjs + @((App-Obj 'src_platform_assoc_registry.o')) + $vendor
    if (Newer-Any $testExe $testObjs) {
        Write-Host '  LINK build\LightCompressor-tests.exe'
        Run-Gpp (@('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
            '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
            '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
            '-Ithird_party\xxhash','-Wl,--no-insert-timestamp') + @('-static','-o',$testExe) + $testObjs + @(
            '-ladvapi32','-lbcrypt','-lpowrprof','-lshell32'))
    }
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw 'tests failed' }

    $selfExe = Join-Path $Build 'LightCompressor-selftest.exe'
    $selfObjs = @((App-Obj 'src_core_selftest_main_st.o'), (App-Obj 'src_core_container.o'), (App-Obj 'src_core_cli.o')) + $formatsObjs + $vendor
    if (Newer-Any $selfExe $selfObjs) {
        Write-Host '  LINK build\LightCompressor-selftest.exe'
        Run-Gpp (@('-std=c++17','-O2','-municode','-static','-o',$selfExe) + $selfObjs + @('-ladvapi32','-lbcrypt','-lpowrprof'))
    }
    & $selfExe
    if ($LASTEXITCODE -ne 0) { throw 'selftest failed' }

    # Render harness: unity-includes the UI TUs, so it has its own object.
    $renderObj = App-Obj 'src_tests_render_windows.o'
    if (Newer-Any $renderObj @('src\tests\render_windows.cpp', 'src\ui\main_window.cpp', 'src\ui\options_window.cpp',
                              'src\ui\main_window.h', 'src\ui\progress_dialog.h', 'src\ui\options_window.h')) {
        Write-Host '  CXX src\tests\render_windows.cpp'
        & g++ @('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
            '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
            '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
            '-Ithird_party\xxhash') @('-c','src\tests\render_windows.cpp','-o',$renderObj)
        if ($LASTEXITCODE -ne 0) { throw 'render compile failed' }
    }
    $renderExe = Join-Path $Build 'LightCompressor-render.exe'
    $renderInputs = @($renderObj) + $coreObjs + $formatsObjs + @(
        (App-Obj 'src_ui_theme.o'), (App-Obj 'src_ui_text.o'), (App-Obj 'src_ui_gfx.o'),
        (App-Obj 'src_platform_shell_settings.o'), (App-Obj 'src_platform_assoc_registry.o')) + $vendor
    if (Newer-Any $renderExe $renderInputs) {
        Write-Host '  LINK build\LightCompressor-render.exe'
        Run-Gpp (@('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
            '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
            '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
            '-Ithird_party\xxhash','-Wl,--no-insert-timestamp') + @('-static','-o',$renderExe) + $renderInputs + $appLibs)
    }
}

# ---- 5. Explorer shell extension DLL ----
$shellDll = Join-Path $Build 'lcshellext.dll'
$shellRes = Join-Path $Build 'lcshellext.res'
if (Newer-Any $shellRes @('src\shell\lcshellext.rc', 'src\shell\lcshellext.manifest', 'src\app_version.h')) {
    Push-Location $Root
    try {
        & windres -I src -I src\shell src\shell\lcshellext.rc -O coff -o $shellRes
        if ($LASTEXITCODE -ne 0) { throw 'lcshellext rc failed' }
    } finally { Pop-Location }
}
if (Newer-Any $shellDll @('src\shell\lcshellext.cpp', $shellRes)) {
    Write-Host '  LINK build\lcshellext.dll'
    & g++ (@('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
        '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
        '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
        '-Ithird_party\xxhash','-Wl,--no-insert-timestamp') + @('-Isrc\shell','-shared','-static','-o',$shellDll,
        'src\shell\lcshellext.cpp',$shellRes,'-lgdi32','-luser32','-lshell32','-ladvapi32','-lole32',
        '-loleaut32','-luuid','-lshlwapi'))
    if ($LASTEXITCODE -ne 0) { throw 'shell dll link failed' }
}

# ---- 6. Sparse identity package (manifest only) ----
$msix = Join-Path $Build 'LightCompressor.identity.msix'
$msixInputs = @(Get-ChildItem 'resources\shellext' -Recurse -File | ForEach-Object { $_.FullName })
if (Newer-Any $msix $msixInputs) {
    & pwsh -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Root 'scripts\make-identity.ps1')
    if ($LASTEXITCODE -ne 0) { throw 'make-identity failed' }
}

# ---- 7. Self-contained setup ----
$setupSrc = @('src\setup\setup.cpp','src\platform\assoc_registry.cpp','src\setup\ui\theme.cpp',
    'src\setup\ui\text.cpp','src\setup\ui\gfx.cpp','src\setup\ui\widgets.cpp')
$setupRes = Join-Path $Build 'setup.res'
$setupInputs = @('src\setup\setup.rc','src\setup\setup.manifest','src\app_version.h',$appExe,$shellDll,$msix) +
    @(Get-ChildItem 'resources\shellext\Assets' -File | ForEach-Object { $_.FullName })
if (Newer-Any $setupRes $setupInputs) {
    Write-Host '  RC setup.rc'
    Push-Location (Join-Path $Root 'src\setup')
    try {
        & windres -I (Join-Path $Root 'src') setup.rc -O coff -o $setupRes
        if ($LASTEXITCODE -ne 0) { throw 'setup rc failed' }
    } finally { Pop-Location }
}
$setupExe = Join-Path $Build 'LightCompressorSetup.exe'
if (Newer-Any $setupExe ($setupSrc + @($setupRes, $shellDll, $msix, $appExe, $cliExe))) {
    Write-Host '  LINK build\LightCompressorSetup.exe'
    Run-Gpp (@('-std=c++17','-O2','-Wall','-Wextra','-DUNICODE','-D_UNICODE','-D_WIN32_WINNT=0x0A00',
        '-DWINVER=0x0A00','-DZSTD_LEGACY_SUPPORT=0','-Isrc','-Isrc\core','-Isrc\platform','-Isrc\ui',
        '-Isrc\formats','-Ithird_party\zstd\lib','-Ithird_party\lzma-sdk\C','-Ithird_party\zlib',
        '-Ithird_party\xxhash','-Wl,--no-insert-timestamp') + @('-municode','-mwindows','-static',
        '-specs=src\setup\no-default-manifest.specs','-o',$setupExe) + $setupSrc + @($setupRes,
        '-lgdiplus','-ldwrite','-lgdi32','-luser32','-lshell32','-ladvapi32','-lole32','-loleaut32',
        '-luuid','-lcomctl32','-ldwmapi'))
}

Write-Host 'BUILD_OK'
