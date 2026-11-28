/**
 * @file  blockdev_mac.c
 * @brief macOS block device adapter for lwext4 (supports /dev/rdisk* and .img files)
 */

#include "blockdev_mac.h"
#include "ext4_mode.h"
#include <ext4_errno.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/disk.h>
#include <pthread.h>

struct mac_dev_ctx {
    int fd;
    char *path;
    bool read_only;
    uint32_t sector_size;
    uint64_t total_size;
    uint8_t *ph_bbuf;
    void *bounce_buf;   /* reusable aligned buffer for unaligned raw I/O */
    size_t bounce_cap;  /* allocated size of bounce_buf */
    pthread_mutex_t io_lock;
    struct ext4_blockdev_iface iface;
    struct ext4_blockdev bdev;
};

static int mac_dev_open(struct ext4_blockdev *bdev)
{
    if (!bdev || !bdev->bdif)
        return EIO;
    struct mac_dev_ctx *ctx = (struct mac_dev_ctx *)bdev->bdif->p_user;
    if (!ctx)
        return EIO;

    if (ctx->fd >= 0)
        return EOK;

    int flags = ctx->read_only ? O_RDONLY : O_RDWR;
    ctx->fd = open(ctx->path, flags);
    if (ctx->fd < 0) {
        return errno ? errno : EIO;
    }

    return EOK;
}

/* Acquire the shared aligned bounce buffer, growing it if necessary.
 * The caller must call mac_dev_bounce_release() when done. */
static void *mac_dev_bounce_acquire(struct mac_dev_ctx *ctx, size_t need,
                                    uint32_t sec)
{
    pthread_mutex_lock(&ctx->io_lock);

    if (ctx->bounce_cap < need) {
        void *nb = NULL;
        size_t align = sec > 4096 ? sec : 4096;
        if (posix_memalign(&nb, align, need) != 0) {
            pthread_mutex_unlock(&ctx->io_lock);
            return NULL;
        }
        free(ctx->bounce_buf);
        ctx->bounce_buf = nb;
        ctx->bounce_cap = need;
    }

    return ctx->bounce_buf;
}

static void mac_dev_bounce_release(struct mac_dev_ctx *ctx)
{
    pthread_mutex_unlock(&ctx->io_lock);
}

static int mac_dev_bread(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    if (!bdev || !bdev->bdif)
        return EIO;
    struct mac_dev_ctx *ctx = (struct mac_dev_ctx *)bdev->bdif->p_user;
    if (!ctx || ctx->fd < 0)
        return EIO;

    if (blk_cnt == 0)
        return EOK;

    uint32_t bsize = bdev->bdif->ph_bsize;
    size_t total_bytes = (size_t)blk_cnt * bsize;
    off_t offset = (off_t)blk_id * bsize;

    uint8_t *ptr = (uint8_t *)buf;
    size_t bytes_left = total_bytes;

    while (bytes_left > 0) {
        ssize_t ret = pread(ctx->fd, ptr, bytes_left, offset);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EINVAL) {
                /* On macOS raw character devices (/dev/rdisk*), pread requires offsets and sizes
                 * to be aligned to physical sector size (often 512 or 4096). */
                uint32_t sec = ctx->sector_size > 0 ? ctx->sector_size : 4096;
                off_t aligned_offset = (offset / sec) * sec;
                size_t offset_diff = (size_t)(offset - aligned_offset);
                size_t needed_len = offset_diff + bytes_left;
                size_t aligned_len = ((needed_len + sec - 1) / sec) * sec;
                size_t max_chunk = (1048576 / sec) * sec;
                if (max_chunk < sec) max_chunk = sec;
                if (aligned_len < sec) aligned_len = sec;
                if (aligned_len > max_chunk) aligned_len = max_chunk;

                void *aligned_buf = mac_dev_bounce_acquire(ctx, aligned_len, sec);
                if (aligned_buf) {
                    do {
                        ret = pread(ctx->fd, aligned_buf, aligned_len, aligned_offset);
                    } while (ret < 0 && errno == EINTR);
                    if (ret > (ssize_t)offset_diff) {
                        size_t valid_bytes = (size_t)ret - offset_diff;
                        size_t copy_cnt = (valid_bytes < bytes_left) ? valid_bytes : bytes_left;
                        memcpy((void *)ptr, (char *)aligned_buf + offset_diff, copy_cnt);
                        mac_dev_bounce_release(ctx);
                        bytes_left -= copy_cnt;
                        offset += (off_t)copy_cnt;
                        ptr += copy_cnt;
                        continue;
                    }
                    mac_dev_bounce_release(ctx);
                }
            }
            return EIO;
        }
        if (ret == 0) {
            /* Unexpected EOF */
            memset(ptr, 0, bytes_left);
            break;
        }
        bytes_left -= (size_t)ret;
        offset += ret;
        ptr += ret;
    }

    return EOK;
}

