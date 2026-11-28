/**
 * @file  ext4_fuse.h
 * @brief FUSE interface implementation for ext2/ext3/ext4 on macOS.
 */

#ifndef EXT4_FUSE_H_
#define EXT4_FUSE_H_

#define FUSE_USE_VERSION 29

#include <fuse/fuse.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *device_path;
    const char *mount_point;
    const char *volume_name;
    bool read_only;
    bool force_rw;
    bool debug;
    bool foreground;
    uid_t uid_override;
    gid_t gid_override;
    bool use_id_override;   /* present on-disk IDs as uid/gid_override */
    bool write_id_override; /* stamp uid/gid_override on newly created files */
    bool block_apple_junk;  /* reject macOS metadata clutter (.Spotlight-V100, ._*) */
    bool normalize_nfc;     /* normalize macOS NFD paths to UTF-8 NFC */
    uint64_t part_offset;   /* byte offset of the filesystem within the image */
    uint64_t part_size;     /* bytes; 0 = to end of image */
} ext4_fuse_config_t;

/**
 * @brief Initialize and start the FUSE loop for the ext4 driver.
 *
 * @param config Configuration options.
 * @param argc   Standard argc from main.
 * @param argv   Standard argv from main.
 * @return Exit status from fuse_main.
 */
int ext4_fuse_main(ext4_fuse_config_t *config, int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_FUSE_H_ */

