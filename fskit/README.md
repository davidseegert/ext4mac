# ext4mac FSKit backend (macOS 15.4+)

A native, sandbox-friendly ext4 backend built on Apple's **FSKit** framework,
sharing the same `ext4_core` C layer and `ext4_probe` superblock validator as
the FUSE frontend.

## Layout

```text
fskit/
  Ext4MacFSKitApp/
    main.m                        Minimal host app bundle
    Info.plist
  Ext4MacFSKitExtension/
    Ext4MacFileSystem.h/.m           FSUnaryFileSystem: probeResource / loadResource
    Ext4MacVolume.h/.m               Inode-backed FSVolume operations (RW, open/close, xattr, pathconf, statfs)
    Ext4MacItem.h/.m                 FSItem backed by stable ext4 inode + cached handle
    Ext4MacFSKitExtensionMain.swift  UnaryFileSystemExtension entry point
    Ext4MacFSKitExtension-Bridging-Header.h
    Info.plist                    EXAppExtensionAttributes (com.apple.fskit.fsmodule)
    Ext4MacFSKitExtension.entitlements
  build.sh                        Builds libExt4MacFSKit.dylib, Ext4MacFSKit.app/.appex, and runs test_fskit_volume
```

## Requirements

- macOS 15.4 or newer **SDK** to build (runtime FSKit ships with macOS 15.4+).
- Xcode Command Line Tools or full Xcode with the FSKit framework.

## Building & Testing (Open-Source Self-Build)

Because this is an open-source project without a paid Apple Developer account,
`fskit/build.sh` builds `build/fskit/Ext4MacFSKit.app` (embedding
`Contents/Extensions/Ext4MacFSKitExtension.appex`) and **ad-hoc signs** it by
default (`CODESIGN_IDENTITY="-"`).

```bash
make fskit-app        # or: ./fskit/build.sh
```

This produces:
- `build/fskit/libExt4MacFSKit.dylib`
- `build/fskit/Ext4MacFSKit.app` (with `Ext4MacFSKitExtension.appex`)
- Runs `tests/test_fskit_volume.m` and validates the modified image with `e2fsck -fn`.

## Enabling the Self-Built Extension Locally

macOS restricts the `com.apple.developer.fskit.fsmodule` entitlement for
third-party binaries unless signed with a provisioning profile or running with
SIP/AMFI developer overrides (`systemextensionsctl developer on` / `amfi_get_out_of_my_way`).
For normal Macs without a Developer ID + Apple entitlement approval, the FUSE
backend (`mount_ext4` with FUSE-T) remains the plug-and-play default.
