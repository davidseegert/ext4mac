/**
 * @file  test_crash_consistency.c
 * @brief Fault-injection crash-consistency test suite for ext4_core + JBD2.
 *
 * Simulates abrupt power loss by cutting block writes mid-operation across
 * multiple write-cutoff points, preventing clean unmount, remounting to trigger
 * JBD2 journal & orphan recovery, and verifying invariants + e2fsck -fn.
 */

#include "ext4_core.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CRASH_TMP_IMG "/tmp/test_crash_recover.img"

typedef struct {
    uint8_t *disk;
    size_t size;
    size_t write_count;
    size_t fail_after_writes;
    bool armed;
    bool block_all_writes;
    bool tripped;
} fault_io_ctx_t;

static int fault_read(void *ctxp, void *buf, uint64_t off, size_t len)
{
    fault_io_ctx_t *ctx = (fault_io_ctx_t *)ctxp;
    if (off > ctx->size || len > ctx->size - off)
        return -EIO;
    memcpy(buf, ctx->disk + off, len);
    return 0;
}

static int fault_write(void *ctxp, const void *buf, uint64_t off, size_t len)
{
    fault_io_ctx_t *ctx = (fault_io_ctx_t *)ctxp;
    if (off > ctx->size || len > ctx->size - off)
        return -EIO;
    if (ctx->block_all_writes)
        return -EIO;
    if (ctx->armed && ctx->write_count >= ctx->fail_after_writes) {
        ctx->tripped = true;
        return -EIO;
    }
    if (ctx->armed)
        ctx->write_count++;
    memcpy(ctx->disk + off, buf, len);
    return 0;
}

static const char *find_e2fsck(void)
{
    static const char *const cands[] = {
        "/opt/homebrew/opt/e2fsprogs/sbin/e2fsck",
        "/usr/local/opt/e2fsprogs/sbin/e2fsck",
        "/sbin/e2fsck",
        "/usr/sbin/e2fsck",
        NULL
    };
    struct stat st;
    for (int i = 0; cands[i]; i++) {
        if (stat(cands[i], &st) == 0 && (st.st_mode & S_IXUSR))
            return cands[i];
    }
    return NULL;
}

static void run_e2fsck_clean(const char *e2fsck, const char *img_path)
{
    if (!e2fsck)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl(e2fsck, e2fsck, "-fn", img_path, (char *)NULL);
        _exit(127);
    }
    assert(pid > 0);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void write_file_bytes(const char *path, const uint8_t *buf, size_t len)
{
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(buf, 1, len, fp) == len);
    fclose(fp);
}

static void verify_file_content(ext4_core_t *core, const char *path,
                                const uint8_t *expected, size_t len)
{
    ext4_core_file_t *f = NULL;
    assert(ext4_core_open(core, path, O_RDONLY, &f) == 0);
    uint8_t *got = malloc(len ? len : 1);
    assert(got != NULL);
    size_t n = 0;
    assert(ext4_core_read(f, got, len, 0, &n) == 0);
    assert(n == len);
    assert(memcmp(got, expected, len) == 0);
    free(got);
    assert(ext4_core_close(f) == 0);
}

