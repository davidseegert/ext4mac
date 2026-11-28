#!/bin/bash
set -e

echo "=================================================="
echo "          Running ext4mac Driver Tests"
echo "=================================================="

# Build if needed
make all

export EXT4MAC_CONFIG="/tmp/ext4mac_test_nonexistent.conf"

echo "[Test 1/15] Testing CLI Help..."
build/bin/mount_ext4 --help > /dev/null
echo "  -> mount_ext4 --help OK"

echo "[Test 2/15] Testing Probe Detection (ext2, ext3, ext4) & CLI Arg Parsing..."
for fs in 2 3 4; do
    IMG="/tmp/test_probe_e${fs}.img"
    dd if=/dev/zero of="$IMG" bs=1M count=16 status=none
    lwext4/build/fs_test/lwext4-mkfs -i "$IMG" -b 1024 -e $fs > /dev/null
    build/bin/mount_ext4 -p "$IMG" > /dev/null
    build/bin/mount_ext4 -v /boot -p "$IMG" > /dev/null
    rc=0; build/bin/ext4.util -p "$IMG" > /dev/null || rc=$?; [ "$rc" -eq 255 ]
    rc=0; build/bin/ext4.util -p "$IMG" removable writable > /dev/null || rc=$?; [ "$rc" -eq 255 ]
    rc=0; build/bin/ext4.util -p removable readonly nosuid nodev "$IMG" > /dev/null || rc=$?; [ "$rc" -eq 255 ]
    rc=0; build/bin/ext4.util -k "$IMG" > /dev/null || rc=$?; [ "$rc" -eq 253 ]
    rm -f "$IMG"
    echo "  -> ext${fs} probing OK"
done

echo "[Test 3/15] Testing Direct Read/Write Operations (ext4)..."
clang -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include \
    tests/test_lwext4_rw.c src/blockdev_mac.c src/ext4_mode.c build/liblwext4.a \
    -o build/bin/test_lwext4_rw

IMG_RW="/tmp/test_rw_suite.img"
dd if=/dev/zero of="$IMG_RW" bs=1M count=32 status=none
lwext4/build/fs_test/lwext4-mkfs -i "$IMG_RW" -b 4096 -e 4 > /dev/null
build/bin/test_lwext4_rw "$IMG_RW"
rm -f "$IMG_RW"

echo "[Test 4/15] Testing FUSE Operations & Bug Regression Suite..."
clang -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include \
    tests/test_ext4_fuse.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c build/liblwext4.a \
    -lpthread -ldl -framework CoreFoundation -framework DiskArbitration -framework IOKit \
    -o build/bin/test_ext4_fuse

IMG_FUSE="/tmp/test_fuse_suite.img"
dd if=/dev/zero of="$IMG_FUSE" bs=1M count=32 status=none
lwext4/build/fs_test/lwext4-mkfs -i "$IMG_FUSE" -b 4096 -e 4 > /dev/null
build/bin/test_ext4_fuse "$IMG_FUSE"
rm -f "$IMG_FUSE"

echo "[Test 5/15] Testing per-device mount lock contention..."
IMG_LOCK="/tmp/test_lock_contention.img"
dd if=/dev/zero of="$IMG_LOCK" bs=1M count=1 status=none
build/bin/mount_ext4 --lock-test "$IMG_LOCK" > /tmp/test_lock_first.out 2>&1 &
LOCK_PID=$!
sleep 0.3
rc=0; build/bin/mount_ext4 --lock-test "$IMG_LOCK" > /tmp/test_lock_second.out 2>&1 || rc=$?
[ "$rc" -eq 3 ]
wait "$LOCK_PID"
[ $? -eq 0 ]
rm -f "$IMG_LOCK" /tmp/test_lock_first.out /tmp/test_lock_second.out
echo "  -> concurrent lock attempt rejected (exit 3) while first holds lock"

echo "[Test 6/15] Testing corruption fuzz harness (50 mutated images)..."
clang -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include \
    tests/test_corrupt_fuzz.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c build/liblwext4.a \
    -lpthread -ldl -framework CoreFoundation -framework DiskArbitration \
    -o build/bin/test_corrupt_fuzz

IMG_FUZZ="/tmp/test_fuzz_base.img"
dd if=/dev/zero of="$IMG_FUZZ" bs=1M count=16 status=none
lwext4/build/fs_test/lwext4-mkfs -i "$IMG_FUZZ" -b 1024 -e 4 > /dev/null
build/bin/test_corrupt_fuzz "$IMG_FUZZ"
rm -f "$IMG_FUZZ"

