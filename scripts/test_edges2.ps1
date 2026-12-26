# Functional edge hunt #2 (end-to-end, real files, hashes everywhere).
# Covers what test_edges/test_roundtrip did not: chunk-boundary sizes,
# empty archives, gzip multi-member, tar PAX long names, zip-slip variants
# (backslash + absolute drive), tar symlink escape, case collisions,
# destination blocked by a directory, read-only destination, locked input
# file, and cancel-mid-job through the shell progress window.
$ErrorActionPreference = "Continue"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$cli = "$root\build\LightCompressor-cli.exe"
$gui = "$env:ProgramFiles\LightCompressor\LightCompressor.exe"
if (-not (Test-Path $cli)) { throw "build first (scripts\build.bat)" }
$work = "$env:TEMP\lc-edge2"
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $work | Out-Null
$fail = 0; $pass = 0
function Check($label, $ok) {
    if ($ok) { $script:pass++; "PASS $label" } else { $script:fail++; "FAIL $label" }
}
function HashOf($p) { if ($p -and (Test-Path $p) -and -not (Test-Path $p -PathType Container)) { (Get-FileHash $p).Hash } else { "" } }
function Rt($label, $arcOut, $expectRel, $expectHash) {
    & $cli extract --to "$work\out-$label" $arcOut 2>$null | Out-Null
    Check "$label round-trip" ((HashOf "$work\out-$label\$expectRel") -eq $expectHash)
}

# ---- 1. Chunk-boundary sizes (Default chunk = 8 MiB for .lcp) ---------------
$rng = [Random]::new(99)
foreach ($n in @(1, 1023, 1024, 1048575, 8388607, 8388608, 8388609, 16777477)) {
    $data = New-Object byte[] $n
    $rng.NextBytes($data)
    # make it partly compressible so both codecs paths engage somewhere
    for ($i = 0; $i -lt $n; $i += 65536) { $data[$i] = 65 }
    $src = "$work\chunk-$n.bin"
    [IO.File]::WriteAllBytes($src, $data)
    $h = HashOf $src
    & $cli compress -o "$work\chunk-$n.lcp" $src | Out-Null
    Rt "lcp-chunk-$n" "$work\chunk-$n.lcp" "chunk-$n.bin" $h
    & $cli compress -o "$work\chunk-$n.zip" $src | Out-Null
    Rt "zip-chunk-$n" "$work\chunk-$n.zip" "chunk-$n.bin" $h
}

# ---- 2. Empty zip / dirs-only zip -------------------------------------------
$env:W = $work
$py = @'
import zipfile, gzip, tarfile, io, os
w = os.environ["W"]
with zipfile.ZipFile(os.path.join(w, "empty.zip"), "w"):
    pass
with zipfile.ZipFile(os.path.join(w, "dirsonly.zip"), "w") as z:
    z.writestr("onlydir/", "")
    z.writestr("onlydir/sub/", "")
# multi-member gzip (two concatenated members, different content)
m1 = gzip.compress(b"first-member-" * 1000)
m2 = gzip.compress(b"second-member-" * 1000)
open(os.path.join(w, "multi.txt.gz"), "wb").write(m1 + m2)
# zip-slip variants: backslash traversal + absolute drive entry
with zipfile.ZipFile(os.path.join(w, "evil2.zip"), "w") as z:
    z.writestr("..\\evil-backslash.txt", "evil")
    z.writestr("C:\\evil-abs.txt", "evil")
    z.writestr("ok.txt", "ok")
# case-collision entries
with zipfile.ZipFile(os.path.join(w, "case.zip"), "w") as z:
    z.writestr("Name.txt", "upper")
    z.writestr("name.txt", "lower")
# tar with PAX long name (300 chars)
name = "paxlong-" + "y" * 231 + ".txt"
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as t:
    info = tarfile.TarInfo(name)
    data = b"pax payload"
    info.size = len(data)
    t.addfile(info, io.BytesIO(data))
