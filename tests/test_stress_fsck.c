/**
 * @file  test_stress_fsck.c
 * @brief Deterministic randomized POSIX stress test validated against an
 *        in-memory reference model, leaving an image for e2fsck -fn.
 */

#include "../src/ext4_fuse.c"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define RF_MAX 24
#define RF_DATA_MAX 65536
#define RF_OPS 520

typedef struct {
    bool used;
    char name[64];
    uint8_t data[RF_DATA_MAX];
    size_t size;
    bool has_xattr;
    size_t xattr_len;
    uint8_t xattr[32];
} rf_file_t;

static rf_file_t g_rf[RF_MAX];

typedef struct {
    int limit;
    int count;
    off_t last_off;
} stress_scan_ctx_t;

static int stress_dir_filler(void *buf, const char *name,
                             const struct stat *stbuf, off_t off)
{
    (void)name;
    (void)stbuf;
    stress_scan_ctx_t *ctx = (stress_scan_ctx_t *)buf;
    if (ctx->count >= ctx->limit)
        return 1;
    ctx->count++;
    ctx->last_off = off;
    return 0;
}
static uint32_t g_seed;
static unsigned g_name_seq;

static uint32_t rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

static int rf_path(int i, char *out, size_t max)
{
    return snprintf(out, max, "/stress/%s", g_rf[i].name);
}

static int find_free(void)
{
    for (int i = 0; i < RF_MAX; i++)
        if (!g_rf[i].used)
            return i;
    return -1;
}

static int find_any(void)
{
    int start = (int)(rnd() % RF_MAX);
    for (int k = 0; k < RF_MAX; k++) {
        int i = (start + k) % RF_MAX;
        if (g_rf[i].used)
            return i;
    }
    return -1;
}

static int open_rw(const char *path, struct fuse_file_info *fi)
{
    memset(fi, 0, sizeof(*fi));
    fi->flags = O_RDWR;
    return ext4_fuse_open(path, fi);
}

static void op_create(void)
{
    int i = find_free();
    if (i < 0)
        return;

    char path[128];
    snprintf(g_rf[i].name, sizeof(g_rf[i].name), "f%u", g_name_seq++);
    rf_path(i, path, sizeof(path));

    size_t len = 1 + (rnd() % 4096);
    for (size_t k = 0; k < len; k++)
        g_rf[i].data[k] = (uint8_t)(k * 13 + i);
    g_rf[i].size = len;
    g_rf[i].used = true;
    g_rf[i].has_xattr = false;
    memset(g_rf[i].data + len, 0, RF_DATA_MAX - len);

    struct fuse_file_info fi;
    memset(&fi, 0, sizeof(fi));
    fi.flags = O_RDWR | O_CREAT | O_TRUNC;
    assert(ext4_fuse_create(path, 0644, &fi) == 0);
    assert(ext4_fuse_write(path, (char *)g_rf[i].data, len, 0, &fi) == (int)len);
    assert(ext4_fuse_release(path, &fi) == 0);
}

static void op_write_verify(void)
{
    int i = find_any();
    if (i < 0) {
        op_create();
        return;
    }

    char path[128];
    rf_path(i, path, sizeof(path));

    off_t off = (off_t)(rnd() % 32768);
    size_t len = 1 + (rnd() % 2048);
    if (off + (off_t)len > RF_DATA_MAX)
        len = RF_DATA_MAX - (size_t)off;

    uint8_t *tmp = malloc(len);
    assert(tmp != NULL);
    for (size_t k = 0; k < len; k++)
        tmp[k] = (uint8_t)(k * 7 + 3 + (off & 0xff));

    struct fuse_file_info fi;
    {
        int orc = open_rw(path, &fi);
        if (orc != 0)
            fprintf(stderr, "[dbg] open %s => %d size=%zu\n", path, orc, g_rf[i].size);
        assert(orc == 0);
    }
    assert(ext4_fuse_write(path, (char *)tmp, len, off, &fi) == (int)len);
    assert(ext4_fuse_release(path, &fi) == 0);

    /* Update the reference model (zero-filled gap semantics). */
    size_t newsize = (size_t)off + len;
    if (newsize > g_rf[i].size) {
        memset(g_rf[i].data + g_rf[i].size, 0, newsize - g_rf[i].size);
        g_rf[i].size = newsize;
    }
    memcpy(g_rf[i].data + off, tmp, len);
    free(tmp);

    assert(ext4_fuse_getattr(path, &(struct stat){0}) == 0);

    /* Verify the whole file against the model. */
    assert(open_rw(path, &fi) == 0);
    uint8_t *got = malloc(g_rf[i].size ? g_rf[i].size : 1);
    assert(got != NULL);
    int n = ext4_fuse_read(path, (char *)got, g_rf[i].size, 0, &fi);
    if (n != (int)g_rf[i].size) {
        struct stat dstat;
        ext4_fuse_getattr(path, &dstat);
        fprintf(stderr, "[dbg] %s read=%d model=%zu fssize=%lld\n",
                path, n, g_rf[i].size, (long long)dstat.st_size);
    }
    assert(n == (int)g_rf[i].size);
    if (memcmp(got, g_rf[i].data, g_rf[i].size) != 0) {
        size_t bad = 0;
        while (bad < g_rf[i].size && got[bad] == g_rf[i].data[bad]) bad++;
        fprintf(stderr, "[dbg] %s mismatch at %zu (off=%lld len=%zu model=%zu fblock=%zu)\n",
                path, bad, (long long)off, len, g_rf[i].size, bad / 4096);
    }
    assert(memcmp(got, g_rf[i].data, g_rf[i].size) == 0);
    free(got);
    assert(ext4_fuse_release(path, &fi) == 0);
}

