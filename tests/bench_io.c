/**
 * @file  bench_io.c
 * @brief Performance & integrity benchmarks for ext4_core (512B, 4Kn, metadata, sparse).
 */

#include "ext4_core.h"
#include "blockdev_mac.h"

#include <ext4_mkfs.h>
#include <ext4_errno.h>

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double elapsed_sec(struct timespec a, struct timespec b)
{
    return (double)(b.tv_sec - a.tv_sec) +
           (double)(b.tv_nsec - a.tv_nsec) / 1e9;
}

typedef struct {
    int fd;
    uint64_t size;
} fd_io_ctx_t;

static int fd_io_read(void *ctxp, void *buf, uint64_t off, size_t len)
{
    fd_io_ctx_t *ctx = (fd_io_ctx_t *)ctxp;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(ctx->fd, (uint8_t *)buf + done, len - done,
                          (off_t)(off + done));
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return -EIO;
        }
        done += (size_t)n;
    }
    return 0;
}

static int fd_io_write(void *ctxp, const void *buf, uint64_t off, size_t len)
{
    fd_io_ctx_t *ctx = (fd_io_ctx_t *)ctxp;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(ctx->fd, (const uint8_t *)buf + done, len - done,
                           (off_t)(off + done));
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return -EIO;
        }
        done += (size_t)n;
    }
    return 0;
}

static int fd_io_sync(void *ctxp)
{
    fd_io_ctx_t *ctx = (fd_io_ctx_t *)ctxp;
    return fsync(ctx->fd) == 0 ? 0 : -EIO;
}

static void format_image(const char *path, size_t img_mb)
{
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)img_mb * 1024LL * 1024LL) == 0);
    close(fd);

    struct ext4_blockdev *bdev = blockdev_mac_create(path, false);
    assert(bdev != NULL);
    struct ext4_fs fs;
    struct ext4_mkfs_info info;
    memset(&fs, 0, sizeof(fs));
    memset(&info, 0, sizeof(info));
    info.block_size = 4096;
    info.label = "BENCH";
    info.journal = true;
    assert(ext4_mkfs(&fs, bdev, &info, F_SET_EXT4) == EOK);
    blockdev_mac_sync(bdev);
    blockdev_mac_destroy(bdev);
}

