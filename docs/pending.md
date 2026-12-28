# Pending / doubts

Open items; nothing here is implemented or verified.

- `.lcp` encryption: design intent only (AES-256-GCM per chunk + encrypted index, PBKDF2-HMAC-SHA256 via CNG default; Argon2id vs PBKDF2 undecided). Code reserves the field (`passwordless`, `src\core\lc_api.h`); no password support today for `.lcp`, ZIP, 7z or RAR.
- `.lcp` multi-volume sets, resume-write and repair-scan: not implemented (single-volume v3 only).
- Virtual drive: read-only mount spike via WinFsp (GPLv3+FLOSS exception or paid licence) or Dokan (LGPL); licence decision is the gate. No custom kernel driver, ever, without a funded driver effort.
- Production sparse-package signing: build uses a self-signed dev certificate (`scripts\make-identity.ps1`); replace with Azure Artifact Signing for end-user machines. Until then unsigned registration needs Developer Mode/sideloading or a trusted signer.
- UX deferred: Create a new folder, Rename (F2), View as submenu. Not yet verified live: dark-theme capture, context-menu item hover highlight, mid-operation progress fill, rubber-band drag painting.
- Format gaps (clean unsupported errors today): spanned multi-cabinet CAB reading, ISO writing, ZIP encryption, PPMd writing; `.tz/.z/.lzh/.lz` deliberately unsupported.
- Performance candidates, none measured as gains: BCJ2 four-stream filter, solid super-chunks, per-archive dictionaries for many-tiny-files corpora, pigz-style chunked ZIP entry speed, own `.7z` writer bench cell.
