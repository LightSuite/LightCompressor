# Progress and measured results (living document)

This file is the honest, dated record of what LightCompressor
supports and how fast it actually is. It is updated in the same
change whenever formats, speed or correctness claims move
(AGENTS.md invariant; procedure in
`skills\lightcompressor-qa\SKILL.md`). Numbers here are copied from
harness output, never from memory or marketing. If a number is not
here, it has not been measured.

Canonical format truth table: `docs\formats-support.md`.
This file summarizes; that file is normative for support.

## Support summary (2026-12-26)

Read+write: `.lcp`, `.zip`, `.zipx`, `.7z`, `.tar`, `.gz`, `.bz2`,
`.xz`, `.zst`, `.lz4`, `.br`, `.tar.gz/.tgz`, `.tar.bz2`, `.tar.xz`,
`.tar.zst`, `.tar.lz4`, `.tar.br`, `.cab` (MSZIP).
Read-only: `.rar` (UnRAR, no password support), `.lzma`, `.iso`
(ISO9660/Joliet/Rock Ridge), split-volume sets, ZIP entries with
methods 0/8/14/93/98.
Not supported (clean errors, documented): `.tz/.z/.lzh/.lz`, RAR
writing (proprietary), spanned multi-cabinet CAB sets, ISO writing,
ZIP encryption, PPMd *writing* (measured poor value).

## Latest measured results

### ZIP benchmark — `scripts\bench_zip.ps1` (medium tier)

2026-12-26, dev machine, corpus 61 files / 153 MiB (text 46 MiB,
wav 30 MiB, random 28 MiB, images 24 MiB, exe/dll 23 MiB, misc 2 MiB),
median of 3 runs after warmup. Every archive extracted and
SHA256-tree-verified before its row was recorded
(`BENCH_ZIP_OK`).

| Cell | Archive bytes | Ratio | Compress | Integrity |
|---|---|---|---|---|
| LC zip Fast (libdeflate 1) | 68,696,382 | 42.82% | 819.5 MiB/s | PASS |
| LC zip Default (libdeflate 6) | 64,835,634 | 40.41% | 533.9 MiB/s | PASS |
| LC zip Maximum (libdeflate 12) | 62,971,560 | 39.25% | 98.2 MiB/s | PASS |
| LC zip Ultra (libdeflate 12) | 62,971,560 | 39.25% | 100.4 MiB/s | PASS |
| LC zipx Ultra (zstd method 93) | 42,805,331 | 26.68% | 27.5 MiB/s | PASS |
| LC lcp Ultra (native, FAST-LZMA2) | 40,710,495 | 25.38% | 22.5 MiB/s | PASS |
| 7-Zip zip -mx=5 | 63,460,330 | 39.56% | 122.9 MiB/s | PASS |
| 7-Zip zip -mx=9 | 62,913,185 | 39.22% | 14.7 MiB/s | PASS |
| 7-Zip 7z -mx=9 (reference) | 38,011,892 | 23.69% | 9.6 MiB/s | PASS |
| WinRAR rar -m5 (reference) | 42,852,996 | 26.71% | 55.1 MiB/s | PASS |

Correction (2026-12-26): earlier WinRAR "zip" rows in this table
were RAR5 artifacts — `Rar.exe` on this build silently writes RAR
format despite `-zip` (verified by magic bytes; sizes were
byte-identical to the RAR row). WinRAR's own ZIP writer is
GUI-only/Deflate-32 KiB per its docs, so the script now reports
WinRAR only as the RAR-format reference. Our ZIP-format peers are
7-Zip (deflate) and our own method-93 zipx.

Reading: LC zip Maximum matches 7-Zip `-mx=9` ratio at ~7x the
speed; method-93 zipx matches WinRAR's RAR5 ratio inside a ZIP
container; native `.lcp` Ultra (FAST-LZMA2, fixed codec by class,
BCJ-x86 on executables) now beats zipx on ratio (25.40% vs 26.68%)
at comparable speed.

Round-2 re-measures (same day): libdeflate 1.24→1.27 + hardware
CRC32 took zip Maximum/Ultra 57→~100 MiB/s at identical ratio;
zipx L19/windowLog≤23 was neutral (~27-29 MiB/s). Native retune
(FAST-LZMA2 L8/L10 fixed-by-class, gate by FL2 jobs, thread-local
zstd contexts): lcp Ultra 25.27%@3.7 MiB/s → 25.40%@21.8 MiB/s
(5.9x faster, acceptance gate ≤25.5% and ≥10 MiB/s met). Persistent
overlapped IO handles landed the same round; effect within noise
on this CPU-bound corpus (no regression, integrity unchanged).

