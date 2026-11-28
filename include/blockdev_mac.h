/**
 * @file  blockdev_mac.h
 * @brief macOS block device adapter for lwext4 (supports /dev/rdisk* and .img files)
 */

#ifndef BLOCKDEV_MAC_H_
#define BLOCKDEV_MAC_H_

#include <ext4_config.h>
#include <ext4_blockdev.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize a macOS block device context.
 *
 * @param path       Path to device (e.g. /dev/rdisk2s1) or image file.
 * @param read_only  True if device should be opened read-only.
 * @return Pointer to struct ext4_blockdev, or NULL on error.
 */
struct ext4_blockdev *blockdev_mac_create(const char *path, bool read_only);

/**
 * @brief Initialize a block device limited to a byte slice (partition) of a file/device.
 *
 * @param path        Path to device or whole-disk image.
 * @param read_only   True if device should be opened read-only.
 * @param part_offset Byte offset of the slice start.
 * @param part_size   Slice size in bytes (0 means "until end of file").
 * @return Pointer to struct ext4_blockdev, or NULL on error.
 */
struct ext4_blockdev *blockdev_mac_create_slice(const char *path, bool read_only,
                                                uint64_t part_offset,
                                                uint64_t part_size);

/**
 * @brief Destroy and free the macOS block device context.
 *
 * @param bdev Pointer to blockdev returned by blockdev_mac_create.
 */
void blockdev_mac_destroy(struct ext4_blockdev *bdev);

/**
 * @brief Get the underlying block size (sector size) of the device.
 */
uint32_t blockdev_mac_get_ph_bsize(struct ext4_blockdev *bdev);

/**
 * @brief Get the total size of the device in bytes.
 */
uint64_t blockdev_mac_get_total_size(struct ext4_blockdev *bdev);

/**
 * @brief Flush OS buffers to physical storage (F_FULLFSYNC / fsync).
 */
int blockdev_mac_sync(struct ext4_blockdev *bdev);

#ifdef __cplusplus
}
#endif

#endif /* BLOCKDEV_MAC_H_ */