static int mac_dev_bwrite(struct ext4_blockdev *bdev, const void *buf, uint64_t blk_id, uint32_t blk_cnt)
{
    if (!bdev || !bdev->bdif)
        return EIO;
    struct mac_dev_ctx *ctx = (struct mac_dev_ctx *)bdev->bdif->p_user;
    if (!ctx || ctx->fd < 0)
        return EIO;

    if (ctx->read_only)
        return EROFS;

    if (blk_cnt == 0)
        return EOK;

    uint32_t bsize = bdev->bdif->ph_bsize;
    size_t total_bytes = (size_t)blk_cnt * bsize;
    off_t offset = (off_t)blk_id * bsize;

    const uint8_t *ptr = (const uint8_t *)buf;
    size_t bytes_left = total_bytes;

    while (bytes_left > 0) {
        ssize_t ret = pwrite(ctx->fd, ptr, bytes_left, offset);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EINVAL) {
                uint32_t sec = ctx->sector_size > 0 ? ctx->sector_size : 4096;
                off_t aligned_offset = (offset / sec) * sec;
                size_t offset_diff = (size_t)(offset - aligned_offset);
                size_t needed_len = offset_diff + bytes_left;
                size_t aligned_len = ((needed_len + sec - 1) / sec) * sec;
                size_t max_chunk = (1048576 / sec) * sec;
                if (max_chunk < sec) max_chunk = sec;
                if (aligned_len < sec) aligned_len = sec;
                if (aligned_len > max_chunk) aligned_len = max_chunk;

                void *aligned_buf = mac_dev_bounce_acquire(ctx, aligned_len, sec);
                if (aligned_buf) {
                    size_t write_cnt = (bytes_left < (aligned_len - offset_diff)) ? bytes_left : (aligned_len - offset_diff);
                    memset(aligned_buf, 0, aligned_len);
                    /* If offset or size unaligned, read existing data first to preserve contents */
                    if (offset_diff != 0 || write_cnt < aligned_len) {
                        size_t rdone = 0;
                        while (rdone < aligned_len) {
                            ssize_t rr = pread(ctx->fd, (char *)aligned_buf + rdone,
                                               aligned_len - rdone, aligned_offset + (off_t)rdone);
                            if (rr < 0) {
                                if (errno == EINTR) continue;
                                mac_dev_bounce_release(ctx);
                                return EIO;
                            }
                            if (rr == 0) {
                                mac_dev_bounce_release(ctx);
                                return EIO;
                            }
                            rdone += (size_t)rr;
                        }
                    }
                    memcpy((char *)aligned_buf + offset_diff, ptr, write_cnt);

                    size_t wdone = 0;
                    while (wdone < aligned_len) {
                        ssize_t wr = pwrite(ctx->fd, (const char *)aligned_buf + wdone,
                                            aligned_len - wdone, aligned_offset + (off_t)wdone);
                        if (wr < 0) {
                            if (errno == EINTR) continue;
                            mac_dev_bounce_release(ctx);
                            return EIO;
                        }
                        if (wr == 0) {
                            mac_dev_bounce_release(ctx);
                            return EIO;
                        }
                        wdone += (size_t)wr;
                    }
                    mac_dev_bounce_release(ctx);
                    bytes_left -= write_cnt;
                    offset += (off_t)write_cnt;
                    ptr += write_cnt;
                    continue;
                }
            }
            return EIO;
        }
        if (ret == 0) {
            return ENOSPC;
        }
        bytes_left -= (size_t)ret;
        offset += ret;
        ptr += ret;
    }

    return EOK;
}

int blockdev_mac_sync(struct ext4_blockdev *bdev)
{
    if (!bdev || !bdev->bdif)
        return EIO;
    struct mac_dev_ctx *ctx = (struct mac_dev_ctx *)bdev->bdif->p_user;
    if (!ctx || ctx->fd < 0)
        return EIO;
    if (ctx->read_only)
        return EOK;

#ifdef F_FULLFSYNC
    if (fcntl(ctx->fd, F_FULLFSYNC) == 0) {
        return EOK;
    }
#endif
    if (fsync(ctx->fd) == 0) {
        return EOK;
    }
    return errno ? errno : EIO;
}

