# ext4mac: read and write support for ext4 mac

**ext4mac** allows your Mac to mount Linux ext2 / ext3 / ext4 drives in read only or read and write mode

If you have a Micro SD card or USB drive from a Linux device like a **Raspberry Pi**, **Steam Deck**, **3D printer**, **Linux PC**, or **NAS**, macOS normally cannot open it. ext4mac automatically detects your drive, mounts it, and displays it right on your **Desktop** and in **Finder**—just like any normal USB flash drive.

No restart required. No disabling System Integrity Protection (SIP). No kernel extensions.

> **Disclaimer:** I built this tool for my own use and decided to share it with everyone who might find it helpful. It was created with AI-assisted "vibe coding"; I am not a filesystem expert, and the code has not been audited or reviewed by filesystem experts. Because it interacts directly with block devices, bugs could cause data loss or filesystem corruption. If you only need to inspect or copy files, use **Read-Only mode**. Always back up your drives before use and proceed at your own risk.

---

## Quick Start

### Step 1: Install FUSE-T (One-Time Setup)
ext4mac uses **FUSE-T**, a lightweight, kext-less helper that lets macOS access Linux filesystems without modifying system security.

If you have [Homebrew](https://brew.sh), open **Terminal** and run:
```bash
brew install --cask fuse-t
```
*Don't have Homebrew? Download and install the package installer directly from [fuse-t.org](https://www.fuse-t.org).*

### Step 2: Install ext4mac

**Option A — From a prebuilt release tarball:**
Extract the release archive, open **Terminal** in the extracted `ext4mac` folder, and run:
```bash
tar -xzf ext4mac-universal.tar.gz
cd ext4mac
sudo ./install.sh
```
*(If macOS Gatekeeper blocks the unsigned binaries, see [Code Signing & Gatekeeper](#code-signing--gatekeeper) below.)*

**Option B — From a source checkout:**
```bash
make all
sudo ./install.sh        # or: make install
```

During installation, you will be asked to choose a mode:
- `1) Read & Write mode` — full read/write access, formatting (`newfs_ext4`), and repair
- `2) Read-Only mode` — safe mode that mounts all drives read-only and blocks all writes, formatting, and repair (writes `mode=ro` to `/etc/ext4mac.conf`)

For non-interactive installs, pass `--rw` or `--ro` (for example `sudo ./install.sh --ro` or `make install MODE=ro`). You can re-run `sudo ./install.sh` anytime to switch modes.

### Step 3: Plug in Your Drive
Plug in your ext2, ext3, or ext4 Micro SD card or USB drive. It will appear on your Desktop and Finder sidebar within seconds.

---

## How It Works: Mount Modes

### 1. Read & Write Mode
When installed in **Read & Write** mode, plugged-in ext2, ext3, or ext4 drives mount read-write automatically:
- **Copy files to the drive**: Drag and drop pictures, music, code, or ROMs directly in Finder.
- **Edit & Delete**: Rename, modify, or delete files directly from your Mac.
- **Eject Safely**: Click the **⏏ Eject** icon next to the volume in Finder (or run `ext4ctl eject --all`) before unplugging.

### 2. Read-Only Mode (Write-Protected)
Recommended if you only want to read/copy files or want protection against accidental writes or bugs.

You can install ext4mac in **Read-Only mode** during `sudo ./install.sh` (choose option `2`, or pass `--ro`). In Read-Only installation mode (`/etc/ext4mac.conf` with `mode=ro`), ext4mac blocks all writes, formatting (`newfs_ext4`), and repairs at every layer—from the automount service and CLI down to the block device layer (`O_RDONLY` only).

Even in Read & Write installation mode, you can mount any individual drive read-only:
```bash
# Find your drive identifier (e.g., /dev/disk4s2)
diskutil list

# Mount it safely in read-only mode
sudo mount_ext4 -r /dev/disk4s2
```
In read-only mode, files can be viewed and copied to your Mac, but no files on the drive can be altered or erased.

---

## Features

- **Plug & Play**: Automatically detects when a Linux card/USB is inserted.
- **Finder & Desktop Integration**: Volumes show up with proper partition names (e.g. `SYSTEM`, `CONFIG`, `rootfs`, `boot`) and native Finder eject buttons.
- **Universal Compatibility**: Works on **macOS 15+** on both **Apple Silicon (M1/M2/M3/M4)** and **Intel** Macs.
- **Safe & Standards-Compliant**: Built on the `lwext4` engine. Supports ext4 extents, 64-bit block numbers, directory HTrees, metadata checksums, and JBD2 journaling recovery.

---

## Everyday Usage & Examples

### Finding Your Drive Identifier
If you want to check or manually mount a specific partition, list connected disks:
```bash
diskutil list
```
Linux drives typically show up as `Microsoft Basic Data` or `Linux` partitions under an external disk (for example `/dev/disk4s2`).

### Manual Mounting (Command Line)
*(Note: Accessing raw macOS disk device nodes `/dev/disk*` requires `sudo` privileges)*
```bash
# Mount automatically to /Volumes/<PartitionName>
sudo mount_ext4 /dev/disk4s2

# Mount to a specific folder
sudo mount_ext4 /dev/disk4s2 /Volumes/MySDCard

# Mount read-only
sudo mount_ext4 -r /dev/disk4s2 /Volumes/MySDCard

# Override the name displayed in Finder
sudo mount_ext4 -v "RaspberryPi" /dev/disk4s2

# Mount a raw Linux .img backup file (sudo not required for local files)
mount_ext4 backup.img /Volumes/BackupView
```

### Inspecting Drive Health & Metadata (Probe Mode)
To check volume details without mounting:
```bash
sudo mount_ext4 -p /dev/disk4s2
```
Example output:
```text
Filesystem Type : ext4
Volume Label    : SYSTEM
Volume UUID     : 8667facb-42cd-414b-9b83-54a26ee40c43
Block Size      : 4096 bytes
Total Size      : 29.80 GB (7811072 blocks)
Free Space      : 21.40 GB (5610240 blocks)
Inodes          : 1953792 total, 1953781 free (size: 256 bytes)
Status          : clean
Features        : has_journal filetype extents 64bit flex_bg sparse_super large_file huge_file dir_nlink extra_isize metadata_csum
Compatibility   : fully supported (read-write)
```

### Ownership and Metadata Options

```bash
sudo mount_ext4 --preserve-ids /dev/disk4s1 /Volumes/linux   # keep on-disk Linux UID/GID
sudo mount_ext4 --uid 1000 --gid 1000 /dev/disk4s1           # present + stamp given IDs
sudo mount_ext4 --no-apple-metadata /dev/disk4s1             # block .Spotlight-V100, ._*
sudo mount_ext4 --normalize-unicode /dev/disk4s1             # NFD lookups match NFC names
sudo mount_ext4 --partition 2 /dev/disk4                     # mount partition 2 of a disk image
sudo mount_ext4 --offset 1048576 image.img                   # mount a filesystem at a byte offset
```

By default, files are presented as the invoking/console user while new files keep Linux ownership (`0:0`) unless `--uid`/`--gid` is given.

### Formatting and Diagnostics

```bash
sudo newfs_ext4 -v MYVOL -t ext4 /dev/disk4s1  # format (also used by Disk Utility; disabled in Read-Only mode)
ext4ctl status                                 # list mounted ext4 volumes and active mode
ext4ctl mode                                   # show Read & Write vs Read-Only install mode
ext4ctl eject --all                            # flush and unmount all ext4 volumes
ext4ctl doctor                                 # installation health check
```

---

## ext4 Feature Support

| Feature | Status |
|---------|--------|
| extents, 64bit | Read/write |
| metadata_csum | Read/write |
| metadata_csum_seed | Read/write |
| has_journal (JBD2) | Recovered on mount, new metadata journaled |
| Extended attributes (`user.*`, `security.*`, `trusted.*`, `system.*`) | Read/write |
| sparse files (holes) | Read/write (holes never allocate blocks) |
| orphan_file (RO_COMPAT) | Not supported — automatic **read-only** fallback |
| bigalloc, verity (RO_COMPAT) | Not supported — read-only fallback |
| encrypt, casefold, inline_data, ea_inode (INCOMPAT) | Not supported — mount refused with feature name |
| 128-byte inodes | Supported (32-bit second timestamps, no nanosecond precision) |
| 256-byte inodes | Full nanosecond + post-2038 timestamps |

Run `mount_ext4 -p <device>` to print the exact feature set and whether the volume is fully supported, read-only only, or unsupported.

---

## Troubleshooting

- **Check installation & FUSE runtime:** Run `ext4ctl doctor` to verify FUSE-T/macFUSE, installed binaries, `ext4.fs`, and the LaunchDaemon.
- **Check active mode & mounts:** Run `ext4ctl status` and `ext4ctl mode`.
- **Inspect automount daemon logs:**
  ```bash
  log show --predicate 'subsystem == "com.ext4mac.automount"' --last 5m
  ```
- **Dirty filesystem warning in Read-Only mode:** Journal recovery does not run in read-only mode; repair or replay on Linux (or in Read & Write mode with `e2fsck`) before writing.
- **Gatekeeper blocks execution:** See [Code Signing & Gatekeeper](#code-signing--gatekeeper) below.

---

## Code Signing & Gatekeeper

Release binaries are **unsigned** (or only **ad-hoc signed** locally for the optional FSKit `.app`/`.appex`). There is no Apple Developer ID signature or notarization, so macOS Gatekeeper may refuse to run a downloaded release ("cannot be opened because the developer cannot be verified") and the background `ext4-automount` daemon may fail to launch.

The safest option is to **build from source** (`make dist`), since binaries you compile locally are not quarantined. If you want to run a downloaded build you trust, remove the quarantine flag after extracting (before or after install):

```bash
# On the extracted release folder (the one containing install.sh), before installing
xattr -dr com.apple.quarantine /path/to/extracted/ext4mac

# Or on the installed binaries, daemon, and filesystem bundle
sudo xattr -dr com.apple.quarantine /usr/local/bin/mount_ext4 \
    /usr/local/bin/ext4-automount /usr/local/bin/ext4.util \
    /usr/local/bin/ext4ctl /usr/local/bin/newfs_ext4 \
    /Library/Filesystems/ext4.fs /Library/LaunchDaemons/com.ext4mac.automount.plist
```

You can also allow a blocked binary under **System Settings → Privacy & Security → Security → "Open Anyway"**. To give self-built binaries a local ad-hoc signature, run `codesign --force --sign - <path>` on each, or set `CODESIGN_IDENTITY` when running `make dist`. Only bypass Gatekeeper for code you trust.

---

## Uninstallation

To remove ext4mac, stop the background service, and delete `/etc/ext4mac.conf`:
```bash
sudo ./uninstall.sh
```

---

## For Developers: Building from Source

### Prerequisites

- **Xcode Command Line Tools** — required for `clang`, `make`, and macOS system frameworks (`CoreFoundation`, `DiskArbitration`, `SystemConfiguration`, `IOKit`). Install with `xcode-select --install`. The `lwext4` engine is vendored in the repo.
- **[FUSE-T](https://www.fuse-t.org)** — runtime required for live FUSE mounting and `make test-live` (set `REQUIRE_FUSE=1 make test-live` to fail instead of skipping when FUSE is absent).
- **CMake** — required to build `lwext4/build/fs_test/lwext4-mkfs` before running `./test_driver.sh`, and for the alternative CMake build:
  ```bash
  cmake -S lwext4 -B lwext4/build -DCMAKE_BUILD_TYPE=Release && cmake --build lwext4/build -j
  ```
- **e2fsprogs** (optional) — `brew install e2fsprogs` lets `test_driver.sh` and `test_fuse_live.sh` cross-validate images with `e2fsck`; skipped if not installed.
- **Full Xcode + macOS 15.4+ SDK** (optional) — required only for `make fskit-app` / `make fskit-check`; skipped automatically if the FSKit SDK is unavailable.

### Building Universal Binaries

```bash
# Build native binaries + ext4.fs bundle
make all

# Build universal Mach-O binaries (arm64 + x86_64), binary tarball, and source tarball into dist/
make dist

# Build the macOS 15.4+ FSKit host app + .appex (ad-hoc signed, requires Xcode FSKit SDK)
make fskit-app
```

### Automated Testing & Benchmarks
```bash
./test_driver.sh
make test-asan
make test-live
make bench
```

### Architecture Overview

```text
+-------------------------------------------------------------------+
|                            macOS Finder                           |
|              (Desktop, Sidebar Locations, Eject Button)           |
+---------------------------------+---------------------------------+
                                  |
         +------------------------+------------------------+
         |                        |                        |
+--------v--------+     +---------v---------+     +--------v--------+
| FUSE-T / macFUSE|     |  ext4-automount   |     | ext4.fs/ext4.util|
|  (FUSE 2 API)   |     | (DiskArbitration) |     | (DiskArbitration)|
+--------+--------+     +---------+---------+     +--------+--------+
         |                        |                        |
         +------------------------+------------------------+
                                  |
                     +------------v------------+
                     |       mount_ext4        |  (plus ext4ctl / newfs_ext4)
                     +------------+------------+
                                  |
                     +------------v------------+   <--- optional FSKit (.appex)
                     |       ext4_core         |
                     |   & ext4_mode policy    |
                     +------------+------------+
                                  |
                     +------------v------------+
                     |      lwext4 Engine      |
                     |   (ext2 / ext3 / ext4)  |
                     +------------+------------+
                                  |
                     +------------v------------+
                     |     blockdev_mac.c      |
                     | (aligned bounce buffer) |
                     +------------+------------+
                                  |
               +------------------+------------------+
               |                                     |
+--------------v--------------+       +--------------v--------------+
|     Micro SD / USB Drive    |       |       Disk Image (.img)     |
|        /dev/rdiskXsY        |       |      (file / test mount)    |
+-----------------------------+       +-----------------------------+
```

---

## License

`ext4mac` is licensed under the **GNU General Public License v3.0** (see `LICENSE`).

Third-party components retain their original licenses and copyright notices:
- `lwext4`: BSD-2/3-Clause and GNU GPLv2-or-later (`lwext4/LICENSE` in the repository; `licenses/LICENSE.lwext4` in release tarballs).
- FUSE 2.x interface headers: GNU LGPLv2.1 (`include/fuse/COPYING.LIB` in the repository; `licenses/COPYING.LIB` in release tarballs).

Corresponding Source for binary releases (`dist/ext4mac-universal.tar.gz`) is packaged in `dist/ext4mac-source.tar.gz` (`make dist-source`) and available in this repository in accordance with GPLv3 §6.
