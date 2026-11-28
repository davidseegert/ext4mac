/**
 * @file  test_ext4_fuse.c
 * @brief Unit tests for FUSE operations, probe fixes, and xattr handling.
 */

#include "../src/ext4_fuse.c"
#include "blockdev_mac.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>
#include <ext4_errno.h>
#include <ext4_inode.h>
#include <ext4_mkfs.h>
#include <ext4_crc32.h>
#include <ext4_super.h>
#include "ext4_probe.h"

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void test_probe_64bit_and_filename(const char *real_img)
{
    ext4_probe_info_t info;
    assert(ext4_probe_device(real_img, &info) == 0);
    assert(info.fs_type == EXT4_FS_TYPE_EXT4);
    assert(info.block_size == 4096);

    /* Synthetic 64-bit ext4 superblock inside a file named rootfs.img */
    const char *synth_path = "/tmp/rootfs.img";
    uint8_t img[4096];
    memset(img, 0, sizeof(img));
    uint8_t *sb = img + 1024;

    write_le32(&sb[4], 10);              /* s_blocks_count_lo */
    write_le32(&sb[12], 5);              /* s_free_blocks_count_lo */
    write_le32(&sb[24], 2);              /* s_log_block_size -> 4096 */
    write_le16(&sb[56], 0xEF53);         /* s_magic */
    write_le16(&sb[58], 1);              /* s_state = clean */
    write_le32(&sb[96], 0x0080 | 0x0040);/* 64BIT | EXTENTS */
    sb[104] = 0xab;                      /* non-zero uuid byte */
    write_le32(&sb[336], 1);             /* s_blocks_count_hi */
    write_le32(&sb[340], 0x11111111U);   /* s_r_blocks_count_hi (must NOT be used for free_blocks) */
    write_le32(&sb[344], 2);             /* s_free_blocks_count_hi */

    FILE *fp = fopen(synth_path, "wb");
    assert(fp != NULL);
    assert(fwrite(img, 1, sizeof(img), fp) == sizeof(img));
    fclose(fp);

    assert(ext4_probe_device(synth_path, &info) == 0);
    assert(info.has_64bit);
    assert(info.total_blocks == ((1ULL << 32) | 10ULL));
    assert(info.free_blocks == ((2ULL << 32) | 5ULL));
    assert(strcmp(info.volume_name, "ab000000") == 0);

    unlink(synth_path);
    printf("  [PASS] 64-bit probe free_blocks offset and rootfs.img handling\n");
}

typedef struct {
    int count_in_batch;
    int max_per_batch;
    int total_seen;
    off_t last_off;
    bool seen_dot;
    bool seen_dotdot;
    bool seen_file[250];
} readdir_test_ctx_t;

static int test_dir_filler(void *buf, const char *name, const struct stat *stbuf, off_t off)
{
    (void)stbuf;
    readdir_test_ctx_t *ctx = (readdir_test_ctx_t *)buf;
    if (ctx->count_in_batch >= ctx->max_per_batch) {
        return 1;
    }
    ctx->count_in_batch++;
    ctx->total_seen++;
    ctx->last_off = off;

    if (strcmp(name, ".") == 0) {
        assert(!ctx->seen_dot);
        ctx->seen_dot = true;
    } else if (strcmp(name, "..") == 0) {
        assert(!ctx->seen_dotdot);
        ctx->seen_dotdot = true;
    } else if (strncmp(name, "file_", 5) == 0) {
        int idx = atoi(name + 5);
        assert(idx >= 0 && idx < 250);
        assert(!ctx->seen_file[idx]);
        ctx->seen_file[idx] = true;
    }
    return 0;
}

