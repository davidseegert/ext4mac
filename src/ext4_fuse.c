/**
 * @file  ext4_fuse.c
 * @brief FUSE frontend for ext2/ext3/ext4 on macOS, backed by ext4_core.
 */

#include "ext4_fuse.h"
#include "ext4_core.h"
#include "ext4_probe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <IOKit/IOMessage.h>

#ifndef ENOATTR
#define ENOATTR 93
#endif

static ext4_fuse_config_t g_config;
static ext4_core_t *g_core = NULL;

static void sync_core_opts(void)
{
    if (g_core) {
        ext4_core_set_opts(g_core,
                           g_config.write_id_override,
                           g_config.uid_override,
                           g_config.gid_override,
                           g_config.block_apple_junk,
                           g_config.normalize_nfc);
    }
}

static bool is_read_only(void)
{
    return g_config.read_only || (g_core && ext4_core_is_read_only(g_core));
}

static int map_error(int r)
{
    if (r == 0)
        return 0;
    return (r < 0) ? r : -r;
}

/* ----- IOKit system-sleep notification ----- */
static io_connect_t g_power_root_port = MACH_PORT_NULL;
static io_object_t g_power_notifier = 0;
static IONotificationPortRef g_power_notify_port = NULL;
static CFRunLoopRef g_power_runloop = NULL;
static pthread_t g_power_thread;
static bool g_power_thread_started = false;
static pthread_mutex_t g_power_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool g_power_stop = false;

static void power_callback(void *refCon, io_service_t service, natural_t messageType,
                           void *messageArgument)
{
    (void)refCon;
    (void)service;

    switch (messageType) {
    case kIOMessageCanSystemSleep:
    case kIOMessageSystemWillSleep:
        if (messageType == kIOMessageSystemWillSleep && g_core && !is_read_only())
            (void)ext4_core_sync(g_core);
        IOAllowPowerChange(g_power_root_port, (long)messageArgument);
        break;
    default:
        break;
    }
}

static void *power_thread_fn(void *arg)
{
    (void)arg;

    CFStringRef mode = kCFRunLoopDefaultMode;
    CFRunLoopSourceRef src =
        IONotificationPortGetRunLoopSource(g_power_notify_port);
    CFRunLoopRef rl = CFRunLoopGetCurrent();

    CFRetain(mode);
    CFRetain(rl);

    if (src)
        CFRunLoopAddSource(rl, src, mode);

    pthread_mutex_lock(&g_power_mutex);
    g_power_runloop = rl;
    while (!g_power_stop && src) {
        pthread_mutex_unlock(&g_power_mutex);
        CFRunLoopRunInMode(mode, 0.25, false);
        pthread_mutex_lock(&g_power_mutex);
    }
    g_power_runloop = NULL;
    pthread_mutex_unlock(&g_power_mutex);

    if (src)
        CFRunLoopRemoveSource(rl, src, mode);
    CFRelease(mode);
    CFRelease(rl);
    return NULL;
}

static void start_power_thread(void)
{
    if (g_power_thread_started)
        return;

    io_object_t notifier = 0;
    IONotificationPortRef port = NULL;
    io_connect_t root = IORegisterForSystemPower(NULL, &port,
                                                 power_callback, &notifier);
    if (root == MACH_PORT_NULL || !port)
        return;

    g_power_notify_port = port;
    g_power_notifier = notifier;
    g_power_root_port = root;

    pthread_mutex_lock(&g_power_mutex);
    g_power_stop = false;
    pthread_mutex_unlock(&g_power_mutex);

    if (pthread_create(&g_power_thread, NULL, power_thread_fn, NULL) != 0) {
        IODeregisterForSystemPower(&g_power_notifier);
        IOServiceClose(g_power_root_port);
        g_power_root_port = MACH_PORT_NULL;
        IONotificationPortDestroy(g_power_notify_port);
        g_power_notify_port = NULL;
        return;
    }
    g_power_thread_started = true;
}

static void stop_power_thread(void)
{
    if (!g_power_thread_started)
        return;

    pthread_mutex_lock(&g_power_mutex);
    g_power_stop = true;
    CFRunLoopRef rl = g_power_runloop;
    if (rl)
        CFRetain(rl);
    pthread_mutex_unlock(&g_power_mutex);

    if (rl) {
        CFRunLoopStop(rl);
        CFRunLoopWakeUp(rl);
        CFRelease(rl);
    }
    pthread_join(g_power_thread, NULL);
    g_power_thread_started = false;

    if (g_power_root_port != MACH_PORT_NULL) {
        IODeregisterForSystemPower(&g_power_notifier);
        IOServiceClose(g_power_root_port);
        g_power_root_port = MACH_PORT_NULL;
    }
    if (g_power_notify_port) {
        IONotificationPortDestroy(g_power_notify_port);
        g_power_notify_port = NULL;
    }
}

/* ----- In-memory BSD flock & POSIX fcntl lock tables ----- */
#define EXT4_FLOCK_MAX 128

typedef struct {
    bool used;
    uint32_t ino;
    uint64_t owner;
    bool exclusive;
} ext4_flock_t;

typedef struct {
    bool used;
    uint32_t ino;
    uint64_t owner;
    int type;   /* F_RDLCK / F_WRLCK */
    off_t start;
    off_t end;  /* inclusive */
} ext4_plock_t;

static pthread_mutex_t g_lock_table_mutex = PTHREAD_MUTEX_INITIALIZER;
static ext4_flock_t g_flocks[EXT4_FLOCK_MAX];
static ext4_plock_t g_plocks[EXT4_FLOCK_MAX];