static void op_truncate(void)
{
    int i = find_any();
    if (i < 0)
        return;

    char path[128];
    rf_path(i, path, sizeof(path));

    size_t newsize = rnd() % (RF_DATA_MAX / 2);
    assert(ext4_fuse_truncate(path, (off_t)newsize) == 0);

    if (newsize > g_rf[i].size)
        memset(g_rf[i].data + g_rf[i].size, 0, newsize - g_rf[i].size);
    g_rf[i].size = newsize;
}

static void op_rename(void)
{
    int i = find_any();
    if (i < 0)
        return;

    char oldp[128], newp[128];
    rf_path(i, oldp, sizeof(oldp));

    int j = (rnd() % 3 == 0) ? find_any() : -1;
    if (j >= 0 && j != i) {
        rf_path(j, newp, sizeof(newp));
        char dest_name[64];
        snprintf(dest_name, sizeof(dest_name), "%s", g_rf[j].name);
        assert(ext4_fuse_rename(oldp, newp) == 0);
        g_rf[j] = g_rf[i];
        snprintf(g_rf[j].name, sizeof(g_rf[j].name), "%s", dest_name);
        g_rf[i].used = false;
    } else {
        /* Give a free slot a new name and move the file there. */
        int k = find_free();
        if (k < 0)
            return;
        char newname[64];
        snprintf(newname, sizeof(newname), "m%u", g_name_seq++);
        snprintf(g_rf[k].name, sizeof(g_rf[k].name), "%s", newname);
        rf_path(k, newp, sizeof(newp));
        assert(ext4_fuse_rename(oldp, newp) == 0);
        g_rf[k] = g_rf[i];
        snprintf(g_rf[k].name, sizeof(g_rf[k].name), "%s", newname);
        g_rf[i].used = false;
    }
}

static void op_hardlink(void)
{
    int i = find_any();
    if (i < 0)
        return;

    char path[128], hl[128];
    rf_path(i, path, sizeof(path));
    snprintf(hl, sizeof(hl), "/stress/hl%u", g_name_seq++);

    assert(ext4_fuse_link(path, hl) == 0);
    assert(ext4_fuse_unlink(path) == 0);

    /* File contents now live under the hardlink name. */
    struct fuse_file_info fi;
    assert(open_rw(hl, &fi) == 0);
    uint8_t *got = malloc(g_rf[i].size ? g_rf[i].size : 1);
    assert(got != NULL);
    if (g_rf[i].size) {
        assert(ext4_fuse_read(hl, (char *)got, g_rf[i].size, 0, &fi) == (int)g_rf[i].size);
        assert(memcmp(got, g_rf[i].data, g_rf[i].size) == 0);
    }
    free(got);
    assert(ext4_fuse_release(hl, &fi) == 0);
    assert(ext4_fuse_unlink(hl) == 0);
    g_rf[i].used = false;
}

static void op_xattr(void)
{
    int i = find_any();
    if (i < 0)
        return;

    char path[128], val[32], got[64];
    rf_path(i, path, sizeof(path));
    size_t len = 1 + (rnd() % sizeof(val));
    for (size_t k = 0; k < len; k++)
        val[k] = (uint8_t)(k * 5 + 1);

    assert(ext4_fuse_setxattr(path, "user.stress", val, len, 0, 0) == 0);
    assert(ext4_fuse_getxattr(path, "user.stress", got, sizeof(got), 0) == (int)len);
    assert(memcmp(got, val, len) == 0);
    memcpy(g_rf[i].xattr, val, len);
    g_rf[i].xattr_len = len;
    g_rf[i].has_xattr = true;

    if (rnd() % 2) {
        assert(ext4_fuse_removexattr(path, "user.stress") == 0);
        g_rf[i].has_xattr = false;
        g_rf[i].xattr_len = 0;
    }
}

static void op_symlink(void)
{
    char linkp[128], target[160], expected[32];
    snprintf(linkp, sizeof(linkp), "/stress/sym%u", g_name_seq++);
    snprintf(expected, sizeof(expected), "target%u", g_name_seq++);

    assert(ext4_fuse_symlink(expected, linkp) == 0);

    memset(target, 0, sizeof(target));
    assert(ext4_fuse_readlink(linkp, target, sizeof(target)) == 0);
    assert(strcmp(target, expected) == 0);
    assert(ext4_fuse_unlink(linkp) == 0);
}