static void run_seq_bench(ext4_core_t *core, const char *label, size_t size_mb)
{
    const size_t chunk = 256 * 1024;
    size_t total = size_mb * 1024 * 1024;
    uint8_t *wbuf = malloc(chunk);
    uint8_t *rbuf = malloc(chunk);
    assert(wbuf && rbuf);

    for (size_t i = 0; i < chunk; i++)
        wbuf[i] = (uint8_t)((i * 31) ^ 0x5A);

    struct timespec t0, t1, t2;
    ext4_core_file_t *f = NULL;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(ext4_core_create(core, "/seq_bench.bin", 0644, false, true, &f) == 0);
    for (size_t off = 0; off < total; off += chunk) {
        size_t put = 0;
        assert(ext4_core_write(f, wbuf, chunk, off, &put) == 0 && put == chunk);
    }
    assert(ext4_core_file_sync(f) == 0);
    assert(ext4_core_close(f) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    assert(ext4_core_open(core, "/seq_bench.bin", O_RDONLY, &f) == 0);
    for (size_t off = 0; off < total; off += chunk) {
        size_t got = 0;
        assert(ext4_core_read(f, rbuf, chunk, off, &got) == 0 && got == chunk);
        assert(memcmp(wbuf, rbuf, chunk) == 0);
    }
    assert(ext4_core_close(f) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t2);

    assert(ext4_core_unlink(core, "/seq_bench.bin", false) == 0);
    free(wbuf);
    free(rbuf);

    double ws = elapsed_sec(t0, t1);
    double rs = elapsed_sec(t1, t2);
    printf("  %-26s  write=%6.1f MB/s (%.3fs)  read=%6.1f MB/s (%.3fs)\n",
           label,
           (double)size_mb / (ws > 0 ? ws : 1e-6), ws,
           (double)size_mb / (rs > 0 ? rs : 1e-6), rs);
}

static int count_dir_cb(void *ctx, const char *name, const ext4_core_stat_t *st)
{
    (void)name;
    (void)st;
    int *cnt = (int *)ctx;
    (*cnt)++;
    return 0;
}

static void run_meta_bench(ext4_core_t *core, int nfiles)
{
    struct timespec t0, t1, t2, t3;
    char path[128];

    assert(ext4_core_create(core, "/bench_meta", 0755, true, true, NULL) == 0);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < nfiles; i++) {
        ext4_core_file_t *f = NULL;
        snprintf(path, sizeof(path), "/bench_meta/f_%04d", i);
        assert(ext4_core_create(core, path, 0644, false, true, &f) == 0);
        assert(ext4_core_close(f) == 0);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    for (int i = 0; i < nfiles; i++) {
        ext4_core_stat_t st;
        snprintf(path, sizeof(path), "/bench_meta/f_%04d", i);
        assert(ext4_core_stat(core, path, &st) == 0);
    }
    int seen = 0;
    assert(ext4_core_readdir(core, "/bench_meta", count_dir_cb, &seen) == 0);
    assert(seen == nfiles);
    clock_gettime(CLOCK_MONOTONIC, &t2);

    for (int i = 0; i < nfiles; i++) {
        snprintf(path, sizeof(path), "/bench_meta/f_%04d", i);
        assert(ext4_core_unlink(core, path, false) == 0);
    }
    assert(ext4_core_unlink(core, "/bench_meta", true) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t3);

    double cs = elapsed_sec(t0, t1);
    double ss = elapsed_sec(t1, t2);
    double us = elapsed_sec(t2, t3);
    printf("  %-26s  create=%6.0f/s  stat+dir=%6.0f/s  unlink=%6.0f/s  (%d files)\n",
           "Metadata ops",
           nfiles / (cs > 0 ? cs : 1e-6),
           nfiles / (ss > 0 ? ss : 1e-6),
           nfiles / (us > 0 ? us : 1e-6),
           nfiles);
}

static void run_sparse_bench(ext4_core_t *core)
{
    const uint64_t logical_size = 16ULL * 1024 * 1024;
    const size_t nblocks = 64;
    const size_t blk = 4096;
    const uint64_t stride = logical_size / nblocks;
    uint8_t page[4096];
    uint8_t zeros[4096];
    memset(page, 0x7D, sizeof(page));
    memset(zeros, 0, sizeof(zeros));

    struct timespec t0, t1, t2;
    ext4_core_file_t *f = NULL;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(ext4_core_create(core, "/sparse_bench.bin", 0644, false, true, &f) == 0);
    for (size_t i = 0; i < nblocks; i++) {
        size_t put = 0;
        assert(ext4_core_write(f, page, blk, i * stride, &put) == 0 && put == blk);
    }
    assert(ext4_core_ftruncate(f, logical_size) == 0);
    assert(ext4_core_file_sync(f) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    ext4_core_stat_t st;
    assert(ext4_core_fstat(f, &st) == 0);
    assert(st.size == logical_size);
    assert(st.blocks < logical_size / 512);

    uint8_t rbuf[4096];
    for (uint64_t off = 0; off < logical_size; off += blk) {
        size_t got = 0;
        assert(ext4_core_read(f, rbuf, blk, off, &got) == 0 && got == blk);
        if ((off % stride) == 0)
            assert(memcmp(rbuf, page, blk) == 0);
        else
            assert(memcmp(rbuf, zeros, blk) == 0);
    }
    assert(ext4_core_close(f) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t2);
    assert(ext4_core_unlink(core, "/sparse_bench.bin", false) == 0);

    double ws = elapsed_sec(t0, t1);
    double rs = elapsed_sec(t1, t2);
    double ratio = (double)(st.blocks * 512) * 100.0 / (double)logical_size;
    printf("  %-26s  write=%.3fs  read16M=%6.1f MB/s  alloc=%.1f%% of logical\n",
           "Sparse 16M (64x4K)",
           ws, 16.0 / (rs > 0 ? rs : 1e-6), ratio);
}

int main(int argc, char **argv)
{
    size_t size_mb = 32;
    int nfiles = 500;
    const char *user_img = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--size-mb") == 0 && i + 1 < argc)
            size_mb = (size_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--files") == 0 && i + 1 < argc)
            nfiles = atoi(argv[++i]);
        else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc)
            user_img = argv[++i];
    }
    if (size_mb < 4)
        size_mb = 4;
    if (nfiles < 10)
        nfiles = 10;

    const char *img = user_img ? user_img : "/tmp/ext4_bench.img";
    size_t img_mb = size_mb * 2 + 24;
    if (img_mb < 64)
        img_mb = 64;
    if (!user_img)
        format_image(img, img_mb);

    printf("[bench_io] ext4_core benchmark (seq=%zu MiB, meta=%d files)\n",
           size_mb, nfiles);

    /* 1. Native 512B path-backed mount */
    char err[256] = {0};
    ext4_core_t *core512 = ext4_core_mount_path(img, false, err, sizeof(err));
    assert(core512 != NULL);
    run_seq_bench(core512, "Sequential 256K (512B)", size_mb);
    run_meta_bench(core512, nfiles);
    run_sparse_bench(core512);
    ext4_core_unmount(core512);

    /* 2. Simulated 4Kn (4096B sector) mount via ext4_core_mount_io */
    int fd = open(img, O_RDWR);
    assert(fd >= 0);
    off_t fsz = lseek(fd, 0, SEEK_END);
    assert(fsz > 0);
    fd_io_ctx_t ctx = { .fd = fd, .size = (uint64_t)fsz };
    ext4_core_io_t io = {
        .ctx = &ctx,
        .read = fd_io_read,
        .write = fd_io_write,
        .sync = fd_io_sync,
    };
    ext4_core_t *core4k = ext4_core_mount_io(&io, 4096, (uint64_t)fsz / 4096,
                                             false, err, sizeof(err));
    assert(core4k != NULL);
    run_seq_bench(core4k, "Sequential 256K (4Kn)", size_mb);
    ext4_core_unmount(core4k);
    close(fd);

    if (!user_img)
        unlink(img);
    printf("[bench_io] BENCHMARKS COMPLETED\n");
    return 0;
}