open(os.path.join(w, "pax.tar"), "wb").write(buf.getvalue())
# tar with a symlink pointing outside + a regular file
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w") as t:
    info = tarfile.TarInfo("real.txt")
    data = b"real"
    info.size = len(data)
    t.addfile(info, io.BytesIO(data))
    link = tarfile.TarInfo("escape-link")
    link.type = tarfile.SYMTYPE
    link.linkname = "../outside.txt"
    t.addfile(link)
open(os.path.join(w, "symlink.tar"), "wb").write(buf.getvalue())
'@
$py | python -
& $cli extract --to "$work\emptyzip-out" "$work\empty.zip" 2>$null | Out-Null
Check "empty zip: extracts cleanly (exit ok)" ($LASTEXITCODE -eq 0)
& $cli list "$work\empty.zip" | Out-Null
Check "empty zip: list ok" ($LASTEXITCODE -eq 0)
& $cli extract --to "$work\dirsonly-out" "$work\dirsonly.zip" 2>$null | Out-Null
Check "dirs-only zip: extracts cleanly" ($LASTEXITCODE -eq 0 -and (Test-Path "$work\dirsonly-out\onlydir\sub" -PathType Container))

# multi-member gzip: both members' content must arrive
& $cli extract --to "$work\multi-out" "$work\multi.txt.gz" 2>&1 | Out-Null
$multi = Get-ChildItem "$work\multi-out" -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
$body = if ($multi) { [IO.File]::ReadAllText($multi.FullName) } else { "" }
Check "gzip multi-member: first+second content present" ($body.Contains("first-member-") -and $body.Contains("second-member-"))

# zip-slip variants: backslash + absolute must not escape; whole archive rejected
$slip = & $cli extract --to "$work\slip2-dest\inner" "$work\evil2.zip" 2>&1 | Out-String
Check "zip-slip variants: rejected cleanly" ($LASTEXITCODE -ne 0 -and $slip -match "Unsafe")
Check "zip-slip variants: nothing outside dest" (-not (Test-Path "$work\slip2-dest\evil-backslash.txt") -and -not (Test-Path "$work\evil-abs.txt") -and -not (Test-Path "C:\evil-abs.txt"))

# case collision: both entries extract without crash (FS decides the survivor)
& $cli extract --to "$work\case-out" "$work\case.zip" 2>$null | Out-Null
Check "case collision: exit ok, at least one survives" ($LASTEXITCODE -eq 0 -and (Test-Path "$work\case-out\Name.txt" -ErrorAction SilentlyContinue))

# tar PAX long name
& $cli extract --to "$work\a\very\deep\destination\path\for\long\names\test" "$work\pax.tar" 2>$null | Out-Null
$pax = Get-ChildItem "$work\a" -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
Check "tar PAX 243-char name in deep dest (total >260) round-trips" ($pax -and $pax.Name.Length -eq 243 -and ([IO.File]::ReadAllText($pax.FullName) -eq "pax payload"))

# tar symlink escape: no link/file may appear outside dest; extract stays inside
& $cli extract --to "$work\symlink-out\inner" "$work\symlink.tar" 2>$null | Out-Null
$linkPath = "$work\symlink-out\inner\escape-link"
$linkIsLink = $false
if (Test-Path $linkPath) {
    $item = Get-Item $linkPath -Force
    $linkIsLink = ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0
}
Check "tar symlink: no outside file created" (-not (Test-Path "$work\symlink-out\outside.txt") -and -not (Test-Path "$work\outside.txt"))
Check "tar symlink: real.txt extracted" (Test-Path "$work\symlink-out\inner\real.txt")
"symlink preserved as reparse point: $linkIsLink (either is acceptable if contained)"

# ---- 3. Destination blocked / read-only ---------------------------------------
New-Item -ItemType Directory -Force "$work\blocked-out\chunk-1024.bin" | Out-Null  # a DIR named like the entry
& $cli compress -o "$work\blocked.zip" "$work\chunk-1024.bin" | Out-Null
$o = & $cli extract --to "$work\blocked-out" "$work\blocked.zip" 2>&1 | Out-String
Check "dest blocked by directory: clean fail" ($LASTEXITCODE -ne 0 -and $o.Length -gt 0)

