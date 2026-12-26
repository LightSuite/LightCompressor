@echo off
setlocal EnableDelayedExpansion
set "SKIP_TESTS="
if "%~1"=="skip-tests" set "SKIP_TESTS=1"
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
if not exist "%ROOT%\build" mkdir "%ROOT%\build"
if not exist "%ROOT%\build\obj" mkdir "%ROOT%\build\obj"

pushd "%ROOT%"
set "RES_OBJ="
if exist "%ROOT%\resources\LightCompressor.rc" (
    pushd "%ROOT%\resources"
    windres -I "%ROOT%\src" LightCompressor.rc -O coff -o "%ROOT%\build\LightCompressor.res"
    if errorlevel 1 (popd & popd & exit /b 1)
    popd
    set "RES_OBJ=build\LightCompressor.res"
)

rem CLI resource: identity-free manifest (long paths only; see cli.manifest)
set "CLI_RES_OBJ="
if exist "%ROOT%\resources\cli.rc" (
    pushd "%ROOT%\resources"
    windres -I "%ROOT%\src" cli.rc -O coff -o "%ROOT%\build\cli.res"
    if errorlevel 1 (popd & popd & exit /b 1)
    popd
    set "CLI_RES_OBJ=build\cli.res"
)

rem ---- Objects: parallel + cached (scripts\build-objects.ps1) ----
rem Vendored C + app C++ TUs compile once into build\obj\ and are reused
rem while sources/headers are unchanged. Cold builds compile in parallel.
rem `build.bat clean-objects` forces a full recompile of every object.
set "FORCE="
if "%~1"=="clean-objects" set "FORCE=-Force"
pwsh -NoProfile -ExecutionPolicy Bypass -File "scripts\build-objects.ps1" %FORCE%
if errorlevel 1 (popd & exit /b 1)
set "VENDOR_OBJS="
for %%F in (build\obj\zs_*.o build\obj\lz_*.o build\obj\zl_*.o build\obj\bz_*.o build\obj\l4_*.o build\obj\br_*.o build\obj\dl_*.o build\obj\fl_*.o build\obj\ur_*.o build\obj\xxh.o) do set "VENDOR_OBJS=!VENDOR_OBJS! "%%F""
set "CORE_OBJS="build\obj\app\src_core_container.o" "build\obj\app\src_core_cli.o""
set "FORMATS_OBJ="build\obj\app\src_formats_formats.o" "build\obj\app\src_formats_rar_reader.o""

set "CXXFLAGS=-std=c++17 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DZSTD_LEGACY_SUPPORT=0 -Isrc -Isrc\core -Isrc\platform -Isrc\ui -Isrc\formats -Ithird_party\zstd\lib -Ithird_party\lzma-sdk\C -Ithird_party\zlib -Ithird_party\xxhash -Wl,--no-insert-timestamp"
rem Full -static on every link below: the dynamic libwinpthread-1.dll /
rem libstdc++-6.dll do not exist on user machines (Explorer silently
rem fails to load the shell DLL; the exe dies with a System Error dialog
rem when launched outside a MinGW PATH). UCRT stays a system DLL.
set "APP_LIBS=-lgdiplus -ldwrite -lgdi32 -luser32 -lshell32 -ladvapi32 -lbcrypt -lpowrprof -lole32 -loleaut32 -luuid -lcomdlg32 -lcomctl32"

g++ %CXXFLAGS% -municode -mwindows -static -o "build\LightCompressor.exe" ^
  "build\obj\app\src_main.o" !CORE_OBJS! %FORMATS_OBJ% "build\obj\app\src_ui_theme.o" "build\obj\app\src_ui_text.o" "build\obj\app\src_ui_gfx.o" "build\obj\app\src_ui_main_window.o" "build\obj\app\src_ui_options_window.o" "build\obj\app\src_platform_shell_settings.o" "build\obj\app\src_platform_assoc_hash.o" !VENDOR_OBJS! %RES_OBJ% %APP_LIBS%
if errorlevel 1 (popd & exit /b 1)

g++ %CXXFLAGS% -municode -static -o "build\LightCompressor-cli.exe" ^
  "build\obj\app\src_cli_main.o" !CORE_OBJS! %FORMATS_OBJ% !VENDOR_OBJS! %CLI_RES_OBJ% -ladvapi32 -lbcrypt -lpowrprof
if errorlevel 1 (popd & exit /b 1)

rem ---- Tests + core self-test ----
if not defined SKIP_TESTS (
    g++ %CXXFLAGS% -static -o "build\LightCompressor-tests.exe" ^
      "build\obj\app\src_tests_test_main.o" !CORE_OBJS! %FORMATS_OBJ% "build\obj\app\src_platform_assoc_hash.o" !VENDOR_OBJS! -ladvapi32 -lbcrypt -lpowrprof -lshell32
    if errorlevel 1 (popd & exit /b 1)
    "build\LightCompressor-tests.exe"
    if errorlevel 1 (popd & exit /b 1)

    g++ %CXXFLAGS% -municode -static -o "build\LightCompressor-selftest.exe" ^
      "build\obj\app\src_core_selftest_main_st.o" "build\obj\app\src_core_container.o" "build\obj\app\src_core_cli.o" %FORMATS_OBJ% !VENDOR_OBJS! -ladvapi32 -lbcrypt -lpowrprof
    if errorlevel 1 (popd & exit /b 1)
    "build\LightCompressor-selftest.exe"
    if errorlevel 1 (popd & exit /b 1)
)

rem ---- Explorer shell extension DLL ----
windres -I "%ROOT%\src" -I "%ROOT%\src\shell" "src\shell\lcshellext.rc" -O coff -o "build\lcshellext.res"
if errorlevel 1 (popd & exit /b 1)
g++ %CXXFLAGS% -Isrc\shell -shared -static -o "build\lcshellext.dll" ^
  "src\shell\lcshellext.cpp" "build\lcshellext.res" ^
  -lgdi32 -luser32 -lshell32 -ladvapi32 -lole32 -loleaut32 -luuid -lshlwapi
if errorlevel 1 (popd & exit /b 1)

rem ---- Sparse identity package (signed .msix for Explorer integration) ----
pwsh -NoProfile -ExecutionPolicy Bypass -File "scripts\make-identity.ps1"
if errorlevel 1 (popd & exit /b 1)

rem ---- Self-contained setup (payloads taken from build\) ----
pushd "%ROOT%\src\setup"
windres -I "%ROOT%\src" setup.rc -O coff -o "%ROOT%\build\setup.res"
if errorlevel 1 (popd & popd & exit /b 1)
popd
g++ %CXXFLAGS% -municode -mwindows -static -specs="src\setup\no-default-manifest.specs" -o "build\LightCompressorSetup.exe" ^
  "src\setup\setup.cpp" "src\platform\assoc_hash.cpp" "src\setup\ui\theme.cpp" "src\setup\ui\text.cpp" "src\setup\ui\gfx.cpp" "src\setup\ui\widgets.cpp" "build\setup.res" ^
  -lgdiplus -ldwrite -lgdi32 -luser32 -lshell32 -ladvapi32 -lole32 -loleaut32 -luuid -lcomctl32 -ldwmapi
if errorlevel 1 (popd & exit /b 1)

popd
echo BUILD_OK
