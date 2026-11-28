/**
 * @file  ext4_probe.h
 * @brief Ext2/3/4 filesystem detection, superblock parsing, and metadata inspection.
 */

#ifndef EXT4_PROBE_H_
#define EXT4_PROBE_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EXT4_FS_TYPE_UNKNOWN = 0,
    EXT4_FS_TYPE_EXT2 = 2,
    EXT4_FS_TYPE_EXT3 = 3,
    EXT4_FS_TYPE_EXT4 = 4
} ext4_fs_type_t;

typedef struct {
    ext4_fs_type_t fs_type;
    const char *fs_type_name; /* "ext2", "ext3", or "ext4" */
    char volume_name[17];     /* 16-char null-terminated volume label */
    char uuid_str[37];        /* Standard 36-char UUID string */
    uint8_t uuid_raw[16];     /* Raw 16-byte superblock UUID */
    uint32_t block_size;      /* 1024, 2048, 4096, etc. */
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t total_size_bytes;
    uint64_t free_size_bytes;
    uint32_t inode_size;
    uint32_t total_inodes;
    uint32_t free_inodes;
    bool is_clean;
    bool has_journal;
    bool has_extents;
    bool has_64bit;
    bool has_metadata_csum;
    bool used_backup_sb;      /* primary superblock missing; backup used */
    uint32_t feature_compat;  /* raw s_feature_compat */
    uint32_t feature_incompat;/* raw s_feature_incompat */
    uint32_t feature_ro_compat;/* raw s_feature_ro_compat */
    bool has_csum_seed;       /* metadata_csum_seed feature present */
} ext4_probe_info_t;

/**
 * @brief Parse a 1024-byte raw ext2/3/4 superblock buffer into ext4_probe_info_t.
 *
 * Does not perform GPT partition-label fallback; leaves volume_name empty if
 * the superblock label itself is empty.
 *
 * @param sb_1024 Pointer to the 1024-byte superblock.
 * @param info    Output struct to receive parsed metadata.
 * @return 0 on success, -ENODATA on magic mismatch, -EINVAL on invalid geometry.
 */
int ext4_probe_buffer(const uint8_t *sb_1024, ext4_probe_info_t *info);

/**
 * @brief Probe a block device or image file for an ext2/ext3/ext4 filesystem.
 *
 * @param path  Path to device (e.g. /dev/rdisk3s1) or image file.
 * @param info  Output struct to receive parsed metadata.
 * @return 0 on success (valid ext2/3/4 detected), negative error code otherwise.
 */
int ext4_probe_device(const char *path, ext4_probe_info_t *info);

/**
 * @brief Probe an ext filesystem starting at a byte offset inside a device/image.
 *
 * Useful for mounting a partition inside a whole-disk image. If the primary
 * superblock at offset+1024 is invalid, standard ext4 backup superblock
 * locations are tried and info->used_backup_sb is set.
 *
 * @param path   Path to device or image file.
 * @param offset Byte offset of the filesystem inside the file.
 * @param info   Output struct to receive parsed metadata.
 * @return 0 on success, negative error code otherwise.
 */
int ext4_probe_device_at(const char *path, uint64_t offset,
                         ext4_probe_info_t *info);

/**
 * @brief Find a 1-based partition in an MBR or GPT partition table.
 *
 * @param path       Path to whole-disk image/device.
 * @param part_num   1-based partition index.
 * @param out_offset Output byte offset of the partition.
 * @param out_size   Output size in bytes (may be 0 if unknown).
 * @return 0 on success, negative error code otherwise.
 */
int ext4_find_partition(const char *path, int part_num,
                        uint64_t *out_offset, uint64_t *out_size);

/**
 * @brief Print a human-readable summary of the probed ext filesystem.
 */
void ext4_probe_print(const ext4_probe_info_t *info);

/**
 * @brief Format feature bitmasks as a space-separated list of names.
 */
void ext4_probe_format_features(uint32_t compat, uint32_t incompat,
                                uint32_t ro_compat, char *buf, size_t max);

/**
 * @brief Check whether lwext4 can handle the probed filesystem.
 *
 * @param info       Probed filesystem info.
 * @param requires_ro Set true when only unsupported RO_COMPAT features exist.
 * @param reason     Output buffer for a human-readable explanation.
 * @param reason_max Size of the reason buffer.
 * @return true if mountable (possibly read-only), false if incompatible.
 */
bool ext4_probe_check_support(const ext4_probe_info_t *info, bool *requires_ro,
                              char *reason, size_t reason_max);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_PROBE_H_ */