# Destination parent is a regular FILE: creation must fail cleanly.
[IO.File]::WriteAllText("$work\afile", "x")
$o = & $cli extract --to "$work\afile\sub" "$work\blocked.zip" 2>&1 | Out-String
Check "dest parent is a file: clean fail" ($LASTEXITCODE -ne 0 -and $o.Length -gt 0)

# ---- 4. Locked input file -------------------------------------------------------
$locked = "$work\locked.bin"
[IO.File]::WriteAllBytes($locked, (New-Object byte[] 100000))
$fs = [IO.File]::Open($locked, 'Open', 'ReadWrite', 'None')  # exclusive lock
$o = & $cli compress -o "$work\locked-out.lcp" $locked 2>&1 | Out-String
$fs.Close()
Check "locked input: clean error (no hang/crash)" ($o -match "error" -or $LASTEXITCODE -ne 0)
Check "locked input: no partial archive passes test" ($LASTEXITCODE -ne 0 -or -not (Test-Path "$work\locked-out.lcp"))

# ---- 5. Cancel mid-job through the shell progress window ----------------------
if (Test-Path $gui) {
    $slow = "$env:TEMP\lc-slowbig.txt"
    if (-not (Test-Path $slow)) {
        python -c "chunk=(b'qa cancel payload 0123456789 abcdefghij\n'*4096); f=open(r'$slow','wb'); [f.write(chunk) for _ in range(2200)]; f.close()"
    }
    Get-Process LightCompressor -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
    $env:LC_FORCE_PROGRESS = "1"
    $out5 = "$work\cancelled.lcp"
    Remove-Item $out5 -Force -ErrorAction SilentlyContinue
    $job = Start-Process $gui -ArgumentList "compress","-P","Maximum","-o","`"$out5`"","`"$slow`"" -PassThru
    $appeared = $false
    for ($i = 0; $i -lt 40 -and -not $appeared; $i++) {
        Start-Sleep -Milliseconds 150
        $appeared = (Get-Process -Id $job.Id -ErrorAction SilentlyContinue).MainWindowHandle -ne 0
    }
    Check "cancel: mini window appeared" $appeared
    # Cancel via WM_CLOSE posted to the job window only (our own hwnd).
    $jh = [IntPtr](Get-Process -Id $job.Id).MainWindowHandle
    if ($jh -ne [IntPtr]::Zero) {
        Add-Type -TypeDefinition 'using System; using System.Runtime.InteropServices; public static class QaPost { [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr wp, IntPtr lp); }' -ErrorAction SilentlyContinue
        [QaPost]::PostMessageW($jh, 0x0010, [IntPtr]0, [IntPtr]0) | Out-Null  # WM_CLOSE -> cancel
    }
    # After cancel the job fails and the mini window stays open showing the
    # error (by design); close it via a second WM_CLOSE to end the process.
    Start-Sleep -Seconds 3
    if (-not $job.HasExited) {
        [QaPost]::PostMessageW($jh, 0x0010, [IntPtr]0, [IntPtr]0) | Out-Null
    }
    $exited = $job.WaitForExit(300000)
    Check "cancel: job exited after cancel + close" ($exited -and $job.ExitCode -ne 0)
    $integrity = "absent"
    if (Test-Path $out5) {
        & $cli test $out5 2>$null | Out-Null
        $integrity = if ($LASTEXITCODE -eq 0) { "valid-complete" } else { "invalid-partial" }
    }
    Check "cancel: partial output absent or detectably invalid" ($integrity -ne "valid-complete") "state=$integrity"
    Remove-Item Env:LC_FORCE_PROGRESS -ErrorAction SilentlyContinue
} else {
    "SKIP cancel test: installed GUI exe not found"
}

""
"EDGES2 pass=$pass fail=$fail"
if ($fail -eq 0) { "EDGES2_OK" } else { "EDGES2_FAIL" }
exit $fail