static uint32_t lock_inode_of(const char *path, struct fuse_file_info *fi)
{
    if (fi && fi->fh)
        return ext4_core_file_inode((ext4_core_file_t *)(uintptr_t)fi->fh);

    if (!g_core || !path)
        return 0;
    ext4_core_stat_t st;
    if (ext4_core_stat(g_core, path, &st) == 0)
        return (uint32_t)st.ino;
    return 0;
}

/* Caller must hold g_lock_table_mutex. */
static void release_owner_flocks(uint64_t owner, uint32_t ino)
{
    if (owner == 0)
        return;
    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        if (g_flocks[i].used && g_flocks[i].owner == owner &&
            g_flocks[i].ino == ino)
            memset(&g_flocks[i], 0, sizeof(g_flocks[i]));
    }
}

/* Caller must hold g_lock_table_mutex. */
static void release_owner_plocks(uint64_t owner, uint32_t ino)
{
    if (owner == 0)
        return;
    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        if (g_plocks[i].used && g_plocks[i].owner == owner &&
            g_plocks[i].ino == ino)
            memset(&g_plocks[i], 0, sizeof(g_plocks[i]));
    }
}

static void fill_statbuf_from_core(const ext4_core_stat_t *cs,
                                   struct stat *stbuf)
{
    memset(stbuf, 0, sizeof(*stbuf));
    stbuf->st_ino = (ino_t)cs->ino;
    stbuf->st_mode = (mode_t)cs->mode;
    stbuf->st_nlink = (nlink_t)cs->nlink;
    stbuf->st_size = (off_t)cs->size;
    stbuf->st_blocks = (blkcnt_t)cs->blocks;
    stbuf->st_blksize = g_core ? (blksize_t)ext4_core_block_size(g_core) : 4096;
    stbuf->st_atimespec.tv_sec = (time_t)cs->atime_sec;
    stbuf->st_atimespec.tv_nsec = (long)cs->atime_nsec;
    stbuf->st_mtimespec.tv_sec = (time_t)cs->mtime_sec;
    stbuf->st_mtimespec.tv_nsec = (long)cs->mtime_nsec;
    stbuf->st_ctimespec.tv_sec = (time_t)cs->ctime_sec;
    stbuf->st_ctimespec.tv_nsec = (long)cs->ctime_nsec;
    stbuf->st_atime = (time_t)cs->atime_sec;
    stbuf->st_mtime = (time_t)cs->mtime_sec;
    stbuf->st_ctime = (time_t)cs->ctime_sec;

    if (S_ISCHR(stbuf->st_mode) || S_ISBLK(stbuf->st_mode))
        stbuf->st_rdev = (dev_t)cs->rdev;

    if (g_config.use_id_override) {
        stbuf->st_uid = g_config.uid_override;
        stbuf->st_gid = g_config.gid_override;
    } else {
        stbuf->st_uid = (uid_t)cs->uid;
        stbuf->st_gid = (gid_t)cs->gid;
    }
}

/* 1. getattr */
static int ext4_fuse_getattr(const char *path, struct stat *stbuf)
{
    sync_core_opts();
    ext4_core_stat_t cs;
    int r = ext4_core_stat(g_core, path, &cs);
    if (r != 0)
        return map_error(r);
    fill_statbuf_from_core(&cs, stbuf);
    return 0;
}

/* 1b. fgetattr */
static int ext4_fuse_fgetattr(const char *path, struct stat *stbuf,
                              struct fuse_file_info *fi)
{
    if (!fi || !fi->fh)
        return ext4_fuse_getattr(path, stbuf);

    sync_core_opts();
    ext4_core_file_t *cf = (ext4_core_file_t *)(uintptr_t)fi->fh;
    ext4_core_stat_t cs;
    int r = ext4_core_fstat(cf, &cs);
    if (r != 0)
        return map_error(r);
    fill_statbuf_from_core(&cs, stbuf);
    return 0;
}

/* 1c. access */
static int ext4_fuse_access(const char *path, int mask)
{
    sync_core_opts();
    int r = ext4_core_access(g_core, path, mask, geteuid(), getegid(),
                             g_config.use_id_override,
                             g_config.uid_override, g_config.gid_override);
    return map_error(r);
}

typedef struct {
    ext4_core_dir_t *dir;
    off_t next_idx;
    bool has_pending;
    off_t pending_idx;
    char pending_name[256];
} ext4_dir_handle_t;

/* 2a. opendir */
static int ext4_fuse_opendir(const char *path, struct fuse_file_info *fi)
{
    sync_core_opts();
    ext4_dir_handle_t *h = calloc(1, sizeof(*h));
    if (!h)
        return -ENOMEM;

    int r = ext4_core_opendir(g_core, path, &h->dir);
    if (r != 0) {
        free(h);
        return map_error(r);
    }

    h->next_idx = 2;
    h->has_pending = false;
    fi->fh = (uint64_t)(uintptr_t)h;
    return 0;
}

/* 2b. releasedir */
static int ext4_fuse_releasedir(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    if (fi && fi->fh) {
        ext4_dir_handle_t *h = (ext4_dir_handle_t *)(uintptr_t)fi->fh;
        (void)ext4_core_closedir(h->dir);
        free(h);
        fi->fh = 0;
    }
    return 0;
}