static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16le(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* Unmounts the active g_core mount. */
static void sparse_unmount(struct ext4_blockdev *bdev)
{
    (void)bdev;
    ext4_core_unmount(g_core);
    g_core = NULL;
}

static struct ext4_blockdev *sparse_remount(const char *img_path)
{
    char err[256] = {0};
    g_core = ext4_core_mount_path(img_path, false, err, sizeof(err));
    assert(g_core != NULL);
    g_config.read_only = ext4_core_is_read_only(g_core);
    return NULL;
}

/* Punches a hole at logical block `lblk` by editing the inode's extent root
 * directly in the raw image (requires a leaf extent root, depth 0). */
static void punch_raw_extent_block(const char *img, uint32_t ino, uint32_t lblk)
{
    FILE *fp = fopen(img, "r+b");
    assert(fp != NULL);

    uint8_t sb[1024];
    assert(fseek(fp, 1024, SEEK_SET) == 0);
    assert(fread(sb, 1, sizeof(sb), fp) == sizeof(sb));

    uint32_t bs = 1024U << sb[24];
    uint32_t ipg = rd32le(sb + 40);
    uint16_t inode_size = rd16le(sb + 88);
    uint32_t fdb = rd32le(sb + 20);
    uint32_t group = (ino - 1) / ipg;

    uint8_t bgd[32];
    uint64_t bgd_off = (uint64_t)(fdb + 1 + group) * bs;
    assert(fseek(fp, (long)bgd_off, SEEK_SET) == 0);
    assert(fread(bgd, 1, sizeof(bgd), fp) == sizeof(bgd));

    uint64_t itable_off = (uint64_t)rd32le(bgd + 8) * bs;
    uint64_t ino_off = itable_off + (uint64_t)((ino - 1) % ipg) * inode_size;

    uint8_t inode[256];
    assert(inode_size <= sizeof(inode));
    assert(fseek(fp, (long)ino_off, SEEK_SET) == 0);
    assert(fread(inode, 1, inode_size, fp) == (size_t)inode_size);

    uint8_t *eh = inode + 40;
    assert(rd16le(eh) == 0xF30A);
    assert(rd16le(eh + 6) == 0);

    uint16_t n = rd16le(eh + 2);
    int hit = -1;
    for (uint16_t i = 0; i < n; i++) {
        uint8_t *e = eh + 12 + 12 * (size_t)i;
        uint32_t b0 = rd32le(e);
        uint16_t len = rd16le(e + 4);
        if (lblk >= b0 && lblk < b0 + len) {
            hit = (int)i;
            break;
        }
    }
    assert(hit >= 0);

    uint8_t *e = eh + 12 + 12 * (size_t)hit;
    uint32_t b0 = rd32le(e);
    uint16_t len = rd16le(e + 4);
    uint32_t start = rd32le(e + 8) | ((uint32_t)rd16le(e + 6) << 16);

    if (len == 1) {
        memmove(e, e + 12, (size_t)(n - hit - 1) * 12);
        n--;
        write_le16(eh + 2, n);
    } else if (lblk == b0) {
        write_le32(e, b0 + 1);
        write_le16(e + 4, (uint16_t)(len - 1));
        start++;
        write_le16(e + 6, (uint16_t)(start >> 16));
        write_le32(e + 8, start & 0xffffffffU);
    } else if (lblk == b0 + len - 1) {
        write_le16(e + 4, (uint16_t)(len - 1));
    } else {
        assert(n < rd16le(eh + 4));
        uint32_t tail_len = b0 + len - (lblk + 1);
        write_le16(e + 4, (uint16_t)(lblk - b0));
        memmove(e + 24, e + 12, (size_t)(n - hit - 1) * 12);
        uint8_t *ne = e + 12;
        uint32_t nstart = start + (lblk - b0 + 1);
        write_le32(ne, lblk + 1);
        write_le16(ne + 4, (uint16_t)tail_len);
        write_le16(ne + 6, (uint16_t)(nstart >> 16));
        write_le32(ne + 8, nstart & 0xffffffffU);
        n++;
        write_le16(eh + 2, n);
    }

    uint32_t iblocks = rd32le(inode + 28);
    write_le32(inode + 28, iblocks - (bs / 512));

    assert(fseek(fp, (long)ino_off, SEEK_SET) == 0);
    assert(fwrite(inode, 1, inode_size, fp) == (size_t)inode_size);
    fclose(fp);
}

/* Sets, gets, lists, updates, and removes enough xattr data to spill out of
 * the inode body into an external xattr block. */
static bool g_r_backup_seen;
static bool g_hidden_open_seen;

static int scan_r_backup_filler(void *buf, const char *name,
                                const struct stat *stbuf, off_t off)
{
    (void)buf;
    (void)stbuf;
    (void)off;
    if (strncmp(name, ".r_", 3) == 0)
        g_r_backup_seen = true;
    if (strncmp(name, ".ext4mac_open_", 14) == 0)
        g_hidden_open_seen = true;
    return 0;
}

static void run_xattr_spill_test(void)
{
    char val[64], val2[64], got[128], lbuf[256];
    char name[32];

    memset(&val[0], 0, sizeof(val));
    for (int k = 0; k < 4; k++) {
        memset(val, (char)('A' + k), 60);
        snprintf(name, sizeof(name), "user.spill%d", k);
        assert(ext4_fuse_setxattr("/xattr_spill.txt", name, val, 60, 0, 0) == 0);
    }

    for (int k = 0; k < 4; k++) {
        memset(val, (char)('A' + k), 60);
        snprintf(name, sizeof(name), "user.spill%d", k);
        assert(ext4_fuse_getxattr("/xattr_spill.txt", name, got, sizeof(got), 0) == 60);
        assert(memcmp(got, val, 60) == 0);
    }

    int lsz = ext4_fuse_listxattr("/xattr_spill.txt", lbuf, sizeof(lbuf));
    assert(lsz > 0);
    int found = 0;
    for (int off = 0; off < lsz; ) {
        const char *n = lbuf + off;
        if (strncmp(n, "user.spill", 10) == 0)
            found++;
        off += (int)strlen(n) + 1;
    }
    assert(found == 4);

    memset(val2, 'Z', 60);
    assert(ext4_fuse_setxattr("/xattr_spill.txt", "user.spill1", val2, 60, XATTR_REPLACE, 0) == 0);
    assert(ext4_fuse_getxattr("/xattr_spill.txt", "user.spill1", got, sizeof(got), 0) == 60);
    assert(memcmp(got, val2, 60) == 0);

    for (int k = 0; k < 4; k++) {
        snprintf(name, sizeof(name), "user.spill%d", k);
        assert(ext4_fuse_removexattr("/xattr_spill.txt", name) == 0);
        assert(ext4_fuse_getxattr("/xattr_spill.txt", name, got, sizeof(got), 0) == -ENOATTR);
    }
    assert(ext4_fuse_listxattr("/xattr_spill.txt", lbuf, sizeof(lbuf)) == 0);
}

/* Points dst_ino's i_file_acl at src_ino's external xattr block and marks
 * the block as shared (refcount 2), mimicking filesystems created on Linux. */
static void share_raw_xattr_block(const char *img, uint32_t dst_ino, uint32_t src_ino)
{
    FILE *fp = fopen(img, "r+b");
    assert(fp != NULL);

    uint8_t sb[1024];
    assert(fseek(fp, 1024, SEEK_SET) == 0);
    assert(fread(sb, 1, sizeof(sb), fp) == sizeof(sb));

    uint32_t bs = 1024U << sb[24];
    uint32_t ipg = rd32le(sb + 40);
    uint16_t inode_size = rd16le(sb + 88);
    uint32_t fdb = rd32le(sb + 20);
    uint32_t group = (dst_ino - 1) / ipg;

    uint8_t bgd[32];
    uint64_t bgd_off = (uint64_t)(fdb + 1 + group) * bs;
    assert(fseek(fp, (long)bgd_off, SEEK_SET) == 0);
    assert(fread(bgd, 1, sizeof(bgd), fp) == sizeof(bgd));

    uint64_t itable_off = (uint64_t)rd32le(bgd + 8) * bs;
    uint64_t dst_off = itable_off + (uint64_t)((dst_ino - 1) % ipg) * inode_size;
    uint64_t src_off = itable_off + (uint64_t)((src_ino - 1) % ipg) * inode_size;

    uint8_t inode[256];
    assert(inode_size <= sizeof(inode));
    assert(fseek(fp, (long)src_off, SEEK_SET) == 0);
    assert(fread(inode, 1, inode_size, fp) == (size_t)inode_size);

    uint32_t xblk = rd32le(inode + 104);
    assert(xblk != 0);

    assert(fseek(fp, (long)dst_off, SEEK_SET) == 0);
    assert(fread(inode, 1, inode_size, fp) == (size_t)inode_size);
    write_le32(inode + 104, xblk);
    assert(fseek(fp, (long)dst_off, SEEK_SET) == 0);
    assert(fwrite(inode, 1, inode_size, fp) == (size_t)inode_size);

    uint8_t refcnt[4];
    assert(fseek(fp, (long)(xblk * bs) + 4, SEEK_SET) == 0);
    assert(fread(refcnt, 1, sizeof(refcnt), fp) == sizeof(refcnt));
    write_le32(refcnt, 2);
    assert(fseek(fp, (long)(xblk * bs) + 4, SEEK_SET) == 0);
    assert(fwrite(refcnt, 1, sizeof(refcnt), fp) == sizeof(refcnt));
    fclose(fp);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ext4_image>\n", argv[0]);
        return 1;
    }

    const char *img_path = argv[1];
    printf("[test_ext4_fuse] Testing FUSE operations on: %s\n", img_path);

    /* 1. Probe tests */
    test_probe_64bit_and_filename(img_path);

    /* Mount via ext4_core */
    memset(&g_config, 0, sizeof(g_config));
    g_config.device_path = img_path;
    g_config.mount_point = "/tmp/test_mp";
    g_config.volume_name = "TEST";
    g_config.read_only = false;
    g_config.use_id_override = false;

    struct ext4_blockdev *bdev = sparse_remount(img_path);

    /* 2. Read at/past EOF + concurrent handle size refresh */
    struct fuse_file_info fi_a = {0};
    struct fuse_file_info fi_b = {0};
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/test_rw.txt", 0644, &fi_a) == 0);
    assert(ext4_fuse_write("/test_rw.txt", "hello", 5, 0, &fi_a) == 5);
    assert(ext4_fuse_release("/test_rw.txt", &fi_a) == 0);

    memset(&fi_a, 0, sizeof(fi_a));
    memset(&fi_b, 0, sizeof(fi_b));
    fi_a.flags = O_RDONLY;
    fi_b.flags = O_RDWR;
    assert(ext4_fuse_open("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_open("/test_rw.txt", &fi_b) == 0);

    char buf[64];
    assert(ext4_fuse_read("/test_rw.txt", buf, sizeof(buf), 5, &fi_a) == 0);
    assert(ext4_fuse_read("/test_rw.txt", buf, sizeof(buf), 100, &fi_a) == 0);

    assert(ext4_fuse_write("/test_rw.txt", "world!", 6, 5, &fi_b) == 6);
    memset(buf, 0, sizeof(buf));
    assert(ext4_fuse_read("/test_rw.txt", buf, sizeof(buf), 5, &fi_a) == 6);
    assert(memcmp(buf, "world!", 6) == 0);
    assert(ext4_fuse_release("/test_rw.txt", &fi_a) == 0);

    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR;
    assert(ext4_fuse_open("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_write("/test_rw.txt", "X", 1, 11, &fi_a) == 1);
    memset(buf, 0, sizeof(buf));
    assert(ext4_fuse_read("/test_rw.txt", buf, sizeof(buf), 0, &fi_b) == 12);
    assert(memcmp(buf, "helloworld!X", 12) == 0);
    assert(ext4_fuse_release("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_release("/test_rw.txt", &fi_b) == 0);
    printf("  [PASS] read EOF returns 0 and concurrent handles stay coherent\n");

    /* 3. write / truncate / ftruncate update mtime and ctime */
    struct stat st;
    struct timespec old_tv[2] = { {1000000, 0}, {1000000, 0} };
    assert(ext4_fuse_utimens("/test_rw.txt", old_tv) == 0);
    assert(ext4_fuse_getattr("/test_rw.txt", &st) == 0);
    assert(st.st_mtime == 1000000);

    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR;
    assert(ext4_fuse_open("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_write("/test_rw.txt", "Y", 1, 0, &fi_a) == 1);
    assert(ext4_fuse_release("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_getattr("/test_rw.txt", &st) == 0);
    assert(st.st_mtime > 1000000 && st.st_ctime > 1000000);

    assert(ext4_fuse_utimens("/test_rw.txt", old_tv) == 0);
    assert(ext4_fuse_truncate("/test_rw.txt", 4) == 0);
    assert(ext4_fuse_getattr("/test_rw.txt", &st) == 0);
    assert(st.st_size == 4);
    assert(st.st_mtime > 1000000 && st.st_ctime > 1000000);

    assert(ext4_fuse_utimens("/test_rw.txt", old_tv) == 0);
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR;
    assert(ext4_fuse_open("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_ftruncate("/test_rw.txt", 10, &fi_a) == 0);
    assert(ext4_fuse_release("/test_rw.txt", &fi_a) == 0);
    assert(ext4_fuse_getattr("/test_rw.txt", &st) == 0);
    assert(st.st_size == 10);
    assert(st.st_mtime > 1000000 && st.st_ctime > 1000000);
    printf("  [PASS] write, truncate, and ftruncate update mtime/ctime\n");

    /* 4. create and mknod non-truncation and O_EXCL */
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/keep.txt", 0640, &fi_a) == 0);
    assert(ext4_fuse_write("/keep.txt", "important_data", 14, 0, &fi_a) == 14);
    assert(ext4_fuse_release("/keep.txt", &fi_a) == 0);

    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT | O_EXCL;
    assert(ext4_fuse_create("/keep.txt", 0777, &fi_a) == -EEXIST);

    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/keep.txt", 0777, &fi_a) == 0);
    assert(ext4_fuse_read("/keep.txt", buf, sizeof(buf), 0, &fi_a) == 14);
    assert(memcmp(buf, "important_data", 14) == 0);
    assert(ext4_fuse_release("/keep.txt", &fi_a) == 0);
    assert(ext4_fuse_getattr("/keep.txt", &st) == 0);
    assert(st.st_size == 14);
    assert((st.st_mode & 0777) == 0640);

    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT | O_TRUNC;
    assert(ext4_fuse_create("/keep.txt", 0777, &fi_a) == 0);
    assert(ext4_fuse_write("/keep.txt", "mknod_keep", 10, 0, &fi_a) == 10);
    assert(ext4_fuse_release("/keep.txt", &fi_a) == 0);
    assert(ext4_fuse_getattr("/keep.txt", &st) == 0);
    assert(st.st_size == 10);
    assert((st.st_mode & 0777) == 0640);

    assert(ext4_fuse_mknod("/keep.txt", S_IFREG | 0600, 0) == -EEXIST);
    assert(ext4_fuse_getattr("/keep.txt", &st) == 0);
    assert(st.st_size == 10);
    printf("  [PASS] create and mknod preserve existing files and honor O_EXCL/O_TRUNC\n");

    /* 5. mkdir / unlink / rmdir type checks */
    assert(ext4_fuse_mkdir("/dir1", 0755) == 0);
    assert(ext4_fuse_mkdir("/dir1", 0755) == -EEXIST);
    assert(ext4_fuse_unlink("/dir1") == -EISDIR);
    assert(ext4_fuse_rmdir("/keep.txt") == -ENOTDIR);
    printf("  [PASS] mkdir/unlink/rmdir error semantics\n");

    /* 6. rename semantics */
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/src.txt", 0644, &fi_a) == 0);
    assert(ext4_fuse_write("/src.txt", "source_payload", 14, 0, &fi_a) == 14);
    assert(ext4_fuse_release("/src.txt", &fi_a) == 0);

    assert(ext4_fuse_link("/src.txt", "/src_hl.txt") == 0);
    assert(ext4_fuse_rename("/src.txt", "/src_hl.txt") == 0);
    assert(ext4_fuse_getattr("/src.txt", &st) == 0);
    assert(ext4_fuse_getattr("/src_hl.txt", &st) == 0);

    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/dst.txt", 0644, &fi_a) == 0);
    assert(ext4_fuse_write("/dst.txt", "dest_payload", 12, 0, &fi_a) == 12);
    assert(ext4_fuse_release("/dst.txt", &fi_a) == 0);

    assert(ext4_fuse_rename("/src.txt", "/dst.txt") == 0);
    assert(ext4_fuse_getattr("/src.txt", &st) == -ENOENT);
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDONLY;
    assert(ext4_fuse_open("/dst.txt", &fi_a) == 0);
    assert(ext4_fuse_read("/dst.txt", buf, sizeof(buf), 0, &fi_a) == 14);
    assert(memcmp(buf, "source_payload", 14) == 0);
    assert(ext4_fuse_release("/dst.txt", &fi_a) == 0);

    assert(ext4_fuse_mkdir("/dir_nonempty", 0755) == 0);
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/dir_nonempty/child.txt", 0644, &fi_a) == 0);
    assert(ext4_fuse_release("/dir_nonempty/child.txt", &fi_a) == 0);

    assert(ext4_fuse_rename("/dir1", "/dir_nonempty") == -ENOTEMPTY);
    assert(ext4_fuse_getattr("/dir_nonempty/child.txt", &st) == 0);
    assert(ext4_fuse_rename("/dir_nonempty", "/dir_nonempty/sub") == -EINVAL);

    assert(ext4_fuse_mkdir("/dir_empty", 0755) == 0);
    assert(ext4_fuse_rename("/dir1", "/dir_empty") == 0);
    assert(ext4_fuse_getattr("/dir1", &st) == -ENOENT);
    assert(ext4_fuse_getattr("/dir_empty", &st) == 0);

    /* type mismatch must be rejected before any change */
    assert(ext4_fuse_mkdir("/mm_dir", 0755) == 0);
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/mm_file", 0644, &fi_a) == 0);
    assert(ext4_fuse_release("/mm_file", &fi_a) == 0);
    assert(ext4_fuse_rename("/mm_file", "/mm_dir") == -EISDIR);
    assert(ext4_fuse_rename("/mm_dir", "/mm_file") == -ENOTDIR);
    assert(ext4_fuse_getattr("/mm_file", &st) == 0 && S_ISREG(st.st_mode));
    assert(ext4_fuse_getattr("/mm_dir", &st) == 0 && S_ISDIR(st.st_mode));
    assert(ext4_fuse_unlink("/mm_file") == 0);
    assert(ext4_fuse_rmdir("/mm_dir") == 0);

    /* overwrite keeps link counts accurate */
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/nlink_src", 0644, &fi_a) == 0);
    assert(ext4_fuse_release("/nlink_src", &fi_a) == 0);
    memset(&fi_a, 0, sizeof(fi_a));
    fi_a.flags = O_RDWR | O_CREAT;
    assert(ext4_fuse_create("/nlink_dst", 0644, &fi_a) == 0);
    assert(ext4_fuse_release("/nlink_dst", &fi_a) == 0);
    assert(ext4_fuse_rename("/nlink_src", "/nlink_dst") == 0);
    assert(ext4_fuse_getattr("/nlink_dst", &st) == 0);
    assert(st.st_nlink == 1);
    assert(ext4_fuse_unlink("/nlink_dst") == 0);
    assert(ext4_fuse_getattr("/dir_empty", &st) == 0);
    assert(st.st_nlink == 2);

    /* no temporary .r_* backup entries anywhere */
    g_r_backup_seen = false;
    struct fuse_file_info fi_root = {0};
    assert(ext4_fuse_opendir("/", &fi_root) == 0);
    assert(ext4_fuse_readdir("/", NULL, scan_r_backup_filler, 0, &fi_root) == 0);
    assert(ext4_fuse_releasedir("/", &fi_root) == 0);
    assert(!g_r_backup_seen);

    printf("  [PASS] rename hardlink no-op, atomic overwrite, and safety checks\n");

    /* 7. readdir pagination with 250+ files */
    assert(ext4_fuse_mkdir("/bigdir", 0755) == 0);
    for (int i = 0; i < 250; i++) {
        char fpath[64];
        snprintf(fpath, sizeof(fpath), "/bigdir/file_%03d", i);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create(fpath, 0644, &fi_a) == 0);
        assert(ext4_fuse_release(fpath, &fi_a) == 0);
    }

    struct fuse_file_info fi_dir = {0};
    assert(ext4_fuse_opendir("/bigdir", &fi_dir) == 0);
    readdir_test_ctx_t rctx;
    memset(&rctx, 0, sizeof(rctx));
    rctx.max_per_batch = 7;
    off_t dir_off = 0;
    int iterations = 0;
    while (1) {
        rctx.count_in_batch = 0;
        assert(ext4_fuse_readdir("/bigdir", &rctx, test_dir_filler, dir_off, &fi_dir) == 0);
        if (rctx.count_in_batch == 0) {
            break;
        }
        dir_off = rctx.last_off;
        iterations++;
        assert(iterations < 100);
    }
    assert(ext4_fuse_releasedir("/bigdir", &fi_dir) == 0);
    assert(rctx.seen_dot && rctx.seen_dotdot);
    assert(rctx.total_seen == 252);
    for (int i = 0; i < 250; i++) {
        assert(rctx.seen_file[i]);
    }
    printf("  [PASS] readdir pagination enumerated all 252 entries in %d batches\n", iterations);

    /* 8. chown with -1 and utimens error propagation */
    assert(ext4_fuse_chown("/dst.txt", 1000, 2000) == 0);
    assert(ext4_fuse_getattr("/dst.txt", &st) == 0);
    assert(st.st_uid == 1000 && st.st_gid == 2000);

    assert(ext4_fuse_chown("/dst.txt", (uid_t)-1, 3000) == 0);
    assert(ext4_fuse_getattr("/dst.txt", &st) == 0);
    assert(st.st_uid == 1000 && st.st_gid == 3000);

    assert(ext4_fuse_chown("/dst.txt", 4000, (gid_t)-1) == 0);
    assert(ext4_fuse_getattr("/dst.txt", &st) == 0);
    assert(st.st_uid == 4000 && st.st_gid == 3000);

    assert(ext4_fuse_utimens("/does_not_exist", NULL) == -ENOENT);
    printf("  [PASS] chown partial -1 preservation and utimens error propagation\n");

    /* 9. fsync & fsyncdir */
    assert(ext4_fuse_fsync("/dst.txt", 0, NULL) == 0);
    assert(ext4_fuse_fsyncdir("/bigdir", 0, NULL) == 0);
    printf("  [PASS] fsync and fsyncdir hardware sync\n");

    /* 10. Extended attributes */
    assert(ext4_fuse_setxattr("/xattr_missing", "user.a", "1", 1, 0, 0) == -ENOENT);
    assert(ext4_fuse_getxattr("/xattr_missing", "user.a", buf, sizeof(buf), 0) == -ENOENT);
    assert(ext4_fuse_listxattr("/xattr_missing", buf, sizeof(buf)) == -ENOENT);
    assert(ext4_fuse_removexattr("/xattr_missing", "user.a") == -ENOENT);

    assert(ext4_fuse_listxattr("/dst.txt", buf, sizeof(buf)) == 0);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.quarantine", buf, sizeof(buf), 0) == -ENOATTR);
    assert(ext4_fuse_removexattr("/dst.txt", "com.apple.quarantine") == -ENOATTR);

    assert(ext4_fuse_setxattr("/dst.txt", "com.apple.quarantine", "0081;abc", 8, XATTR_REPLACE, 0) == -ENOATTR);
    assert(ext4_fuse_setxattr("/dst.txt", "com.apple.quarantine", "0081;abc", 8, XATTR_CREATE, 0) == 0);
    assert(ext4_fuse_setxattr("/dst.txt", "com.apple.quarantine", "0081;def", 8, XATTR_CREATE, 0) == -EEXIST);
    assert(ext4_fuse_setxattr("/dst.txt", "com.apple.quarantine", "0081;def", 8, XATTR_REPLACE, 0) == 0);

    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.quarantine", NULL, 0, 0) == 8);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.quarantine", buf, 4, 0) == -ERANGE);
    memset(buf, 0, sizeof(buf));
    assert(ext4_fuse_getxattr("/dst.txt", "user.com.apple.quarantine", buf, sizeof(buf), 0) == 8);
    assert(memcmp(buf, "0081;def", 8) == 0);

    assert(ext4_fuse_setxattr("/dst.txt", "security.capability", "capdata", 7, 0, 0) == 0);
    memset(buf, 0, sizeof(buf));
    assert(ext4_fuse_getxattr("/dst.txt", "security.capability", buf, sizeof(buf), 0) == 7);
    assert(memcmp(buf, "capdata", 7) == 0);

    int lsz = ext4_fuse_listxattr("/dst.txt", NULL, 0);
    assert(lsz > 0);
    char lbuf[256];
    assert(ext4_fuse_listxattr("/dst.txt", lbuf, 4) == -ERANGE);
    assert(ext4_fuse_listxattr("/dst.txt", lbuf, sizeof(lbuf)) == lsz);
    bool found_q = false, found_cap = false;
    for (int off = 0; off < lsz; ) {
        const char *name = lbuf + off;
        if (strcmp(name, "user.com.apple.quarantine") == 0) found_q = true;
        if (strcmp(name, "security.capability") == 0) found_cap = true;
        off += (int)strlen(name) + 1;
    }
    assert(found_q && found_cap);

    assert(ext4_fuse_removexattr("/dst.txt", "com.apple.quarantine") == 0);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.quarantine", buf, sizeof(buf), 0) == -ENOATTR);
    assert(ext4_fuse_removexattr("/dst.txt", "security.capability") == 0);
    assert(ext4_fuse_listxattr("/dst.txt", lbuf, sizeof(lbuf)) == 0);

    /* 10b. macOS FUSE2 xattr position ABI */
    assert(ext4_fuse_setxattr("/dst.txt", "user.pos", "abcdefgh", 8, 0, 7) == -EINVAL);
    assert(ext4_fuse_setxattr("/dst.txt", "user.pos", "abcdefgh", 8, 0, 0) == 0);
    assert(ext4_fuse_getxattr("/dst.txt", "user.pos", buf, sizeof(buf), 7) == -EINVAL);
    assert(ext4_fuse_getxattr("/dst.txt", "user.pos", buf, sizeof(buf), 0) == 8);
    assert(memcmp(buf, "abcdefgh", 8) == 0);

    assert(ext4_fuse_setxattr("/dst.txt", "com.apple.ResourceFork", "0123456789", 10, 0, 0) == 0);
    assert(ext4_fuse_setxattr("/dst.txt", "com.apple.ResourceFork", "X", 1, 0, 10) == -EINVAL);

    memset(buf, 0, sizeof(buf));
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.ResourceFork", buf, sizeof(buf), 4) == 6);
    assert(memcmp(buf, "456789", 6) == 0);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.ResourceFork", NULL, 0, 4) == 6);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.ResourceFork", buf, sizeof(buf), 10) == 0);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.ResourceFork", buf, sizeof(buf), 25) == 0);
    assert(ext4_fuse_getxattr("/dst.txt", "com.apple.ResourceFork", buf, 3, 4) == 3);
    assert(memcmp(buf, "456", 3) == 0);

    assert(ext4_fuse_removexattr("/dst.txt", "user.pos") == 0);
    assert(ext4_fuse_removexattr("/dst.txt", "com.apple.ResourceFork") == 0);
    printf("  [PASS] macOS FUSE2 xattr position parameter (reject + ResourceFork slicing)\n");
    printf("  [PASS] extended attributes (set/get/list/remove and flags)\n");

    /* 11. sparse file reads: genuine fblock==0 holes return zeroes */
    {
        const size_t bs = 4096;

        /* a) middle-hole file: size 4*bs+100 (blocks 0-4), hole punched at block 2 */
        size_t mid_size = 4 * bs + 100;
        uint8_t *mid_exp = malloc(mid_size);
        uint8_t *mid_got = malloc(mid_size);
        assert(mid_exp != NULL && mid_got != NULL);
        memset(mid_exp, 0, mid_size);
        for (size_t i = 0; i < bs; i++)
            mid_exp[bs + i] = (uint8_t)(i * 7 + 3);
        for (size_t i = 0; i < bs; i++)
            mid_exp[3 * bs + i] = (uint8_t)(i * 13 + 11);
        for (size_t i = 0; i < 100; i++)
            mid_exp[4 * bs + i] = (uint8_t)(i * 5 + 1);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/sparse_mid.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/sparse_mid.bin", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/sparse_mid.bin", &fi_a) == 0);
        /* Allocate the head and the block we later punch, then the data runs. */
        assert(ext4_fuse_write("/sparse_mid.bin", "A", 1, 0, &fi_a) == 1);
        assert(ext4_fuse_write("/sparse_mid.bin", "B", 1, 2 * bs, &fi_a) == 1);
        assert(ext4_fuse_write("/sparse_mid.bin", (char *)mid_exp + bs, bs, bs, &fi_a) == (int)bs);
        assert(ext4_fuse_write("/sparse_mid.bin", (char *)mid_exp + 3 * bs, bs, 3 * bs, &fi_a) == (int)bs);
        assert(ext4_fuse_write("/sparse_mid.bin", (char *)mid_exp + 4 * bs, 100, 4 * bs, &fi_a) == 100);
        assert(ext4_fuse_release("/sparse_mid.bin", &fi_a) == 0);
        mid_exp[0] = 'A';
        assert(ext4_fuse_getattr("/sparse_mid.bin", &st) == 0);
        assert((size_t)st.st_size == mid_size);

        /* b) tail-hole file: size 2*bs+100, hole punched at last (partial) block 2 */
        size_t tail_size = 2 * bs + 100;
        uint8_t *tail_exp = malloc(tail_size);
        uint8_t *tail_got = malloc(tail_size);
        assert(tail_exp != NULL && tail_got != NULL);
        memset(tail_exp, 0, tail_size);
        for (size_t i = 0; i < bs; i++)
            tail_exp[i] = (uint8_t)(i * 11 + 7);
        for (size_t i = 0; i < 100; i++)
            tail_exp[2 * bs + i] = (uint8_t)(i * 3 + 5);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/sparse_tail.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/sparse_tail.bin", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/sparse_tail.bin", &fi_a) == 0);
        assert(ext4_fuse_write("/sparse_tail.bin", (char *)tail_exp, bs, 0, &fi_a) == (int)bs);
        assert(ext4_fuse_write("/sparse_tail.bin", (char *)tail_exp + 2 * bs, 100, 2 * bs, &fi_a) == 100);
        assert(ext4_fuse_release("/sparse_tail.bin", &fi_a) == 0);
        /* Block 1 is now a sparse hole; block 2 is allocated and gets punched. */
        assert(ext4_fuse_getattr("/sparse_tail.bin", &st) == 0);
        assert((size_t)st.st_size == tail_size);

        struct stat st_ino_lookup;
        assert(ext4_fuse_getattr("/sparse_mid.bin", &st_ino_lookup) == 0);
        uint32_t mid_ino = (uint32_t)st_ino_lookup.st_ino;
        assert(ext4_fuse_getattr("/sparse_tail.bin", &st_ino_lookup) == 0);
        uint32_t tail_ino = (uint32_t)st_ino_lookup.st_ino;

        sparse_unmount(bdev);
        punch_raw_extent_block(img_path, mid_ino, 2);
        punch_raw_extent_block(img_path, tail_ino, 2);
        bdev = sparse_remount(img_path);

        memset(mid_exp + 2 * bs, 0, bs);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/sparse_mid.bin", &fi_a) == 0);
        memset(mid_got, 0xAA, mid_size);
        assert(ext4_fuse_read("/sparse_mid.bin", (char *)mid_got, mid_size, 0, &fi_a) == (int)mid_size);
        assert(memcmp(mid_got, mid_exp, mid_size) == 0);

        memset(mid_got, 0xAA, bs);
        assert(ext4_fuse_read("/sparse_mid.bin", (char *)mid_got, bs, 2 * bs, &fi_a) == (int)bs);
        for (size_t i = 0; i < bs; i++)
            assert(mid_got[i] == 0x00);

        memset(mid_got, 0xAA, 100);
        assert(ext4_fuse_read("/sparse_mid.bin", (char *)mid_got, 100, 2 * bs + 50, &fi_a) == 100);
        for (size_t i = 0; i < 100; i++)
            assert(mid_got[i] == 0x00);
        assert(ext4_fuse_release("/sparse_mid.bin", &fi_a) == 0);

        memset(tail_exp + 2 * bs, 0, 100);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/sparse_tail.bin", &fi_a) == 0);
        memset(tail_got, 0xAA, tail_size);
        assert(ext4_fuse_read("/sparse_tail.bin", (char *)tail_got, tail_size, 0, &fi_a) == (int)tail_size);
        assert(memcmp(tail_got, tail_exp, tail_size) == 0);
        assert(ext4_fuse_release("/sparse_tail.bin", &fi_a) == 0);

        assert(ext4_fuse_unlink("/sparse_mid.bin") == 0);
        assert(ext4_fuse_unlink("/sparse_tail.bin") == 0);
        free(mid_exp);
        free(mid_got);
        free(tail_exp);
        free(tail_got);
        printf("  [PASS] sparse file reads return zeroes for holes without shifting data\n");
    }

    /* 12. write past filesystem capacity returns -ENOSPC */
    {
        const size_t chunk = 64 * 1024;
        uint8_t *chunk_buf = malloc(chunk);
        assert(chunk_buf != NULL);
        memset(chunk_buf, 0x5A, chunk);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/enospc.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/enospc.bin", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/enospc.bin", &fi_a) == 0);

        int last_result = 0;
        off_t off = 0;
        for (int i = 0; i < 4096; i++) {
            last_result = ext4_fuse_write("/enospc.bin", (char *)chunk_buf,
                                          chunk, off, &fi_a);
            if (last_result != (int)chunk)
                break;
            off += chunk;
        }
        assert(last_result == -ENOSPC);
        assert(ext4_fuse_release("/enospc.bin", &fi_a) == 0);

        assert(ext4_fuse_unlink("/enospc.bin") == 0);
        free(chunk_buf);
        printf("  [PASS] write past capacity returns -ENOSPC and unmount stays clean\n");
    }

    /* 13. multi-xattr spillover + shared xattr block insertion (256B and 128B inodes) */
    {
        uint8_t val200[200], got[256];
        memset(val200, 'S', sizeof(val200));
        memset(got, 0, sizeof(got));

        /* --- 256-byte inode image --- */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/xattr_spill.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/xattr_spill.txt", &fi_a) == 0);
        run_xattr_spill_test();
        assert(ext4_fuse_unlink("/xattr_spill.txt") == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/xa.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/xa.txt", &fi_a) == 0);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/xb.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/xb.txt", &fi_a) == 0);

        char val60[60];
        memset(val60, 'P', sizeof(val60));
        assert(ext4_fuse_setxattr("/xa.txt", "user.one", (char *)val200, sizeof(val200), 0, 0) == 0);
        assert(ext4_fuse_setxattr("/xb.txt", "user.tmp", val60, sizeof(val60), 0, 0) == 0);

        struct stat st_xa, st_xb;
        assert(ext4_fuse_getattr("/xa.txt", &st_xa) == 0);
        uint32_t xa_ino = (uint32_t)st_xa.st_ino;
        assert(ext4_fuse_getattr("/xb.txt", &st_xb) == 0);
        uint32_t xb_ino = (uint32_t)st_xb.st_ino;

        sparse_unmount(bdev);
        share_raw_xattr_block(img_path, xb_ino, xa_ino);
        bdev = sparse_remount(img_path);

        assert(ext4_fuse_setxattr("/xb.txt", "user.two", (char *)val200, sizeof(val200), 0, 0) == 0);
        assert(ext4_fuse_getxattr("/xb.txt", "user.two", (char *)got, sizeof(got), 0) == (int)sizeof(val200));
        assert(memcmp(got, val200, sizeof(val200)) == 0);
        assert(ext4_fuse_getxattr("/xa.txt", "user.one", (char *)got, sizeof(got), 0) == (int)sizeof(val200));
        assert(memcmp(got, val200, sizeof(val200)) == 0);

        assert(ext4_fuse_removexattr("/xb.txt", "user.two") == 0);
        {
            int rrt = ext4_fuse_removexattr("/xb.txt", "user.tmp");
            assert(rrt == 0 || rrt == -ENOATTR);
        }
        assert(ext4_fuse_removexattr("/xa.txt", "user.one") == 0);
        assert(ext4_fuse_unlink("/xa.txt") == 0);
        assert(ext4_fuse_unlink("/xb.txt") == 0);

        /* --- 128-byte inode image --- */
        const char *ximg = "/tmp/test_xattr128.img";
        FILE *xf = fopen(ximg, "wb");
        assert(xf != NULL);
        assert(fseek(xf, 8 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, xf) != EOF);
        fclose(xf);

        struct ext4_blockdev *xbdev = blockdev_mac_create(ximg, false);
        assert(xbdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.inode_size = 128;
        mi.journal = false;
        mi.label = "X128";
        assert(ext4_mkfs(&mkfs_fs, xbdev, &mi, F_SET_EXT4) == EOK);
        blockdev_mac_destroy(xbdev);

        sparse_unmount(bdev);
        bdev = sparse_remount(ximg);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/xattr_spill.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/xattr_spill.txt", &fi_a) == 0);
        run_xattr_spill_test();
        assert(ext4_fuse_unlink("/xattr_spill.txt") == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/xa.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/xa.txt", &fi_a) == 0);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/xb.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/xb.txt", &fi_a) == 0);

        assert(ext4_fuse_setxattr("/xa.txt", "user.one", val60, sizeof(val60), 0, 0) == 0);
        assert(ext4_fuse_setxattr("/xb.txt", "user.tmp", val60, sizeof(val60), 0, 0) == 0);

        assert(ext4_fuse_getattr("/xa.txt", &st_xa) == 0);
        xa_ino = (uint32_t)st_xa.st_ino;
        assert(ext4_fuse_getattr("/xb.txt", &st_xb) == 0);
        xb_ino = (uint32_t)st_xb.st_ino;

        sparse_unmount(bdev);
        share_raw_xattr_block(ximg, xb_ino, xa_ino);
        bdev = sparse_remount(ximg);

        assert(ext4_fuse_setxattr("/xb.txt", "user.two", (char *)val200, sizeof(val200), 0, 0) == 0);
        assert(ext4_fuse_getxattr("/xb.txt", "user.two", (char *)got, sizeof(got), 0) == (int)sizeof(val200));
        assert(memcmp(got, val200, sizeof(val200)) == 0);
        assert(ext4_fuse_getxattr("/xa.txt", "user.one", (char *)got, sizeof(got), 0) == (int)sizeof(val60));
        assert(memcmp(got, val60, sizeof(val60)) == 0);

        assert(ext4_fuse_removexattr("/xb.txt", "user.two") == 0);
        {
            int rrt = ext4_fuse_removexattr("/xb.txt", "user.tmp");
            assert(rrt == 0 || rrt == -ENOATTR);
        }
        assert(ext4_fuse_removexattr("/xa.txt", "user.one") == 0);
        assert(ext4_fuse_unlink("/xa.txt") == 0);
        assert(ext4_fuse_unlink("/xb.txt") == 0);

        sparse_unmount(bdev);
        bdev = sparse_remount(img_path);
        unlink(ximg);
        printf("  [PASS] xattr spillover + shared-block insertion on 128B and 256B inode images\n");
    }

    /* 14. superblock state flags and forced read-only detection */
    {
        /* a) clean RW mount: ERROR_FS must not be set, VALID_FS must be cleared */
        struct ext4_sblock *sbp = NULL;
        assert(ext4_get_sblock(ext4_core_mount_point(g_core), &sbp) == EOK);
        assert(!(sbp->state & to_le16(EXT4_SUPERBLOCK_STATE_ERROR_FS)));
        assert(!(sbp->state & to_le16(EXT4_SUPERBLOCK_STATE_VALID_FS)));

        /* b) unsupported RO_COMPAT feature (QUOTA) forces read-only */
        const char *roimg = "/tmp/test_rocompat.img";
        FILE *rf = fopen(roimg, "wb");
        assert(rf != NULL);
        assert(fseek(rf, 8 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, rf) != EOF);
        fclose(rf);

        struct ext4_blockdev *rbdev = blockdev_mac_create(roimg, false);
        assert(rbdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.journal = false;
        mi.label = "ROF";
        assert(ext4_mkfs(&mkfs_fs, rbdev, &mi, F_SET_EXT4) == EOK);
        blockdev_mac_destroy(rbdev);

        FILE *fp2 = fopen(roimg, "r+b");
        assert(fp2 != NULL);
        uint8_t sbraw[1024];
        assert(fseek(fp2, 1024, SEEK_SET) == 0);
        assert(fread(sbraw, 1, sizeof(sbraw), fp2) == sizeof(sbraw));
        uint32_t ro_feats = rd32le(sbraw + 100) | 0x0100;
        write_le32(sbraw + 100, ro_feats);
        assert(fseek(fp2, 1024, SEEK_SET) == 0);
        assert(fwrite(sbraw, 1, sizeof(sbraw), fp2) == sizeof(sbraw));
        fclose(fp2);

        assert(!ext4_core_is_read_only(g_core));
        sparse_unmount(bdev);
        bdev = sparse_remount(roimg);
        assert(ext4_core_is_read_only(g_core));

        sparse_unmount(bdev);
        bdev = sparse_remount(img_path);
        unlink(roimg);
        printf("  [PASS] clean RW mount leaves no ERROR_FS flag; unsupported RO_COMPAT forces read-only\n");
    }

    /* 15. metadata_csum_seed: mount RW and write seed-based checksums
     * even when the superblock UUID differs from the original UUID */
    {
        const char *csimg = "/tmp/test_csumseed.img";
        FILE *cf = fopen(csimg, "wb");
        assert(cf != NULL);
        assert(fseek(cf, 8 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, cf) != EOF);
        fclose(cf);

        struct ext4_blockdev *cbdev = blockdev_mac_create(csimg, false);
        assert(cbdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.journal = false;
        mi.label = "CSEED";
        assert(ext4_mkfs(&mkfs_fs, cbdev, &mi, F_SET_EXT4) == EOK);
        blockdev_mac_destroy(cbdev);

        uint8_t sbraw[1024];
        FILE *cfp = fopen(csimg, "r+b");
        assert(cfp != NULL);
        assert(fseek(cfp, 1024, SEEK_SET) == 0);
        assert(fread(sbraw, 1, sizeof(sbraw), cfp) == sizeof(sbraw));

        uint8_t orig_uuid[16];
        memcpy(orig_uuid, sbraw + 104, 16);

        uint32_t ro_feats = rd32le(sbraw + 100) | 0x0400; /* METADATA_CSUM */
        write_le32(sbraw + 100, ro_feats);
        uint32_t inc_feats = rd32le(sbraw + 96) | 0x2000; /* CSUM_SEED */
        write_le32(sbraw + 96, inc_feats);

        uint32_t seed = ext4_crc32c(EXT4_CRC32_INIT, orig_uuid, 16);
        write_le32(sbraw + 0x270, seed);

        memset(sbraw + 104, 0xAB, 16); /* change the UUID */

        uint32_t sbc = ext4_crc32c(EXT4_CRC32_INIT, sbraw, 1020);
        write_le32(sbraw + 1020, sbc);

        assert(fseek(cfp, 1024, SEEK_SET) == 0);
        assert(fwrite(sbraw, 1, sizeof(sbraw), cfp) == sizeof(sbraw));
        fclose(cfp);

        sparse_unmount(bdev);
        bdev = sparse_remount(csimg);
        assert(!ext4_core_is_read_only(g_core));

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/cseed.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/cseed.txt", "metadata_csum_seed", 18, 0, &fi_a) == 18);
        assert(ext4_fuse_release("/cseed.txt", &fi_a) == 0);

        char csval[64];
        memset(csval, 'C', sizeof(csval));
        assert(ext4_fuse_setxattr("/cseed.txt", "user.cs", csval, sizeof(csval), 0, 0) == 0);

        struct stat st_cs;
        assert(ext4_fuse_getattr("/cseed.txt", &st_cs) == 0);
        uint32_t cs_ino = (uint32_t)st_cs.st_ino;

        sparse_unmount(bdev);

        /* Verify the on-disk inode checksum is seed-based, not UUID-based */
        uint8_t sbraw2[1024];
        cfp = fopen(csimg, "r+b");
        assert(cfp != NULL);
        assert(fseek(cfp, 1024, SEEK_SET) == 0);
        assert(fread(sbraw2, 1, sizeof(sbraw2), cfp) == sizeof(sbraw2));

        uint32_t cs_bs = 1024U << sbraw2[24];
        uint32_t cs_ipg = rd32le(sbraw2 + 40);
        uint16_t cs_isz = rd16le(sbraw2 + 88);
        uint8_t bgd2[32];
        assert(fseek(cfp, (long)((rd32le(sbraw2 + 20) + 1) * cs_bs), SEEK_SET) == 0);
        assert(fread(bgd2, 1, sizeof(bgd2), cfp) == sizeof(bgd2));
        uint64_t cs_itab = (uint64_t)rd32le(bgd2 + 8) * cs_bs;

        uint8_t inode_raw[256];
        uint64_t cs_ino_off = cs_itab + (uint64_t)((cs_ino - 1) % cs_ipg) * cs_isz;
        assert(fseek(cfp, (long)cs_ino_off, SEEK_SET) == 0);
        assert(fread(inode_raw, 1, cs_isz, cfp) == (size_t)cs_isz);
        fclose(cfp);

        struct ext4_sblock *sbv = (struct ext4_sblock *)sbraw2;
        struct ext4_inode *ipv = (struct ext4_inode *)inode_raw;
        uint32_t stored = ext4_inode_get_csum(sbv, ipv);
        uint32_t orig_csum = stored;
        ext4_inode_set_csum(sbv, ipv, 0);
        uint32_t expect = ext4_sb_csum_seed(sbv);
        uint32_t idx_le = to_le32(cs_ino);
        expect = ext4_crc32c(expect, &idx_le, sizeof(idx_le));
        uint32_t gen_le = ipv->generation;
        expect = ext4_crc32c(expect, &gen_le, sizeof(gen_le));
        expect = ext4_crc32c(expect, ipv, cs_isz);
        ext4_inode_set_csum(sbv, ipv, orig_csum);
        assert(stored == expect);

        /* Remount must also succeed cleanly */
        bdev = sparse_remount(csimg);
        char rbuf[32];
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/cseed.txt", &fi_a) == 0);
        assert(ext4_fuse_read("/cseed.txt", rbuf, 18, 0, &fi_a) == 18);
        assert(memcmp(rbuf, "metadata_csum_seed", 18) == 0);
        assert(ext4_fuse_release("/cseed.txt", &fi_a) == 0);

        sparse_unmount(bdev);
        bdev = sparse_remount(img_path);
        unlink(csimg);
        printf("  [PASS] metadata_csum_seed volume mounts RW and writes seed-based checksums\n");
    }

    /* 16. Y2038-safe and nanosecond timestamps */
    {
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/ts.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/ts.txt", "t", 1, 0, &fi_a) == 1);
        assert(ext4_fuse_release("/ts.txt", &fi_a) == 0);

        struct timespec ts[2];
        struct stat st;

        ts[0].tv_sec = 1700000000;
        ts[0].tv_nsec = 123456789;
        ts[1].tv_sec = 1700000000;
        ts[1].tv_nsec = 987654321;
        assert(ext4_fuse_utimens("/ts.txt", ts) == 0);
        assert(ext4_fuse_getattr("/ts.txt", &st) == 0);
        assert(st.st_atimespec.tv_sec == 1700000000);
        assert(st.st_atimespec.tv_nsec == 123456789);
        assert(st.st_mtimespec.tv_sec == 1700000000);
        assert(st.st_mtimespec.tv_nsec == 987654321);

        ts[0].tv_sec = 2500000000LL;
        ts[0].tv_nsec = 500000000;
        ts[1].tv_sec = 2500000000LL;
        ts[1].tv_nsec = 250000000;
        assert(ext4_fuse_utimens("/ts.txt", ts) == 0);
        assert(ext4_fuse_getattr("/ts.txt", &st) == 0);
        assert(st.st_atimespec.tv_sec == 2500000000LL);
        assert(st.st_atimespec.tv_nsec == 500000000);
        assert(st.st_mtimespec.tv_sec == 2500000000LL);
        assert(st.st_mtimespec.tv_nsec == 250000000);

        assert(ext4_fuse_unlink("/ts.txt") == 0);

        /* 128-byte inode image: graceful 32-bit fallback (nsec lost) */
        const char *timg = "/tmp/test_ts128.img";
        FILE *tf = fopen(timg, "wb");
        assert(tf != NULL);
        assert(fseek(tf, 8 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, tf) != EOF);
        fclose(tf);

        struct ext4_blockdev *tbdev = blockdev_mac_create(timg, false);
        assert(tbdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.inode_size = 128;
        mi.journal = false;
        mi.label = "T128";
        assert(ext4_mkfs(&mkfs_fs, tbdev, &mi, F_SET_EXT4) == EOK);
        blockdev_mac_destroy(tbdev);

        sparse_unmount(bdev);
        bdev = sparse_remount(timg);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/ts128.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/ts128.txt", &fi_a) == 0);

        ts[0].tv_sec = 2500000000LL;
        ts[0].tv_nsec = 500000000;
        ts[1].tv_sec = 2500000000LL;
        ts[1].tv_nsec = 500000000;
        assert(ext4_fuse_utimens("/ts128.txt", ts) == 0);
        assert(ext4_fuse_getattr("/ts128.txt", &st) == 0);
        assert(st.st_atimespec.tv_sec == (int32_t)(uint32_t)2500000000LL);
        assert(st.st_atimespec.tv_nsec == 0);
        assert(st.st_mtimespec.tv_sec == (int32_t)(uint32_t)2500000000LL);
        assert(st.st_mtimespec.tv_nsec == 0);
        assert(ext4_fuse_unlink("/ts128.txt") == 0);

        sparse_unmount(bdev);
        bdev = sparse_remount(img_path);
        unlink(timg);
        printf("  [PASS] nanosecond and post-2038 timestamps round-trip; 128B inodes fall back to 32-bit\n");
    }

    /* 17. POSIX completeness: statfs reserved, fgetattr, access, O_APPEND, id policy */
    {
        struct statvfs vfs;
        assert(ext4_fuse_statfs("/", &vfs) == 0);
        struct ext4_sblock *sbp = NULL;
        assert(ext4_get_sblock(ext4_core_mount_point(g_core), &sbp) == EOK);
        uint64_t rblocks = ext4_get32(sbp, reserved_blocks_count_lo);
        if (ext4_sb_feature_incom(sbp, EXT4_FINCOM_64BIT))
            rblocks |= (uint64_t)ext4_get32(sbp, reserved_blocks_count_hi) << 32;
        uint64_t expect_avail = (vfs.f_bfree > rblocks) ? (vfs.f_bfree - rblocks) : 0;
        assert(vfs.f_bavail == expect_avail);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/posix.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/posix.txt", "hello", 5, 0, &fi_a) == 5);
        assert(ext4_fuse_release("/posix.txt", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/posix.txt", &fi_a) == 0);
        struct stat st_g, st_f;
        assert(ext4_fuse_getattr("/posix.txt", &st_g) == 0);
        assert(ext4_fuse_fgetattr("/posix.txt", &st_f, &fi_a) == 0);
        assert(st_f.st_ino == st_g.st_ino);
        assert(st_f.st_size == st_g.st_size);
        assert(st_f.st_mode == st_g.st_mode);

        assert(ext4_fuse_access("/posix.txt", F_OK) == 0);
        assert(ext4_fuse_access("/posix.txt", R_OK) == 0);
        assert(ext4_fuse_access("/posix.txt", X_OK) == -EACCES);
        assert(ext4_fuse_access("/no_such_file", F_OK) == -ENOENT);
        assert(ext4_fuse_chmod("/posix.txt", 0666) == 0);
        assert(ext4_fuse_access("/posix.txt", W_OK) == 0);
        assert(ext4_fuse_release("/posix.txt", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_WRONLY | O_APPEND;
        assert(ext4_fuse_open("/posix.txt", &fi_a) == 0);
        fi_a.flags = 0; /* FUSE2 does not preserve open flags on write() */
        assert(ext4_fuse_write("/posix.txt", "XY", 2, 0, &fi_a) == 2);
        assert(ext4_fuse_release("/posix.txt", &fi_a) == 0);

        char rbuf[16];
        memset(rbuf, 0, sizeof(rbuf));
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/posix.txt", &fi_a) == 0);
        assert(ext4_fuse_read("/posix.txt", rbuf, sizeof(rbuf), 0, &fi_a) == 7);
        assert(memcmp(rbuf, "helloXY", 7) == 0);
        assert(ext4_fuse_release("/posix.txt", &fi_a) == 0);

        /* Preserve on-disk IDs: no macOS uid/gid stamping unless configured */
        g_config.use_id_override = false;
        g_config.write_id_override = false;
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/noid.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/noid.txt", &fi_a) == 0);
        assert(ext4_fuse_getattr("/noid.txt", &st) == 0);
        assert(st.st_uid == 0 && st.st_gid == 0);

        g_config.write_id_override = true;
        g_config.uid_override = 1234;
        g_config.gid_override = 5678;
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/withid.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/withid.txt", &fi_a) == 0);
        assert(ext4_fuse_getattr("/withid.txt", &st) == 0);
        assert(st.st_uid == 1234 && st.st_gid == 5678);
        g_config.write_id_override = false;
        g_config.uid_override = 0;
        g_config.gid_override = 0;

        assert(ext4_fuse_unlink("/posix.txt") == 0);
        assert(ext4_fuse_unlink("/noid.txt") == 0);
        assert(ext4_fuse_unlink("/withid.txt") == 0);
        printf("  [PASS] statfs reserved blocks, fgetattr, access, O_APPEND, and id policy\n");
    }

    /* 18. unlinked-while-open file handles operate by inode */
    {
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/unlink_open.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/unlink_open.txt", "before", 6, 0, &fi_a) == 6);

        /* Keep the handle open while removing the visible name. */
        assert(ext4_fuse_unlink("/unlink_open.txt") == 0);
        assert(ext4_fuse_getattr("/unlink_open.txt", &st) == -ENOENT);

        assert(ext4_fuse_write("/unlink_open.txt", "AFTER", 5, 6, &fi_a) == 5);
        char ubuf[32];
        memset(ubuf, 0, sizeof(ubuf));
        assert(ext4_fuse_read("/unlink_open.txt", ubuf, sizeof(ubuf), 0, &fi_a) == 11);
        assert(memcmp(ubuf, "beforeAFTER", 11) == 0);

        assert(ext4_fuse_ftruncate("/unlink_open.txt", 3, &fi_a) == 0);
        memset(ubuf, 0, sizeof(ubuf));
        assert(ext4_fuse_read("/unlink_open.txt", ubuf, sizeof(ubuf), 0, &fi_a) == 3);
        assert(memcmp(ubuf, "bef", 3) == 0);

        struct stat ust;
        assert(ext4_fuse_fgetattr("/unlink_open.txt", &ust, &fi_a) == 0);
        assert(ust.st_size == 3);

        assert(ext4_fuse_release("/unlink_open.txt", &fi_a) == 0);

        /* The deferred hidden file must be gone after the final release. */
        g_hidden_open_seen = false;
        struct fuse_file_info fi_root2 = {0};
        assert(ext4_fuse_opendir("/", &fi_root2) == 0);
        assert(ext4_fuse_readdir("/", NULL, scan_r_backup_filler, 0, &fi_root2) == 0);
        assert(ext4_fuse_releasedir("/", &fi_root2) == 0);
        assert(!g_hidden_open_seen);

        printf("  [PASS] unlinked-while-open handles support read/write/ftruncate/fgetattr\n");
    }

    /* 19. Unicode NFC normalization and Apple metadata filtering */
    {
        /* "café" NFC = 'c','a','f',U+00E9 (C3 A9); NFD = 'e' + U+0301 (CC 81) */
        const char *nfc_name = "/caf\xC3\xA9.txt";
        const char *nfd_name = "/cafe\xCC\x81.txt";

        g_config.normalize_nfc = true;

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create(nfc_name, 0644, &fi_a) == 0);
        assert(ext4_fuse_release(nfc_name, &fi_a) == 0);

        /* A decomposed lookup must resolve to the precomposed on-disk name. */
        struct stat nst;
        assert(ext4_fuse_getattr(nfd_name, &nst) == 0);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open(nfd_name, &fi_a) == 0);
        assert(ext4_fuse_release(nfd_name, &fi_a) == 0);
        assert(ext4_fuse_unlink(nfd_name) == 0);
        g_config.normalize_nfc = false;

        /* Pre-existing NFD filename on disk must resolve via NFC lookup when normalize_nfc is enabled. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create(nfd_name, 0644, &fi_a) == 0);
        assert(ext4_fuse_release(nfd_name, &fi_a) == 0);
        g_config.normalize_nfc = true;
        assert(ext4_fuse_getattr(nfc_name, &nst) == 0);
        assert(ext4_fuse_unlink(nfc_name) == 0);
        g_config.normalize_nfc = false;

        /* Apple metadata clutter is rejected when filtering is enabled. */
        g_config.block_apple_junk = true;
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/.Spotlight-V100", 0755, &fi_a) == -EACCES);
        assert(ext4_fuse_create("/._foo", 0644, &fi_a) == -EACCES);
        assert(ext4_fuse_mkdir("/.Trashes", 0755) == -EACCES);
        assert(ext4_fuse_create("/normal_ok.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/normal_ok.txt", &fi_a) == 0);
        assert(ext4_fuse_rename("/normal_ok.txt", "/.DS_Store") == -EACCES);
        assert(ext4_fuse_link("/normal_ok.txt", "/.DS_Store") == -EACCES);
        assert(ext4_fuse_unlink("/normal_ok.txt") == 0);
        g_config.block_apple_junk = false;

        printf("  [PASS] Unicode NFC/NFD lookup and Apple metadata filtering\n");
    }

    /* 20. MBR partition discovery, slice mounting, and backup superblock */
    {
        const char *part_img = "/tmp/test_part_fs.img";
        const char *disk_img = "/tmp/test_disk_mbr.img";
        const size_t fs_size = 16 * 1024 * 1024;
        const uint64_t part_off = 1024 * 1024; /* 1 MiB */

        /* Build a standalone ext4 filesystem image. */
        FILE *pf = fopen(part_img, "wb");
        assert(pf != NULL);
        assert(fseek(pf, (long)fs_size - 1, SEEK_SET) == 0);
        assert(fputc(0, pf) != EOF);
        fclose(pf);

        struct ext4_blockdev *pbdev = blockdev_mac_create(part_img, false);
        assert(pbdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.journal = false;
        mi.block_size = 1024; /* backup superblock at 8193*1024 (8 MiB) */
        mi.label = "PARTSLICE";
        assert(ext4_mkfs(&mkfs_fs, pbdev, &mi, F_SET_EXT4) == EOK);
        blockdev_mac_destroy(pbdev);

        /* Compose a whole-disk image: zeroed MBR + partition at 1 MiB. */
        uint8_t *disk = calloc(1, part_off + fs_size);
        assert(disk != NULL);
        {
            FILE *in = fopen(part_img, "rb");
            assert(in != NULL);
            assert(fread(disk + part_off, 1, fs_size, in) == fs_size);
            fclose(in);
        }

        disk[510] = 0x55;
        disk[511] = 0xAA;
        uint8_t *e = &disk[446];
        e[0] = 0x00;
        e[1] = 0x01;
        e[2] = 0x01;
        e[3] = 0x00;
        e[4] = 0x83; /* Linux */
        write_le32(&e[8], (uint32_t)(part_off / 512));   /* start LBA */
        write_le32(&e[12], (uint32_t)(fs_size / 512));   /* sector count */

        FILE *df = fopen(disk_img, "wb");
        assert(df != NULL);
        assert(fwrite(disk, 1, part_off + fs_size, df) == part_off + fs_size);
        fclose(df);
        free(disk);

        uint64_t off = 0, sz = 0;
        assert(ext4_find_partition(disk_img, 1, &off, &sz) == 0);
        assert(off == part_off);
        assert(sz == fs_size);
        assert(ext4_find_partition(disk_img, 2, &off, &sz) != 0);

        ext4_probe_info_t pinfo;
        assert(ext4_probe_device_at(disk_img, part_off, &pinfo) == 0);
        assert(pinfo.fs_type == EXT4_FS_TYPE_EXT4);
        assert(!pinfo.used_backup_sb);
        assert(strcmp(pinfo.volume_name, "PARTSLICE") == 0);

        /* Mount the slice directly through blockdev_mac_create_slice. */
        struct ext4_blockdev *sbdev = blockdev_mac_create_slice(disk_img, false,
                                                               part_off, fs_size);
        assert(sbdev != NULL);
        assert(ext4_device_register(sbdev, "slice_dev") == EOK);
        assert(ext4_mount("slice_dev", "/slice/", false) == EOK);
        {
            int rr = ext4_recover("/slice/");
            assert(rr == EOK || rr == ENOTSUP);
        }
        ext4_file sf;
        assert(ext4_fopen2(&sf, "/slice/hello.txt", O_RDWR | O_CREAT) == EOK);
        size_t swcnt = 0;
        assert(ext4_fwrite(&sf, "slice", 5, &swcnt) == EOK);
        assert(swcnt == 5);
        assert(ext4_fclose(&sf) == EOK);
        ext4_cache_flush("/slice/");
        assert(ext4_umount("/slice/") == EOK);
        assert(ext4_device_unregister("slice_dev") == EOK);
        blockdev_mac_destroy(sbdev);

        /* Backup superblock: 1K-block fs with a copy at 8193*1024. */
        uint8_t sb1k[1024];
        FILE *bf = fopen(part_img, "r+b");
        assert(bf != NULL);
        assert(fseek(bf, 1024, SEEK_SET) == 0);
        assert(fread(sb1k, 1, sizeof(sb1k), bf) == sizeof(sb1k));
        assert(fseek(bf, (long)(8193 * 1024), SEEK_SET) == 0);
        assert(fwrite(sb1k, 1, sizeof(sb1k), bf) == sizeof(sb1k));
        /* Corrupt the primary magic. */
        assert(fseek(bf, 1024 + 56, SEEK_SET) == 0);
        uint8_t bad[2] = {0, 0};
        assert(fwrite(bad, 1, sizeof(bad), bf) == sizeof(bad));
        fclose(bf);

        ext4_probe_info_t binfo;
        /* A 4K-block fs has no backup at 8193*1024; force the 1K geometry by
         * rewriting the backup magic check - use offset probing on the same
         * image and require detection via the 1K backup copy. */
        assert(ext4_probe_device_at(part_img, 0, &binfo) == 0);
        assert(binfo.used_backup_sb);

        unlink(disk_img);
        unlink(part_img);
        printf("  [PASS] MBR discovery, slice mount, and backup superblock fallback\n");
    }

    /* 21. path length limits and root guardrails */
    {
        /* 256-byte single component must be rejected by NAME_MAX. */
        char long_name[258];
        long_name[0] = '/';
        memset(&long_name[1], 'a', 256);
        long_name[257] = '\0';
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create(long_name, 0644, &fi_a) == -ENAMETOOLONG);

        /* A >4096-byte path must be rejected, and must not touch a file
         * whose name is a truncated prefix of it. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/prefix_probe", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/prefix_probe", &fi_a) == 0);

        size_t long_len = 6000;
        char *long_path = malloc(long_len + 1);
        assert(long_path != NULL);
        const char *pfx = "/prefix_probe/";
        size_t pfx_len = strlen(pfx);
        memcpy(long_path, pfx, pfx_len);
        for (size_t i = pfx_len; i < long_len; i++) {
            long_path[i] = 'b';
            if ((i - pfx_len) % 64 == 63)
                long_path[i] = '/';
        }
        long_path[long_len] = '\0';
        assert(ext4_fuse_unlink(long_path) == -ENAMETOOLONG);
        assert(ext4_fuse_getattr("/prefix_probe", &st) == 0);
        free(long_path);
        assert(ext4_fuse_unlink("/prefix_probe") == 0);

        /* Root path guards (including duplicate slashes). */
        assert(ext4_fuse_unlink("/") == -EISDIR);
        assert(ext4_fuse_unlink("//") == -EISDIR);
        assert(ext4_fuse_rmdir("/") == -EBUSY);
        assert(ext4_fuse_rmdir("//") == -EBUSY);
        assert(ext4_fuse_rename("/", "/x") == -EBUSY);
        assert(ext4_fuse_rename("//", "/x") == -EBUSY);
        assert(ext4_fuse_rename("/x", "/") == -EINVAL);
        assert(ext4_fuse_rename("/x", "//") == -EINVAL);
        assert(ext4_fuse_getattr("/", &st) == 0);

        printf("  [PASS] overlong paths rejected and root mutations guarded\n");
    }

    /* 22. probe feature classification */
    {
        ext4_probe_info_t fi2;
        memset(&fi2, 0, sizeof(fi2));
        char reason[512];
        bool ro = false;

        fi2.feature_ro_compat = 0x1000; /* orphan_file */
        assert(ext4_probe_check_support(&fi2, &ro, reason, sizeof(reason)));
        assert(ro);
        assert(strstr(reason, "orphan_file") != NULL);

        fi2.feature_ro_compat = 0;
        fi2.feature_incompat = 0x10000; /* encrypt */
        ro = false;
        assert(!ext4_probe_check_support(&fi2, &ro, reason, sizeof(reason)));
        assert(!ro);
        assert(strstr(reason, "encrypt") != NULL);

        fi2.feature_incompat = 0x0002 | 0x0040 | 0x2000;
        fi2.feature_ro_compat = 0x0001 | 0x0002 | 0x0400;
        assert(ext4_probe_check_support(&fi2, &ro, reason, sizeof(reason)));
        assert(!ro);

        char feats[256];
        ext4_probe_format_features(0, 0x10000 | 0x0040 | 0x0002, 0x1000, feats, sizeof(feats));
        assert(strstr(feats, "extents") != NULL);
        assert(strstr(feats, "encrypt") != NULL);
        assert(strstr(feats, "orphan_file") != NULL);

        /* Exact bitmask regression checks for EXT4-12. */
        ext4_probe_format_features(0x0004, 0, 0, feats, sizeof(feats));
        assert(strstr(feats, "has_journal") != NULL);
        ext4_probe_format_features(0x0001, 0, 0, feats, sizeof(feats));
        assert(strstr(feats, "has_journal") == NULL);

        ext4_probe_format_features(0, 0x0040, 0, feats, sizeof(feats));
        assert(strstr(feats, "extents") != NULL);
        ext4_probe_format_features(0, 0x0002, 0, feats, sizeof(feats));
        assert(strstr(feats, "extents") == NULL);

        ext4_probe_format_features(0, 0x4000 | 0x80000, 0, feats, sizeof(feats));
        assert(strstr(feats, "largedir") != NULL);
        assert(strstr(feats, "incompat:0x80000") != NULL);

        printf("  [PASS] probe feature names and support classification\n");
    }

    /* 23. sparse writes/truncates past EOF allocate minimal blocks */
    {
        const off_t sparse_sz = 16 * 1024 * 1024;

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/sparse_wr.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/sparse_wr.bin", &fi_a) == 0);

        assert(ext4_fuse_truncate("/sparse_wr.bin", sparse_sz) == 0);
        assert(ext4_fuse_getattr("/sparse_wr.bin", &st) == 0);
        assert(st.st_size == sparse_sz);
        assert(st.st_blocks < (sparse_sz / 512) / 8);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/sparse_wr.bin", &fi_a) == 0);
        assert(ext4_fuse_write("/sparse_wr.bin", "END", 3, sparse_sz, &fi_a) == 3);
        assert(ext4_fuse_release("/sparse_wr.bin", &fi_a) == 0);

        assert(ext4_fuse_getattr("/sparse_wr.bin", &st) == 0);
        assert(st.st_size == sparse_sz + 3);
        assert(st.st_blocks < (sparse_sz / 512) / 8); /* still sparse */

        char sz_buf[4096];
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/sparse_wr.bin", &fi_a) == 0);
        memset(sz_buf, 0xAA, sizeof(sz_buf));
        assert(ext4_fuse_read("/sparse_wr.bin", sz_buf, sizeof(sz_buf), 0, &fi_a) == (int)sizeof(sz_buf));
        for (size_t i = 0; i < sizeof(sz_buf); i++)
            assert(sz_buf[i] == 0);
        memset(sz_buf, 0xAA, sizeof(sz_buf));
        assert(ext4_fuse_read("/sparse_wr.bin", sz_buf, sizeof(sz_buf), 8 * 1024 * 1024, &fi_a) == (int)sizeof(sz_buf));
        for (size_t i = 0; i < sizeof(sz_buf); i++)
            assert(sz_buf[i] == 0);
        memset(sz_buf, 0, sizeof(sz_buf));
        assert(ext4_fuse_read("/sparse_wr.bin", sz_buf, 3, sparse_sz, &fi_a) == 3);
        assert(memcmp(sz_buf, "END", 3) == 0);
        assert(ext4_fuse_release("/sparse_wr.bin", &fi_a) == 0);

        /* Extending a partially-filled block zeroes the stale tail. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/tail_zero.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/tail_zero.txt", "hello", 5, 0, &fi_a) == 5);
        assert(ext4_fuse_release("/tail_zero.txt", &fi_a) == 0);
        assert(ext4_fuse_truncate("/tail_zero.txt", 10) == 0);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/tail_zero.txt", &fi_a) == 0);
        memset(sz_buf, 0xAA, 16);
        assert(ext4_fuse_read("/tail_zero.txt", sz_buf, 10, 0, &fi_a) == 10);
        assert(memcmp(sz_buf, "hello", 5) == 0);
        for (int i = 5; i < 10; i++)
            assert(sz_buf[i] == 0);
        assert(ext4_fuse_release("/tail_zero.txt", &fi_a) == 0);

        assert(ext4_fuse_unlink("/sparse_wr.bin") == 0);
        assert(ext4_fuse_unlink("/tail_zero.txt") == 0);
        printf("  [PASS] sparse writes/truncates allocate minimal blocks and zero tail\n");
    }

    /* 24. flock, fcntl byte-range locks, and fallocate */
    {
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/lockfile", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/lockfile", &fi_a) == 0);

        struct fuse_file_info lf1 = {0};
        struct fuse_file_info lf2 = {0};
        lf1.lock_owner = 1001;
        lf2.lock_owner = 2002;

        /* BSD flock: exclusive blocks exclusive and shared */
        assert(ext4_fuse_flock("/lockfile", &lf1, LOCK_EX | LOCK_NB) == 0);
        assert(ext4_fuse_flock("/lockfile", &lf2, LOCK_EX | LOCK_NB) == -EWOULDBLOCK);
        assert(ext4_fuse_flock("/lockfile", &lf2, LOCK_SH | LOCK_NB) == -EWOULDBLOCK);
        assert(ext4_fuse_flock("/lockfile", &lf1, LOCK_UN) == 0);
        assert(ext4_fuse_flock("/lockfile", &lf2, LOCK_SH | LOCK_NB) == 0);
        /* shared locks coexist */
        assert(ext4_fuse_flock("/lockfile", &lf1, LOCK_SH | LOCK_NB) == 0);
        assert(ext4_fuse_flock("/lockfile", &lf2, LOCK_EX | LOCK_NB) == -EWOULDBLOCK);
        assert(ext4_fuse_flock("/lockfile", &lf1, LOCK_UN) == 0);
        assert(ext4_fuse_flock("/lockfile", &lf2, LOCK_UN) == 0);

        /* POSIX byte-range locks */
        struct flock fl;
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lockfile", &lf1, F_SETLK, &fl) == 0);

        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 5;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lockfile", &lf2, F_SETLK, &fl) == -EAGAIN);

        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 5;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lockfile", &lf2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_WRLCK);
        assert(fl.l_start == 0);

        /* Non-overlapping range is allowed */
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 10;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lockfile", &lf2, F_SETLK, &fl) == 0);

        /* Unlock and re-acquire */
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_UNLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 0;
        assert(ext4_fuse_lock("/lockfile", &lf1, F_SETLK, &fl) == 0);
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 5;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lockfile", &lf2, F_SETLK, &fl) == 0);

        /* fallocate */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/lockfile", &fi_a) == 0);
        assert(ext4_fuse_write("/lockfile", "hello", 5, 0, &fi_a) == 5);
        assert(ext4_fuse_fallocate("/lockfile", 0, 0, 4096, &fi_a) == 0);
        assert(ext4_fuse_fallocate("/lockfile", 1, 0, 4096, &fi_a) == -EOPNOTSUPP);
        assert(ext4_fuse_fallocate("/lockfile", 0, -1, 4096, &fi_a) == -EINVAL);
        assert(ext4_fuse_fallocate("/lockfile", 0, 0, 0, &fi_a) == -EINVAL);
        assert(ext4_fuse_getattr("/lockfile", &st) == 0);
        assert(st.st_size == 4096);
        char lbuf2[8];
        memset(lbuf2, 0xAA, sizeof(lbuf2));
        assert(ext4_fuse_read("/lockfile", lbuf2, 5, 0, &fi_a) == 5);
        assert(memcmp(lbuf2, "hello", 5) == 0);
        assert(ext4_fuse_release("/lockfile", &fi_a) == 0);

        /* Drop the fake-owner locks so the inode can be safely reused. */
        {
            struct fuse_file_info ow = {0};
            memset(&fl, 0, sizeof(fl));
            fl.l_type = F_UNLCK;
            fl.l_whence = SEEK_SET;
            ow.lock_owner = 1001;
            assert(ext4_fuse_lock("/lockfile", &ow, F_SETLK, &fl) == 0);
            ow.lock_owner = 2002;
            assert(ext4_fuse_lock("/lockfile", &ow, F_SETLK, &fl) == 0);
        }

        assert(ext4_fuse_unlink("/lockfile") == 0);
        printf("  [PASS] flock/fcntl byte-range locks and fallocate\n");
    }

    /* 25. orphan inode recovery and mount/write timestamps */
    {
        const char *oimg = "/tmp/test_orphan.img";
        FILE *of = fopen(oimg, "wb");
        assert(of != NULL);
        assert(fseek(of, 16 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, of) != EOF);
        fclose(of);

        struct ext4_blockdev *obdev = blockdev_mac_create(oimg, false);
        assert(obdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.journal = true;
        mi.label = "ORPH";
        assert(ext4_mkfs(&mkfs_fs, obdev, &mi, F_SET_EXT4) == EOK);
        blockdev_mac_destroy(obdev);

        sparse_unmount(bdev);
        bdev = sparse_remount(oimg);
        assert(!ext4_core_is_read_only(g_core));

        struct ext4_sblock *sbp = NULL;
        assert(ext4_get_sblock(ext4_core_mount_point(g_core), &sbp) == EOK);
        assert(to_le32(sbp->mount_time) != 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/orphan_victim", 0644, &fi_a) == 0);
        char odata[8192];
        memset(odata, 0x5A, sizeof(odata));
        assert(ext4_fuse_write("/orphan_victim", odata, sizeof(odata), 0, &fi_a) == (int)sizeof(odata));
        assert(ext4_fuse_release("/orphan_victim", &fi_a) == 0);

        struct stat st_ov;
        assert(ext4_fuse_getattr("/orphan_victim", &st_ov) == 0);
        uint32_t victim_ino = (uint32_t)st_ov.st_ino;

        sparse_unmount(bdev);

        ext4_probe_info_t obefore;
        assert(ext4_probe_device(oimg, &obefore) == 0);

        /* Synthesize the orphan: links_count = 0 and sb.last_orphan chain. */
        {
            FILE *rf = fopen(oimg, "r+b");
            assert(rf != NULL);
            uint8_t sbraw[1024];
            assert(fseek(rf, 1024, SEEK_SET) == 0);
            assert(fread(sbraw, 1, sizeof(sbraw), rf) == sizeof(sbraw));

            uint32_t bs = 1024U << sbraw[24];
            uint32_t ipg = rd32le(sbraw + 40);
            uint16_t isz = rd16le(sbraw + 88);
            uint8_t bgd[32];
            assert(fseek(rf, (long)((rd32le(sbraw + 20) + 1) * bs), SEEK_SET) == 0);
            assert(fread(bgd, 1, sizeof(bgd), rf) == sizeof(bgd));
            uint64_t itab = (uint64_t)rd32le(bgd + 8) * bs;
            uint64_t ino_off = itab + (uint64_t)((victim_ino - 1) % ipg) * isz;

            uint8_t inode_raw[256];
            assert(fseek(rf, (long)ino_off, SEEK_SET) == 0);
            assert(fread(inode_raw, 1, isz, rf) == (size_t)isz);
            /* links_count is a u16 at its offset; write explicitly */
            inode_raw[offsetof(struct ext4_inode, links_count)] = 0;
            inode_raw[offsetof(struct ext4_inode, links_count) + 1] = 0;
            write_le32(inode_raw + offsetof(struct ext4_inode, deletion_time), 0);
            assert(fseek(rf, (long)ino_off, SEEK_SET) == 0);
            assert(fwrite(inode_raw, 1, isz, rf) == (size_t)isz);

            /* sb.last_orphan = victim_ino */
            size_t lo = offsetof(struct ext4_sblock, last_orphan);
            write_le32(sbraw + lo, victim_ino);
            assert(fseek(rf, 1024, SEEK_SET) == 0);
            assert(fwrite(sbraw, 1, sizeof(sbraw), rf) == sizeof(sbraw));
            fclose(rf);
        }

        /* Remount runs recovery which must process the orphan chain. */
        bdev = sparse_remount(oimg);
        assert(ext4_get_sblock(ext4_core_mount_point(g_core), &sbp) == EOK);
        assert(to_le32(sbp->last_orphan) == 0);

        sparse_unmount(bdev);

        ext4_probe_info_t oafter;
        assert(ext4_probe_device(oimg, &oafter) == 0);
        /* The two orphan data blocks must have been freed. */
        assert(oafter.free_blocks >= obefore.free_blocks + 2);

        /* write_time is persisted on clean unmount. */
        {
            FILE *rf = fopen(oimg, "rb");
            assert(rf != NULL);
            uint8_t sbraw[1024];
            assert(fseek(rf, 1024, SEEK_SET) == 0);
            assert(fread(sbraw, 1, sizeof(sbraw), rf) == sizeof(sbraw));
            fclose(rf);
            uint32_t wt = rd32le(sbraw + offsetof(struct ext4_sblock, write_time));
            assert(wt != 0);
            assert(rd16le(sbraw + 58) & 0x0001); /* VALID_FS after clean unmount */
        }

        bdev = sparse_remount(img_path);
        unlink(oimg);
        printf("  [PASS] orphan inode recovery and mount/write timestamps\n");
    }

    /* 26. large single-call write/read (big_writes path) */
    {
        const size_t big = 256 * 1024;
        uint8_t *bigw = malloc(big);
        uint8_t *bigr = malloc(big);
        assert(bigw != NULL && bigr != NULL);
        for (size_t i = 0; i < big; i++)
            bigw[i] = (uint8_t)((i * 17 + 3) ^ (i >> 7));
        memset(bigr, 0, big);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/bigchunk.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/bigchunk.bin", (char *)bigw, big, 0, &fi_a) == (int)big);
        assert(ext4_fuse_release("/bigchunk.bin", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/bigchunk.bin", &fi_a) == 0);
        assert(ext4_fuse_read("/bigchunk.bin", (char *)bigr, big, 0, &fi_a) == (int)big);
        assert(ext4_fuse_release("/bigchunk.bin", &fi_a) == 0);
        assert(memcmp(bigw, bigr, big) == 0);

        assert(ext4_fuse_unlink("/bigchunk.bin") == 0);
        free(bigw);
        free(bigr);
        printf("  [PASS] 256 KB single-call write/read round-trip\n");
    }

    /* 27. unaligned writes into hole blocks never expose stale bytes */
    {
        /* Seed the disk with a recognizable pattern, then delete it. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/stale_seed.bin", 0644, &fi_a) == 0);
        char *seed = malloc(16384);
        assert(seed != NULL);
        memset(seed, 0xCC, 16384);
        assert(ext4_fuse_write("/stale_seed.bin", seed, 16384, 0, &fi_a) == 16384);
        assert(ext4_fuse_release("/stale_seed.bin", &fi_a) == 0);
        assert(ext4_fuse_unlink("/stale_seed.bin") == 0);
        free(seed);

        /* Sparse file, then an unaligned write inside a hole block. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/stale_test.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_truncate("/stale_test.bin", 16384) == 0);
        assert(ext4_fuse_write("/stale_test.bin", "XY", 2, 8194, &fi_a) == 2);
        assert(ext4_fuse_release("/stale_test.bin", &fi_a) == 0);

        char *chk = malloc(16384);
        assert(chk != NULL);
        memset(chk, 0xEE, 16384);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/stale_test.bin", &fi_a) == 0);
        assert(ext4_fuse_read("/stale_test.bin", chk, 16384, 0, &fi_a) == 16384);
        assert(ext4_fuse_release("/stale_test.bin", &fi_a) == 0);
        for (size_t i = 0; i < 16384; i++) {
            uint8_t want = (i == 8194) ? 'X' : (i == 8195) ? 'Y' : 0x00;
            assert(chk[i] == want);
        }
        free(chk);
        assert(ext4_fuse_unlink("/stale_test.bin") == 0);
        printf("  [PASS] unaligned hole writes expose no stale disk bytes\n");
    }

    /* 28. hardlink + unlinked-open and rename over an open target */
    {
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/hl_open.txt", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/hl_open.txt", "HLDATA", 6, 0, &fi_a) == 6);
        assert(ext4_fuse_link("/hl_open.txt", "/hl_other.txt") == 0);

        assert(ext4_fuse_unlink("/hl_open.txt") == 0);
        assert(ext4_fuse_getattr("/hl_other.txt", &st) == 0);
        char hbuf[16];
        memset(hbuf, 0, sizeof(hbuf));
        assert(ext4_fuse_read("/hl_open.txt", hbuf, sizeof(hbuf), 0, &fi_a) == 6);
        assert(memcmp(hbuf, "HLDATA", 6) == 0);
        assert(ext4_fuse_release("/hl_open.txt", &fi_a) == 0);
        assert(ext4_fuse_unlink("/hl_other.txt") == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/ro_src", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/ro_src", "SRC", 3, 0, &fi_a) == 3);
        assert(ext4_fuse_release("/ro_src", &fi_a) == 0);

        struct fuse_file_info open_dst = {0};
        open_dst.flags = O_RDWR;
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/ro_dst", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/ro_dst", "DST", 3, 0, &fi_a) == 3);
        open_dst.fh = fi_a.fh;
        open_dst.lock_owner = 77;

        assert(ext4_fuse_rename("/ro_src", "/ro_dst") == 0);

        memset(hbuf, 0, sizeof(hbuf));
        memset(&fi_b, 0, sizeof(fi_b));
        fi_b.flags = O_RDONLY;
        assert(ext4_fuse_open("/ro_dst", &fi_b) == 0);
        assert(ext4_fuse_read("/ro_dst", hbuf, 3, 0, &fi_b) == 3);
        assert(memcmp(hbuf, "SRC", 3) == 0);
        assert(ext4_fuse_release("/ro_dst", &fi_b) == 0);

        memset(hbuf, 0, sizeof(hbuf));
        assert(ext4_fuse_read("/ro_dst", hbuf, 3, 0, &open_dst) == 3);
        assert(memcmp(hbuf, "DST", 3) == 0);
        assert(ext4_fuse_fgetattr("/ro_dst", &st, &open_dst) == 0);
        assert(st.st_nlink == 0);

        /* Hidden open-unlinked files must not appear in opendir/readdir. */
        {
            g_hidden_open_seen = false;
            struct fuse_file_info fi_r = {0};
            assert(ext4_fuse_opendir("/", &fi_r) == 0);
            assert(ext4_fuse_readdir("/", NULL, scan_r_backup_filler, 0,
                                     &fi_r) == 0);
            assert(ext4_fuse_releasedir("/", &fi_r) == 0);
            assert(!g_hidden_open_seen);
        }

        assert(ext4_fuse_release("/ro_dst", &open_dst) == 0);
        assert(ext4_fuse_unlink("/ro_dst") == 0);

        /* Renaming over an open hardlink (links_cnt > 1) must keep the other
         * link valid and unlinking it afterward must not fail with -EEXIST. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/rhl_a", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/rhl_a", "RHL", 3, 0, &fi_a) == 3);
        assert(ext4_fuse_link("/rhl_a", "/rhl_b") == 0);

        memset(&fi_b, 0, sizeof(fi_b));
        fi_b.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/rhl_src", 0644, &fi_b) == 0);
        assert(ext4_fuse_write("/rhl_src", "NEW", 3, 0, &fi_b) == 3);
        assert(ext4_fuse_release("/rhl_src", &fi_b) == 0);

        assert(ext4_fuse_rename("/rhl_src", "/rhl_a") == 0);
        assert(ext4_fuse_fgetattr("/rhl_a", &st, &fi_a) == 0);
        assert(st.st_nlink == 1);
        assert(ext4_fuse_unlink("/rhl_b") == 0);
        assert(ext4_fuse_fgetattr("/rhl_a", &st, &fi_a) == 0);
        assert(st.st_nlink == 0);
        memset(hbuf, 0, sizeof(hbuf));
        assert(ext4_fuse_read("/rhl_a", hbuf, 3, 0, &fi_a) == 3);
        assert(memcmp(hbuf, "RHL", 3) == 0);
        assert(ext4_fuse_release("/rhl_a", &fi_a) == 0);
        assert(ext4_fuse_unlink("/rhl_a") == 0);

        /* Same-inode hardlink rename while open is a no-op (no pinning). */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/shl_a", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/shl_a", "SHL", 3, 0, &fi_a) == 3);
        assert(ext4_fuse_link("/shl_a", "/shl_b") == 0);
        assert(ext4_fuse_rename("/shl_a", "/shl_b") == 0);
        assert(ext4_fuse_fgetattr("/shl_a", &st, &fi_a) == 0);
        assert(st.st_nlink == 2);
        assert(ext4_fuse_getattr("/shl_a", &st) == 0);
        assert(ext4_fuse_getattr("/shl_b", &st) == 0);
        assert(ext4_fuse_release("/shl_a", &fi_a) == 0);
        assert(ext4_fuse_unlink("/shl_a") == 0);
        assert(ext4_fuse_unlink("/shl_b") == 0);
        printf("  [PASS] unlinked hardlinks stay usable and rename keeps open targets\n");
    }

    /* 29. lock semantics extras and fallocate validation */
    {
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/lock2", 0644, &fi_a) == 0);
        assert(ext4_fuse_release("/lock2", &fi_a) == 0);

        struct fuse_file_info o1 = {0}, o2 = {0};
        o1.lock_owner = 5001;
        o2.lock_owner = 5002;
        struct flock fl;

        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == 0);

        /* Same-owner downgrade to a read lock. */
        fl.l_type = F_RDLCK;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == 0);
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lock2", &o2, F_SETLK, &fl) == 0);
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_UNLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 0;
        assert(ext4_fuse_lock("/lock2", &o2, F_SETLK, &fl) == 0);

        /* Partial unlock splits the owner's range. */
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == 0);
        fl.l_type = F_UNLCK;
        fl.l_start = 3;
        fl.l_len = 2;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == 0);

        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 4;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lock2", &o2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_UNLCK);

        fl.l_type = F_RDLCK;
        fl.l_start = 2;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lock2", &o2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_WRLCK);

        /* Release the owner's range before re-using it. */
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_UNLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 0;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == 0);

        /* Negative l_len covers [start+len, start-1] (here [5, 9]). */
        {
            struct fuse_file_info o3 = {0};
            o3.lock_owner = 5003;
            memset(&fl, 0, sizeof(fl));
            fl.l_type = F_WRLCK;
            fl.l_whence = SEEK_SET;
            fl.l_start = 10;
            fl.l_len = -5;
            assert(ext4_fuse_lock("/lock2", &o3, F_SETLK, &fl) == 0);
        }
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 5;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lock2", &o2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_WRLCK);

        fl.l_type = F_RDLCK;
        fl.l_start = 9;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lock2", &o2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_WRLCK);

        fl.l_type = F_RDLCK;
        fl.l_start = 4;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lock2", &o2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_UNLCK);

        fl.l_type = F_RDLCK;
        fl.l_start = 10;
        fl.l_len = 1;
        assert(ext4_fuse_lock("/lock2", &o2, F_GETLK, &fl) == 0);
        assert(fl.l_type == F_UNLCK);

        /* Failed F_RDLCK -> F_WRLCK upgrade must preserve caller's RDLCK. */
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_RDLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 20;
        fl.l_len = 10;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == 0);
        assert(ext4_fuse_lock("/lock2", &o2, F_SETLK, &fl) == 0);
        fl.l_type = F_WRLCK;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == -EAGAIN);
        assert(ext4_fuse_lock("/lock2", &o2, F_SETLK, &fl) == -EAGAIN);

        /* Invalid lock ranges must be rejected with -EINVAL. */
        memset(&fl, 0, sizeof(fl));
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = -1;
        fl.l_len = 0;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == -EINVAL);
        fl.l_start = -1;
        fl.l_len = 5;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == -EINVAL);
        fl.l_start = 2;
        fl.l_len = -5;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == -EINVAL);
        fl.l_start = 0;
        fl.l_len = -1;
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == -EINVAL);
        fl.l_start = 10;
        fl.l_len = (off_t)(-0x7FFFFFFFFFFFFFFFLL - 1);
        assert(ext4_fuse_lock("/lock2", &o1, F_SETLK, &fl) == -EINVAL);

        /* Auto-release-on-close & per-inode scoping (flush/release). */
        {
            struct fuse_file_info a1 = {0}, a2 = {0}, b2 = {0};
            a1.flags = O_RDWR | O_CREAT;
            a1.lock_owner = 6001;
            a2.flags = O_RDWR | O_CREAT;
            a2.lock_owner = 6001;
            b2.lock_owner = 6002;
            assert(ext4_fuse_create("/lock_auto1", 0644, &a1) == 0);
            assert(ext4_fuse_create("/lock_auto2", 0644, &a2) == 0);

            assert(ext4_fuse_flock("/lock_auto1", &a1, LOCK_EX | LOCK_NB) == 0);
            assert(ext4_fuse_flock("/lock_auto2", &a2, LOCK_EX | LOCK_NB) == 0);
            memset(&fl, 0, sizeof(fl));
            fl.l_type = F_WRLCK;
            fl.l_whence = SEEK_SET;
            fl.l_start = 0;
            fl.l_len = 8;
            assert(ext4_fuse_lock("/lock_auto1", &a1, F_SETLK, &fl) == 0);
            assert(ext4_fuse_lock("/lock_auto2", &a2, F_SETLK, &fl) == 0);

            assert(ext4_fuse_flush("/lock_auto1", &a1) == 0);
            assert(ext4_fuse_lock("/lock_auto1", &b2, F_SETLK, &fl) == 0);
            assert(ext4_fuse_lock("/lock_auto2", &b2, F_SETLK, &fl) == -EAGAIN);
            assert(ext4_fuse_flock("/lock_auto1", &b2, LOCK_EX | LOCK_NB) ==
                   -EWOULDBLOCK);

            assert(ext4_fuse_release("/lock_auto1", &a1) == 0);
            assert(ext4_fuse_flock("/lock_auto1", &b2, LOCK_EX | LOCK_NB) == 0);
            assert(ext4_fuse_flock("/lock_auto2", &b2, LOCK_EX | LOCK_NB) ==
                   -EWOULDBLOCK);

            fl.l_type = F_UNLCK;
            fl.l_len = 0;
            assert(ext4_fuse_lock("/lock_auto1", &b2, F_SETLK, &fl) == 0);
            assert(ext4_fuse_flock("/lock_auto1", &b2, LOCK_UN) == 0);
            assert(ext4_fuse_release("/lock_auto2", &a2) == 0);
            assert(ext4_fuse_unlink("/lock_auto1") == 0);
            assert(ext4_fuse_unlink("/lock_auto2") == 0);
        }

        /* fallocate: read-only handle even if fi->flags==0, RW even if 0. */
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/lock2", &fi_a) == 0);
        fi_a.flags = 0; /* FUSE2 does not always pass open flags */
        assert(ext4_fuse_fallocate("/lock2", 0, 0, 4096, &fi_a) == -EBADF);
        assert(ext4_fuse_release("/lock2", &fi_a) == 0);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR;
        assert(ext4_fuse_open("/lock2", &fi_a) == 0);
        assert(ext4_fuse_fallocate("/lock2", 0, 0x7FFFFFFFFFFFFF00LL, 4096,
                                   &fi_a) == -EFBIG);
        fi_a.flags = 0;
        assert(ext4_fuse_fallocate("/lock2", 0, 0, 8192, &fi_a) == 0);
        assert(ext4_fuse_getattr("/lock2", &st) == 0);
        assert(st.st_size == 8192);
        assert(st.st_mtime > 1000000);
        assert(ext4_fuse_release("/lock2", &fi_a) == 0);
        {
            struct fuse_file_info ow = {0};
            memset(&fl, 0, sizeof(fl));
            fl.l_type = F_UNLCK;
            fl.l_whence = SEEK_SET;
            int owners[3] = {5001, 5002, 5003};
            for (int oi = 0; oi < 3; oi++) {
                ow.lock_owner = (uint64_t)owners[oi];
                assert(ext4_fuse_lock("/lock2", &ow, F_SETLK, &fl) == 0);
            }
        }
        assert(ext4_fuse_unlink("/lock2") == 0);
        printf("  [PASS] lock downgrade/partial-unlock/negative-len and fallocate checks\n");
    }

    /* 30. ext2 hole writes must never touch block 0 (superblock) */
    {
        const char *e2img = "/tmp/test_ext2_hole.img";
        FILE *ef = fopen(e2img, "wb");
        assert(ef != NULL);
        assert(fseek(ef, 16 * 1024 * 1024 - 1, SEEK_SET) == 0);
        assert(fputc(0, ef) != EOF);
        fclose(ef);

        struct ext4_blockdev *ebdev = blockdev_mac_create(e2img, false);
        assert(ebdev != NULL);
        struct ext4_fs mkfs_fs;
        struct ext4_mkfs_info mi;
        memset(&mkfs_fs, 0, sizeof(mkfs_fs));
        memset(&mi, 0, sizeof(mi));
        mi.journal = false;
        mi.label = "E2HOLE";
        assert(ext4_mkfs(&mkfs_fs, ebdev, &mi, F_SET_EXT2) == EOK);
        blockdev_mac_destroy(ebdev);

        ext4_probe_info_t before, after;
        assert(ext4_probe_device(e2img, &before) == 0);
        assert(before.fs_type == EXT4_FS_TYPE_EXT2);
        char uuid_before[40];
        snprintf(uuid_before, sizeof(uuid_before), "%s", before.uuid_str);

        sparse_unmount(bdev);
        bdev = sparse_remount(e2img);

        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/hole.bin", 0644, &fi_a) == 0);
        assert(ext4_fuse_truncate("/hole.bin", 8192) == 0);
        assert(ext4_fuse_write("/hole.bin", "Z", 1, 4096, &fi_a) == 1);
        char ebuf[16];
        memset(ebuf, 0xAA, sizeof(ebuf));
        assert(ext4_fuse_read("/hole.bin", ebuf, 1, 4096, &fi_a) == 1);
        assert(ebuf[0] == 'Z');
        assert(ext4_fuse_release("/hole.bin", &fi_a) == 0);

        sparse_unmount(bdev);
        assert(ext4_probe_device(e2img, &after) == 0);
        assert(after.fs_type == EXT4_FS_TYPE_EXT2);
        assert(strcmp(after.uuid_str, uuid_before) == 0);
        bdev = sparse_remount(img_path);
        unlink(e2img);
        printf("  [PASS] ext2 hole writes leave the superblock intact\n");
    }

    /* 31. partition scanner is safe on tiny/odd images */
    {
        const char *tinyimg = "/tmp/test_tiny_part.img";
        FILE *tf = fopen(tinyimg, "wb");
        assert(tf != NULL);
        uint8_t tiny[600];
        memset(tiny, 0, sizeof(tiny));
        tiny[510] = 0x55;
        tiny[511] = 0xAA;
        assert(fwrite(tiny, 1, sizeof(tiny), tf) == sizeof(tiny));
        fclose(tf);
        uint64_t off = 1, sz = 1;
        assert(ext4_find_partition(tinyimg, 1, &off, &sz) != 0);
        unlink(tinyimg);
        printf("  [PASS] tiny image partition scan is bounds-safe\n");
    }

    /* 28. Exact 128-byte inode timestamp safety & rename to non-existent destinations */
    {
        struct ext4_inode *small_ino = malloc(128);
        assert(small_ino != NULL);
        memset(small_ino, 0xAA, 128);
        ext4_inode_set_access_time_ns(small_ino, 128, 1700000001LL, 999);
        ext4_inode_set_change_inode_time_ns(small_ino, 128, 1700000002LL, 888);
        ext4_inode_set_modif_time_ns(small_ino, 128, 1700000003LL, 777);

        uint32_t ns = 123;
        assert(ext4_inode_get_access_time_ns(small_ino, 128, &ns) == 1700000001LL && ns == 0);
        ns = 123;
        assert(ext4_inode_get_change_inode_time_ns(small_ino, 128, &ns) == 1700000002LL && ns == 0);
        ns = 123;
        assert(ext4_inode_get_modif_time_ns(small_ino, 128, &ns) == 1700000003LL && ns == 0);
        free(small_ino);

        assert(ext4_fuse_mkdir("/ren_sub", 0755) == 0);
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create("/ren_src", 0644, &fi_a) == 0);
        assert(ext4_fuse_write("/ren_src", "ren-ok", 6, 0, &fi_a) == 6);
        assert(ext4_fuse_release("/ren_src", &fi_a) == 0);

        /* Same-dir rename to non-existent destination. */
        assert(ext4_fuse_rename("/ren_src", "/ren_dst") == 0);
        assert(ext4_fuse_getattr("/ren_src", &st) == -ENOENT);
        /* Cross-dir rename to non-existent destination. */
        assert(ext4_fuse_rename("/ren_dst", "/ren_sub/dst") == 0);
        assert(ext4_fuse_getattr("/ren_dst", &st) == -ENOENT);

        char rbuf[16] = {0};
        memset(&fi_a, 0, sizeof(fi_a));
        fi_a.flags = O_RDONLY;
        assert(ext4_fuse_open("/ren_sub/dst", &fi_a) == 0);
        assert(ext4_fuse_read("/ren_sub/dst", rbuf, 6, 0, &fi_a) == 6);
        assert(memcmp(rbuf, "ren-ok", 6) == 0);
        assert(ext4_fuse_release("/ren_sub/dst", &fi_a) == 0);
        assert(ext4_fuse_unlink("/ren_sub/dst") == 0);
        assert(ext4_fuse_rmdir("/ren_sub") == 0);

        printf("  [PASS] 128B inode timestamp bounds and same/cross-dir rename to new dest\n");
    }

    /* Clean unmount */
    sparse_unmount(bdev);

    printf("[test_ext4_fuse] ALL FUSE UNIT TESTS PASSED!\n");
    return 0;
}
