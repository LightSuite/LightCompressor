# QA helper library for LightCompressor (Windows, agent-driven UI tests).
#
# Rules encoded here (from repo skills + FlaUI/pywinauto research):
# 1. Interaction only via PostMessageW/SendMessageW to OUR OWN HWNDs,
#    never to GetForegroundWindow()/the desktop (the foreground may be
#    the user's window). Client coordinates come from GetClientRect of
#    that HWND, computed per logical-pixel layout, never guessed.
# 2. Screenshots: PrintWindow(PW_RENDERFULLCONTENT) per HWND, validated
#    before use (nonzero size, color variety above threshold, not all
#    black). A failed capture is a FAIL, never a silent screen grab.
# 3. Waits poll for a CONDITION (window exists / file exists / dialog
#    closed); sleeps are only poll intervals, never sync points.
# 4. Assertions are deterministic state checks (files, exit codes,
#    window/class presence), not picture comparisons. Pictures are
#    evidence, saved per checkpoint with the step number.
# 5. The harness launches its OWN instances (build\ exe), backs up and
#    restores any user state it mutates, and cleans up its processes.
# 6. Report: numbered steps, PASS/FAIL/counts to stdout and a log file.

$script:QA_LOG = $null
$script:QA_PASS = 0
$script:QA_FAIL = 0

function Qa-Start([string]$name) {
    $qaDir = Join-Path (Split-Path $PSScriptRoot -Parent) "build\qa"
    if (-not (Test-Path $qaDir)) { New-Item -ItemType Directory -Force -Path $qaDir | Out-Null }
    $script:QA_LOG = Join-Path $qaDir "lc-qa-$name.log"
    $script:QA_PASS = 0
    $script:QA_FAIL = 0
    "QA $name $(Get-Date -Format o)" | Out-File $script:QA_LOG -Encoding utf8
}

function Qa-Log([string]$text) {
    $text | Out-File $script:QA_LOG -Append -Encoding utf8
}

function Qa-Pass([int]$step, [string]$label, [string]$detail = "") {
    $script:QA_PASS++
    $line = "PASS [$step] $label $(if ($detail) { "· $detail" })"
    Write-Host $line
    Qa-Log $line
}

function Qa-Fail([int]$step, [string]$label, [string]$detail = "") {
    $script:QA_FAIL++
    $line = "FAIL [$step] $label $(if ($detail) { "· $detail" })"
    Write-Host $line
    Qa-Log $line
}

function Qa-Check([int]$step, [string]$label, [bool]$ok, [string]$detail = "") {
    if ($ok) { Qa-Pass $step $label $detail } else { Qa-Fail $step $label $detail }
    return $ok
}

# Wait until the condition returns true or the timeout (seconds) elapses.
# Poll interval 150 ms: sleep is an interval, never the sync point.
function Wait-True([scriptblock]$condition, [double]$timeoutSec = 10) {
    $deadline = [DateTime]::UtcNow.AddSeconds($timeoutSec)
    while ([DateTime]::UtcNow -lt $deadline) {
        if (& $condition) { return $true }
        Start-Sleep -Milliseconds 150
    }
    return & $condition
}

# ---- Win32 helpers (own windows only) ---------------------------------------

Add-Type -TypeDefinition @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class QaWin {
// Enumerate top-level windows and match by class + optional title
// (FindWindowW proved unreliable from this host; EnumWindows always sees
// our windows).
public delegate bool EnumProc(IntPtr h, IntPtr l);
[DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder sb, int max);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder sb, int max);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool SendMessageW(IntPtr h, uint msg, IntPtr wp, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
    [DllImport("user32.dll")] public static extern IntPtr GetDC(IntPtr h);
    [DllImport("user32.dll")] public static extern int ReleaseDC(IntPtr h, IntPtr dc);
    [DllImport("gdi32.dll")] public static extern IntPtr CreateCompatibleDC(IntPtr dc);
    [DllImport("gdi32.dll")] public static extern IntPtr CreateCompatibleBitmap(IntPtr dc, int w, int h);
    [DllImport("gdi32.dll")] public static extern IntPtr SelectObject(IntPtr dc, IntPtr obj);
    [DllImport("gdi32.dll")] public static extern bool GetDIBits(IntPtr dc, IntPtr bmp, uint start, uint lines, byte[] data, ref BITMAPINFO info, uint usage);
    [DllImport("gdi32.dll")] public static extern bool DeleteObject(IntPtr obj);
    [DllImport("gdi32.dll")] public static extern bool DeleteDC(IntPtr dc);
    [DllImport("user32.dll")] public static extern bool InvalidateRect(IntPtr h, IntPtr rect, bool erase);
    [DllImport("user32.dll")] public static extern bool UpdateWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int w, int hh, uint flags);
    [DllImport("user32.dll")] public static extern IntPtr GetWindow(IntPtr h, uint cmd);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
    [StructLayout(LayoutKind.Sequential)] public struct BITMAPINFOHEADER { public uint Size; public int W, H; public ushort Planes, BitCount; public uint Compression, SizeImage; public int XPels, YPels; public uint ClrUsed, ClrImportant; }
    [StructLayout(LayoutKind.Sequential)] public struct BITMAPINFO { public BITMAPINFOHEADER Head; public int Colors; }
}
"@ -ErrorAction SilentlyContinue

