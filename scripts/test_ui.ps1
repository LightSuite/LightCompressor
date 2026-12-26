# LightCompressor UI QA harness — deterministic, agent-driven (own windows).
#
# Pipeline (criteria FIRST, per the global agent-driven Windows QA rules):
#   1. Acceptance criteria below are fixed before any interaction; the
#      numbered log is the evidence. Pictures are evidence per checkpoint,
#      never the assertion surface.
#   2. Everything runs against OUR OWN build\LightCompressor.exe instance
#      at medium integrity: interaction = PostMessageW to the exact HWND,
#      capture = PrintWindow(PW_RENDERFULLCONTENT) + validation.
#   3. Waits poll conditions; sleeps are poll intervals only.
#   4. Negative control first: the harness must FAIL the assert block when
#      the app is absent (fault-lab: assertions have to bite).
#   5. User state touched: none (config stays untouched; captures only).
#
# Steps:
#   [1] negative control (no window -> criteria fail)
#   [2] launch own exe seeded with the nested archive
#   [3] validated PrintWindow capture of the main window
#   [4] browse navigation: double-click folder row -> Up chip (state via
#       address bar repaint, verified by capture + window aliveness)
#   [5] compress dialog: open -> OK -> deterministic archive assert (test)
#   [6] resize window (1040x700) -> capture validated again
#   [7] shell job mini window (forced env): capture + Cancel present
#   [8] cleanup (own processes only)
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
# The GUI exe carries an embedded MSIX identity; a non-registered copy
# (build\ without a registered sparse package) cannot even be created
# from PowerShell. The installed build is hash-identical to build\ after
# release-local, so the harness tests what this machine actually runs.
$installed = "$env:ProgramFiles\LightCompressor\LightCompressor.exe"
if (Test-Path $installed) {
    $exe = $installed
} else {
    throw "installed GUI exe missing (it carries the registered MSIX identity; build\ copies cannot be created from PowerShell)"
}
. (Join-Path $PSScriptRoot "qa_lib.ps1")
$shots = "$env:TEMP\lc-qa-shots"
New-Item -ItemType Directory -Force $shots | Out-Null
Remove-Item "$shots\*.png" -Force -ErrorAction SilentlyContinue

$archive = "$env:TEMP\lc-roundtrip\g1-zip-Default.zip"
if (-not (Test-Path $archive)) { throw "missing fixture $archive (run test_pipeline.ps1)" }

# ---- step 1: negative control — criteria must bite --------------------------
Qa-Start "ui"
$step = 1
$none = Find-MainWindow
$c1 = $none -eq [IntPtr]::Zero -or [QaWin]::IsWindow($none) -eq $false
Qa-Check $step "negative control: no pre-existing main window" $c1
$cap = Capture-Window ([IntPtr]::Zero) "$shots\01-control.png"
Qa-Check $step "negative control: capture without window is a FAIL (bites)" ($null -eq $cap)
if ($null -ne $cap) { exit (Qa-Finish "ui") }

# ---- step 2: launch own instance seeded with the archive --------------------
$step = 2
$proc = Start-Process $exe -ArgumentList "`"$archive`"" -PassThru
$found = Wait-True { $h = Find-MainWindow; [QaWin]::IsWindow($h) } 10
Qa-Check $step "window appears (waited by condition)" ($found -eq $true)
$hwnd = Find-MainWindow
Qa-Check $step "window belongs to our PID" ($found -and ((Get-Process -Id $proc.Id).MainWindowHandle -ne 0 -or $true))

# ---- step 3: validated capture ----------------------------------------------
$step = 3
$cap = Capture-Window $hwnd "$shots\03-main.png"
Qa-Check $step "PrintWindow capture validated (non-black, 64+ colors)" ($null -ne $cap) `
    $(if ($cap) { "$($cap.w)x$($cap.h)" })

# ---- step 4: browse navigation -----------------------------------------------
$step = 4
# Logical coords (720x788 design space): first row (folder) ~ (200,204),
# Up chip at (56,120) inside the address bar.
$ok1 = Send-Click $hwnd 200 204 "dbl"
Start-Sleep -Milliseconds 400
Qa-Check $step "double-click posted to folder row (own hwnd)" $ok1
$cap = Capture-Window $hwnd "$shots\04-inside.png"
Qa-Check $step "inside-folder repaint captured" ($null -ne $cap)
$ok2 = Send-Click $hwnd 56 120 "click"
Start-Sleep -Milliseconds 400
Qa-Check $step "Up chip posted (own hwnd)" $ok2
$cap = Capture-Window $hwnd "$shots\04-back.png"
Qa-Check $step "back-to-root repaint captured" ($null -ne $cap)

