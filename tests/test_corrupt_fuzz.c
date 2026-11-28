/**
 * @file  test_corrupt_fuzz.c
 * @brief Deterministic corruption fuzzing of ext4 images.
 *
 * Takes a valid ext4 image, produces 50 mutated copies (superblock, block
 * group descriptors, inode table, extent headers and directory blocks), and
 * runs probe/mount/readdir/getattr/read on each. The harness must never
 * crash, abort or hang: a watchdog alarm turns a hang into a failure.
 */

#include "blockdev_mac.h"
#include "ext4_probe.h"
#include <ext4.h>
#include <ext4_errno.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <assert.h>

#define FUZZ_CASES 50
#define IMG_TMP "/tmp/test_corrupt_fuzz.img"

static uint32_t g_rng;

static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static void watchdog(int sig)
{
    (void)sig;
    static const char msg[] =
        "[test_corrupt_fuzz] FAIL: watchdog timeout (possible hang)\n";
    (void)write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(1);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Locate the root directory's first data block (depth-0 extent root only). */
static uint64_t root_dir_block(const uint8_t *img)
{
    const uint8_t *sb = img + 1024;
    uint32_t bs = 1024U << sb[24];
    uint32_t ipg = rd32(sb + 40);
    uint16_t isz = rd16(sb + 88);
    uint32_t fdb = rd32(sb + 20);

    (void)ipg;
    uint64_t bgd_off = (uint64_t)(fdb + 1) * bs;
    uint64_t itab = (uint64_t)rd32(img + bgd_off + 8) * bs;
    const uint8_t *inode = img + itab + (2 - 1) * isz;

    const uint8_t *eh = inode + 40;
    if (rd16(eh) != 0xF30A || rd16(eh + 6) != 0)
        return 0;

    const uint8_t *first = eh + 12;
    uint64_t start = (uint64_t)rd32(first + 8) |
                     ((uint64_t)rd16(first + 6) << 32);
    return start * bs;
}

static void mutate(uint8_t *img, size_t size, int mode)
{
    switch (mode) {
    case 0: { /* superblock bit flips */
        for (int k = 0; k < 8; k++) {
            size_t o = 1024 + (rnd() % 1024);
            img[o] ^= (uint8_t)(1u << (rnd() % 8));
        }
        break;
    }
    case 1: { /* block group descriptors */
        const uint8_t *sb = img + 1024;
        uint32_t bs = 1024U << (sb[24] < 6 ? sb[24] : 2);
        uint32_t fdb = rd32(sb + 20);
        size_t off = (size_t)(fdb + 1) * bs;
        if (off + 64 < size)
            for (int k = 0; k < 64; k++)
                img[off + k] = (uint8_t)rnd();
        break;
    }
    case 2: { /* inode table region */
        size_t off = 20480;
        if (off + 512 < size)
            for (int k = 0; k < 512; k += 7)
                img[off + (rnd() % 512)] = (uint8_t)rnd();
        break;
    }
    case 3: { /* corrupt root inode extent header magic */
        const uint8_t *sb = img + 1024;
        uint32_t bs = 1024U << sb[24];
        uint32_t fdb = rd32(sb + 20);
        uint16_t isz = rd16(sb + 88);
        uint64_t bgd_off = (uint64_t)(fdb + 1) * bs;
        uint64_t itab = (uint64_t)rd32(img + bgd_off + 8) * bs;
        uint64_t ino_off = itab + (2 - 1) * isz;
        if (ino_off + 50 < size) {
            img[ino_off + 40] = 0xAA;
            img[ino_off + 41] = 0x55;
            img[ino_off + 44] = 0xFF; /* bogus entries_count */
        }
        break;
    }
    case 4: { /* directory entry rec_len = 0 in root dir block */
        uint64_t blk = root_dir_block(img);
        if (blk && blk * 1 + 8 < size) {
            img[blk] = 2;      /* inode */
            img[blk + 4] = 0;  /* rec_len low */
            img[blk + 5] = 0;  /* rec_len high -> 0 */
        }
        break;
    }
    default: { /* broad random corruption */
        for (int k = 0; k < 200; k++) {
            size_t o = rnd() % size;
            img[o] = (uint8_t)rnd();
        }
        break;
    }
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <valid_ext4_image>\n", argv[0]);
        return 1;
    }

    const char *base_path = argv[1];

    FILE *fp = fopen(base_path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long fsz = ftell(fp);
    assert(fsz > 0);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    uint8_t *base = malloc((size_t)fsz);
    uint8_t *img = malloc((size_t)fsz);
    assert(base != NULL && img != NULL);
    assert(fread(base, 1, (size_t)fsz, fp) == (size_t)fsz);
    fclose(fp);

    signal(SIGALRM, watchdog);

    printf("[test_corrupt_fuzz] Running %d corruption cases on: %s\n",
           FUZZ_CASES, base_path);

    for (int c = 0; c < FUZZ_CASES; c++) {
        memcpy(img, base, (size_t)fsz);
        g_rng = 0x9E3779B9u ^ (uint32_t)(c * 2654435761u);
        int mode = c % 6;

        if (mode == 4 && root_dir_block(img) == 0)
            mode = 5;

        mutate(img, (size_t)fsz, mode);

        alarm(5);

        FILE *out = fopen(IMG_TMP, "wb");
        assert(out != NULL);
        assert(fwrite(img, 1, (size_t)fsz, out) == (size_t)fsz);
        fclose(out);

        ext4_probe_info_t info;
        (void)ext4_probe_device(IMG_TMP, &info);

        struct ext4_blockdev *bdev = blockdev_mac_create(IMG_TMP, true);
        if (bdev) {
            if (ext4_device_register(bdev, "fuzz_dev") == EOK) {
                if (ext4_mount("fuzz_dev", "/fz/", true) == EOK) {
                    {
                        struct ext4_mount_stats st;
                        (void)ext4_mount_point_stats("/fz/", &st);
                    }

                    ext4_dir d;
                    char first_file[300] = {0};
                    if (ext4_dir_open(&d, "/fz/") == EOK) {
                        const ext4_direntry *de;
                        int guard = 0;
                        while ((de = ext4_dir_entry_next(&d)) != NULL) {
                            if (!first_file[0] && de->inode_type == EXT4_DE_REG_FILE &&
                                de->name_length > 0 && de->name_length < 255) {
                                snprintf(first_file, sizeof(first_file), "/fz/%.*s",
                                         (int)de->name_length, (const char *)de->name);
                            }
                            if (++guard > 10000)
                                break;
                        }
                        if (mode == 3)
                            assert(guard == 0);
                        (void)ext4_dir_close(&d);
                    }

                    if (mode == 3) {
                        uint32_t dummy_ino = 0;
                        struct ext4_inode dummy_inode;
                        assert(ext4_raw_inode_fill("/fz/probe", &dummy_ino, &dummy_inode) != EOK);
                    }

                    if (first_file[0]) {
                        ext4_file f;
                        if (ext4_fopen2(&f, first_file, O_RDONLY) == EOK) {
                            char tmp[512];
                            size_t rcnt = 0;
                            (void)ext4_fread(&f, tmp, sizeof(tmp), &rcnt);
                            (void)ext4_fclose(&f);
                        }
                    }

                    (void)ext4_umount("/fz/");
                }
                (void)ext4_device_unregister("fuzz_dev");
            }
            blockdev_mac_destroy(bdev);
        }

        alarm(0);
        printf("  [fuzz %02d/%d] mode=%d survived\n", c + 1, FUZZ_CASES, mode);
    }

    unlink(IMG_TMP);
    free(base);
    free(img);
    printf("[test_corrupt_fuzz] ALL %d CORRUPTION CASES SURVIVED!\n", FUZZ_CASES);
    return 0;
}