Round-3 (same day): delta distance auto-pick by sample entropy
(format v3; v2 archives still readable), BCJ by dominant class
(continuation chunks included), Ultra dict 128 MiB/chunk 64 MiB,
Maximum dict 64/chunk 32. Measured on this corpus: ≈neutral
(25.40%→25.38%, 21.8→22.5 MiB/s) — kept as principled wins with
no regression; the remaining gap to 7z-solid is chunk-boundary
loss + match-finder quality (BCJ2 and solid super-chunks are the
next levers). External ceiling reference (single timed probes,
not bench cells): zpaqfranz default config 27.9% in ~1.5 s;
upstream `-715 -m5` context mixing 23.03% in 188 s — the ratio
ceiling of this corpus class, at ~100x the cost. The bench now
carries a presence-guarded zpaqfranz default cell.

### Multi-drive (same day, `-DataDrive`)

Same corpus regenerated per volume; ratios identical everywhere
(compression is CPU-bound). Extraction is where disks differ —
zipx extract: C: NVMe 641 MiB/s, E: SATA SSD 803 MiB/s, F: HDD
350 MiB/s; lcp extract ~390-410 MiB/s on all three (page-cache
assisted after warmup runs). Full per-drive CSVs:
`E:\LightCompressorBench-medium\`, `F:\LightCompressorBench-medium\`.

### Corpus matrix — `scripts\test_corpus_matrix.ps1`

2026-12-26: **FAIL=0**. All external fixtures PASS (lcp, zip, tar,
gz, tar.gz, tgz, zst, tar.zst, lz4, tar.lz4, bz2, tar.bz2, xz,
tar.xz, rar, cab single-file, iso, zipx/PPMd, 001 split, 7z, lzma)
and all self-write rows PASS with external-reader checks where a
stock reader exists (w-zip, w-7z, w-cab, w-tar, w-tar.gz, w-tar.bz2,
w-tar.xz, w-tar.zst, w-tar.lz4, w-tar.br, w-gz, w-bz2, w-xz, w-zst,
w-lz4, w-br). SKIP: tz/z/lzh/lz (no creator on this machine),
br external (no stock creator; covered by w-br).

### ZIP chain torture — `scripts\test_zip_chain.ps1`

2026-12-26: **ZIP_CHAIN_OK**. Diverse corpus (50 files, 7.33 MiB:
20 text/10 ext, 10 music/5 ext, 10 images/5 ext, 10 data/5 ext)
through zip → 7z → tar.xz → lcp → zipx → zip, SHA256-tree verified
after every hop.

| Hop | Bytes | Ratio | Tree hash |
|---|---|---|---|
| seed.zip | 3,669,704 | 47.76% | PASS |
| hop1.7z | 3,267,904 | 42.53% | PASS |
| hop2.tar.xz | 3,266,168 | 42.51% | PASS |
| hop3.lcp | 3,589,094 | 46.71% | PASS |
| hop4.zipx | 3,570,311 | 46.47% | PASS |
| hop5.zip | 3,613,579 | 47.03% | PASS |

### Gates (2026-12-26)

- `scripts\build.bat`: `TEST_OK 11 checks`, `SELFTEST_OK 75 checks`,
  `BUILD_OK`.
- `scripts\test_installer.ps1`: `TEST_INSTALLER_OK` (sandboxed).

## Applied but NOT yet measured (do not quote as gains)

As of 2026-12-26 the tree contains, pending a fresh bench run:
nothing performance-shaped — libdeflate 1.27/CRC32, zipx tuning,
FAST-LZMA2 native retune and IO handles are all measured above.
Main-window toolbar polish (compact 32px buttons, system-accent
colors) is visual-only and was screenshot-verified 2026-12-26.
Expected gains from research reports become claims only after
`bench_zip.ps1` re-runs green and this table is updated with its
output.

## Known gaps / next optimization targets

1. Native `.lcp` further tuning: BCJ2 four-stream filter for
   Executable chunks, solid super-chunks for very large inputs,
   per-archive dictionaries for many-tiny-files corpora — only with
   a bench proving the gain first. (Delta distance auto-pick and
   class-based BCJ already landed in round 3.)
2. Spanned multi-cabinet CAB reading; ISO writing; BCJ/Delta
   filters via method-95 XZ entries (research complete, not
   implemented).
3. Single-huge-file ZIP entry speed (pigz-style chunked deflate)
   if profiled hot; our own `.7z` writer speed/ratio cell in
   `bench_zip.ps1` (currently only interop-verified).

## How to update this file

After any change touching codecs, containers, profiles or I/O:
run the full gate, then `test_corpus_matrix.ps1`,
`test_zip_chain.ps1` and `bench_zip.ps1`; copy the new numbers
into the tables above with the date and corpus description;
move superseded measured rows out (keep the correction notes);
update `docs\formats-support.md` if support changed. A claim
without a dated harness row here is not a claim.
