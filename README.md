# cpm

`cpm` is a small, fast native package manager for Core7 and other minimal
Unix-like systems. It uses a compact `CPM1PKG` binary format and installs
regular files without spawning `tar`, `gzip` or a helper process.

## Build and test

```sh
make
make check

build/cpm pack NAME VERSION STAGE OUTPUT.cpm
build/cpm --root ROOT install OUTPUT.cpm
build/cpm --root ROOT list
build/cpm --root ROOT verify NAME
build/cpm --root ROOT remove NAME
```

For a static Core7 target:

```sh
make target CORE7_CC=/path/to/core7/toolchain/scripts/core7-cc
```

## Design

- Package records are little-endian and sorted during creation.
- Install writes each file to a same-directory temporary file, then renames it.
- Paths are checked for absolute names, `.` and `..` traversal.
- Existing files and files owned by another package are not overwritten.
- Installed state is line-oriented and human-readable; no database dependency.
- The v0.1 checksum is fast FNV-1a 64-bit. It is for corruption detection,
  not a signature or trust boundary.

Recommended target layout:

| Path | Role |
| --- | --- |
| `/var/cache/cpm/packages` | disposable downloaded package cache |
| `/var/db/cpm/installed` | authoritative package manifests and ownership |
| `/etc/cpm/repositories` | repository configuration |
| `/var/lib/cpm/repo` | optional durable offline repository |

Core7 currently generates its local repository at `dist/cpm/repo` and packages
all selected OpenBSD ports from the main operating-system repository.

## Roadmap

The next format revision should add signed repository indexes, dependencies,
cryptographic hashes, symlink policy and repository fetching while preserving
the `CPM1PKG` reader for existing bootstrap images.
