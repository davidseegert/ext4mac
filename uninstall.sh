#!/bin/bash
set -e

echo "=================================================="
echo "          Uninstalling ext4mac Driver"
echo "=================================================="

# Unload daemon
if [ -f "/Library/LaunchDaemons/com.ext4mac.automount.plist" ]; then
    echo "Unloading auto-mount service..."
    sudo launchctl bootout system/com.ext4mac.automount 2>/dev/null || \
        sudo launchctl unload /Library/LaunchDaemons/com.ext4mac.automount.plist 2>/dev/null || true
    sudo rm -f /Library/LaunchDaemons/com.ext4mac.automount.plist
fi

# Remove binaries
PREFIX="/usr/local/bin"
echo "Removing binaries from $PREFIX..."
sudo rm -f "$PREFIX/mount_ext4" "$PREFIX/ext4-automount" "$PREFIX/ext4.util" "$PREFIX/newfs_ext4" "$PREFIX/ext4ctl"

# Remove filesystem bundle
if [ -d "/Library/Filesystems/ext4.fs" ]; then
    echo "Removing /Library/Filesystems/ext4.fs..."
    sudo rm -rf /Library/Filesystems/ext4.fs
fi

# Remove system configuration
if [ -f "/etc/ext4mac.conf" ]; then
    echo "Removing /etc/ext4mac.conf..."
    sudo rm -f /etc/ext4mac.conf
fi

echo "=================================================="
echo "         ext4mac Uninstalled Successfully"
echo "=================================================="

