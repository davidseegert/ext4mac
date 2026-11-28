/**
 * @file  ext4_probe.c
 * @brief Ext2/3/4 filesystem detection, superblock parsing, and metadata inspection.
 */

#include "ext4_probe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>

#define EXT4_SUPERBLOCK_OFFSET 1024
#define EXT4_SUPERBLOCK_SIZE   1024
#define EXT4_MAGIC             0xEF53

/* Feature flags */
#define EXT3_FEATURE_COMPAT_HAS_JOURNAL      0x0004
#define EXT4_FEATURE_RO_COMPAT_GDT_CSUM      0x0010
#define EXT4_FEATURE_RO_COMPAT_DIR_NLINK     0x0020
#define EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE   0x0040
#define EXT4_FEATURE_RO_COMPAT_METADATA_CSUM 0x0400

#define EXT4_FEATURE_INCOMPAT_FILETYPE       0x0002
#define EXT4_FEATURE_INCOMPAT_RECOVER        0x0004
#define EXT4_FEATURE_INCOMPAT_EXTENTS        0x0040
#define EXT4_FEATURE_INCOMPAT_64BIT          0x0080
#define EXT4_FEATURE_INCOMPAT_MMP            0x0100
#define EXT4_FEATURE_INCOMPAT_FLEX_BG        0x0200
#define EXT4_FEATURE_INCOMPAT_CSUM_SEED      0x2000
#define EXT4_FEATURE_INCOMPAT_EA_INODE       0x0400
#define EXT4_FEATURE_INCOMPAT_LARGEDIR       0x4000
#define EXT4_FEATURE_INCOMPAT_INLINE_DATA    0x8000
#define EXT4_FEATURE_INCOMPAT_ENCRYPT        0x10000
#define EXT4_FEATURE_INCOMPAT_CASEFOLD       0x20000
#define EXT4_FEATURE_RO_COMPAT_BIGALLOC      0x0200
#define EXT4_FEATURE_RO_COMPAT_ORPHAN_FILE   0x1000
#define EXT4_FEATURE_RO_COMPAT_VERITY        0x8000
#define EXT4_FEATURE_RO_COMPAT_HUGE_FILE     0x0008
#define EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER  0x0001
#define EXT4_FEATURE_RO_COMPAT_LARGE_FILE    0x0002

static inline uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t read_le64(const uint8_t *p_lo, const uint8_t *p_hi) {
    uint64_t lo = read_le32(p_lo);
    uint64_t hi = p_hi ? read_le32(p_hi) : 0;
    return lo | (hi << 32);
}

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <DiskArbitration/DiskArbitration.h>

static void get_gpt_partition_name(const char *path, char *out_name, size_t max_len)
{
    if (!path || !out_name || max_len == 0) return;

    const char *bsd = NULL;
    if (strncmp(path, "/dev/rdisk", 10) == 0) {
        bsd = path + 6;
    } else if (strncmp(path, "/dev/disk", 9) == 0) {
        bsd = path + 5;
    } else if (strncmp(path, "rdisk", 5) == 0) {
        bsd = path + 1;
    } else if (strncmp(path, "disk", 4) == 0) {
        bsd = path;
    } else {
        return;
    }

    DASessionRef session = DASessionCreate(kCFAllocatorDefault);
    if (!session) return;

    DADiskRef disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, bsd);
    if (disk) {
        CFDictionaryRef desc = DADiskCopyDescription(disk);
        if (desc) {
            CFStringRef mediaName = (CFStringRef)CFDictionaryGetValue(desc, kDADiskDescriptionMediaNameKey);
            if (mediaName && CFGetTypeID(mediaName) == CFStringGetTypeID()) {
                CFStringGetCString(mediaName, out_name, max_len, kCFStringEncodingUTF8);
            }
            CFRelease(desc);
        }
        CFRelease(disk);
    }
    CFRelease(session);
}
#endif

/* Reads `len` bytes at `off`, transparently handling raw character devices
 * that require 512/4096-aligned transfers (4K-sector /dev/rdisk*). */
