#!/bin/bash
# End-to-end integration test for mount_ext4 against a live FUSE mount.
# Skips cleanly when no FUSE runtime is installed (unless REQUIRE_FUSE=1).
set -euo pipefail

export EXT4MAC_CONFIG="/tmp/ext4mac_test_nonexistent.conf"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MOUNT_EXT4="$ROOT/build/bin/mount_ext4"
NEWFS="$ROOT/build/bin/newfs_ext4"
IMG="/tmp/ext4mac_live_test.img"
MP="/tmp/ext4mac_live_mnt"
MP_REAL="/private/tmp/ext4mac_live_mnt"
FUSE_PID=""

log() { echo "  -> $*"; }
fail() { echo "FAIL: $*" >&2; exit 1; }

cleanup() {
    set +e
    cd "$ROOT" 2>/dev/null || cd /
    if mount | grep -q "on $MP_REAL "; then
        umount "$MP" 2>/dev/null || umount -f "$MP" 2>/dev/null
    fi
    if [ -n "$FUSE_PID" ]; then
        kill "$FUSE_PID" 2>/dev/null
        wait "$FUSE_PID" 2>/dev/null
    fi
    rmdir "$MP" 2>/dev/null
    rm -f "$IMG"
}
trap cleanup EXIT INT TERM

# FUSE runtime detection
has_fuse=0
for lib in /usr/local/lib/libfuse-t.dylib /opt/homebrew/lib/libfuse-t.dylib \
           /usr/local/lib/libfuse.2.dylib /opt/homebrew/lib/libfuse.2.dylib \
           /usr/local/lib/libosxfuse.2.dylib /opt/homebrew/lib/libosxfuse.2.dylib; do
    if [ -f "$lib" ]; then has_fuse=1; break; fi
done

if [ "$has_fuse" -eq 0 ]; then
    if [ "${REQUIRE_FUSE:-0}" = "1" ]; then
        echo "FAIL: no FUSE runtime found (install with: brew install --cask fuse-t)" >&2
        exit 1
    fi
    echo "SKIP: no FUSE runtime installed (brew install --cask fuse-t); set REQUIRE_FUSE=1 to enforce"
    exit 0
fi

[ -x "$MOUNT_EXT4" ] || fail "missing $MOUNT_EXT4 (run make all)"
[ -x "$NEWFS" ] || fail "missing $NEWFS (run make all)"

echo "[test_fuse_live] Live FUSE end-to-end test"

dd if=/dev/zero of="$IMG" bs=1M count=32 status=none
"$NEWFS" -v LIVE -t ext4 "$IMG" >/dev/null
mkdir -p "$MP"

"$MOUNT_EXT4" -f "$IMG" "$MP" >/tmp/ext4mac_live_mount.log 2>&1 &
FUSE_PID=$!

mounted=0
for _ in $(seq 1 50); do
    if mount | grep -q "on $MP_REAL "; then mounted=1; break; fi
    sleep 0.1
done
[ "$mounted" -eq 1 ] || fail "mount did not appear (see /tmp/ext4mac_live_mount.log)"
log "mounted at $MP (PID $FUSE_PID)"

cd "$MP"

# Basic tools
printf 'hello live world\n' > hello.txt
tail -n 1 hello.txt | grep -q "hello live world"
cp hello.txt copy.txt
cmp -s hello.txt copy.txt

# Overwrite via mv
printf 'destination\n' > dst.txt
mv hello.txt dst.txt
grep -q "hello live world" dst.txt

# Hardlink + same-inode rename no-op + hardlink rename
ln dst.txt hard.txt
mv dst.txt hard.txt
cmp -s dst.txt hard.txt
mv hard.txt hard2.txt
cmp -s dst.txt hard2.txt

# Symlink
ln -s dst.txt link.txt
[ "$(readlink link.txt)" = "dst.txt" ]

chmod 640 dst.txt
touch -t 202001010000 touched.txt

# xattrs
xattr -w user.live "value123" dst.txt 2>/dev/null || fail "xattr write failed"
[ "$(xattr -p user.live dst.txt)" = "value123" ] || fail "xattr read mismatch"
xattr -l dst.txt | grep -q user.live
xattr -d user.live dst.txt

# Large directory
mkdir bigdir
for i in $(seq 1 300); do : > "bigdir/f_$i"; done
[ "$(ls bigdir | wc -l | tr -d ' ')" = "300" ]

# dd sparse-ish write
dd if=/dev/zero of=dd.bin bs=1024 count=64 status=none
[ "$(stat -f %z dd.bin)" = "65536" ]

# rsync
mkdir rsync_src && printf 'rsync data\n' > rsync_src/a.txt
rsync -a rsync_src/ rsync_dst/
cmp -s rsync_src/a.txt rsync_dst/a.txt

# Concurrent two-FD read/write check
python3 - <<'PY'
import os
path = "concurrent.txt"
with open(path, "w") as w:
    w.write("ABCDEFGH")
fd1 = os.open(path, os.O_RDWR)
fd2 = os.open(path, os.O_RDWR)
os.write(fd2, b"XY")
os.lseek(fd1, 0, os.SEEK_SET)
data = os.read(fd1, 8)
assert data == b"XYCDEFGH", data
os.close(fd1); os.close(fd2)
PY

cd "$ROOT"

umount "$MP"
for _ in $(seq 1 50); do
    if ! kill -0 "$FUSE_PID" 2>/dev/null; then break; fi
    sleep 0.1
done
wait "$FUSE_PID"
rc=$?
FUSE_PID=""
[ "$rc" -eq 0 ] || fail "mount_ext4 exited with $rc after unmount"

E2FSCK=""
for cand in /opt/homebrew/opt/e2fsprogs/sbin/e2fsck /usr/local/opt/e2fsprogs/sbin/e2fsck "$(command -v e2fsck 2>/dev/null || true)"; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then E2FSCK="$cand"; break; fi
done
if [ -n "$E2FSCK" ]; then
    "$E2FSCK" -fn "$IMG" >/dev/null
    log "e2fsck -fn passed"
fi

echo "[test_fuse_live] ALL LIVE FUSE CHECKS PASSED"