/* 2c. readdir */
static int ext4_fuse_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                             off_t offset, struct fuse_file_info *fi)
{
    if (offset < 0)
        return -EINVAL;

    sync_core_opts();

    if (offset == 0) {
        if (filler(buf, ".", NULL, 1) != 0)
            return 0;
    }
    if (offset <= 1) {
        if (filler(buf, "..", NULL, 2) != 0)
            return 0;
    }

    off_t want = (offset < 2) ? 2 : offset;

    if (fi && fi->fh) {
        ext4_dir_handle_t *h = (ext4_dir_handle_t *)(uintptr_t)fi->fh;
        if (h->has_pending) {
            if (want == h->pending_idx) {
                if (filler(buf, h->pending_name, NULL, h->pending_idx + 1) != 0)
                    return 0;
                h->has_pending = false;
                want++;
            } else if (want > h->pending_idx) {
                h->has_pending = false;
            }
        }

        if (want < h->next_idx) {
            ext4_core_dir_rewind(h->dir);
            h->next_idx = 2;
            h->has_pending = false;
        }

        char name[256];
        while (ext4_core_readdir_next(h->dir, name, sizeof(name)) == 1) {
            off_t cur_idx = h->next_idx++;
            if (cur_idx < want)
                continue;
            if (filler(buf, name, NULL, cur_idx + 1) != 0) {
                h->has_pending = true;
                h->pending_idx = cur_idx;
                snprintf(h->pending_name, sizeof(h->pending_name), "%s", name);
                break;
            }
        }
        return 0;
    }

    ext4_core_dir_t *d = NULL;
    int r = ext4_core_opendir(g_core, path, &d);
    if (r != 0)
        return map_error(r);

    off_t cur = 2;
    char name[256];
    while (ext4_core_readdir_next(d, name, sizeof(name)) == 1) {
        off_t cur_idx = cur++;
        if (cur_idx < want)
            continue;
        if (filler(buf, name, NULL, cur_idx + 1) != 0)
            break;
    }
    (void)ext4_core_closedir(d);
    return 0;
}

/* 3. open */
static int ext4_fuse_open(const char *path, struct fuse_file_info *fi)
{
    if (is_read_only() && (fi->flags & O_ACCMODE) != O_RDONLY)
        return -EROFS;

    sync_core_opts();
    ext4_core_file_t *cf = NULL;
    int r = ext4_core_open(g_core, path, fi->flags & ~O_CREAT, &cf);
    if (r != 0)
        return map_error(r);

    fi->fh = (uint64_t)(uintptr_t)cf;
    return 0;
}

/* 4. read */
static int ext4_fuse_read(const char *path, char *buf, size_t size, off_t offset,
                          struct fuse_file_info *fi)
{
    if (offset < 0)
        return -EINVAL;
    if (size == 0)
        return 0;
    if (size > (size_t)INT_MAX)
        size = (size_t)INT_MAX;

    sync_core_opts();
    ext4_core_file_t *cf = (fi && fi->fh)
                         ? (ext4_core_file_t *)(uintptr_t)fi->fh : NULL;
    bool local_f = false;
    if (!cf) {
        int r = ext4_core_open(g_core, path, O_RDONLY, &cf);
        if (r != 0)
            return map_error(r);
        local_f = true;
    }

    size_t got = 0;
    int r = ext4_core_read(cf, buf, size, (uint64_t)offset, &got);
    if (local_f)
        (void)ext4_core_close(cf);

    if (r != 0)
        return map_error(r);
    return (int)got;
}

/* 5. write */
static int ext4_fuse_write(const char *path, const char *buf, size_t size,
                           off_t offset, struct fuse_file_info *fi)
{
    if (is_read_only())
        return -EROFS;
    if (offset < 0)
        return -EINVAL;
    if (size == 0)
        return 0;
    if (size > (size_t)INT_MAX)
        size = (size_t)INT_MAX;

    sync_core_opts();
    if (g_config.block_apple_junk && ext4_core_is_apple_junk_path(path))
        return -EACCES;

    ext4_core_file_t *cf = (fi && fi->fh)
                         ? (ext4_core_file_t *)(uintptr_t)fi->fh : NULL;
    bool local_f = false;
    if (!cf) {
        int r = ext4_core_open(g_core, path, O_RDWR, &cf);
        if (r != 0)
            return map_error(r);
        local_f = true;
    }

    uint64_t woff = (uint64_t)offset;
    if (fi && (fi->flags & O_APPEND) &&
        !(ext4_core_file_flags(cf) & O_APPEND)) {
        ext4_core_stat_t st;
        if (ext4_core_fstat(cf, &st) == 0)
            woff = st.size;
    }

    size_t put = 0;
    int r = ext4_core_write(cf, buf, size, woff, &put);
    if (local_f)
        (void)ext4_core_close(cf);

    if (r != 0)
        return map_error(r);
    return (int)put;
}

/* 6. create */
static int ext4_fuse_create(const char *path, mode_t mode,
                            struct fuse_file_info *fi)
{
    if (is_read_only())
        return -EROFS;

    sync_core_opts();
    int pflags = fi ? fi->flags : (O_RDWR | O_CREAT);
    ext4_core_file_t *cf = NULL;
    int r = ext4_core_create_ex(g_core, path, (uint32_t)mode, pflags,
                                fi ? &cf : NULL);
    if (r != 0)
        return map_error(r);
    if (fi)
        fi->fh = (uint64_t)(uintptr_t)cf;
    return 0;
}