static void op_delete(void)
{
    int i = find_any();
    if (i < 0)
        return;

    char path[128];
    rf_path(i, path, sizeof(path));
    assert(ext4_fuse_unlink(path) == 0);
    g_rf[i].used = false;
}

static void op_dir_ops(void)
{
    char d1[128], d2[128];
    snprintf(d1, sizeof(d1), "/stress/d%u", g_name_seq++);
    snprintf(d2, sizeof(d2), "/stress/d%u", g_name_seq++);
    assert(ext4_fuse_mkdir(d1, 0755) == 0);
    assert(ext4_fuse_mkdir(d2, 0755) == 0);
    /* Exercise renaming an empty directory over an existing empty directory. */
    assert(ext4_fuse_rename(d1, d2) == 0);
    assert(ext4_fuse_rmdir(d2) == 0);
}

static void big_directory(void)
{
    assert(ext4_fuse_mkdir("/stress/many", 0755) == 0);

    for (int i = 0; i < 1000; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/stress/many/entry_%04d", i);
        struct fuse_file_info fi;
        memset(&fi, 0, sizeof(fi));
        fi.flags = O_RDWR | O_CREAT;
        assert(ext4_fuse_create(p, 0644, &fi) == 0);
        assert(ext4_fuse_release(p, &fi) == 0);
    }

    struct fuse_file_info di;
    memset(&di, 0, sizeof(di));
    assert(ext4_fuse_opendir("/stress/many", &di) == 0);

    int seen = 0;
    off_t off = 0;
    for (;;) {
        stress_scan_ctx_t ctx = { .limit = 64, .count = 0 };
        assert(ext4_fuse_readdir("/stress/many", &ctx, stress_dir_filler,
                                 off, &di) == 0);
        if (ctx.count == 0)
            break;
        seen += ctx.count;
        off = ctx.last_off;
    }
    assert(ext4_fuse_releasedir("/stress/many", &di) == 0);
    assert(seen == 1002); /* . and .. */
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ext4_image> [seed]\n", argv[0]);
        return 1;
    }

    const char *img_path = argv[1];
    g_seed = (argc > 2) ? (uint32_t)strtoul(argv[2], NULL, 0) : 0xC0FFEEu;
    if (!g_seed)
        g_seed = 1;

    printf("[test_stress_fsck] Randomized POSIX stress on: %s (seed=0x%x)\n",
           img_path, g_seed);

    char err[256] = {0};
    g_core = ext4_core_mount_path(img_path, false, err, sizeof(err));
    assert(g_core != NULL);

    memset(&g_config, 0, sizeof(g_config));
    g_config.device_path = img_path;
    g_config.mount_point = "/tmp/stress_mp";
    g_config.read_only = false;

    {
        int mr = ext4_fuse_mkdir("/stress", 0755);
        assert(mr == 0 || mr == -EEXIST);
    }

    for (int op = 0; op < RF_OPS; op++) {
        switch (rnd() % 10) {
        case 0: op_create(); break;
        case 1:
        case 2: op_write_verify(); break;
        case 3: op_truncate(); break;
        case 4: op_rename(); break;
        case 5: op_hardlink(); break;
        case 6: op_xattr(); break;
        case 7: op_symlink(); break;
        case 8: op_dir_ops(); break;
        default: op_delete(); break;
        }
    }

    /* Final full verification sweep of every live file. */
    for (int i = 0; i < RF_MAX; i++) {
        if (!g_rf[i].used)
            continue;
        char path[128];
        rf_path(i, path, sizeof(path));
        struct fuse_file_info fi;
        assert(open_rw(path, &fi) == 0);
        uint8_t *got = malloc(g_rf[i].size ? g_rf[i].size : 1);
        assert(got != NULL);
        if (g_rf[i].size) {
            assert(ext4_fuse_read(path, (char *)got, g_rf[i].size, 0, &fi) == (int)g_rf[i].size);
            assert(memcmp(got, g_rf[i].data, g_rf[i].size) == 0);
        }
        free(got);
        assert(ext4_fuse_release(path, &fi) == 0);
        if (g_rf[i].has_xattr) {
            uint8_t xgot[64];
            assert(ext4_fuse_getxattr(path, "user.stress", (char *)xgot,
                                      sizeof(xgot), 0) == (int)g_rf[i].xattr_len);
            assert(memcmp(xgot, g_rf[i].xattr, g_rf[i].xattr_len) == 0);
        }
    }

    big_directory();

    ext4_core_unmount(g_core);
    g_core = NULL;

    printf("[test_stress_fsck] %d mixed operations + 1000-entry directory OK\n",
           RF_OPS);
    return 0;
}