static ext4_core_t *mount_fault_io(fault_io_ctx_t *ctx)
{
    ext4_core_io_t io = {
        .ctx = ctx,
        .read = fault_read,
        .write = fault_write,
        .sync = NULL,
    };
    char err[256] = {0};
    ext4_core_t *core = ext4_core_mount_io(&io, 512, ctx->size / 512, false,
                                           err, sizeof(err));
    assert(core != NULL);
    return core;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <ext4_image>\n", argv[0]);
        return 1;
    }

    const char *src_img = argv[1];
    const char *e2fsck = find_e2fsck();

    struct stat st;
    assert(stat(src_img, &st) == 0 && st.st_size >= 1024 * 1024);
    size_t disk_size = (size_t)st.st_size;

    uint8_t *base_disk = malloc(disk_size);
    uint8_t *work_disk = malloc(disk_size);
    assert(base_disk != NULL && work_disk != NULL);

    FILE *fp = fopen(src_img, "rb");
    assert(fp != NULL);
    assert(fread(base_disk, 1, disk_size, fp) == disk_size);
    fclose(fp);

    printf("[test_crash_consistency] Fault-injection tests on: %s (%zu MB)\n",
           src_img, disk_size / (1024 * 1024));

    /* Prepare committed baseline payloads */
    uint8_t base_a[16384], base_b[8192];
    memset(base_a, 0xA5, sizeof(base_a));
    memset(base_b, 0x3C, sizeof(base_b));

    uint8_t old_ren[4096], new_ren[4096];
    memset(old_ren, 0x11, sizeof(old_ren));
    memset(new_ren, 0x22, sizeof(new_ren));

    /* Commit baseline files cleanly into base_disk */
    {
        fault_io_ctx_t ctx = {
            .disk = base_disk,
            .size = disk_size,
            .fail_after_writes = SIZE_MAX,
        };
        ext4_core_t *core = mount_fault_io(&ctx);
        assert(ext4_core_has_journal(core));

        ext4_core_file_t *f = NULL;
        size_t put = 0;

        assert(ext4_core_create(core, "/baseline_a.bin", 0644, false, true, &f) == 0);
        assert(ext4_core_write(f, base_a, sizeof(base_a), 0, &put) == 0 && put == sizeof(base_a));
        assert(ext4_core_close(f) == 0);

        assert(ext4_core_create(core, "/baseline_b.bin", 0644, false, true, &f) == 0);
        assert(ext4_core_write(f, base_b, sizeof(base_b), 0, &put) == 0 && put == sizeof(base_b));
        assert(ext4_core_close(f) == 0);

        assert(ext4_core_create(core, "/target.bin", 0644, false, true, &f) == 0);
        assert(ext4_core_write(f, old_ren, sizeof(old_ren), 0, &put) == 0 && put == sizeof(old_ren));
        assert(ext4_core_close(f) == 0);

        assert(ext4_core_create(core, "/staged.bin", 0644, false, true, &f) == 0);
        assert(ext4_core_write(f, new_ren, sizeof(new_ren), 0, &put) == 0 && put == sizeof(new_ren));
        assert(ext4_core_close(f) == 0);

        assert(ext4_core_create(core, "/to_unlink.txt", 0644, false, true, &f) == 0);
        assert(ext4_core_write(f, "bye", 3, 0, &put) == 0);
        assert(ext4_core_close(f) == 0);

        assert(ext4_core_sync(core) == 0);
        ext4_core_unmount(core);
    }

    /* Scenario 1: Mid-write power loss across cutoffs */
    static const size_t cutoffs_write[] = {1, 2, 4, 8, 16, 32};
    uint8_t payload64k[65536];
    memset(payload64k, 0x5E, sizeof(payload64k));

    for (size_t i = 0; i < sizeof(cutoffs_write) / sizeof(cutoffs_write[0]); i++) {
        memcpy(work_disk, base_disk, disk_size);
        fault_io_ctx_t ctx = {
            .disk = work_disk,
            .size = disk_size,
            .fail_after_writes = cutoffs_write[i],
        };
        ext4_core_t *core = mount_fault_io(&ctx);
        ctx.write_count = 0;
        ctx.armed = true;

        ext4_core_file_t *f = NULL;
        if (ext4_core_create(core, "/mid_crash.bin", 0644, false, true, &f) == 0) {
            size_t put = 0;
            (void)ext4_core_write(f, payload64k, sizeof(payload64k), 0, &put);
            (void)ext4_core_close(f);
        }
        (void)ext4_core_sync(core);

        /* Sudden power loss: prevent unmount from writing or marking clean */
        ctx.block_all_writes = true;
        ext4_core_unmount(core);

        write_file_bytes(CRASH_TMP_IMG, work_disk, disk_size);

        char err[256] = {0};
        ext4_core_t *rec = ext4_core_mount_path(CRASH_TMP_IMG, false, err, sizeof(err));
        assert(rec != NULL);
        verify_file_content(rec, "/baseline_a.bin", base_a, sizeof(base_a));
        verify_file_content(rec, "/baseline_b.bin", base_b, sizeof(base_b));
        ext4_core_unmount(rec);

        run_e2fsck_clean(e2fsck, CRASH_TMP_IMG);
    }
    printf("  [PASS] Mid-write power loss recovery + e2fsck (6 cutoffs)\n");

    /* Scenario 2: Atomic rename overwrite crash sweep */
    static const size_t cutoffs_ren[] = {1, 2, 3, 4, 6, 8, 12};
    for (size_t i = 0; i < sizeof(cutoffs_ren) / sizeof(cutoffs_ren[0]); i++) {
        memcpy(work_disk, base_disk, disk_size);
        fault_io_ctx_t ctx = {
            .disk = work_disk,
            .size = disk_size,
            .fail_after_writes = cutoffs_ren[i],
        };
        ext4_core_t *core = mount_fault_io(&ctx);
        ctx.write_count = 0;
        ctx.armed = true;
        (void)ext4_core_rename(core, "/staged.bin", "/target.bin");
        (void)ext4_core_sync(core);

        ctx.block_all_writes = true;
        ext4_core_unmount(core);

        write_file_bytes(CRASH_TMP_IMG, work_disk, disk_size);

        char err[256] = {0};
        ext4_core_t *rec = ext4_core_mount_path(CRASH_TMP_IMG, false, err, sizeof(err));
        assert(rec != NULL);

        ext4_core_stat_t tst;
        assert(ext4_core_stat(rec, "/target.bin", &tst) == 0);
        assert(tst.size == sizeof(old_ren));

        ext4_core_file_t *tf = NULL;
        assert(ext4_core_open(rec, "/target.bin", O_RDONLY, &tf) == 0);
        uint8_t got[4096];
        size_t n = 0;
        assert(ext4_core_read(tf, got, sizeof(got), 0, &n) == 0 && n == sizeof(got));
        assert(memcmp(got, old_ren, sizeof(got)) == 0 ||
               memcmp(got, new_ren, sizeof(got)) == 0);
        assert(ext4_core_close(tf) == 0);

        verify_file_content(rec, "/baseline_a.bin", base_a, sizeof(base_a));
        ext4_core_unmount(rec);

        run_e2fsck_clean(e2fsck, CRASH_TMP_IMG);
    }
    printf("  [PASS] Atomic rename overwrite crash invariant + e2fsck (7 cutoffs)\n");

    /* Scenario 3: Mixed unlink + mkdir + xattr + sparse truncate crash sweep */
    static const size_t cutoffs_mix[] = {1, 3, 6, 10};
    for (size_t i = 0; i < sizeof(cutoffs_mix) / sizeof(cutoffs_mix[0]); i++) {
        memcpy(work_disk, base_disk, disk_size);
        fault_io_ctx_t ctx = {
            .disk = work_disk,
            .size = disk_size,
            .fail_after_writes = cutoffs_mix[i],
        };
        ext4_core_t *core = mount_fault_io(&ctx);
        ctx.write_count = 0;
        ctx.armed = true;
        (void)ext4_core_unlink(core, "/to_unlink.txt", false);
        (void)ext4_core_create(core, "/crash_dir", 0755, true, true, NULL);
        (void)ext4_core_xattr_set(core, "/baseline_a.bin", "user.crash", "v1", 2);
        ext4_core_file_t *sf = NULL;
        if (ext4_core_create(core, "/sparse_crash.bin", 0644, false, true, &sf) == 0) {
            size_t put = 0;
            (void)ext4_core_write(sf, "S", 1, 8192, &put);
            (void)ext4_core_close(sf);
        }
        (void)ext4_core_sync(core);

        ctx.block_all_writes = true;
        ext4_core_unmount(core);

        write_file_bytes(CRASH_TMP_IMG, work_disk, disk_size);

        char err[256] = {0};
        ext4_core_t *rec = ext4_core_mount_path(CRASH_TMP_IMG, false, err, sizeof(err));
        assert(rec != NULL);
        verify_file_content(rec, "/baseline_a.bin", base_a, sizeof(base_a));
        verify_file_content(rec, "/baseline_b.bin", base_b, sizeof(base_b));
        ext4_core_unmount(rec);

        run_e2fsck_clean(e2fsck, CRASH_TMP_IMG);
    }
    printf("  [PASS] Mixed unlink/mkdir/xattr/sparse crash recovery + e2fsck (4 cutoffs)\n");

    unlink(CRASH_TMP_IMG);
    free(base_disk);
    free(work_disk);
    printf("[test_crash_consistency] ALL CRASH-CONSISTENCY TESTS PASSED!\n");
    return 0;
}