/* 7. truncate */
static int ext4_fuse_truncate(const char *path, off_t size)
{
    if (is_read_only())
        return -EROFS;
    if (size < 0)
        return -EINVAL;

    sync_core_opts();
    int r = ext4_core_truncate(g_core, path, (uint64_t)size);
    return map_error(r);
}

/* 7b. ftruncate */
static int ext4_fuse_ftruncate(const char *path, off_t size,
                               struct fuse_file_info *fi)
{
    if (is_read_only())
        return -EROFS;
    if (size < 0)
        return -EINVAL;

    sync_core_opts();
    if (fi && fi->fh) {
        ext4_core_file_t *cf = (ext4_core_file_t *)(uintptr_t)fi->fh;
        return map_error(ext4_core_ftruncate(cf, (uint64_t)size));
    }
    return map_error(ext4_core_truncate(g_core, path, (uint64_t)size));
}

/* 8. unlink */
static int ext4_fuse_unlink(const char *path)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_unlink(g_core, path, false));
}

/* 9. mkdir */
static int ext4_fuse_mkdir(const char *path, mode_t mode)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_create(g_core, path, (uint32_t)mode, true,
                                      true, NULL));
}

/* 10. rmdir */
static int ext4_fuse_rmdir(const char *path)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_unlink(g_core, path, true));
}

/* 11. rename */
static int ext4_fuse_rename(const char *from, const char *to)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_rename(g_core, from, to));
}

/* 12. statfs */
static int ext4_fuse_statfs(const char *path, struct statvfs *stbuf)
{
    (void)path;
    memset(stbuf, 0, sizeof(*stbuf));

    ext4_core_statfs_t sfs;
    int r = ext4_core_statfs(g_core, &sfs);
    if (r != 0)
        return map_error(r);

    stbuf->f_bsize   = sfs.block_size;
    stbuf->f_frsize  = sfs.block_size;
    stbuf->f_blocks  = (fsblkcnt_t)sfs.total_blocks;
    stbuf->f_bfree   = (fsblkcnt_t)sfs.free_blocks;
    stbuf->f_bavail  = (fsblkcnt_t)sfs.available_blocks;
    stbuf->f_files   = (fsfilcnt_t)sfs.total_inodes;
    stbuf->f_ffree   = (fsfilcnt_t)sfs.free_inodes;
    stbuf->f_favail  = (fsfilcnt_t)sfs.free_inodes;
    stbuf->f_namemax = 255;
    return 0;
}

/* 13. chmod */
static int ext4_fuse_chmod(const char *path, mode_t mode)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_chmod(g_core, path, (uint32_t)mode));
}

/* 14. chown */
static int ext4_fuse_chown(const char *path, uid_t uid, gid_t gid)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    int32_t u = (uid == (uid_t)-1) ? -1 : (int32_t)uid;
    int32_t g = (gid == (gid_t)-1) ? -1 : (int32_t)gid;
    return map_error(ext4_core_chown(g_core, path, u, g));
}

/* 15. utimens */
static int ext4_fuse_utimens(const char *path, const struct timespec tv[2])
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_utimens_ex(g_core, path, tv));
}

/* 16. symlink */
static int ext4_fuse_symlink(const char *target, const char *linkpath)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_symlink(g_core, target, linkpath));
}

/* 17. readlink */
static int ext4_fuse_readlink(const char *path, char *buf, size_t size)
{
    if (!buf || size == 0)
        return -EINVAL;

    sync_core_opts();
    size_t rcnt = 0;
    int r = ext4_core_readlink(g_core, path, buf, size - 1, &rcnt);
    if (r != 0)
        return map_error(r);

    buf[rcnt < size ? rcnt : size - 1] = '\0';
    return 0;
}

/* 18. flush */
static int ext4_fuse_flush(const char *path, struct fuse_file_info *fi)
{
    if (fi && fi->lock_owner != 0) {
        uint32_t ino = fi->fh
                     ? ext4_core_file_inode((ext4_core_file_t *)(uintptr_t)fi->fh)
                     : lock_inode_of(path, fi);
        if (ino != 0) {
            pthread_mutex_lock(&g_lock_table_mutex);
            release_owner_plocks(fi->lock_owner, ino);
            pthread_mutex_unlock(&g_lock_table_mutex);
        }
    }
    if (fi && fi->fh)
        return map_error(ext4_core_file_flush((ext4_core_file_t *)(uintptr_t)fi->fh));
    return map_error(ext4_core_sync(g_core));
}

/* 19. release */
static int ext4_fuse_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    if (fi && fi->fh) {
        ext4_core_file_t *cf = (ext4_core_file_t *)(uintptr_t)fi->fh;
        uint32_t ino = ext4_core_file_inode(cf);
        uint64_t owner = fi->lock_owner;
        (void)ext4_core_close(cf);
        fi->fh = 0;

        pthread_mutex_lock(&g_lock_table_mutex);
        release_owner_flocks(owner, ino);
        release_owner_plocks(owner, ino);
        pthread_mutex_unlock(&g_lock_table_mutex);
    }
    return 0;
}

/* 20. fsync */
static int ext4_fuse_fsync(const char *path, int isdatasync,
                           struct fuse_file_info *fi)
{
    (void)path;
    (void)isdatasync;
    (void)fi;
    return map_error(ext4_core_sync(g_core));
}

/* 20b. fsyncdir */
static int ext4_fuse_fsyncdir(const char *path, int isdatasync,
                              struct fuse_file_info *fi)
{
    return ext4_fuse_fsync(path, isdatasync, fi);
}