echo "[Test 7/15] Testing ext4ctl management CLI..."
build/bin/ext4ctl --help > /dev/null
build/bin/ext4ctl status > /dev/null
build/bin/ext4ctl mode > /dev/null
rc=0; build/bin/ext4ctl doctor > /dev/null || rc=$?; [ "$rc" -eq 0 ] || [ "$rc" -eq 3 ]
echo "  -> ext4ctl help/status/mode/doctor OK"

echo "[Test 8/15] Testing newfs_ext4 formatter..."
IMG_NEW="/tmp/test_newfs.img"
dd if=/dev/zero of="$IMG_NEW" bs=1M count=16 status=none
build/bin/newfs_ext4 -v "TESTVOL" -t ext4 "$IMG_NEW" > /dev/null
PROBE_OUT="$(build/bin/mount_ext4 -p "$IMG_NEW")"
echo "$PROBE_OUT" | grep -q "ext4"
echo "$PROBE_OUT" | grep -q "TESTVOL"
E2FSCK_NEW=""
for cand in /opt/homebrew/opt/e2fsprogs/sbin/e2fsck /usr/local/opt/e2fsprogs/sbin/e2fsck "$(command -v e2fsck 2>/dev/null || true)"; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then E2FSCK_NEW="$cand"; break; fi
done
if [ -n "$E2FSCK_NEW" ]; then
    "$E2FSCK_NEW" -fn "$IMG_NEW" > /dev/null
fi
rm -f "$IMG_NEW"
echo "  -> newfs_ext4 formatted image probes as ext4 with label TESTVOL"

echo "[Test 9/15] Testing randomized POSIX stress + e2fsck cross-validation..."
clang -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include \
    tests/test_stress_fsck.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c build/liblwext4.a \
    -lpthread -ldl -framework CoreFoundation -framework DiskArbitration -framework IOKit \
    -o build/bin/test_stress_fsck

IMG_STRESS="/tmp/test_stress_suite.img"
dd if=/dev/zero of="$IMG_STRESS" bs=1M count=64 status=none
build/bin/newfs_ext4 -v STRESS -t ext4 "$IMG_STRESS" > /dev/null
build/bin/test_stress_fsck "$IMG_STRESS"
E2FSCK=""
for cand in /opt/homebrew/opt/e2fsprogs/sbin/e2fsck /usr/local/opt/e2fsprogs/sbin/e2fsck "$(command -v e2fsck 2>/dev/null || true)"; do
    if [ -n "$cand" ] && [ -x "$cand" ]; then E2FSCK="$cand"; break; fi
done
if [ -n "$E2FSCK" ]; then
    "$E2FSCK" -fn "$IMG_STRESS" > /dev/null
    echo "  -> e2fsck -fn passed"
else
    echo "  -> e2fsck not installed locally; skipping cross-validation (CI runs it)"
fi
rm -f "$IMG_STRESS"

echo "[Test 10/15] Testing ext4.util verify/repair..."
IMG_UTIL="/tmp/test_util_fs.img"
dd if=/dev/zero of="$IMG_UTIL" bs=1M count=16 status=none
build/bin/newfs_ext4 -v UTIL -t ext4 "$IMG_UTIL" > /dev/null
rc=0; build/bin/ext4.util -v "$IMG_UTIL" > /dev/null || rc=$?; [ "$rc" -eq 253 ]
rc=0; build/bin/ext4.util -r "$IMG_UTIL" > /dev/null || rc=$?; [ "$rc" -eq 253 ]
rc=0; build/bin/ext4.util -y "$IMG_UTIL" > /dev/null || rc=$?; [ "$rc" -eq 253 ]

# Dirty image: clear VALID_FS, then the built-in lwext4 recovery must clean it.
python3 - "$IMG_UTIL" <<'PYC'
import sys
p = sys.argv[1]
with open(p, "r+b") as f:
    f.seek(1024 + 58)
    f.write(b"\x00\x00")
PYC
rc=0; EXT4_UTIL_DISABLE_E2FSCK=1 build/bin/ext4.util -r "$IMG_UTIL" > /dev/null || rc=$?; [ "$rc" -eq 253 ]
rc=0; EXT4_UTIL_DISABLE_E2FSCK=1 build/bin/ext4.util -v "$IMG_UTIL" > /dev/null || rc=$?; [ "$rc" -eq 253 ]

# Invalid CLI geometry must be rejected.
rc=0; build/bin/mount_ext4 -p --offset " -1" "$IMG_UTIL" > /dev/null 2>&1 || rc=$?; [ "$rc" -eq 1 ]
rc=0; build/bin/mount_ext4 -p --offset "abc" "$IMG_UTIL" > /dev/null 2>&1 || rc=$?; [ "$rc" -eq 1 ]
rc=0; build/bin/mount_ext4 -p --partition -1 "$IMG_UTIL" > /dev/null 2>&1 || rc=$?; [ "$rc" -eq 1 ]
rm -f "$IMG_UTIL"
echo "  -> ext4.util -v/-r/-y, dirty recovery, and CLI validation OK"

