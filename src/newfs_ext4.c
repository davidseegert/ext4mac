/**
 * @file  newfs_ext4.c
 * @brief macOS newfs_* style formatter for ext2/ext3/ext4 filesystems.
 */

#include "blockdev_mac.h"
#include "ext4_mode.h"

#include <ext4_mkfs.h>
#include <ext4_errno.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <errno.h>

#if defined(__APPLE__)
#include <stdlib.h>
#endif

#ifndef F_SET_EXT2
#define F_SET_EXT2 2
#define F_SET_EXT3 3
#define F_SET_EXT4 4
#endif

static void usage(const char *prog)
{
    printf("newfs_ext4 - create an ext2/ext3/ext4 filesystem\n\n");
    printf("Usage: %s [-v label] [-b block-size] [-t ext2|ext3|ext4] "
           "<device|image>\n\n", prog);
    printf("  -v <label>    Volume label (max 16 bytes)\n");
    printf("  -b <size>     Block size: 1024, 2048 or 4096 (default 4096)\n");
    printf("  -t <type>     Filesystem type: ext2, ext3 or ext4 (default ext4)\n");
}

int main(int argc, char **argv)
{
    const char *label = "";
    uint32_t block_size = 4096;
    int fs_type = F_SET_EXT4;
    int opt;

    while ((opt = getopt(argc, argv, "v:b:t:h")) != -1) {
        switch (opt) {
        case 'v':
            label = optarg;
            break;
        case 'b':
            block_size = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 't':
            if (strcmp(optarg, "ext2") == 0)
                fs_type = F_SET_EXT2;
            else if (strcmp(optarg, "ext3") == 0)
                fs_type = F_SET_EXT3;
            else if (strcmp(optarg, "ext4") == 0)
                fs_type = F_SET_EXT4;
            else {
                fprintf(stderr, "newfs_ext4: unsupported filesystem type '%s'\n", optarg);
                return 1;
            }
            break;
        case 'h':
            usage(argv[0]);
            return 0;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (optind >= argc) {
        fprintf(stderr, "newfs_ext4: missing device or image path\n\n");
        usage(argv[0]);
        return 1;
    }

    if (ext4_install_mode_is_read_only()) {
        fprintf(stderr,
                "newfs_ext4: formatting refused because ext4mac is installed in Read-Only mode (%s).\n"
                "Re-run install.sh and select Read & Write mode to enable formatting.\n",
                ext4_install_mode_config_path());
        return 1;
    }

    const char *dev = argv[optind];

    if (block_size != 1024 && block_size != 2048 && block_size != 4096) {
        fprintf(stderr, "newfs_ext4: invalid block size %u\n", block_size);
        return 1;
    }

    if (strlen(label) > 16)
        fprintf(stderr, "newfs_ext4: warning: label truncated to 16 bytes\n");

    struct ext4_blockdev *bdev = blockdev_mac_create(dev, false);
    if (!bdev) {
        fprintf(stderr, "newfs_ext4: cannot open '%s': %s\n", dev, strerror(errno));
        return 1;
    }

    uint64_t total = blockdev_mac_get_total_size(bdev);
    if (total < 1024ULL * 1024ULL) {
        fprintf(stderr, "newfs_ext4: '%s' is too small (minimum 1 MiB)\n", dev);
        blockdev_mac_destroy(bdev);
        return 1;
    }

    struct ext4_mkfs_info info;
    memset(&info, 0, sizeof(info));
    info.block_size = block_size;
    info.label = label;
    info.journal = (fs_type == F_SET_EXT3 || fs_type == F_SET_EXT4);

    arc4random_buf(info.uuid, sizeof(info.uuid));
    info.uuid[6] = (uint8_t)((info.uuid[6] & 0x0F) | 0x40); /* version 4 */
    info.uuid[8] = (uint8_t)((info.uuid[8] & 0x3F) | 0x80); /* variant */

    struct ext4_fs fs;
    memset(&fs, 0, sizeof(fs));

    int r = ext4_mkfs(&fs, bdev, &info, fs_type);
    if (r != EOK) {
        fprintf(stderr, "newfs_ext4: formatting failed (%d)\n", r);
        blockdev_mac_destroy(bdev);
        return 1;
    }

    blockdev_mac_sync(bdev);
    blockdev_mac_destroy(bdev);

    printf("newfs_ext4: created %s filesystem on %s (label '%s', block size %u)\n",
           fs_type == F_SET_EXT2 ? "ext2" : (fs_type == F_SET_EXT3 ? "ext3" : "ext4"),
           dev, label, block_size);
    return 0;
}