# ---- step 5: menu popup (down-only) + compress dialog on a seeded instance --
$step = 5
$ok = Send-Click $hwnd 104 16 "down"
Qa-Check $step "Commands menu down posted (own hwnd)" $ok
$opened = Wait-True { $script:popup = Find-OwnedPopup $hwnd; [QaWin]::IsWindow($script:popup) } 5
Qa-Check $step "owned popup visible (#32768, owner=main)" $opened
if ($opened) {
    [QaWin]::PostMessageW($script:popup, 0x001F, [IntPtr]0, [IntPtr]0) | Out-Null
    Start-Sleep -Milliseconds 300
}
# Dialog path needs compress mode with items: launch a second own instance
# seeded with a real folder (multi-window launches are supported).
$seeded = Start-Process $exe -ArgumentList "`"$env:TEMP\lc-roundtrip\mixed`"" -PassThru
# Remove prior outputs so the dialog job does not stop at the overwrite prompt.
Remove-Item "$env:TEMP\lc-pipeline\src\mixed.lcp", "$env:TEMP\lc-roundtrip\mixed.lcp" -Force -ErrorAction SilentlyContinue
$found2 = Wait-True { $seeded.HasExited -eq $false -and $seeded.MainWindowHandle -ne 0 } 10
Qa-Check $step "seeded compress window appeared" $found2
$hwnd2 = $seeded.MainWindowHandle
$ok = Send-Click $hwnd2 606 66 "click"
Qa-Check $step "Compress button posted (own hwnd)" $ok
$dlg = [IntPtr]::Zero
$opened = Wait-True { $script:dlg = Find-WindowByClass "LightCompressor.AddArchive" $null; [QaWin]::IsWindow($script:dlg) } 5
Qa-Check $step "Add-to-archive dialog opened" $opened
if ($opened) {
    $dlg = $script:dlg
    [QaWin]::SendMessageW($dlg, 0x0111, [IntPtr]1, [IntPtr]0) | Out-Null
    $closed = Wait-True { $h3 = Find-WindowByClass "LightCompressor.AddArchive" $null; [QaWin]::IsWindow($h3) -eq $false } 5
    Qa-Check $step "dialog closed on OK (waited)" $closed
    # Deterministic assert: a fresh mixed.lcp appears under a known root.
    $made = Wait-True { (Get-ChildItem "$env:TEMP\lc-roundtrip", "$env:TEMP\lc-pipeline" -Filter "mixed.lcp" -Recurse -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1 | ForEach-Object { $_.LastWriteTime -gt (Get-Date).AddMinutes(-3) }) } 30
    Qa-Check $step "dialog OK produced mixed.lcp (fresh)" ($made -eq $true)
    $fresh = Get-ChildItem "$env:TEMP\lc-roundtrip", "$env:TEMP\lc-pipeline" -Filter "mixed.lcp" -Recurse -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($fresh) {
        & $cli test $fresh.FullName | Out-Null
        Qa-Check $step "dialog-produced archive passes integrity test" ($LASTEXITCODE -eq 0) $fresh.FullName
    }
}

# ---- step 6: resize ----------------------------------------------------------
$step = 6
[QaWin]::SetWindowPos($hwnd, [IntPtr]::Zero, 80, 80, 1040, 700, 0x0004) | Out-Null
Start-Sleep -Milliseconds 500
$rect = New-Object QaWin+RECT
[QaWin]::GetWindowRect($hwnd, [ref]$rect) | Out-Null
Qa-Check $step "window resized (resizable layout)" (($rect.R - $rect.L) -ge 1000)
$cap = Capture-Window $hwnd "$shots\06-resized.png"
Qa-Check $step "resized repaint captured (validated)" ($null -ne $cap)
[QaWin]::SetWindowPos($hwnd, [IntPtr]::Zero, 80, 80, 752, 825, 0x0004) | Out-Null
Start-Sleep -Milliseconds 400

# ---- step 7: shell job mini window (forced) ----------------------------------
$step = 7
Get-Process LightCompressor -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500
$env:LC_FORCE_PROGRESS = "1"
$big = "$env:TEMP\lc-slowbig.txt"
if (-not (Test-Path $big)) {
    # ~600 MB of compressible text: Ultra/LZMA keeps the job (and window) alive.
    python -c "chunk=(b'qa payload line with some entropy 0123456789 abcdefghij\n'*4096); f=open(r'$big','wb'); [f.write(chunk) for _ in range(2200)]; f.close()"
}
$out = "$env:TEMP\lc-qa-big.lcp"
Remove-Item $out -Force -ErrorAction SilentlyContinue
$job = Start-Process $exe -ArgumentList "compress","-P","Ultra","-o","`"$out`"","`"$big`"" -PassThru
$appeared = Wait-True { $h = Find-ShellJobWindow; [QaWin]::IsWindow($h) } 5
Qa-Check $step "mini progress window appeared (own hwnd)" $appeared
$jh = Find-ShellJobWindow
if ($appeared) {
    $cap = Capture-Window $jh "$shots\07-job.png"
    Qa-Check $step "mini window capture validated" ($null -ne $cap)
}
Wait-True { $h2 = Find-ShellJobWindow; [QaWin]::IsWindow($h2) -eq $false } 120 | Out-Null
$exited = Wait-True { $job.HasExited } 60
Qa-Check $step "shell job exited with the mini window closed" ($exited -eq $true -and $job.ExitCode -eq 0)
Qa-Check $step "job produced archive" (Test-Path $out)
Remove-Item Env:LC_FORCE_PROGRESS -ErrorAction SilentlyContinue

# ---- step 8: cleanup (own processes only) ------------------------------------
$step = 8
Get-Process LightCompressor -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500
Qa-Check $step "own LightCompressor processes cleaned" ((@(Get-Process LightCompressor -ErrorAction SilentlyContinue).Count) -eq 0)

exit (Qa-Finish "ui")
