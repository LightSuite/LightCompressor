# Format support truth table

Verified by `scripts\test_corpus_matrix.ps1` (deterministic corpus:
20 images + 20 music WAVs + 20 docs = 60 files; per-format archives must
contain the full corpus, then list/test/extract + SHA256-compare).

| Extension | Read (list/test/extract) | Write | Notes |
|---|---|---|---|
| `.lcp` | Yes | Yes | Native format (parallel chunks) |
| `.zip` | Yes (store/deflate, ZIP64) | Yes | Encrypted entries and LZMA/BZip2/PPMd methods: clean unsupported error |
| `.tar` | Yes | No | |
| `.gz` | Single file | No | |
| `.tar.gz`, `.tgz` | Yes | No | |
| `.zst` | Single file | No | Vendored zstd streaming decoder |
| `.tar.zst` | Yes | No | bsdtar-style `./` entries normalized; entry `.`/`./` skipped |
| `.lz4` | Single file (LZ4 frame) | No | Internal decoder; linked + independent blocks |
| `.tar.lz4` | Yes | No | |
| `.bz2`, `.tar.bz2` | **No** | No | Sniffed; clean unsupported error, nothing extracted |
| `.xz`, `.tar.xz` | **No** | No | Sniffed; clean unsupported error |
| `.rar` | **No** | No | Sniffed; clean unsupported error |
| `.7z` | **No** | No | Sniffed; clean unsupported error |
| `.cab` | **No** | No | Clean unsupported error |
| `.iso` | **No** | No | Sniffed (CD001); clean unsupported error |
| `.zipx` | **No** (PPMd entries) | No | ZIP entries with unsupported methods fail cleanly |
| `.001` (split) | **No** | No | Clean unsupported error |
| `.tz`, `.z`, `.lzh`, `.lz` | No | No | No creator available to fixture-test; not associated |

Installer associations (`kAssocExts`, setup + shell_settings mirrors)
list **only** the Yes rows above: every offered extension really opens.
Re-run the matrix after any format change and update this table in the
same commit.
