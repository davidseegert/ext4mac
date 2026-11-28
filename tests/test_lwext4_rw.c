/**
 * @file  test_lwext4_rw.c
 * @brief Direct verification of ext2/3/4 read and write operations using blockdev_mac.
 */

#include "blockdev_mac.h"
#include <ext4.h>
#include <ext4_errno.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <image_or_device>\n", argv[0]);
        return 1;
    }

    const char *img_path = argv[1];
    printf("[test_lwext4_rw] Testing read/write operations on: %s\n", img_path);

    /* 1. Create blockdev */
    struct ext4_blockdev *bdev = blockdev_mac_create(img_path, false);
    assert(bdev != NULL);

    /* 2. Register device */
    int r = ext4_device_register(bdev, "test_dev");
    assert(r == EOK);

    /* 3. Mount filesystem */
    r = ext4_mount("test_dev", "/mp/", false);
    if (r != EOK) {
        printf("ext4_mount returned %d, attempting recovery...\n", r);
        ext4_recover("/mp/");
        r = ext4_mount("test_dev", "/mp/", false);
    }
    assert(r == EOK);
    printf("  [PASS] Filesystem mounted successfully\n");

    /* 4. Start journal */
    ext4_journal_start("/mp/");

    /* 5. Create a directory */
    r = ext4_dir_mk("/mp/testdir");
    assert(r == EOK || r == EEXIST);
    printf("  [PASS] Directory created: /mp/testdir\n");

    /* 6. Create and write to a file */
    ext4_file f;
    r = ext4_fopen(&f, "/mp/testdir/hello.txt", "wb");
    assert(r == EOK);

    const char *message = "Hello from ext4 macOS driver!";
    size_t wcnt = 0;
    r = ext4_fwrite(&f, message, strlen(message), &wcnt);
    assert(r == EOK);
    assert(wcnt == strlen(message));
    ext4_fclose(&f);
    printf("  [PASS] Wrote %zu bytes to /mp/testdir/hello.txt\n", wcnt);

    /* 7. Read back and verify contents */
    r = ext4_fopen(&f, "/mp/testdir/hello.txt", "rb");
    assert(r == EOK);

    char read_buf[64];
    memset(read_buf, 0, sizeof(read_buf));
    size_t rcnt = 0;
    r = ext4_fread(&f, read_buf, sizeof(read_buf) - 1, &rcnt);
    assert(r == EOK);
    assert(rcnt == strlen(message));
    assert(strcmp(read_buf, message) == 0);
    ext4_fclose(&f);
    printf("  [PASS] Read back verified: '%s'\n", read_buf);

    /* 8. Enumerate directory */
    ext4_dir dir;
    r = ext4_dir_open(&dir, "/mp/testdir");
    assert(r == EOK);
    bool found = false;
    const ext4_direntry *de;
    while ((de = ext4_dir_entry_next(&dir)) != NULL) {
        if (strncmp((const char *)de->name, "hello.txt", de->name_length) == 0) {
            found = true;
            break;
        }
    }
    ext4_dir_close(&dir);
    assert(found);
    printf("  [PASS] Directory enumeration found 'hello.txt'\n");

    /* 9. Test overwrite at offset 0 (header update test) */
    r = ext4_fopen(&f, "/mp/testdir/hello.txt", "r+b");
    assert(r == EOK);
    r = ext4_fseek(&f, 0, SEEK_SET);
    assert(r == EOK);
    const char *header_patch = "HELLO";
    r = ext4_fwrite(&f, header_patch, strlen(header_patch), &wcnt);
    assert(r == EOK);
    assert(wcnt == strlen(header_patch));
    ext4_fclose(&f);

    r = ext4_fopen(&f, "/mp/testdir/hello.txt", "rb");
    assert(r == EOK);
    memset(read_buf, 0, sizeof(read_buf));
    r = ext4_fread(&f, read_buf, sizeof(read_buf) - 1, &rcnt);
    assert(r == EOK);
    assert(strncmp(read_buf, "HELLO from ext4", 15) == 0);
    ext4_fclose(&f);
    printf("  [PASS] Overwrite at offset 0 verified: '%s'\n", read_buf);

    /* 10. Test rename */
    r = ext4_frename("/mp/testdir/hello.txt", "/mp/testdir/renamed.txt");
    assert(r == EOK);
    r = ext4_fopen(&f, "/mp/testdir/renamed.txt", "rb");
    assert(r == EOK);
    ext4_fclose(&f);
    printf("  [PASS] Rename verified: /mp/testdir/renamed.txt\n");

    /* 10b. 8 MB sequential write/read-back integrity (block cache + bounce buffer) */
    {
        const size_t big = 8 * 1024 * 1024;
        uint8_t *wbuf = malloc(big);
        uint8_t *rbuf = malloc(big);
        assert(wbuf != NULL && rbuf != NULL);

        for (size_t i = 0; i < big; i++)
            wbuf[i] = (uint8_t)((i * 31 + 7) ^ (i >> 8));
        memset(rbuf, 0, big);

        r = ext4_fopen(&f, "/mp/testdir/big.bin", "wb");
        assert(r == EOK);
        size_t done = 0;
        while (done < big) {
            size_t chunk = (big - done > 65536) ? 65536 : (big - done);
            wcnt = 0;
            r = ext4_fwrite(&f, wbuf + done, chunk, &wcnt);
            assert(r == EOK);
            assert(wcnt == chunk);
            done += wcnt;
        }
        ext4_fclose(&f);

        r = ext4_fopen(&f, "/mp/testdir/big.bin", "rb");
        assert(r == EOK);
        done = 0;
        while (done < big) {
            size_t chunk = (big - done > 65536) ? 65536 : (big - done);
            size_t rcnt = 0;
            r = ext4_fread(&f, rbuf + done, chunk, &rcnt);
            assert(r == EOK);
            assert(rcnt == chunk);
            done += rcnt;
        }
        ext4_fclose(&f);

        assert(memcmp(wbuf, rbuf, big) == 0);
        free(wbuf);
        free(rbuf);
        printf("  [PASS] 8 MB write/read-back integrity verified\n");
    }

    /* 11. Unmount cleanly */
    ext4_cache_flush("/mp/");
    ext4_journal_stop("/mp/");
    ext4_umount("/mp/");
    ext4_device_unregister("test_dev");
    blockdev_mac_destroy(bdev);

    printf("  [PASS] Clean unmount completed with journal flushed\n");
    printf("[test_lwext4_rw] ALL VERIFICATION CHECKS PASSED!\n");
    return 0;
}
