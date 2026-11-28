#!/bin/bash
# Builds the FSKit extension dylib, self-built .app + .appex bundle (ad-hoc signed),
# and runs the FSKit volume unit test when the macOS 15.4+ FSKit SDK is available.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/fskit"
EXT="$ROOT/fskit/Ext4MacFSKitExtension"
APP_SRC="$ROOT/fskit/Ext4MacFSKitApp"
SIGN_ID="${CODESIGN_IDENTITY:--}"

if ! echo 'import FSKit' | xcrun swiftc -typecheck - >/dev/null 2>&1; then
    echo "SKIP: FSKit SDK not available (requires macOS 15.4+ SDK)"
    exit 0
fi

mkdir -p "$OUT"

CFLAGS="-O2 -Wall -Wextra -fobjc-arc \
        -D_FILE_OFFSET_BITS=64 -I$ROOT/include -I$ROOT/lwext4/include -I$EXT"

for src in Ext4MacItem Ext4MacVolume Ext4MacFileSystem; do
    clang -c $CFLAGS "$EXT/$src.m" -o "$OUT/$src.o"
done

clang -c -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 \
    -I"$ROOT/include" -I"$ROOT/lwext4/include" \
    "$ROOT/src/ext4_core.c" -o "$OUT/ext4_core.o"
clang -c -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 \
    -I"$ROOT/include" -I"$ROOT/lwext4/include" \
    "$ROOT/src/ext4_probe.c" -o "$OUT/ext4_probe.o"
clang -c -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 \
    -I"$ROOT/include" -I"$ROOT/lwext4/include" \
    "$ROOT/src/ext4_mode.c" -o "$OUT/ext4_mode.o"
clang -c -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 \
    -I"$ROOT/include" -I"$ROOT/lwext4/include" \
    "$ROOT/src/blockdev_mac.c" -o "$OUT/blockdev_mac.o"

# 1. Shared dylib for linking/smoke checks
clang -dynamiclib $CFLAGS \
    "$OUT/Ext4MacItem.o" "$OUT/Ext4MacVolume.o" "$OUT/Ext4MacFileSystem.o" \
    "$OUT/ext4_core.o" "$OUT/ext4_probe.o" "$OUT/ext4_mode.o" "$OUT/blockdev_mac.o" \
    "$ROOT/build/liblwext4.a" \
    -framework FSKit -framework Foundation -framework CoreFoundation \
    -framework DiskArbitration -lpthread \
    -o "$OUT/libExt4MacFSKit.dylib"

echo "FSKit extension compiled and linked: $OUT/libExt4MacFSKit.dylib"

