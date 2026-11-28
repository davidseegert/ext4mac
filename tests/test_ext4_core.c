/**
 * @file  test_ext4_core.c
 * @brief Smoke test for the shared ext4_core backend layer.
 */

#include "ext4_core.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static int list_cb(void *ctx, const char *name, const ext4_core_stat_t *st)
{
    int *count = (int *)ctx;
    (void)name;
    (void)st;
    (*count)++;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ext4_image>\n", argv[0]);
        return 1;
    }

    char err[256] = {0};
    ext4_core_t *core = ext4_core_mount_path(argv[1], false, err, sizeof(err));
    if (!core) {
        fprintf(stderr, "[test_ext4_core] mount failed: %s\n", err);
        return 1;
    }
    assert(!ext4_core_is_read_only(core));

    ext4_core_stat_t st;
    assert(ext4_core_stat(core, "/", &st) == 0);
    assert(st.nlink >= 1);

    ext4_core_statfs_t sfs;
    assert(ext4_core_statfs(core, &sfs) == 0);
    assert(sfs.total_blocks > 0);
    assert(sfs.free_blocks <= sfs.total_blocks);

    int entries = 0;
    assert(ext4_core_readdir(core, "/", list_cb, &entries) == 0);

    /* File lifecycle through the core layer. */
    ext4_core_file_t *f = NULL;
    assert(ext4_core_create(core, "/core_file.txt", 0644, false, false,
                            &f) == 0);
    assert(f != NULL);
    size_t put = 0;
    assert(ext4_core_write(f, "core-layer-data", 15, 0, &put) == 0);
    assert(put == 15);
    assert(ext4_core_file_sync(f) == 0);
    assert(ext4_core_close(f) == 0);

    char buf[32];
    memset(buf, 0, sizeof(buf));
    assert(ext4_core_open(core, "/core_file.txt", 0 /* O_RDONLY */, &f) == 0);
    size_t got = 0;
    assert(ext4_core_read(f, buf, sizeof(buf), 0, &got) == 0);
    assert(got == 15);
    assert(memcmp(buf, "core-layer-data", 15) == 0);
    assert(ext4_core_close(f) == 0);

    assert(ext4_core_stat(core, "/core_file.txt", &st) == 0);
    assert(st.size == 15);

    /* Read at / past EOF must return 0 with got == 0. */
    assert(ext4_core_open(core, "/core_file.txt", O_RDONLY, &f) == 0);
    assert(ext4_core_read(f, buf, sizeof(buf), 15, &got) == 0 && got == 0);
    assert(ext4_core_read(f, buf, sizeof(buf), 4096, &got) == 0 && got == 0);
    assert(ext4_core_close(f) == 0);

    /* Exclusive create on an existing file must fail with EEXIST. */
    assert(ext4_core_create(core, "/core_file.txt", 0644, false, true,
                            NULL) == EEXIST);

    /* Partial chown (-1) must preserve the untouched id. */
    assert(ext4_core_chown(core, "/core_file.txt", 123, 456) == 0);
    assert(ext4_core_chown(core, "/core_file.txt", -1, 789) == 0);
    assert(ext4_core_stat(core, "/core_file.txt", &st) == 0);
    assert(st.uid == 123 && st.gid == 789);
    assert(ext4_core_chown(core, "/core_file.txt", 321, -1) == 0);
    assert(ext4_core_stat(core, "/core_file.txt", &st) == 0);
    assert(st.uid == 321 && st.gid == 789);

    /* Sparse extension through the core. */
    assert(ext4_core_truncate(core, "/core_file.txt", 8192) == 0);
    assert(ext4_core_stat(core, "/core_file.txt", &st) == 0);
    assert(st.size == 8192);
    assert(st.blocks < 8192 / 512);

    /* xattrs */
    assert(ext4_core_xattr_set(core, "/core_file.txt", "user.core", "v", 1) == 0);
    memset(buf, 0, sizeof(buf));
    assert(ext4_core_xattr_get(core, "/core_file.txt", "user.core", buf,
                               sizeof(buf), &got) == 0);
    assert(got == 1 && buf[0] == 'v');
    assert(ext4_core_xattr_remove(core, "/core_file.txt", "user.core") == 0);

    /* rename + mkdir + rmdir */
    assert(ext4_core_rename(core, "/core_file.txt", "/core_moved.txt") == 0);
    assert(ext4_core_stat(core, "/core_file.txt", &st) != 0);
    assert(ext4_core_stat(core, "/core_moved.txt", &st) == 0);

    assert(ext4_core_create(core, "/core_dir", 0755, true, false, NULL) == 0);
    assert(ext4_core_stat(core, "/core_dir", &st) == 0);
    assert(ext4_core_unlink(core, "/core_dir", true) == 0);
    assert(ext4_core_unlink(core, "/core_moved.txt", false) == 0);

    /* Removing a non-empty directory must return ENOTEMPTY without deleting children. */
    assert(ext4_core_create(core, "/nonempty_dir", 0755, true, false,
                            NULL) == 0);
    assert(ext4_core_create(core, "/nonempty_dir/child.txt", 0644, false,
                            false, NULL) == 0);
    assert(ext4_core_unlink(core, "/nonempty_dir", true) == ENOTEMPTY);
    assert(ext4_core_stat(core, "/nonempty_dir/child.txt", &st) == 0);
    assert(ext4_core_unlink(core, "/nonempty_dir/child.txt", false) == 0);
    assert(ext4_core_unlink(core, "/nonempty_dir", true) == 0);

    assert(ext4_core_sync(core) == 0);

    /* Unlinked-while-open handle semantics */
    {
        ext4_core_file_t *uf = NULL;
        assert(ext4_core_create(core, "/unlinked_open.txt", 0644, false, true, &uf) == 0);
        uint32_t uino = ext4_core_file_inode(uf);
        assert(uino != 0);
        size_t uput = 0;
        assert(ext4_core_write(uf, "alive", 5, 0, &uput) == 0 && uput == 5);
        assert(ext4_core_unlink(core, "/unlinked_open.txt", false) == 0);
        assert(ext4_core_stat(core, "/unlinked_open.txt", &st) == ENOENT);
        assert(ext4_core_fstat(uf, &st) == 0);
        assert(st.nlink == 0 && st.size == 5);
        char ubuf[16] = {0};
        size_t ugot = 0;
        assert(ext4_core_read(uf, ubuf, sizeof(ubuf), 0, &ugot) == 0 && ugot == 5);
        assert(memcmp(ubuf, "alive", 5) == 0);
        assert(ext4_core_ftruncate(uf, 3) == 0);
        assert(ext4_core_fstat(uf, &st) == 0 && st.size == 3);
        assert(ext4_core_close(uf) == 0);
        assert(ext4_core_stat_ino(core, uino, &st) != 0 || st.nlink == 0);
    }

    /* Inode-direct APIs */
    {
        ext4_core_file_t *inf = NULL;
        assert(ext4_core_create(core, "/ino_target.txt", 0644, false, true, &inf) == 0);
        uint32_t ino = ext4_core_file_inode(inf);
        assert(ext4_core_close(inf) == 0);

        assert(ext4_core_chmod_ino(core, ino, 0600) == 0);
        assert(ext4_core_chown_ino(core, ino, 42, 84) == 0);
        assert(ext4_core_utimens_ino(core, ino, true, 1800000000LL, 123,
                                     true, 1800000005LL, 456) == 0);
        assert(ext4_core_stat_ino(core, ino, &st) == 0);
        assert((st.mode & 0777) == 0600);
        assert(st.uid == 42 && st.gid == 84);
        assert(st.mtime_sec == 1800000005LL);

        assert(ext4_core_open_ino(core, ino, O_RDWR, &inf) == 0);
        size_t iput = 0;
        assert(ext4_core_write(inf, "via-ino", 7, 0, &iput) == 0 && iput == 7);
        assert(ext4_core_close(inf) == 0);

        assert(ext4_core_xattr_set_ino(core, ino, "com.apple.FinderInfo",
                                       "finfo", 5, XATTR_CREATE) == 0);
        assert(ext4_core_xattr_set_ino(core, ino, "com.apple.FinderInfo",
                                       "dup", 3, XATTR_CREATE) == EEXIST);
        assert(ext4_core_xattr_set_ino(core, ino, "com.apple.FinderInfo",
                                       "f2", 2, XATTR_REPLACE) == 0);
        char xval[16] = {0};
        size_t xout = 0;
        assert(ext4_core_xattr_get_ino(core, ino, "com.apple.FinderInfo",
                                       xval, sizeof(xval), &xout) == 0);
        assert(xout == 2 && memcmp(xval, "f2", 2) == 0);
        assert(ext4_core_xattr_remove_ino(core, ino, "com.apple.FinderInfo") == 0);

        assert(ext4_core_symlink(core, "ino_target.txt", "/ino_link") == 0);
        assert(ext4_core_stat(core, "/ino_link", &st) == 0);
        char lbuf[64] = {0};
        size_t lout = 0;
        assert(ext4_core_readlink_ino(core, (uint32_t)st.ino, lbuf,
                                      sizeof(lbuf) - 1, &lout) == 0);
        assert(lout == 14 && strcmp(lbuf, "ino_target.txt") == 0);
        assert(ext4_core_unlink(core, "/ino_link", false) == 0);
        assert(ext4_core_unlink(core, "/ino_target.txt", false) == 0);
    }

    /* Concurrent second volume mount & isolation */
    {
        const char *img2 = "/tmp/test_core_second.img";
        FILE *fp = fopen(img2, "wb");
        assert(fp != NULL);
        assert(fseek(fp, 16 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, fp) != EOF);
        fclose(fp);

        /* Copy formatted image layout by running newfs_ext4-equivalent or dd?
         * Reuse the existing clean image via a copy after sync. */
        ext4_core_unmount(core);
        {
            FILE *src = fopen(argv[1], "rb");
            FILE *dst = fopen(img2, "wb");
            assert(src && dst);
            uint8_t buf4k[4096];
            size_t n;
            while ((n = fread(buf4k, 1, sizeof(buf4k), src)) > 0)
                assert(fwrite(buf4k, 1, n, dst) == n);
            fclose(src);
            fclose(dst);
        }

        core = ext4_core_mount_path(argv[1], false, err, sizeof(err));
        assert(core != NULL);
        ext4_core_t *core2 = ext4_core_mount_path(img2, false, err, sizeof(err));
        assert(core2 != NULL);

        ext4_core_file_t *f1 = NULL, *f2 = NULL;
        assert(ext4_core_create(core, "/vol1_only.txt", 0644, false, true, &f1) == 0);
        assert(ext4_core_create(core2, "/vol2_only.txt", 0644, false, true, &f2) == 0);
        size_t p1 = 0, p2 = 0;
        assert(ext4_core_write(f1, "one", 3, 0, &p1) == 0 && p1 == 3);
        assert(ext4_core_write(f2, "two", 3, 0, &p2) == 0 && p2 == 3);
        assert(ext4_core_close(f1) == 0);
        assert(ext4_core_close(f2) == 0);

        assert(ext4_core_stat(core, "/vol2_only.txt", &st) == ENOENT);
        assert(ext4_core_stat(core2, "/vol1_only.txt", &st) == ENOENT);
        assert(ext4_core_unlink(core, "/vol1_only.txt", false) == 0);

        ext4_core_unmount(core2);
        unlink(img2);
    }

    ext4_core_unmount(core);

    printf("[test_ext4_core] ALL SHARED-CORE CHECKS PASSED\n");
    return 0;
}