# Find the LightCompressor main window by class (our own instance).
function Find-MainWindow {
    return Find-WindowByClass "LightCompressor.MainWindow" $null
}

function Find-ShellJobWindow {
    # Shell-launched jobs show the native Windows IProgressDialog (#32770)
    # titled "Creating archive <name>" or "Extracting <name>".
    $h = Find-WindowByClass "#32770" "Creating archive"
    if ($h -eq [IntPtr]::Zero) { $h = Find-WindowByClass "#32770" "Extracting" }
    return $h
}

function Find-OwnedPopup([IntPtr]$owner) {
    $script:qa_hit = [IntPtr]::Zero
    $mainRect = New-Object QaWin+RECT
    [QaWin]::GetWindowRect($owner, [ref]$mainRect) | Out-Null
    $cb = [QaWin+EnumProc] {
        param($h, $l)
        $sb = New-Object System.Text.StringBuilder 64
        [QaWin]::GetClassNameW($h, $sb, 64) | Out-Null
        if ($sb.ToString() -eq "#32768" -and [QaWin]::IsWindowVisible($h)) {
            $owned = [QaWin]::GetWindow($h, 4) -eq $owner
            if (-not $owned) {
                # Popup menus may report no owner; accept geometry instead:
                # popup top-left inside (or just below) the main window.
                $r = New-Object QaWin+RECT
                [QaWin]::GetWindowRect($h, [ref]$r) | Out-Null
                $owned = $r.L -ge $mainRect.L -and $r.R -le ($mainRect.R + 4) -and
                         $r.T -ge $mainRect.T -and $r.T -le ($mainRect.B)
            }
            if ($owned) {
                $script:qa_hit = $h
                return $false
            }
        }
        return $true
    }
    [QaWin]::EnumWindows($cb, [IntPtr]::Zero) | Out-Null
    return $script:qa_hit
}

function Find-WindowByClass([string]$class, [string]$title) {
    $hit = [IntPtr]::Zero
    $cb = [QaWin+EnumProc] {
        param($h, $l)
        $sb = New-Object System.Text.StringBuilder 256
        [QaWin]::GetClassNameW($h, $sb, 256) | Out-Null
        if ($sb.ToString() -eq $class -and [QaWin]::IsWindowVisible($h)) {
            $tb = New-Object System.Text.StringBuilder 256
            [QaWin]::GetWindowTextW($h, $tb, 256) | Out-Null
            $t = $tb.ToString()
            if ([string]::IsNullOrEmpty($title) -or $t -like "*$title*") {
                $script:qa_hit = $h
                return $false
            }
        }
        return $true
    }
    $script:qa_hit = [IntPtr]::Zero
    [QaWin]::EnumWindows($cb, [IntPtr]::Zero) | Out-Null
    return $script:qa_hit
}

# Post a mouse event (WM_LBUTTONDOWN etc.) at client logical coords to a
# specific HWND. Coordinates come from the documented logical layout,
# scaled by the real client size — never guessed screen positions.
function Send-Click([IntPtr]$hwnd, [int]$lx, [int]$ly, [string]$kind = "down") {
    if ([QaWin]::IsWindow($hwnd) -eq $false) { return $false }
    $rect = New-Object QaWin+RECT
    [QaWin]::GetClientRect($hwnd, [ref]$rect) | Out-Null
    $cw = $rect.R - $rect.L
    $ch = $rect.B - $rect.T
    $px = [int][Math]::Round($lx * $cw / 720.0)
    $py = [int][Math]::Round($ly * $ch / 788.0)
    $lp = [IntPtr](($px -band 0xFFFF) -bor (($py -band 0xFFFF) -shl 16))
    switch ($kind) {
        "dbl"   { [QaWin]::PostMessageW($hwnd, 0x0203, [IntPtr]1, $lp) | Out-Null }
        "down"  { [QaWin]::PostMessageW($hwnd, 0x0201, [IntPtr]1, $lp) | Out-Null }
        "click" {
            [QaWin]::PostMessageW($hwnd, 0x0201, [IntPtr]1, $lp) | Out-Null
            Start-Sleep -Milliseconds 40
            [QaWin]::PostMessageW($hwnd, 0x0202, [IntPtr]0, $lp) | Out-Null
        }
        default { return $false }
    }
    return $true
}