/* 21. setxattr */
#ifdef __APPLE__
static int ext4_fuse_setxattr(const char *path, const char *name,
                              const char *value, size_t size,
                              int flags, uint32_t position)
#else
static int ext4_fuse_setxattr(const char *path, const char *name,
                              const char *value, size_t size, int flags)
#endif
{
    if (is_read_only())
        return -EROFS;

#ifdef __APPLE__
    if (position != 0)
        return -EINVAL;
#endif

    sync_core_opts();
    int r = ext4_core_xattr_set_ex(g_core, path, name, value, size, flags);
    return map_error(r);
}

/* 22. getxattr */
#ifdef __APPLE__
static int ext4_fuse_getxattr(const char *path, const char *name,
                              char *value, size_t size, uint32_t position)
#else
static int ext4_fuse_getxattr(const char *path, const char *name,
                              char *value, size_t size)
#endif
{
    sync_core_opts();

#ifdef __APPLE__
    bool resource_fork = (strcmp(name, "com.apple.ResourceFork") == 0);
    if (position != 0 && !resource_fork)
        return -EINVAL;

    if (resource_fork && position != 0) {
        size_t total = 0;
        int pr = ext4_core_xattr_get(g_core, path, name, NULL, 0, &total);
        if (pr == ENODATA || pr == ENOATTR)
            return -ENOATTR;
        if (pr != 0)
            return map_error(pr);

        if (size == 0)
            return (int)(total > position ? total - position : 0);
        if (position >= total)
            return 0;

        size_t avail = total - position;
        size_t n = avail < size ? avail : size;
        char *full = malloc(total ? total : 1);
        if (!full)
            return -ENOMEM;

        size_t got = 0;
        pr = ext4_core_xattr_get(g_core, path, name, full, total, &got);
        if (pr != 0) {
            free(full);
            return (pr == ENODATA || pr == ENOATTR) ? -ENOATTR : map_error(pr);
        }
        memcpy(value, full + position, n);
        free(full);
        return (int)n;
    }
#endif

    size_t data_size = 0;
    int r = ext4_core_xattr_get(g_core, path, name, value, size, &data_size);
    if (r == ENODATA || r == ENOATTR)
        return -ENOATTR;
    if (r != 0)
        return map_error(r);
    if (size > 0 && data_size > size)
        return -ERANGE;

    return (int)data_size;
}

/* 23. listxattr */
static int ext4_fuse_listxattr(const char *path, char *list, size_t size)
{
    sync_core_opts();
    size_t ret_size = 0;
    int r = ext4_core_xattr_list(g_core, path, list, size, &ret_size);
    if (r != 0)
        return map_error(r);
    return (int)ret_size;
}

/* 24. removexattr */
static int ext4_fuse_removexattr(const char *path, const char *name)
{
    if (is_read_only())
        return -EROFS;

    sync_core_opts();
    int r = ext4_core_xattr_remove(g_core, path, name);
    if (r == ENODATA || r == ENOATTR)
        return -ENOATTR;
    return map_error(r);
}

/* 25. mknod */
static int ext4_fuse_mknod(const char *path, mode_t mode, dev_t rdev)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_mknod(g_core, path, (uint32_t)mode,
                                     (uint32_t)rdev));
}

/* 26. link (hardlink) */
static int ext4_fuse_link(const char *from, const char *to)
{
    if (is_read_only())
        return -EROFS;
    sync_core_opts();
    return map_error(ext4_core_link(g_core, from, to));
}

/* 26b. BSD flock */
static int ext4_fuse_flock(const char *path, struct fuse_file_info *fi, int op)
{
    bool nb = (op & LOCK_NB) != 0;
    int base = op & ~LOCK_NB;

    if (base != LOCK_SH && base != LOCK_EX && base != LOCK_UN)
        return -EINVAL;

    pthread_mutex_lock(&g_lock_table_mutex);
    uint32_t ino = lock_inode_of(path, fi);
    if (!ino) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return -ENOENT;
    }
    uint64_t owner = fi ? fi->lock_owner : 0;
    bool want_ex = (base == LOCK_EX);

    if (base == LOCK_UN) {
        for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
            if (g_flocks[i].used && g_flocks[i].ino == ino &&
                g_flocks[i].owner == owner) {
                memset(&g_flocks[i], 0, sizeof(g_flocks[i]));
                break;
            }
        }
        pthread_mutex_unlock(&g_lock_table_mutex);
        return 0;
    }

    bool conflicted = true;
    for (int attempt = 0; attempt < 200; attempt++) {
        bool conflict = false;
        for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
            if (!g_flocks[i].used || g_flocks[i].ino != ino ||
                g_flocks[i].owner == owner)
                continue;
            if (want_ex || g_flocks[i].exclusive) {
                conflict = true;
                break;
            }
        }
        conflicted = conflict;
        if (!conflict)
            break;
        if (nb) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -EWOULDBLOCK;
        }
        pthread_mutex_unlock(&g_lock_table_mutex);
        usleep(10000);
        pthread_mutex_lock(&g_lock_table_mutex);
        ino = lock_inode_of(path, fi);
        if (!ino) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -ENOENT;
        }
    }

    if (conflicted) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return nb ? -EWOULDBLOCK : -EAGAIN;
    }

    ext4_flock_t *mine = NULL;
    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        if (g_flocks[i].used && g_flocks[i].ino == ino &&
            g_flocks[i].owner == owner) {
            mine = &g_flocks[i];
            break;
        }
    }
    if (!mine) {
        for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
            if (!g_flocks[i].used) {
                mine = &g_flocks[i];
                mine->used = true;
                mine->ino = ino;
                mine->owner = owner;
                break;
            }
        }
    }
    if (!mine) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return -ENOLCK;
    }
    mine->exclusive = want_ex;
    pthread_mutex_unlock(&g_lock_table_mutex);
    return 0;
}