# 2. Build .app + .appex bundle (open-source self-build, ad-hoc signed by default)
# Stage on /tmp (APFS) so external/exFAT volumes do not inject ._* AppleDouble files
# that break codesign.
if [ "${BUILD_FSKIT_APP:-1}" = "1" ]; then
    STAGE="$(mktemp -d /tmp/ext4macfskit.XXXXXX)"
    trap 'rm -rf "$STAGE"' EXIT

    APP_STAGE="$STAGE/Ext4MacFSKit.app"
    APPEX_STAGE="$APP_STAGE/Contents/Extensions/Ext4MacFSKitExtension.appex"
    mkdir -p "$APP_STAGE/Contents/MacOS" "$APPEX_STAGE/Contents/MacOS"

    cp "$APP_SRC/Info.plist" "$APP_STAGE/Contents/Info.plist"
    cp "$EXT/Info.plist" "$APPEX_STAGE/Contents/Info.plist"

    clang -O2 -Wall -Wextra -fobjc-arc \
        "$APP_SRC/main.m" \
        -framework FSKit -framework Foundation \
        -o "$APP_STAGE/Contents/MacOS/Ext4MacFSKitApp"

    # Build the appex executable using Swift UnaryFileSystemExtension entry point
    # bridged to our Objective-C Ext4MacFileSystem/Ext4MacVolume/Ext4MacItem classes.
    swiftc -O -parse-as-library \
        -import-objc-header "$EXT/Ext4MacFSKitExtension-Bridging-Header.h" \
        -I"$ROOT/include" -I"$ROOT/lwext4/include" -I"$EXT" \
        "$EXT/Ext4MacFSKitExtensionMain.swift" \
        "$OUT/Ext4MacItem.o" "$OUT/Ext4MacVolume.o" "$OUT/Ext4MacFileSystem.o" \
        "$OUT/ext4_core.o" "$OUT/ext4_probe.o" "$OUT/ext4_mode.o" "$OUT/blockdev_mac.o" \
        "$ROOT/build/liblwext4.a" \
        -framework FSKit -framework ExtensionFoundation -framework Foundation \
        -framework CoreFoundation -framework DiskArbitration -lpthread \
        -Xlinker -e -Xlinker _EXExtensionMain \
        -o "$APPEX_STAGE/Contents/MacOS/Ext4MacFSKitExtension" 2>/dev/null || {
            swiftc -O -parse-as-library \
                -import-objc-header "$EXT/Ext4MacFSKitExtension-Bridging-Header.h" \
                -I"$ROOT/include" -I"$ROOT/lwext4/include" -I"$EXT" \
                "$EXT/Ext4MacFSKitExtensionMain.swift" \
                "$OUT/Ext4MacItem.o" "$OUT/Ext4MacVolume.o" "$OUT/Ext4MacFileSystem.o" \
                "$OUT/ext4_core.o" "$OUT/ext4_probe.o" "$OUT/ext4_mode.o" "$OUT/blockdev_mac.o" \
                "$ROOT/build/liblwext4.a" \
                -framework FSKit -framework ExtensionFoundation -framework Foundation \
                -framework CoreFoundation -framework DiskArbitration -lpthread \
                -o "$APPEX_STAGE/Contents/MacOS/Ext4MacFSKitExtension"
        }

    find "$APP_STAGE" -exec xattr -c {} + 2>/dev/null || true
    codesign --force --sign "$SIGN_ID" \
        --entitlements "$EXT/Ext4MacFSKitExtension.entitlements" \
        "$APPEX_STAGE" 2>/dev/null || codesign --force --sign "$SIGN_ID" "$APPEX_STAGE"
    codesign --force --sign "$SIGN_ID" "$APP_STAGE"
    codesign --verify --deep "$APP_STAGE"

    rm -rf "$OUT/Ext4MacFSKit.app"
    COPYFILE_DISABLE=1 ditto --norsrc "$APP_STAGE" "$OUT/Ext4MacFSKit.app"
    find "$OUT/Ext4MacFSKit.app" -name '._*' -delete 2>/dev/null || true
    echo "FSKit app bundle built (signed with '$SIGN_ID'): $OUT/Ext4MacFSKit.app"
fi

# 3. Run in-process FSKit volume functional test + e2fsck cross-validation
if [ -x "$ROOT/build/bin/newfs_ext4" ] && [ -f "$ROOT/tests/test_fskit_volume.m" ]; then
    clang $CFLAGS \
        "$ROOT/tests/test_fskit_volume.m" \
        "$OUT/Ext4MacItem.o" "$OUT/Ext4MacVolume.o" "$OUT/Ext4MacFileSystem.o" \
        "$OUT/ext4_core.o" "$OUT/ext4_probe.o" "$OUT/ext4_mode.o" "$OUT/blockdev_mac.o" \
        "$ROOT/build/liblwext4.a" \
        -framework FSKit -framework Foundation -framework CoreFoundation \
        -framework DiskArbitration -lpthread \
        -o "$OUT/test_fskit_volume"

    FSKIT_IMG="/tmp/test_fskit_vol.img"
    rm -f "$FSKIT_IMG"
    dd if=/dev/zero of="$FSKIT_IMG" bs=1M count=16 status=none
    EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf "$ROOT/build/bin/newfs_ext4" -v FSKITVOL -t ext4 "$FSKIT_IMG" >/dev/null
    EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf "$OUT/test_fskit_volume" "$FSKIT_IMG"

    for cand in /opt/homebrew/opt/e2fsprogs/sbin/e2fsck /usr/local/opt/e2fsprogs/sbin/e2fsck "$(command -v e2fsck 2>/dev/null || true)"; do
        if [ -n "$cand" ] && [ -x "$cand" ]; then
            "$cand" -fn "$FSKIT_IMG" >/dev/null
            echo "  -> FSKit e2fsck -fn passed"
            break
        fi
    done
    rm -f "$FSKIT_IMG"
fi