echo "[Test 11/15] Testing shared ext4_core layer..."
clang -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include \
    tests/test_ext4_core.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c build/liblwext4.a \
    -lpthread -framework CoreFoundation -framework DiskArbitration \
    -o build/bin/test_ext4_core
IMG_CORE="/tmp/test_core_suite.img"
dd if=/dev/zero of="$IMG_CORE" bs=1M count=32 status=none
build/bin/newfs_ext4 -v CORE -t ext4 "$IMG_CORE" > /dev/null
build/bin/test_ext4_core "$IMG_CORE"
rm -f "$IMG_CORE"

echo "[Test 12/15] Testing JBD2 fault-injection crash consistency..."
clang -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include \
    tests/test_crash_consistency.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c build/liblwext4.a \
    -lpthread -framework CoreFoundation -framework DiskArbitration \
    -o build/bin/test_crash_consistency
IMG_CRASH="/tmp/test_crash_suite.img"
dd if=/dev/zero of="$IMG_CRASH" bs=1M count=32 status=none
build/bin/newfs_ext4 -v CRASH -t ext4 "$IMG_CRASH" > /dev/null
build/bin/test_crash_consistency "$IMG_CRASH"
rm -f "$IMG_CRASH"

echo "[Test 13/15] Testing FSKit extension build (skips without FSKit SDK)..."
./fskit/build.sh

echo "[Test 14/15] Verifying Apple Filesystem Bundle Structure..."
test -f fs_bundle/ext4.fs/Contents/Info.plist
test -f fs_bundle/ext4.fs/Contents/Resources/ext4.util
test -f fs_bundle/ext4.fs/Contents/Resources/mount_ext4
test -f fs_bundle/ext4.fs/Contents/Resources/newfs_ext4
echo "  -> Bundle structure verified OK"

echo "[Test 15/15] Testing Read-Only installation mode enforcement..."
RO_CONF="/tmp/ext4mac_test_ro.conf"
RW_CONF="/tmp/ext4mac_test_rw.conf"
BAD_CONF="/tmp/ext4mac_test_bad.conf"
IMG_RO="/tmp/ext4mac_test_ro.img"
printf 'mode=ro\n' > "$RO_CONF"
printf 'mode=rw\n' > "$RW_CONF"
printf 'mode=bogus\n' > "$BAD_CONF"

dd if=/dev/zero of="$IMG_RO" bs=1M count=16 status=none
build/bin/newfs_ext4 -v ROMODE -t ext4 "$IMG_RO" > /dev/null

EXT4MAC_CONFIG="$RO_CONF" build/bin/ext4ctl mode | grep -q "Read-Only"
EXT4MAC_CONFIG="$RW_CONF" build/bin/ext4ctl mode | grep -q "Read & Write"
EXT4MAC_CONFIG="$BAD_CONF" build/bin/ext4ctl mode 2>/dev/null | grep -q "Read-Only"

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/newfs_ext4 -v X -t ext4 "$IMG_RO" > /dev/null 2>&1 || rc=$?
[ "$rc" -ne 0 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/mount_ext4 -w "$IMG_RO" /tmp/ext4mac_ro_unused_mp > /dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/mount_ext4 -o rw "$IMG_RO" /tmp/ext4mac_ro_unused_mp > /dev/null 2>&1 || rc=$?
[ "$rc" -eq 1 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/ext4.util -r "$IMG_RO" > /dev/null 2>&1 || rc=$?
[ "$rc" -eq 252 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/ext4.util -y "$IMG_RO" > /dev/null 2>&1 || rc=$?
[ "$rc" -eq 252 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/ext4.util -v "$IMG_RO" > /dev/null 2>&1 || rc=$?
[ "$rc" -eq 253 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/ext4.util -p "$IMG_RO" > /dev/null 2>&1 || rc=$?
[ "$rc" -eq 255 ]

rc=0; EXT4MAC_CONFIG="$RO_CONF" build/bin/test_lwext4_rw "$IMG_RO" > /dev/null 2>&1 || rc=$?
[ "$rc" -ne 0 ]

bash -n install.sh uninstall.sh
rm -f "$IMG_RO" "$RO_CONF" "$RW_CONF" "$BAD_CONF"
echo "  -> Read-Only mode enforcement OK"

echo "=================================================="
echo "          ALL TESTS PASSED SUCCESSFULLY!          "
echo "=================================================="

