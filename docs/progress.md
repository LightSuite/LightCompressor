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
| LC zip Fast (libdeflate 1) | 68,696,382 | 42.82% | 827.7 MiB/s | PASS |
| LC zip Default (libdeflate 6) | 64,835,634 | 40.41% | 531.3 MiB/s | PASS |
| LC zip Maximum (libdeflate 12) | 62,971,560 | 39.25% | 100.5 MiB/s | PASS |
| LC zip Ultra (libdeflate 12) | 62,971,560 | 39.25% | 101.5 MiB/s | PASS |
| LC zipx Ultra (zstd method 93) | 42,805,331 | 26.68% | 27.3 MiB/s | PASS |
| LC lcp Ultra (native) | 40,531,962 | 25.27% | 3.5 MiB/s | PASS |
| 7-Zip zip -mx=5 | 63,460,330 | 39.56% | 121.1 MiB/s | PASS |
| 7-Zip zip -mx=9 | 62,913,185 | 39.22% | 14.7 MiB/s | PASS |
| 7-Zip 7z -mx=9 (reference) | 38,011,892 | 23.69% | 9.7 MiB/s | PASS |
| WinRAR rar -m5 (reference) | 42,852,996 | 26.71% | 52.6 MiB/s | PASS |

Correction (2026-12-26): earlier WinRAR "zip" rows in this table
were RAR5 artifacts — `Rar.exe` on this build silently writes RAR
format despite `-zip` (verified by magic bytes; sizes were
byte-identical to the RAR row). WinRAR's own ZIP writer is
GUI-only/Deflate-32 KiB per its docs, so the script now reports
WinRAR only as the RAR-format reference. Our ZIP-format peers are
7-Zip (deflate) and our own method-93 zipx.

Reading: LC zip Maximum matches 7-Zip `-mx=9` ratio at ~7x the
speed; method-93 zipx matches WinRAR's RAR5 ratio inside a ZIP
container; native `.lcp` Ultra ratio is good but its speed is the
worst in the table (retune pending, see below).

Round-2 re-measure (same day, after libdeflate 1.24→1.27, hardware
CRC32, zipx L19/windowLog≤23): zip Maximum/Ultra 57→~100 MiB/s at
identical ratio (+76%); Fast/Default within noise (+3%/+2%);
zipx unchanged (26.68%, ~27 MiB/s — L19 vs L22 is a wash at these
entry sizes). Native lcp untouched this round.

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
main-window toolbar polish (compact 32px buttons, system-accent
colors; visual only, verified by screenshot 2026-12-26). Everything
in the tables above is measured; expected gains from research
reports become claims only after `bench_zip.ps1` re-runs green and
this table is updated with its output.

## Known gaps / next optimization targets

1. Native `.lcp` Maximum/Ultra retune (research complete:
   FAST-LZMA2 solid-style encode, fixed codec-per-class instead of
   serial trials, ungated LZMA; acceptance: ≤25.5% at ≥10 MiB/s on
   the bench corpus).
2. I/O handle work (producer handle cache, persistent overlapped
   extract handles, shared overlapped archive reads).
3. Spanned multi-cabinet CAB reading; ISO writing; BCJ/Delta
   filters via method-95 XZ entries (research complete, not
   implemented).
4. Single-huge-file ZIP entry speed (pigz-style chunked deflate)
   if profiled hot.

## How to update this file

After any change touching codecs, containers, profiles or I/O:
run the full gate, then `test_corpus_matrix.ps1`,
`test_zip_chain.ps1` and `bench_zip.ps1`; copy the new numbers
into the tables above with the date and corpus description;
move superseded measured rows out (keep the correction notes);
update `docs\formats-support.md` if support changed. A claim
without a dated harness row here is not a claim.