/* Caller must hold g_lock_table_mutex. */
static int trim_or_split_plocks_locked(uint32_t ino, uint64_t owner,
                                       off_t start, off_t end,
                                       int extra_needed)
{
    int free_slots = 0, will_free = 0, splits_needed = 0;
    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        ext4_plock_t *pl = &g_plocks[i];
        if (!pl->used) {
            free_slots++;
            continue;
        }
        if (pl->ino != ino || pl->owner != owner)
            continue;
        if (end < pl->start || start > pl->end)
            continue;
        if (start <= pl->start && end >= pl->end)
            will_free++;
        else if (start > pl->start && end < pl->end)
            splits_needed++;
    }
    if (free_slots + will_free < splits_needed + extra_needed)
        return -ENOLCK;

    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        ext4_plock_t *pl = &g_plocks[i];
        if (!pl->used || pl->ino != ino || pl->owner != owner)
            continue;
        if (end < pl->start || start > pl->end)
            continue;
        if (start <= pl->start && end >= pl->end) {
            memset(pl, 0, sizeof(*pl));
        } else if (start > pl->start && end < pl->end) {
            continue;
        } else if (start <= pl->start) {
            pl->start = end + 1;
        } else {
            pl->end = start - 1;
        }
    }

    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        ext4_plock_t *pl = &g_plocks[i];
        if (!pl->used || pl->ino != ino || pl->owner != owner)
            continue;
        if (!(start > pl->start && end < pl->end))
            continue;

        int free_idx = -1;
        for (int k = 0; k < EXT4_FLOCK_MAX; k++) {
            if (!g_plocks[k].used) {
                free_idx = k;
                break;
            }
        }
        if (free_idx < 0)
            return -ENOLCK;
        g_plocks[free_idx] = *pl;
        g_plocks[free_idx].start = end + 1;
        g_plocks[free_idx].end = pl->end;
        pl->end = start - 1;
    }
    return 0;
}

/* 27. POSIX fcntl byte-range locks */
static int ext4_fuse_lock(const char *path, struct fuse_file_info *fi, int cmd,
                          struct flock *lock)
{
    if (cmd != F_GETLK && cmd != F_SETLK && cmd != F_SETLKW)
        return -EINVAL;
    if (!lock)
        return -EINVAL;

