# Progress and measured results

Living dated record of measured support, speeds and ratios. Numbers are copied from harness output only - never from memory; a claim without a dated row here is not a claim. Update procedure: `skills\lightcompressor-qa\SKILL.md` § Progress record. Format truth table: `docs\formats-support.md` (normative).
Pre-purge original (complete, 2026-12-27): `docs\history\progress-pre-purge-2026-12-27.md`.

## Support summary (2026-12-26)

Read+write: `.lcp`, `.zip`, `.zipx`, `.7z`, `.tar`, `.gz`, `.bz2`, `.xz`, `.zst`, `.lz4`, `.br`, `.tar.gz/.tgz`, `.tar.bz2`, `.tar.xz`, `.tar.zst`, `.tar.lz4`, `.tar.br`, `.cab` (MSZIP). Read-only: `.rar` (UnRAR, no password support), `.lzma`, `.iso` (ISO9660/Joliet/Rock Ridge), split-volume sets, ZIP entries with methods 0/8/14/93/98. Not supported (clean errors): `.tz/.z/.lzh/.lz`, RAR writing (proprietary), spanned multi-cabinet CAB, ISO writing, ZIP encryption, PPMd writing.

## Latest measured results

### ZIP benchmark — `scripts\bench_zip.ps1` (medium tier)

2026-12-26, dev machine, corpus 61 files / 153 MiB (text 46, wav 30, random 28, images 24, exe/dll 23, misc 2 MiB), median of 3 after warmup; every archive SHA256-tree-verified before its row (`BENCH_ZIP_OK`).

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

Correction (2026-12-26): earlier WinRAR "zip" rows were RAR5 artifacts (`Rar.exe` writes RAR despite `-zip` on this build, verified by magic); WinRAR is reported only as the RAR-format reference.

- 2026-12-26 external ceiling (single timed probes, not bench cells): zpaqfranz default 27.9% in ~1.5 s; upstream `-715 -m5` context mixing 23.03% in 188 s — corpus-class ratio ceiling at ~100× cost; bench carries a presence-guarded zpaqfranz default cell.
- 2026-12-26 multi-drive (`-DataDrive`, same corpus per volume; ratios identical, CPU-bound): zipx extract NVMe 641 MiB/s, SATA SSD 803 MiB/s, HDD 350 MiB/s; lcp extract ~390–410 MiB/s on all three.

### Corpus matrix — `scripts\test_corpus_matrix.ps1`

2026-12-26: **FAIL=0**. All external fixtures PASS (lcp, zip, tar, gz, tar.gz, tgz, zst, tar.zst, lz4, tar.lz4, bz2, tar.bz2, xz, tar.xz, rar, cab single-file, iso, zipx/PPMd, 001 split, 7z, lzma) and all self-write rows PASS with external-reader checks where a stock reader exists. SKIP: tz/z/lzh/lz (no creator), br external (no stock creator; covered by w-br).

### ZIP chain torture — `scripts\test_zip_chain.ps1`

2026-12-26: **ZIP_CHAIN_OK**. 50 files / 7.33 MiB through zip → 7z → tar.xz → lcp → zipx → zip, SHA256-tree verified after every hop (47.76% / 42.53% / 42.51% / 46.71% / 46.47% / 47.03%).

### Gates (2026-12-26)

- `scripts\build.bat`: `TEST_OK 11 checks`, `SELFTEST_OK 75 checks`, `BUILD_OK`.
- `scripts\test_installer.ps1`: `TEST_INSTALLER_OK` (sandboxed).

## Applied but NOT yet measured

As of 2026-12-26: nothing performance-shaped pending measurement. Expected gains become claims only after a fresh green `bench_zip.ps1` run copied here with its date.

- 2026-12-26 toolbar polish (compact 32px buttons, system-accent colors): visual-only, screenshot-verified; no performance claim.