static int mac_dev_close(struct ext4_blockdev *bdev)
{
    if (!bdev || !bdev->bdif)
        return EOK;
    struct mac_dev_ctx *ctx = (struct mac_dev_ctx *)bdev->bdif->p_user;
    if (!ctx)
        return EOK;

    if (ctx->fd >= 0) {
        if (!ctx->read_only) {
            blockdev_mac_sync(bdev);
        }
        close(ctx->fd);
        ctx->fd = -1;
    }
    return EOK;
}

static char *canonicalize_dev_path(const char *path)
{
    /* On macOS, using the raw device /dev/rdiskX is significantly faster
     * than the buffered block device /dev/diskX.
     * Convert /dev/disk... to /dev/rdisk... if applicable.
     */
    if (strncmp(path, "/dev/disk", 9) == 0) {
        size_t len = strlen(path);
        char *rpath = malloc(len + 2);
        if (!rpath)
            return strdup(path);
        strcpy(rpath, "/dev/rdisk");
        strcat(rpath, path + 9);
        return rpath;
    }
    return strdup(path);
}

struct ext4_blockdev *blockdev_mac_create_slice(const char *path, bool read_only,
                                                uint64_t part_offset,
                                                uint64_t part_size)
{
    if (!path)
        return NULL;

    if (!read_only && ext4_install_mode_is_read_only()) {
        fprintf(stderr,
                "ext4mac: write access to '%s' blocked (read-only installation mode active in %s)\n",
                path, ext4_install_mode_config_path());
        errno = EROFS;
        return NULL;
    }

    struct mac_dev_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;

    ctx->path = canonicalize_dev_path(path);
    if (!ctx->path) {
        free(ctx);
        return NULL;
    }

    ctx->read_only = read_only;
    ctx->fd = -1;
    pthread_mutex_init(&ctx->io_lock, NULL);

    /* Probe device dimensions */
    int probe_fd = open(ctx->path, O_RDONLY);
    if (probe_fd < 0 && strncmp(ctx->path, "/dev/rdisk", 10) == 0) {
        /* Fall back to non-raw path if raw fails */
        free(ctx->path);
        ctx->path = strdup(path);
        probe_fd = open(ctx->path, O_RDONLY);
    }

    if (probe_fd < 0) {
        free(ctx->path);
        free(ctx);
        return NULL;
    }

    uint32_t sector_size = 512;
    uint64_t block_count = 0;

    struct stat st;
    memset(&st, 0, sizeof(st));
    if (fstat(probe_fd, &st) == 0) {
        if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode)) {
            /* Block / Character disk device on macOS */
            uint32_t ss = 0;
            if (ioctl(probe_fd, DKIOCGETBLOCKSIZE, &ss) == 0 && ss > 0) {
                sector_size = ss;
            }
            uint64_t bc = 0;
            if (ioctl(probe_fd, DKIOCGETBLOCKCOUNT, &bc) == 0 && bc > 0) {
                block_count = bc;
            }
            ctx->total_size = block_count * sector_size;
        } else if (S_ISREG(st.st_mode)) {
            /* Regular image file */
            ctx->total_size = (uint64_t)st.st_size;
            sector_size = 512;
            block_count = ctx->total_size / sector_size;
        }
    }

    if (sector_size < 512)
        sector_size = 512;

    /* Fallbacks if DKIOCGETBLOCKCOUNT failed (e.g. ramdisks, virtual disks, loop devices) */
    if (ctx->total_size == 0) {
        off_t end = lseek(probe_fd, 0, SEEK_END);
        if (end > 0) {
            ctx->total_size = (uint64_t)end;
            lseek(probe_fd, 0, SEEK_SET);
        } else if (st.st_size > 0) {
            ctx->total_size = (uint64_t)st.st_size;
        } else {
            void *sb_buf = NULL;
            if (posix_memalign(&sb_buf, 4096, 4096) == 0) {
                const uint8_t *sb = NULL;
                ssize_t r = pread(probe_fd, sb_buf, 4096, 0);
                if (r >= 2048) {
                    sb = (const uint8_t *)sb_buf + 1024;
                } else {
                    r = pread(probe_fd, sb_buf, 1024, 1024);
                    if (r == 1024) {
                        sb = (const uint8_t *)sb_buf;
                    }
                }
                if (sb) {
                    uint16_t magic = (uint16_t)sb[56] | ((uint16_t)sb[57] << 8);
                    uint32_t log_bs = (uint32_t)sb[24] | ((uint32_t)sb[25] << 8) |
                                      ((uint32_t)sb[26] << 16) | ((uint32_t)sb[27] << 24);
                    if (magic == 0xEF53 && log_bs <= 6) {
                        uint32_t bs = 1024U << log_bs;
                        uint32_t incompat = (uint32_t)sb[96] | ((uint32_t)sb[97] << 8) |
                                            ((uint32_t)sb[98] << 16) | ((uint32_t)sb[99] << 24);
                        uint64_t blocks = (uint32_t)sb[4] | ((uint32_t)sb[5] << 8) |
                                          ((uint32_t)sb[6] << 16) | ((uint32_t)sb[7] << 24);
                        if (incompat & 0x0080) {
                            uint64_t hi = (uint32_t)sb[336] | ((uint32_t)sb[337] << 8) |
                                          ((uint32_t)sb[338] << 16) | ((uint32_t)sb[339] << 24);
                            blocks |= (hi << 32);
                        }
                        ctx->total_size = blocks * (uint64_t)bs;
                    }
                }
                free(sb_buf);
            }
        }
    }
    close(probe_fd);

    if (ctx->total_size == 0) {
        free(ctx->path);
        free(ctx);
        return NULL;
    }

    ctx->sector_size = sector_size;

    ctx->ph_bbuf = malloc(sector_size);
    if (!ctx->ph_bbuf) {
        free(ctx->path);
        free(ctx);
        return NULL;
    }

    /* For lwext4 interface ph_bsize: if device reports 4K sector size but filesystem
     * might use 1024/2048/4096 blocks, exposing 512 physical block size with our bounce-buffer
     * logic allows ext4_block_set_lb_size (which asserts lb_bsize % ph_bsize == 0) to succeed
     * for all standard ext filesystem block sizes (1024, 2048, 4096). */
    uint32_t iface_ph_bsize = 512;
    uint64_t iface_ph_bcnt = ctx->total_size / iface_ph_bsize;

    ctx->iface.open = mac_dev_open;
    ctx->iface.bread = mac_dev_bread;
    ctx->iface.bwrite = mac_dev_bwrite;
    ctx->iface.close = mac_dev_close;
    ctx->iface.ph_bsize = iface_ph_bsize;
    ctx->iface.ph_bcnt = iface_ph_bcnt;
    ctx->iface.ph_bbuf = ctx->ph_bbuf;
    ctx->iface.p_user = ctx;

    /* Set up ext4_blockdev (overflow-safe, sector-aligned slices). */
    if (part_offset >= ctx->total_size ||
        (part_offset % iface_ph_bsize) != 0 ||
        (part_size != 0 && part_size > ctx->total_size - part_offset)) {
        if (ctx->fd >= 0)
            close(ctx->fd);
        free(ctx->path);
        free(ctx->ph_bbuf);
        free(ctx->bounce_buf);
        pthread_mutex_destroy(&ctx->io_lock);
        free(ctx);
        errno = EINVAL;
        return NULL;
    }

    ctx->bdev.bdif = &ctx->iface;
    ctx->bdev.part_offset = part_offset;
    ctx->bdev.part_size = part_size ? part_size
                                    : (ctx->total_size - part_offset);

    return &ctx->bdev;
}

struct ext4_blockdev *blockdev_mac_create(const char *path, bool read_only)
{
    return blockdev_mac_create_slice(path, read_only, 0, 0);
}

void blockdev_mac_destroy(struct ext4_blockdev *bdev)
{
    if (!bdev || !bdev->bdif)
        return;

    struct mac_dev_ctx *ctx = (struct mac_dev_ctx *)bdev->bdif->p_user;
    if (ctx) {
        if (ctx->fd >= 0) {
            mac_dev_close(bdev);
        }
        if (ctx->path) {
            free(ctx->path);
        }
        if (ctx->ph_bbuf) {
            free(ctx->ph_bbuf);
        }
        free(ctx->bounce_buf);
        pthread_mutex_destroy(&ctx->io_lock);
        free(ctx);
    }
}

uint32_t blockdev_mac_get_ph_bsize(struct ext4_blockdev *bdev)
{
    if (!bdev || !bdev->bdif)
        return 512;
    return bdev->bdif->ph_bsize;
}

uint64_t blockdev_mac_get_total_size(struct ext4_blockdev *bdev)
{
    if (!bdev)
        return 0;
    return bdev->part_size;
}