static ssize_t read_aligned(int fd, void *buf, size_t len, uint64_t off)
{
    ssize_t ret = pread(fd, buf, len, (off_t)off);
    if (ret >= 0 || errno != EINVAL)
        return ret;

    {
        size_t sec = 4096;
        uint64_t base = off & ~(uint64_t)(sec - 1);
        size_t delta = (size_t)(off - base);
        size_t need = delta + len;
        size_t total = ((need + sec - 1) / sec) * sec;
        uint8_t *tmp = NULL;

        if (total > (16u * 1024u * 1024u))
            return -1;
        if (posix_memalign((void **)&tmp, sec, total) != 0)
            return -1;

        ssize_t got = pread(fd, tmp, total, (off_t)base);
        if (got < 0) {
            free(tmp);
            return got;
        }
        if ((size_t)got < delta) {
            free(tmp);
            return 0;
        }
        size_t avail = (size_t)got - delta;
        size_t n = avail < len ? avail : len;
        memcpy(buf, tmp + delta, n);
        free(tmp);
        return (ssize_t)n;
    }
}

int ext4_probe_buffer(const uint8_t *sb, ext4_probe_info_t *info)
{
    if (!sb || !info)
        return -EINVAL;

    memset(info, 0, sizeof(*info));

    /* Verify magic number at offset 0x38 (56) */
    uint16_t magic = read_le16(&sb[56]);
    if (magic != EXT4_MAGIC)
        return -ENODATA;

    /* Extract superblock fields */
    uint16_t s_state = read_le16(&sb[58]);

    uint32_t s_log_block_size = read_le32(&sb[24]);
    if (s_log_block_size > 6)
        return -EINVAL; /* Corrupt or invalid block size */
    info->block_size = 1024U << s_log_block_size;

    uint32_t s_feature_compat   = read_le32(&sb[92]);
    uint32_t s_feature_incompat = read_le32(&sb[96]);
    uint32_t s_feature_ro_compat = read_le32(&sb[100]);

    info->feature_compat    = s_feature_compat;
    info->feature_incompat  = s_feature_incompat;
    info->feature_ro_compat = s_feature_ro_compat;
    info->has_csum_seed     = (s_feature_incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) != 0;
    info->has_journal       = (s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) != 0;
    info->has_extents       = (s_feature_incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) != 0;
    info->has_64bit         = (s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
    info->has_metadata_csum = (s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;

    /* A filesystem is clean if s_state == 1 AND recovery is not pending */
    bool needs_recovery = (s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) != 0;
    info->is_clean = (s_state == 1) && !needs_recovery;

    /* Classify filesystem: ext2 vs ext3 vs ext4 */
    if (info->has_extents || info->has_64bit || info->has_metadata_csum ||
        (s_feature_incompat & (EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_MMP))) {
        info->fs_type = EXT4_FS_TYPE_EXT4;
        info->fs_type_name = "ext4";
    } else if (info->has_journal) {
        info->fs_type = EXT4_FS_TYPE_EXT3;
        info->fs_type_name = "ext3";
    } else {
        info->fs_type = EXT4_FS_TYPE_EXT2;
        info->fs_type_name = "ext2";
    }

    /* Total blocks and free blocks */
    const uint8_t *blocks_hi = info->has_64bit ? &sb[336] : NULL;
    const uint8_t *free_blocks_hi = info->has_64bit ? &sb[344] : NULL;
    info->total_blocks = read_le64(&sb[4], blocks_hi);
    info->free_blocks  = read_le64(&sb[12], free_blocks_hi);

    info->total_size_bytes = info->total_blocks * (uint64_t)info->block_size;
    info->free_size_bytes  = info->free_blocks * (uint64_t)info->block_size;

    /* Inodes */
    info->total_inodes = read_le32(&sb[0]);
    info->free_inodes  = read_le32(&sb[16]);
    info->inode_size   = read_le16(&sb[88]);
    if (info->inode_size == 0)
        info->inode_size = 128;

    /* Volume label (offset 120, up to 16 bytes) */
    memcpy(info->volume_name, &sb[120], 16);
    info->volume_name[16] = '\0';

    /* Clean trailing whitespace or control characters */
    for (int i = 15; i >= 0; i--) {
        if (info->volume_name[i] == ' ' || info->volume_name[i] == '\0') {
            info->volume_name[i] = '\0';
        } else {
            break;
        }
    }

    /* UUID (offset 104, 16 bytes) */
    memcpy(info->uuid_raw, &sb[104], 16);
    const uint8_t *u = info->uuid_raw;
    snprintf(info->uuid_str, sizeof(info->uuid_str),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);

    return 0;
}

int ext4_probe_device_at(const char *path, uint64_t offset,
                         ext4_probe_info_t *info)
{
    if (!path || !info)
        return -EINVAL;

    memset(info, 0, sizeof(*info));

    /* Prepare candidate paths: try raw character device and block device */
    char rpath[1024];
    char bpath[1024];

    if (strncmp(path, "/dev/rdisk", 10) == 0) {
        snprintf(rpath, sizeof(rpath), "%s", path);
        snprintf(bpath, sizeof(bpath), "/dev/disk%s", path + 10);
    } else if (strncmp(path, "/dev/disk", 9) == 0) {
        snprintf(rpath, sizeof(rpath), "/dev/rdisk%s", path + 9);
        snprintf(bpath, sizeof(bpath), "%s", path);
    } else {
        snprintf(rpath, sizeof(rpath), "%s", path);
        snprintf(bpath, sizeof(bpath), "%s", path);
    }

    const char *candidates[2];
    int candidate_count = 0;
    candidates[candidate_count++] = rpath;
    if (strcmp(bpath, rpath) != 0) {
        candidates[candidate_count++] = bpath;
    }

    /* Allocate page-aligned buffer for direct I/O compatibility (at least 8192 bytes for 4K sector drives) */
    uint8_t *sb = NULL;
    size_t alloc_size = 8192;
    if (posix_memalign((void **)&sb, 4096, alloc_size) != 0) {
        sb = malloc(alloc_size);
    }
    if (!sb) return -ENOMEM;

    ssize_t bytes = -1;
    int last_err = -ENOENT;

    for (int i = 0; i < candidate_count; i++) {
        const char *cand = candidates[i];
        int fd = -1;
        for (int retry = 0; retry < 3; retry++) {
            fd = open(cand, O_RDONLY);
            if (fd >= 0) break;
            if (errno == EBUSY || errno == EAGAIN) {
                usleep(100000); /* 100ms */
                continue;
            }
            break;
        }

        if (fd < 0) {
            last_err = -errno;
            continue;
        }

        /* First try reading at the partition start (4096 bytes) to support
         * 4K-sector drives, then fall back to the superblock offset. */
        bytes = read_aligned(fd, sb, 4096, offset);
        if (bytes >= (EXT4_SUPERBLOCK_OFFSET + EXT4_SUPERBLOCK_SIZE)) {
            memmove(sb, sb + EXT4_SUPERBLOCK_OFFSET, EXT4_SUPERBLOCK_SIZE);
            bytes = EXT4_SUPERBLOCK_SIZE;
        } else {
            bytes = read_aligned(fd, sb, EXT4_SUPERBLOCK_SIZE,
                                 offset + EXT4_SUPERBLOCK_OFFSET);
        }
        close(fd);

        if (bytes == (ssize_t)EXT4_SUPERBLOCK_SIZE) {
            break;
        }
    }

    if (bytes != (ssize_t)EXT4_SUPERBLOCK_SIZE) {
        free(sb);
        return (last_err != 0) ? last_err : -EIO;
    }

    bool used_backup = false;
    /* Verify magic number at offset 0x38 (56) */
    uint16_t magic = read_le16(&sb[56]);
    if (magic != EXT4_MAGIC) {
        /* Primary superblock unusable: try standard ext4 backup locations. */
        static const uint64_t backups[] = {
            8193ULL * 1024,      /* 1K blocks */
            16384ULL * 2048,     /* 2K blocks */
            32768ULL * 4096      /* 4K blocks */
        };
        int found = 0;

        for (size_t bi = 0; bi < sizeof(backups) / sizeof(backups[0]); bi++) {
            int fd = open(path, O_RDONLY);
            if (fd < 0)
                break;
            ssize_t got = read_aligned(fd, sb, EXT4_SUPERBLOCK_SIZE,
                                       offset + backups[bi]);
            close(fd);
            if (got == (ssize_t)EXT4_SUPERBLOCK_SIZE &&
                read_le16(&sb[56]) == EXT4_MAGIC &&
                read_le32(&sb[24]) == (uint32_t)bi) {
                /* Only accept a backup whose block size matches the
                 * standard location for that geometry. */
                used_backup = true;
                found = 1;
                break;
            }
        }

        if (!found) {
            free(sb);
            return -ENODATA; /* Not an ext filesystem */
        }
    }

    int pr = ext4_probe_buffer(sb, info);
    free(sb);
    if (pr != 0)
        return pr;
    info->used_backup_sb = used_backup;

    /* If volume name is empty, try querying GPT partition name */
    if (info->volume_name[0] == '\0') {
#ifdef __APPLE__
        get_gpt_partition_name(path, info->volume_name, sizeof(info->volume_name));
#endif
    }

    /* Fallback to UUID prefix if still empty */
    if (info->volume_name[0] == '\0') {
        snprintf(info->volume_name, sizeof(info->volume_name), "%.8s", info->uuid_str);
    }

    return 0;
}

int ext4_probe_device(const char *path, ext4_probe_info_t *info)
{
    return ext4_probe_device_at(path, 0, info);
}

int ext4_find_partition(const char *path, int part_num,
                        uint64_t *out_offset, uint64_t *out_size)
{
    if (!path || !out_offset || !out_size || part_num < 1)
        return -EINVAL;

    *out_offset = 0;
    *out_size = 0;

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;

    uint8_t sector[4096];
    memset(sector, 0, sizeof(sector));

    /* Read the first 4 KiB once so 4K-aligned raw devices work for both the
     * MBR (offset 0) and the GPT header (LBA 1 at offset 512). */
    {
        ssize_t got = read_aligned(fd, sector, sizeof(sector), 0);
        if (got < 512) {
            close(fd);
            return -EIO;
        }
    }

    /* GPT first: protective MBR may also be present. Only trust the GPT
     * header when LBA 1 was actually read from the image. */
    if (memcmp(sector + 512, "EFI PART", 8) == 0) {
        uint64_t part_lba = read_le64(&sector[512 + 72], &sector[512 + 76]);
        uint32_t num_parts = read_le32(&sector[512 + 80]);
        uint32_t entry_size = read_le32(&sector[512 + 84]);

        if ((uint32_t)part_num > num_parts || entry_size < 128 ||
            entry_size > 4096 || part_lba > (uint64_t)INT64_MAX / 512) {
            close(fd);
            return -ENOENT;
        }

        uint8_t *entry = malloc(entry_size);
        if (!entry) {
            close(fd);
            return -ENOMEM;
        }

        uint64_t entry_off64 = part_lba * 512 +
                               (uint64_t)(part_num - 1) * entry_size;
        if (entry_off64 > (uint64_t)INT64_MAX) {
            free(entry);
            close(fd);
            return -EINVAL;
        }
        off_t entry_off = (off_t)entry_off64;
        ssize_t got = read_aligned(fd, entry, entry_size, (uint64_t)entry_off);
        close(fd);
        if (got != (ssize_t)entry_size) {
            free(entry);
            return -EIO;
        }

        uint64_t first_lba = read_le64(&entry[32], &entry[36]);
        uint64_t last_lba = read_le64(&entry[40], &entry[44]);
        bool empty = true;
        for (int i = 0; i < 16; i++) {
            if (entry[i] != 0) {
                empty = false;
                break;
            }
        }
        free(entry);

        if (empty || first_lba == 0 || last_lba < first_lba ||
            last_lba > (uint64_t)INT64_MAX / 512)
            return -ENOENT;

        *out_offset = first_lba * 512;
        *out_size = (last_lba - first_lba + 1) * 512;
        return 0;
    }

    /* MBR: 4 partition entries at byte 446. */
    if (sector[510] == 0x55 && sector[511] == 0xAA && part_num <= 4) {
        const uint8_t *e = &sector[446 + (part_num - 1) * 16];
        uint8_t type = e[4];
        uint32_t lba = read_le32(&e[8]);
        uint32_t sectors = read_le32(&e[12]);
        close(fd);
        if (type == 0 || lba == 0 || sectors == 0)
            return -ENOENT;
        *out_offset = (uint64_t)lba * 512;
        *out_size = (uint64_t)sectors * 512;
        return 0;
    }

    close(fd);
    return -ENOENT;
}

typedef struct {
    uint32_t bit;
    const char *name;
    int kind; /* 0=compat, 1=incompat, 2=ro_compat */
} probe_feature_t;

static const probe_feature_t g_probe_features[] = {
    {EXT3_FEATURE_COMPAT_HAS_JOURNAL, "has_journal", 0},
    {EXT4_FEATURE_INCOMPAT_FILETYPE, "filetype", 1},
    {EXT4_FEATURE_INCOMPAT_EXTENTS, "extents", 1},
    {EXT4_FEATURE_INCOMPAT_64BIT, "64bit", 1},
    {EXT4_FEATURE_INCOMPAT_FLEX_BG, "flex_bg", 1},
    {EXT4_FEATURE_INCOMPAT_RECOVER, "recover", 1},
    {EXT4_FEATURE_INCOMPAT_MMP, "mmp", 1},
    {EXT4_FEATURE_INCOMPAT_CSUM_SEED, "csum_seed", 1},
    {EXT4_FEATURE_INCOMPAT_EA_INODE, "ea_inode", 1},
    {EXT4_FEATURE_INCOMPAT_LARGEDIR, "largedir", 1},
    {EXT4_FEATURE_INCOMPAT_INLINE_DATA, "inline_data", 1},
    {EXT4_FEATURE_INCOMPAT_ENCRYPT, "encrypt", 1},
    {EXT4_FEATURE_INCOMPAT_CASEFOLD, "casefold", 1},
    {EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER, "sparse_super", 2},
    {EXT4_FEATURE_RO_COMPAT_LARGE_FILE, "large_file", 2},
    {EXT4_FEATURE_RO_COMPAT_HUGE_FILE, "huge_file", 2},
    {EXT4_FEATURE_RO_COMPAT_GDT_CSUM, "gdt_csum", 2},
    {EXT4_FEATURE_RO_COMPAT_DIR_NLINK, "dir_nlink", 2},
    {EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE, "extra_isize", 2},
    {EXT4_FEATURE_RO_COMPAT_BIGALLOC, "bigalloc", 2},
    {EXT4_FEATURE_RO_COMPAT_METADATA_CSUM, "metadata_csum", 2},
    {EXT4_FEATURE_RO_COMPAT_ORPHAN_FILE, "orphan_file", 2},
    {EXT4_FEATURE_RO_COMPAT_VERITY, "verity", 2},
};

static void append_feature_token(char *buf, size_t max, size_t *used,
                                 const char *fmt, uint32_t arg, bool is_hex)
{
    int n = is_hex
        ? snprintf(buf + *used, max - *used, fmt, *used ? " " : "", arg)
        : snprintf(buf + *used, max - *used, "%s%s", *used ? " " : "", fmt);
    if (n > 0 && (size_t)n < max - *used)
        *used += (size_t)n;
}

void ext4_probe_format_features(uint32_t compat, uint32_t incompat,
                                uint32_t ro_compat, char *buf, size_t max)
{
    size_t used = 0;
    uint32_t matched_c = 0, matched_i = 0, matched_r = 0;
    if (!buf || max == 0)
        return;
    buf[0] = '\0';

    for (size_t i = 0;
         i < sizeof(g_probe_features) / sizeof(g_probe_features[0]); i++) {
        const probe_feature_t *f = &g_probe_features[i];
        uint32_t mask = (f->kind == 0) ? compat
                       : (f->kind == 1) ? incompat : ro_compat;
        if (!(mask & f->bit))
            continue;
        if (f->kind == 0) matched_c |= f->bit;
        else if (f->kind == 1) matched_i |= f->bit;
        else matched_r |= f->bit;
        append_feature_token(buf, max, &used, f->name, 0, false);
    }

    if (compat & ~matched_c)
        append_feature_token(buf, max, &used, "%scompat:0x%x",
                             compat & ~matched_c, true);
    if (incompat & ~matched_i)
        append_feature_token(buf, max, &used, "%sincompat:0x%x",
                             incompat & ~matched_i, true);
    if (ro_compat & ~matched_r)
        append_feature_token(buf, max, &used, "%sro_compat:0x%x",
                             ro_compat & ~matched_r, true);
}

bool ext4_probe_check_support(const ext4_probe_info_t *info, bool *requires_ro,
                              char *reason, size_t reason_max)
{
    static const uint32_t supported_incompat =
        EXT4_FEATURE_INCOMPAT_FILETYPE |
        EXT4_FEATURE_INCOMPAT_EXTENTS |
        EXT4_FEATURE_INCOMPAT_64BIT |
        EXT4_FEATURE_INCOMPAT_FLEX_BG |
        EXT4_FEATURE_INCOMPAT_CSUM_SEED |
        EXT4_FEATURE_INCOMPAT_RECOVER |
        EXT4_FEATURE_INCOMPAT_MMP |
        0x0010; /* META_BG */
    static const uint32_t supported_ro_compat =
        EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER |
        EXT4_FEATURE_RO_COMPAT_LARGE_FILE |
        EXT4_FEATURE_RO_COMPAT_HUGE_FILE |
        EXT4_FEATURE_RO_COMPAT_GDT_CSUM |
        EXT4_FEATURE_RO_COMPAT_DIR_NLINK |
        EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE |
        EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;

    if (requires_ro)
        *requires_ro = false;
    if (reason && reason_max)
        reason[0] = '\0';

    uint32_t bad_incompat = info->feature_incompat & ~supported_incompat;
    if (bad_incompat) {
        char names[256];
        ext4_probe_format_features(0, bad_incompat, 0, names, sizeof(names));
        if (reason && reason_max)
            snprintf(reason, reason_max,
                     "unsupported INCOMPAT feature(s): %s", names);
        return false;
    }

    uint32_t bad_ro = info->feature_ro_compat & ~supported_ro_compat;
    if (bad_ro) {
        char names[256];
        ext4_probe_format_features(0, 0, bad_ro, names, sizeof(names));
        if (requires_ro)
            *requires_ro = true;
        if (reason && reason_max)
            snprintf(reason, reason_max,
                     "unsupported RO_COMPAT feature(s): %s (read-only mount "
                     "required)", names);
        return true;
    }

    return true;
}

void ext4_probe_print(const ext4_probe_info_t *info)
{
    if (!info) return;

    double total_gb = (double)info->total_size_bytes / (1024.0 * 1024.0 * 1024.0);
    double free_gb  = (double)info->free_size_bytes / (1024.0 * 1024.0 * 1024.0);

    printf("Filesystem Type : %s\n", info->fs_type_name);
    printf("Volume Label    : %s\n", info->volume_name);
    printf("Volume UUID     : %s\n", info->uuid_str);
    printf("Block Size      : %u bytes\n", info->block_size);
    printf("Total Size      : %.2f GB (%" PRIu64 " blocks)\n", total_gb, info->total_blocks);
    printf("Free Space      : %.2f GB (%" PRIu64 " blocks)\n", free_gb, info->free_blocks);
    printf("Inodes          : %u total, %u free (size: %u bytes)\n",
           info->total_inodes, info->free_inodes, info->inode_size);
    printf("Status          : %s\n", info->is_clean ? "clean" : "needs recovery");
    char feats[512];
    ext4_probe_format_features(info->feature_compat, info->feature_incompat,
                               info->feature_ro_compat, feats, sizeof(feats));
    printf("Features        : %s\n", feats);

    {
        bool ro = false;
        char reason[512];
        if (!ext4_probe_check_support(info, &ro, reason, sizeof(reason)))
            printf("Compatibility   : NOT MOUNTABLE - %s\n", reason);
        else if (ro)
            printf("Compatibility   : read-only - %s\n", reason);
        else
            printf("Compatibility   : fully supported (read-write)\n");
    }
}