# Validated capture of one HWND. Primary mechanism: `winapp ui screenshot`
# (Windows.Graphics.Capture — works while occluded, verifies foreground
# itself, never photographs another window). Fallback: PrintWindow +
# Control.DrawToBitmap. Either way the PNG is validated (size + sampled
# colors) before it counts as evidence; a failed capture returns $null.
function Capture-Window([IntPtr]$hwnd, [string]$pngPath) {
    if ($hwnd -eq [IntPtr]::Zero -or [QaWin]::IsWindow($hwnd) -eq $false) {
        Qa-Log "capture: window gone"
        return $null
    }
    $rect = New-Object QaWin+RECT
    [QaWin]::GetWindowRect($hwnd, [ref]$rect) | Out-Null
    $w = $rect.R - $rect.L
    $h = $rect.B - $rect.T
    if ($w -le 0 -or $h -le 0) {
        Qa-Log "capture: empty bounds"
        return $null
    }
    # Winapp (WGC) first.
    $winapp = Get-Command winapp -ErrorAction SilentlyContinue
    if ($winapp) {
        # WGC can deliver blank first frames right after launch/resize:
        # retry by condition until the image validates (or ~2.5 s pass).
        for ($try = 0; $try -lt 8; $try++) {
            Remove-Item $pngPath -Force -ErrorAction SilentlyContinue
            & winapp ui screenshot -w ([Int64]$hwnd) --output $pngPath 2>&1 | Out-Null
            if (Test-Path $pngPath) {
                try {
                    $bmp = [System.Drawing.Image]::FromFile($pngPath)
                    $ok = Qa-TestImage $bmp
                    $res = @{ w = $bmp.Width; h = $bmp.Height; path = $pngPath }
                    $bmp.Dispose()
                    if ($ok) { return $res }
                Qa-Log "capture: winapp invalid ($script:qa_cap_detail)"
                } catch {
                    Qa-Log "capture: winapp image unreadable: $_"
                }
            }
            Start-Sleep -Milliseconds 300
        }
        Qa-Log "capture: winapp image failed validation (retries exhausted)"
    }
    # Fallback: WinForms DrawToBitmap (PrintWindow inside).
    [QaWin]::InvalidateRect($hwnd, [IntPtr]::Zero, $false) | Out-Null
    [QaWin]::UpdateWindow($hwnd) | Out-Null
    $bmp = New-Object System.Drawing.Bitmap($w, $h)
    try {
        $ctl = [System.Windows.Forms.Control]::FromHandle($hwnd)
        if ($null -eq $ctl) { throw "FromHandle returned null" }
        $ctl.DrawToBitmap($bmp, (New-Object System.Drawing.Rectangle(0, 0, $w, $h)))
    } catch {
        Qa-Log "capture: DrawToBitmap threw: $_"
        $bmp.Dispose()
        return $null
    }
    if (Qa-TestImage $bmp) {
        $bmp.Save($pngPath, [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
        return @{ w = $w; h = $h; path = $pngPath }
    }
    Qa-Log "capture: fallback image failed validation"
    $bmp.Dispose()
    return $null
}

function Qa-TestImage($bmp) {
    $w = $bmp.Width; $h = $bmp.Height
    if ($w -lt 50 -or $h -lt 50) { $script:qa_cap_detail = "too small"; return $false }
    $colors = New-Object 'System.Collections.Generic.HashSet[int]'
    $sum = 0; $n = 0
    for ($yy = 7; $yy -lt $h; $yy += 13) {
        for ($xx = 5; $xx -lt $w; $xx += 11) {
            $c = $bmp.GetPixel($xx, $yy)
            [void]$colors.Add(($c.R * 65536) -bor ($c.G * 256) -bor $c.B)
            $sum += $c.R + $c.G + $c.B
            $n++
        }
    }
    $mean = $sum / [Math]::Max(1, $n) / 3.0
    $script:qa_cap_detail = "distinct=$($colors.Count) mean=$([Math]::Round($mean,1)) samples=$n"
    # Reject blank captures (all-black or all-white surfaces): a real
    # Light window is bright but never uniform (accent/text/borders).
    return ($colors.Count -ge 3 -and $mean -ge 12 -and $mean -le 252)
}

function Qa-Finish([string]$name) {
    $total = $script:QA_PASS + $script:QA_FAIL
    $line = "QA $name pass=$($script:QA_PASS) fail=$($script:QA_FAIL) total=$total"
    Write-Host $line
    Qa-Log $line
    if ($script:QA_FAIL -eq 0 -and $total -gt 0) {
        "QA_${name}_OK" | Out-File $script:QA_LOG -Append -Encoding utf8
        Write-Host "QA_${name}_OK"
        return 0
    }
    "QA_${name}_FAIL" | Out-File $script:QA_LOG -Append -Encoding utf8
    Write-Host "QA_${name}_FAIL"
    return 1
}

Add-Type -AssemblyName System.Drawing -ErrorAction SilentlyContinue
Add-Type -AssemblyName System.Windows.Forms -ErrorAction SilentlyContinue