    pthread_mutex_lock(&g_lock_table_mutex);
    uint32_t ino = lock_inode_of(path, fi);
    if (!ino) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return -ENOENT;
    }
    uint64_t owner = fi ? fi->lock_owner : 0;

    off_t start = lock->l_start;
    off_t end;
    if (lock->l_len == 0) {
        if (start < 0) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -EINVAL;
        }
        end = (off_t)0x7FFFFFFFFFFFFFFFLL;
    } else if (lock->l_len > 0) {
        if (start < 0 ||
            start > (off_t)0x7FFFFFFFFFFFFFFFLL - (lock->l_len - 1)) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -EINVAL;
        }
        end = start + lock->l_len - 1;
    } else {
        if (lock->l_len == (off_t)(-0x7FFFFFFFFFFFFFFFLL - 1)) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -EINVAL;
        }
        off_t len = -lock->l_len;
        if (start < len) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -EINVAL;
        }
        end = start - 1;
        start = start - len;
    }
    if (start > end) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return -EINVAL;
    }

    if (cmd == F_GETLK) {
        for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
            ext4_plock_t *pl = &g_plocks[i];
            if (!pl->used || pl->ino != ino || pl->owner == owner)
                continue;
            if (lock->l_type == F_RDLCK && pl->type == F_RDLCK)
                continue;
            if (end < pl->start || start > pl->end)
                continue;
            lock->l_type = pl->type;
            lock->l_whence = SEEK_SET;
            lock->l_start = pl->start;
            lock->l_len = (pl->end == (off_t)0x7FFFFFFFFFFFFFFFLL)
                          ? 0 : (pl->end - pl->start + 1);
            lock->l_pid = 0;
            pthread_mutex_unlock(&g_lock_table_mutex);
            return 0;
        }
        lock->l_type = F_UNLCK;
        pthread_mutex_unlock(&g_lock_table_mutex);
        return 0;
    }

    if (lock->l_type == F_UNLCK) {
        int tr = trim_or_split_plocks_locked(ino, owner, start, end, 0);
        pthread_mutex_unlock(&g_lock_table_mutex);
        return tr;
    }

    if (lock->l_type != F_RDLCK && lock->l_type != F_WRLCK) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return -EINVAL;
    }

    bool conflicted = true;
    for (int attempt = 0; attempt < 200; attempt++) {
        bool conflict = false;
        for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
            ext4_plock_t *pl = &g_plocks[i];
            if (!pl->used || pl->ino != ino || pl->owner == owner)
                continue;
            if (lock->l_type == F_RDLCK && pl->type == F_RDLCK)
                continue;
            if (end < pl->start || start > pl->end)
                continue;
            conflict = true;
            break;
        }
        conflicted = conflict;
        if (!conflict)
            break;
        if (cmd == F_SETLK) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -EAGAIN;
        }
        pthread_mutex_unlock(&g_lock_table_mutex);
        usleep(10000);
        pthread_mutex_lock(&g_lock_table_mutex);
        ino = lock_inode_of(path, fi);
        if (!ino) {
            pthread_mutex_unlock(&g_lock_table_mutex);
            return -ENOENT;
        }
    }

    if (conflicted) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return -EAGAIN;
    }

    int tr = trim_or_split_plocks_locked(ino, owner, start, end, 1);
    if (tr != 0) {
        pthread_mutex_unlock(&g_lock_table_mutex);
        return tr;
    }

    for (int i = 0; i < EXT4_FLOCK_MAX; i++) {
        ext4_plock_t *pl = &g_plocks[i];
        if (!pl->used) {
            pl->used = true;
            pl->ino = ino;
            pl->owner = owner;
            pl->type = lock->l_type;
            pl->start = start;
            pl->end = end;
            pthread_mutex_unlock(&g_lock_table_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_lock_table_mutex);
    return -ENOLCK;
}

/* 28. fallocate */
static int ext4_fuse_fallocate(const char *path, int mode, off_t offset,
                               off_t length, struct fuse_file_info *fi)
{
    if (is_read_only())
        return -EROFS;
    if (mode != 0)
        return -EOPNOTSUPP;
    if (offset < 0 || length <= 0)
        return -EINVAL;
    if (offset > (off_t)0x7FFFFFFFFFFFFFFFLL - length)
        return -EFBIG;

    sync_core_opts();
    ext4_core_file_t *cf = (fi && fi->fh)
                         ? (ext4_core_file_t *)(uintptr_t)fi->fh : NULL;
    if (cf && (ext4_core_file_flags(cf) & O_ACCMODE) == O_RDONLY)
        return -EBADF;

    bool local_f = false;
    if (!cf) {
        int r = ext4_core_open(g_core, path, O_RDWR, &cf);
        if (r != 0)
            return map_error(r);
        local_f = true;
    }

    int r = ext4_core_fallocate(cf, (uint64_t)offset, (uint64_t)length);
    if (local_f)
        (void)ext4_core_close(cf);
    return map_error(r);
}

static void *ext4_fuse_init(struct fuse_conn_info *conn)
{
    (void)conn;
    if (g_core && !is_read_only())
        (void)ext4_core_start_flush_thread(g_core);
    start_power_thread();
    return NULL;
}

static void ext4_fuse_destroy(void *private_data)
{
    (void)private_data;
    stop_power_thread();
    if (g_core) {
        ext4_core_stop_flush_thread(g_core);
        if (!is_read_only())
            (void)ext4_core_sync(g_core);
    }
}

static struct fuse_operations g_ext4_oper = {
    .init       = ext4_fuse_init,
    .destroy    = ext4_fuse_destroy,
    .getattr    = ext4_fuse_getattr,
    .fgetattr   = ext4_fuse_fgetattr,
    .access     = ext4_fuse_access,
    .opendir    = ext4_fuse_opendir,
    .readdir    = ext4_fuse_readdir,
    .releasedir = ext4_fuse_releasedir,
    .open       = ext4_fuse_open,
    .read       = ext4_fuse_read,
    .write      = ext4_fuse_write,
    .create     = ext4_fuse_create,
    .mknod      = ext4_fuse_mknod,
    .link       = ext4_fuse_link,
    .truncate   = ext4_fuse_truncate,
    .ftruncate  = ext4_fuse_ftruncate,
    .unlink     = ext4_fuse_unlink,
    .mkdir      = ext4_fuse_mkdir,
    .rmdir      = ext4_fuse_rmdir,
    .rename     = ext4_fuse_rename,
    .statfs     = ext4_fuse_statfs,
    .chmod      = ext4_fuse_chmod,
    .chown      = ext4_fuse_chown,
    .utimens    = ext4_fuse_utimens,
    .symlink    = ext4_fuse_symlink,
    .readlink   = ext4_fuse_readlink,
    .flush      = ext4_fuse_flush,
    .release    = ext4_fuse_release,
    .fsync      = ext4_fuse_fsync,
    .fsyncdir   = ext4_fuse_fsyncdir,
    .flock      = ext4_fuse_flock,
    .lock       = ext4_fuse_lock,
    .fallocate  = ext4_fuse_fallocate,
    .setxattr   = ext4_fuse_setxattr,
    .getxattr   = ext4_fuse_getxattr,
    .listxattr  = ext4_fuse_listxattr,
    .removexattr= ext4_fuse_removexattr,
    .flag_utime_omit_ok = 1,
};

typedef int (*fuse_main_real_fn)(int argc, char *argv[],
                                 const struct fuse_operations *op,
                                 size_t op_size, void *user_data);

static void *load_fuse_library(fuse_main_real_fn *out_fuse_main)
{
    const char *candidates[] = {
        "/usr/local/lib/libfuse-t.dylib",
        "/opt/homebrew/lib/libfuse-t.dylib",
        "/usr/local/lib/libfuse.2.dylib",
        "/opt/homebrew/lib/libfuse.2.dylib",
        "/usr/local/lib/libosxfuse.2.dylib",
        "/opt/homebrew/lib/libosxfuse.2.dylib",
        "libfuse.2.dylib",
        "libfuse-t.dylib",
        NULL
    };

    void *handle = NULL;
    const char *loaded_path = NULL;
    for (int i = 0; candidates[i]; i++) {
        handle = dlopen(candidates[i], RTLD_NOW | RTLD_GLOBAL);
        if (handle) {
            loaded_path = candidates[i];
            break;
        }
    }

    if (!handle)
        return NULL;

    const char *kind = strstr(loaded_path, "libfuse-t.dylib") ? "FUSE-T"
                     : (strstr(loaded_path, "libosxfuse.2.dylib") ? "macFUSE (osxfuse)"
                                                                  : "macFUSE");
    fprintf(stderr, "ext4mac: loaded %s runtime: %s\n", kind, loaded_path);

    fuse_main_real_fn fn = (fuse_main_real_fn)dlsym(handle, "fuse_main_real");
    if (!fn) {
        dlclose(handle);
        return NULL;
    }

    *out_fuse_main = fn;
    return handle;
}

int ext4_fuse_main(ext4_fuse_config_t *config, int argc, char **argv)
{
    (void)argc;
    if (!config || !config->device_path || !config->mount_point) {
        fprintf(stderr, "ext4mac: Missing device path or mount point\n");
        return 1;
    }

    memcpy(&g_config, config, sizeof(g_config));

    ext4_core_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.read_only = config->read_only;
    opts.part_offset = config->part_offset;
    opts.part_size = config->part_size;
    opts.write_id_override = config->write_id_override;
    opts.uid_override = config->uid_override;
    opts.gid_override = config->gid_override;
    opts.block_apple_junk = config->block_apple_junk;
    opts.normalize_nfc = config->normalize_nfc;

    char err[256] = {0};
    g_core = ext4_core_mount_path_opts(config->device_path, &opts,
                                       err, sizeof(err));
    if (!g_core) {
        fprintf(stderr, "ext4mac: Unable to mount '%s': %s\n",
                config->device_path, err[0] ? err : "unknown error");
        return 1;
    }

    if (!config->read_only && ext4_core_is_read_only(g_core)) {
        fprintf(stderr,
                "ext4mac: filesystem requests forced read-only mode "
                "(unsupported features); mounting read-only\n");
        config->read_only = true;
        g_config.read_only = true;
    }

    fuse_main_real_fn run_fuse = NULL;
    void *fuse_lib = load_fuse_library(&run_fuse);
    if (!fuse_lib) {
        fprintf(stderr, "\n===================================================================\n");
        fprintf(stderr, "ext4mac: No FUSE runtime found on this Mac.\n");
        fprintf(stderr, "To mount ext4 drives in Finder, install FUSE-T (kext-less, recommended):\n");
        fprintf(stderr, "    brew install --cask fuse-t\n");
        fprintf(stderr, "or macFUSE:\n");
        fprintf(stderr, "    brew install --cask macfuse\n");
        fprintf(stderr, "===================================================================\n\n");

        ext4_core_unmount(g_core);
        g_core = NULL;
        return 2;
    }

    int f_argc = 0;
    char *f_argv[32];

    f_argv[f_argc++] = argv[0];
    char *mp_copy = strdup(config->mount_point);
    f_argv[f_argc++] = mp_copy;

    /* Single-threaded mode ensures maximum safety with FUSE-T / macFUSE */
    f_argv[f_argc++] = "-s";

    if (config->foreground)
        f_argv[f_argc++] = "-f";

    char volname_opt[128];
    if (config->volume_name && config->volume_name[0]) {
        char safe_volname[112];
        size_t vi = 0;
        while (config->volume_name[vi] != '\0' && vi + 1 < sizeof(safe_volname)) {
            safe_volname[vi] = (config->volume_name[vi] == ',') ? '_' : config->volume_name[vi];
            vi++;
        }
        safe_volname[vi] = '\0';
        snprintf(volname_opt, sizeof(volname_opt), "-ovolname=%s", safe_volname);
    } else {
        snprintf(volname_opt, sizeof(volname_opt), "-ovolname=EXT4");
    }
    f_argv[f_argc++] = volname_opt;

    char fsname_opt[PATH_MAX + 32];
    {
        char safe_dev[PATH_MAX];
        size_t di = 0;
        while (config->device_path[di] != '\0' && di + 1 < sizeof(safe_dev)) {
            safe_dev[di] = (config->device_path[di] == ',') ? '_' : config->device_path[di];
            di++;
        }
        safe_dev[di] = '\0';
        snprintf(fsname_opt, sizeof(fsname_opt), "-ofsname=ext4mac:%s", safe_dev);
    }
    f_argv[f_argc++] = fsname_opt;

    f_argv[f_argc++] = "-obig_writes";
    f_argv[f_argc++] = "-olocal";
    f_argv[f_argc++] = "-odefault_permissions";
    f_argv[f_argc++] = "-oallow_other";

    if (config->read_only)
        f_argv[f_argc++] = "-oro";

    if (config->block_apple_junk) {
        f_argv[f_argc++] = "-onoappledouble";
        f_argv[f_argc++] = "-onoapplexattr";
    }

    if (config->debug)
        f_argv[f_argc++] = "-d";

    f_argv[f_argc] = NULL;

    printf("ext4mac: Mounting %s -> %s (%s, volname=%s)...\n",
           config->device_path, config->mount_point,
           config->read_only ? "read-only" : "read-write",
           config->volume_name ? config->volume_name : "EXT4");

    int status = run_fuse(f_argc, f_argv, &g_ext4_oper, sizeof(g_ext4_oper), NULL);
    free(mp_copy);

    printf("ext4mac: Unmounting %s...\n", config->mount_point);
    ext4_core_unmount(g_core);
    g_core = NULL;
    dlclose(fuse_lib);

    return status;
}
