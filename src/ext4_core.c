/**
 * @file  ext4_core.c
 * @brief Backend-agnostic ext2/3/4 operations shared by FUSE and FSKit.
 */

#include "ext4_core.h"
#include "blockdev_mac.h"
#include "ext4_mode.h"
#include "ext4_probe.h"

#include <ext4.h>
#include <ext4_errno.h>
#include <ext4_inode.h>
#include <ext4_super.h>
#include <ext4_oflags.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

#ifndef ENOATTR
#define ENOATTR 93
#endif

#define CORE_PATH_MAX     4096
#define CORE_OPEN_INO_MAX 256

typedef struct {
    uint32_t ino;
    int open_cnt;
    int pin_cnt;
    bool pending_unlink;
    char hidden_path[CORE_PATH_MAX];
} core_open_ino_t;

struct ext4_core {
    char dev_name[32];
    char mount_point[32];
    bool read_only;
    bool external_bdev;      /* blockdev provided via io callbacks */
    ext4_core_opts_t opts;
    struct ext4_blockdev *bdev;
    struct ext4_blockdev_iface *iface;
    ext4_core_io_t io;
    uint8_t *bounce;
    char volume_name[32];
    uint8_t uuid[16];
    char uuid_str[37];
    uint32_t block_size;
    bool has_journal;
    pthread_mutex_t lock;
    core_open_ino_t open_inos[CORE_OPEN_INO_MAX];

    /* Per-core dirty-cache flush thread */
    volatile bool dirty;
    pthread_t flush_thread;
    bool flush_thread_started;
    pthread_mutex_t flush_mutex;
    pthread_cond_t flush_cond;
    bool flush_stop;

    struct ext4_core *next;
};

struct ext4_core_file {
    struct ext4_core *core;
    ext4_file f;
    char path[CORE_PATH_MAX];
};

struct ext4_core_dir {
    struct ext4_core *core;
    ext4_dir dir;
};

/* Global rwlock protects g_cores and lwext4's s_mp[]/s_bdevices[] tables.
 * Lock order: g_mp_rwlock -> core->lock. */
static pthread_rwlock_t g_mp_rwlock = PTHREAD_RWLOCK_INITIALIZER;
static ext4_core_t *g_cores = NULL;
static unsigned g_core_seq = 0;

static void core_mark_dirty(ext4_core_t *core)
{
    __atomic_store_n(&core->dirty, true, __ATOMIC_RELEASE);
}

static void core_now_timespec(int64_t *sec, uint32_t *nsec)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    *sec = (int64_t)ts.tv_sec;
    *nsec = (uint32_t)ts.tv_nsec;
}

static bool core_is_root_path(const char *path)
{
    if (!path || *path != '/')
        return false;
    while (*path == '/')
        path++;
    return *path == '\0';
}

static bool core_is_apple_junk_path(const char *path)
{
    static const char *const junk_dirs[] = {
        ".Spotlight-V100", ".fseventsd", ".Trashes", ".AppleDouble",
        ".DocumentRevisions-V100", ".TemporaryItems", NULL
    };

    if (!path)
        return false;

    const char *p = path;
    char comp[256];

    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;

        size_t len = 0;
        while (p[len] && p[len] != '/' && len + 1 < sizeof(comp)) {
            comp[len] = p[len];
            len++;
        }
        comp[len] = '\0';

        if (!(len == 1 && comp[0] == '.')) {
            if (len >= 2 && comp[0] == '.' && comp[1] == '_')
                return true;
            if (strcmp(comp, ".DS_Store") == 0)
                return true;
            for (int i = 0; junk_dirs[i]; i++) {
                if (strcmp(comp, junk_dirs[i]) == 0)
                    return true;
            }
        }

        while (p[len] && p[len] != '/')
            len++;
        p += len;
    }
    return false;
}

/* Caller holds core->lock (or immutable opts). */
static int core_reject_apple_junk(const ext4_core_t *core, const char *path)
{
    if (core && core->opts.block_apple_junk && core_is_apple_junk_path(path))
        return EACCES;
    return 0;
}

bool ext4_core_is_apple_junk_path(const char *path)
{
    return core_is_apple_junk_path(path);
}

#ifdef __APPLE__
static void core_normalize_path_form(const char *in, char *out, size_t max,
                                     CFStringNormalizationForm form)
{
    if (!in || max == 0)
        return;

    CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, in,
                                              kCFStringEncodingUTF8);
    if (!s) {
        snprintf(out, max, "%s", in);
        return;
    }

    CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, s);
    CFRelease(s);
    if (!m) {
        snprintf(out, max, "%s", in);
        return;
    }

    CFStringNormalize(m, form);
    if (!CFStringGetCString(m, out, (CFIndex)max, kCFStringEncodingUTF8))
        snprintf(out, max, "%s", in);
    CFRelease(m);
}
#endif

static int core_format_lw_path(const ext4_core_t *core, const char *src,
                               char *out, size_t max)
{
    if (src) {
        const char *c = src;
        while (*c) {
            while (*c == '/')
                c++;
            if (!*c)
                break;
            size_t len = 0;
            while (c[len] && c[len] != '/')
                len++;
            if (len > 255)
                return ENAMETOOLONG;
            c += len;
        }
    }

    int n;
    if (!src || core_is_root_path(src)) {
        n = snprintf(out, max, "%s", core->mount_point);
    } else if (src[0] == '/') {
        n = snprintf(out, max, "%s%s", core->mount_point, src + 1);
    } else {
        n = snprintf(out, max, "%s%s", core->mount_point, src);
    }

    if (n < 0 || (size_t)n >= max)
        return ENAMETOOLONG;
    return 0;
}

static int core_to_lw_path(const ext4_core_t *core, const char *in,
                           char *out, size_t max)
{
    const char *src = in;
#ifdef __APPLE__
    char norm[CORE_PATH_MAX];
    if (in && core->opts.normalize_nfc) {
        core_normalize_path_form(in, norm, sizeof(norm),
                                 kCFStringNormalizationFormC);
        src = norm;
    }
#endif
    return core_format_lw_path(core, src, out, max);
}

/* Caller holds core->lock. */
static void core_resolve_nfc_or_nfd(ext4_core_t *core, const char *orig_in,
                                    char *p, size_t max)
{
#ifdef __APPLE__
    if (!orig_in || !p || !core->opts.normalize_nfc ||
        core_is_root_path(orig_in))
        return;

    uint32_t ino = 0;
    struct ext4_inode inode;
    if (ext4_raw_inode_fill(p, &ino, &inode) == EOK)
        return;

    char nfd_in[CORE_PATH_MAX];
    core_normalize_path_form(orig_in, nfd_in, sizeof(nfd_in),
                             kCFStringNormalizationFormD);

    char nfd_p[CORE_PATH_MAX];
    if (core_format_lw_path(core, nfd_in, nfd_p, sizeof(nfd_p)) != 0)
        return;

    if (strcmp(nfd_p, p) == 0)
        return;

    if (ext4_raw_inode_fill(nfd_p, &ino, &inode) == EOK)
        snprintf(p, max, "%s", nfd_p);
#else
    (void)core;
    (void)orig_in;
    (void)p;
    (void)max;
#endif
}

/* Caller holds core->lock. */
static void core_touch_parent_dir(ext4_core_t *core, const char *lw_path,
                                  int64_t now_sec, uint32_t now_nsec)
{
    if (!lw_path)
        return;
    size_t mp_len = strlen(core->mount_point);
    char parent[CORE_PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", lw_path);
    size_t len = strlen(parent);
    while (len > mp_len && parent[len - 1] == '/')
        parent[--len] = '\0';
    if (len <= mp_len)
        return;

    char *slash = strrchr(parent, '/');
    if (!slash)
        return;
    if ((size_t)(slash - parent) < mp_len) {
        snprintf(parent, sizeof(parent), "%s", core->mount_point);
    } else {
        *slash = '\0';
    }
    ext4_mtime_set_ns(parent, now_sec, now_nsec);
    ext4_ctime_set_ns(parent, now_sec, now_nsec);
}

/* Caller holds core->lock. */
static core_open_ino_t *core_open_ino_lookup(ext4_core_t *core, uint32_t ino,
                                             bool create)
{
    core_open_ino_t *free_slot = NULL;
    for (int i = 0; i < CORE_OPEN_INO_MAX; i++) {
        if (core->open_inos[i].ino == ino)
            return &core->open_inos[i];
        if (!free_slot && core->open_inos[i].ino == 0)
            free_slot = &core->open_inos[i];
    }
    if (!create || !free_slot)
        return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->ino = ino;
    return free_slot;
}

/* Caller holds core->lock. */
static void core_open_ino_add_ref(ext4_core_t *core, uint32_t ino)
{
    core_open_ino_t *e = core_open_ino_lookup(core, ino, true);
    if (e)
        e->open_cnt++;
}

/* Caller holds core->lock. */
static void core_open_ino_release_slot_if_idle(core_open_ino_t *e)
{
    if (!e || e->open_cnt + e->pin_cnt > 0)
        return;
    if (e->pending_unlink && e->hidden_path[0])
        (void)ext4_fremove(e->hidden_path);
    memset(e, 0, sizeof(*e));
}

/* Caller holds core->lock. */
static void core_open_ino_drop_ref(ext4_core_t *core, uint32_t ino)
{
    core_open_ino_t *e = core_open_ino_lookup(core, ino, false);
    if (!e)
        return;
    if (e->open_cnt > 0)
        e->open_cnt--;
    core_open_ino_release_slot_if_idle(e);
}

/* Caller holds core->lock. */
static void core_refresh_file_size(ext4_core_t *core, ext4_file *f,
                                   const char *lw_path)
{
    struct ext4_inode inode;
    struct ext4_sblock *sb = NULL;

    if (!f)
        return;

    ext4_get_sblock(core->mount_point, &sb);
    if (ext4_fraw_inode_fill(f, &inode) == EOK) {
        if (sb)
            f->fsize = ext4_inode_get_size(sb, &inode);
        return;
    }

    if (lw_path) {
        uint32_t ino = 0;
        if (ext4_raw_inode_fill(lw_path, &ino, &inode) == EOK && sb)
            f->fsize = ext4_inode_get_size(sb, &inode);
    }
}

/* Caller must hold g_mp_rwlock (wrlock). */
static int core_register_locked(ext4_core_t *core, char *err, size_t err_len)
{
    snprintf(core->dev_name, sizeof(core->dev_name), "ext4core%u",
             g_core_seq++);
    snprintf(core->mount_point, sizeof(core->mount_point), "/%s/",
             core->dev_name);

    if (ext4_device_register(core->bdev, core->dev_name) != EOK) {
        if (err) snprintf(err, err_len, "device register failed");
        return -EIO;
    }
    if (ext4_mount(core->dev_name, core->mount_point, core->read_only) != EOK) {
        ext4_device_unregister(core->dev_name);
        if (err) snprintf(err, err_len, "mount failed");
        return -EIO;
    }

    struct ext4_sblock *sb = NULL;
    if (ext4_get_sblock(core->mount_point, &sb) == EOK && sb) {
        ext4_probe_info_t pinfo;
        if (ext4_probe_buffer((const uint8_t *)sb, &pinfo) == 0) {
            bool req_ro = false;
            char reason[256];
            if (!ext4_probe_check_support(&pinfo, &req_ro, reason,
                                          sizeof(reason))) {
                ext4_umount(core->mount_point);
                ext4_device_unregister(core->dev_name);
                if (err) snprintf(err, err_len, "%s", reason);
                return -ENOTSUP;
            }
            if (req_ro && !core->read_only) {
                core->read_only = true;
                ext4_umount(core->mount_point);
                if (ext4_mount(core->dev_name, core->mount_point,
                               true) != EOK) {
                    ext4_device_unregister(core->dev_name);
                    if (err) snprintf(err, err_len, "read-only remount failed");
                    return -EIO;
                }
                ext4_get_sblock(core->mount_point, &sb);
            }
            memcpy(core->uuid, pinfo.uuid_raw, sizeof(core->uuid));
            snprintf(core->uuid_str, sizeof(core->uuid_str), "%s",
                     pinfo.uuid_str);
            core->block_size = pinfo.block_size;
            core->has_journal = pinfo.has_journal;
        }
    }

    if (!core->read_only && ext4_is_read_only(core->mount_point))
        core->read_only = true;

    if (!core->read_only) {
        int rr = ext4_recover(core->mount_point);
        if (rr != EOK && rr != ENOTSUP) {
            ext4_umount(core->mount_point);
            ext4_device_unregister(core->dev_name);
            if (err) snprintf(err, err_len, "journal recovery failed");
            return -EIO;
        }
        int jr = ext4_journal_start(core->mount_point);
        if (jr != EOK && jr != ENOTSUP) {
            ext4_umount(core->mount_point);
            ext4_device_unregister(core->dev_name);
            if (err) snprintf(err, err_len, "journal start failed");
            return -EIO;
        }
    }

    if (sb) {
        size_t n = sizeof(sb->volume_name);
        if (n >= sizeof(core->volume_name))
            n = sizeof(core->volume_name) - 1;
        memcpy(core->volume_name, sb->volume_name, n);
        core->volume_name[n] = '\0';
        for (int i = (int)strlen(core->volume_name) - 1; i >= 0; i--) {
            if (core->volume_name[i] == ' ')
                core->volume_name[i] = '\0';
            else
                break;
        }
    }

    core->next = g_cores;
    g_cores = core;
    return 0;
}

static void core_free_storage(ext4_core_t *core)
{
    if (!core)
        return;
    free(core->bounce);
    core->bounce = NULL;
    if (core->external_bdev) {
        free(core->iface);
        free(core->bdev);
    } else if (core->bdev) {
        blockdev_mac_destroy(core->bdev);
        core->bdev = NULL;
    }
    pthread_mutex_destroy(&core->lock);
    pthread_mutex_destroy(&core->flush_mutex);
    pthread_cond_destroy(&core->flush_cond);
    free(core);
}

static ext4_core_t *core_alloc(const ext4_core_opts_t *opts)
{
    ext4_core_t *core = calloc(1, sizeof(*core));
    if (!core)
        return NULL;
    if (opts)
        core->opts = *opts;
    core->read_only = core->opts.read_only;
    if (ext4_install_mode_is_read_only())
        core->read_only = true;
    core->block_size = 4096;
    pthread_mutex_init(&core->lock, NULL);
    pthread_mutex_init(&core->flush_mutex, NULL);
    pthread_cond_init(&core->flush_cond, NULL);
    return core;
}

ext4_core_t *ext4_core_mount_path_opts(const char *path,
                                       const ext4_core_opts_t *opts,
                                       char *err, size_t err_len)
{
    if (!path) {
        if (err) snprintf(err, err_len, "missing path");
        return NULL;
    }

    ext4_core_t *core = core_alloc(opts);
    if (!core)
        return NULL;

    core->bdev = blockdev_mac_create_slice(path, core->read_only,
                                           core->opts.part_offset,
                                           core->opts.part_size);
    if (!core->bdev) {
        if (err) snprintf(err, err_len, "cannot open device");
        core_free_storage(core);
        return NULL;
    }

    pthread_rwlock_wrlock(&g_mp_rwlock);
    if (core_register_locked(core, err, err_len) != 0) {
        pthread_rwlock_unlock(&g_mp_rwlock);
        core_free_storage(core);
        return NULL;
    }
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (core->opts.enable_flush_thread && !core->read_only)
        ext4_core_start_flush_thread(core);
    return core;
}

ext4_core_t *ext4_core_mount_path(const char *path, bool read_only,
                                  char *err, size_t err_len)
{
    ext4_core_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.read_only = read_only;
    return ext4_core_mount_path_opts(path, &opts, err, err_len);
}

static int core_io_bread(struct ext4_blockdev *bdev, void *buf,
                         uint64_t blk_id, uint32_t blk_cnt)
{
    struct ext4_core *core = (struct ext4_core *)bdev->bdif->p_user;
    uint64_t off = blk_id * bdev->bdif->ph_bsize;
    size_t len = (size_t)blk_cnt * bdev->bdif->ph_bsize;

    if (!core || !core->io.read)
        return EIO;
    return core->io.read(core->io.ctx, buf, off, len) == 0 ? EOK : EIO;
}

static int core_io_bwrite(struct ext4_blockdev *bdev, const void *buf,
                          uint64_t blk_id, uint32_t blk_cnt)
{
    struct ext4_core *core = (struct ext4_core *)bdev->bdif->p_user;
    uint64_t off = blk_id * bdev->bdif->ph_bsize;
    size_t len = (size_t)blk_cnt * bdev->bdif->ph_bsize;

    if (!core)
        return EIO;
    if (core->read_only)
        return EROFS;
    if (!core->io.write)
        return EIO;
    return core->io.write(core->io.ctx, buf, off, len) == 0 ? EOK : EIO;
}

static int core_io_open(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

static int core_io_close(struct ext4_blockdev *bdev)
{
    (void)bdev;
    return EOK;
}

ext4_core_t *ext4_core_mount_io_opts(const ext4_core_io_t *io, uint32_t ph_bsize,
                                     uint64_t ph_bcnt,
                                     const ext4_core_opts_t *opts,
                                     char *err, size_t err_len)
{
    if (!io || !io->read || ph_bsize == 0 || ph_bsize > 65536 ||
        ph_bcnt == 0) {
        if (err) snprintf(err, err_len, "invalid block device parameters");
        return NULL;
    }

    ext4_core_t *core = core_alloc(opts);
    if (!core)
        return NULL;

    core->external_bdev = true;
    core->io = *io;

    core->bounce = malloc(ph_bsize < 4096 ? 4096 : ph_bsize);
    core->iface = calloc(1, sizeof(*core->iface));
    core->bdev = calloc(1, sizeof(*core->bdev));
    if (!core->bounce || !core->iface || !core->bdev) {
        core_free_storage(core);
        return NULL;
    }

    /* Expose 512B physical block size when device sector size is larger (e.g.
     * 4Kn) so lwext4 supports 1K/2K/4K filesystems; bounce via io callbacks. */
    uint32_t iface_bsize = ph_bsize;
    uint64_t iface_bcnt = ph_bcnt;
    if (ph_bsize > 512 && (ph_bsize % 512) == 0) {
        iface_bsize = 512;
        iface_bcnt = ph_bcnt * (uint64_t)(ph_bsize / 512);
    }

    core->iface->open = core_io_open;
    core->iface->bread = core_io_bread;
    core->iface->bwrite = core_io_bwrite;
    core->iface->close = core_io_close;
    core->iface->ph_bsize = iface_bsize;
    core->iface->ph_bcnt = iface_bcnt;
    core->iface->ph_bbuf = core->bounce;
    core->iface->p_user = core;

    core->bdev->bdif = core->iface;
    core->bdev->part_offset = 0;
    core->bdev->part_size = iface_bcnt * (uint64_t)iface_bsize;

    pthread_rwlock_wrlock(&g_mp_rwlock);
    if (core_register_locked(core, err, err_len) != 0) {
        pthread_rwlock_unlock(&g_mp_rwlock);
        core_free_storage(core);
        return NULL;
    }
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (core->opts.enable_flush_thread && !core->read_only)
        ext4_core_start_flush_thread(core);
    return core;
}

ext4_core_t *ext4_core_mount_io(const ext4_core_io_t *io, uint32_t ph_bsize,
                                uint64_t ph_bcnt, bool read_only,
                                char *err, size_t err_len)
{
    ext4_core_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.read_only = read_only;
    return ext4_core_mount_io_opts(io, ph_bsize, ph_bcnt, &opts, err, err_len);
}

static void *core_flush_thread_fn(void *arg)
{
    ext4_core_t *core = (ext4_core_t *)arg;

    pthread_mutex_lock(&core->flush_mutex);
    while (!core->flush_stop) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;

        int rc = pthread_cond_timedwait(&core->flush_cond,
                                        &core->flush_mutex, &ts);
        if (rc != 0 && rc != ETIMEDOUT) {
            pthread_mutex_unlock(&core->flush_mutex);
            usleep(100000);
            pthread_mutex_lock(&core->flush_mutex);
        }
        if (core->flush_stop)
            break;
        pthread_mutex_unlock(&core->flush_mutex);

        if (__atomic_exchange_n(&core->dirty, false, __ATOMIC_ACQ_REL))
            (void)ext4_core_sync(core);

        pthread_mutex_lock(&core->flush_mutex);
    }
    pthread_mutex_unlock(&core->flush_mutex);
    return NULL;
}

int ext4_core_start_flush_thread(ext4_core_t *core)
{
    if (!core || core->read_only)
        return 0;
    pthread_mutex_lock(&core->flush_mutex);
    if (core->flush_thread_started) {
        pthread_mutex_unlock(&core->flush_mutex);
        return 0;
    }
    core->flush_stop = false;
    int r = pthread_create(&core->flush_thread, NULL,
                           core_flush_thread_fn, core);
    if (r == 0)
        core->flush_thread_started = true;
    pthread_mutex_unlock(&core->flush_mutex);
    return r;
}

void ext4_core_stop_flush_thread(ext4_core_t *core)
{
    if (!core)
        return;
    pthread_mutex_lock(&core->flush_mutex);
    if (!core->flush_thread_started) {
        pthread_mutex_unlock(&core->flush_mutex);
        return;
    }
    core->flush_stop = true;
    pthread_cond_signal(&core->flush_cond);
    pthread_mutex_unlock(&core->flush_mutex);

    pthread_join(core->flush_thread, NULL);

    pthread_mutex_lock(&core->flush_mutex);
    core->flush_thread_started = false;
    pthread_mutex_unlock(&core->flush_mutex);
}

void ext4_core_unmount(ext4_core_t *core)
{
    if (!core)
        return;

    ext4_core_stop_flush_thread(core);

    pthread_rwlock_wrlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    /* Remove any lingering pinned open-unlinked files before teardown. */
    for (int i = 0; i < CORE_OPEN_INO_MAX; i++) {
        if (core->open_inos[i].ino != 0 &&
            core->open_inos[i].pending_unlink &&
            core->open_inos[i].hidden_path[0]) {
            (void)ext4_fremove(core->open_inos[i].hidden_path);
        }
        memset(&core->open_inos[i], 0, sizeof(core->open_inos[i]));
    }

    (void)ext4_cache_flush(core->mount_point);
    if (!core->read_only)
        (void)ext4_journal_stop(core->mount_point);
    (void)ext4_umount(core->mount_point);
    (void)ext4_device_unregister(core->dev_name);

    ext4_core_t **pp = &g_cores;
    while (*pp) {
        if (*pp == core) {
            *pp = core->next;
            break;
        }
        pp = &(*pp)->next;
    }

    if (!core->external_bdev && core->bdev)
        (void)blockdev_mac_sync(core->bdev);
    else if (core->external_bdev && core->io.sync)
        (void)core->io.sync(core->io.ctx);

    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);

    core_free_storage(core);
}

bool ext4_core_is_read_only(const ext4_core_t *core)
{
    return core ? core->read_only : true;
}

const char *ext4_core_volume_name(const ext4_core_t *core)
{
    return core ? core->volume_name : "";
}

const char *ext4_core_mount_point(const ext4_core_t *core)
{
    return core ? core->mount_point : NULL;
}

const uint8_t *ext4_core_uuid(const ext4_core_t *core)
{
    return core ? core->uuid : NULL;
}

const char *ext4_core_uuid_str(const ext4_core_t *core)
{
    return core ? core->uuid_str : "";
}

uint32_t ext4_core_block_size(const ext4_core_t *core)
{
    return core ? core->block_size : 4096;
}

bool ext4_core_has_journal(const ext4_core_t *core)
{
    return core ? core->has_journal : false;
}

void ext4_core_set_opts(ext4_core_t *core, bool write_id_override,
                        uint32_t uid_override, uint32_t gid_override,
                        bool block_apple_junk, bool normalize_nfc)
{
    if (!core)
        return;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    core->opts.write_id_override = write_id_override;
    core->opts.uid_override = uid_override;
    core->opts.gid_override = gid_override;
    core->opts.block_apple_junk = block_apple_junk;
    core->opts.normalize_nfc = normalize_nfc;
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
}

int ext4_core_sync(ext4_core_t *core)
{
    int r;

    if (!core)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_cache_flush(core->mount_point);
    if (r == EOK) {
        if (!core->external_bdev && core->bdev)
            r = blockdev_mac_sync(core->bdev);
        else if (core->external_bdev && core->io.sync)
            r = core->io.sync(core->io.ctx) == 0 ? EOK : EIO;
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

static void core_fill_stat(ext4_core_t *core, uint32_t ino,
                           struct ext4_inode *inode,
                           ext4_core_stat_t *out)
{
    struct ext4_sblock *sb = NULL;
    uint16_t isz = 128;

    ext4_get_sblock(core->mount_point, &sb);
    if (sb)
        isz = ext4_get16(sb, inode_size);
    if (isz == 0)
        isz = 128;

    memset(out, 0, sizeof(*out));
    out->ino = ino;
    out->mode = ext4_inode_get_mode(sb, inode);
    out->uid = ext4_inode_get_uid(inode);
    out->gid = ext4_inode_get_gid(inode);
    out->nlink = ext4_inode_get_links_cnt(inode);
    if (S_ISCHR(out->mode) || S_ISBLK(out->mode))
        out->rdev = ext4_inode_get_dev(inode);
    out->size = ext4_inode_get_size(sb, inode);
    out->blocks = ext4_inode_get_blocks_count(sb, inode);
    out->atime_sec = ext4_inode_get_access_time_ns(inode, isz,
                                                   &out->atime_nsec);
    out->mtime_sec = ext4_inode_get_modif_time_ns(inode, isz,
                                                  &out->mtime_nsec);
    out->ctime_sec = ext4_inode_get_change_inode_time_ns(inode, isz,
                                                         &out->ctime_nsec);

    core_open_ino_t *e = core_open_ino_lookup(core, ino, false);
    if (e && e->pending_unlink && (e->open_cnt + e->pin_cnt) > 0)
        out->nlink = 0;
}

int ext4_core_stat(ext4_core_t *core, const char *path,
                   ext4_core_stat_t *out)
{
    char p[CORE_PATH_MAX];
    uint32_t ino = 0;
    struct ext4_inode inode;
    int r;

    if (!core || !path || !out)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        r = ext4_raw_inode_fill(p, &ino, &inode);
        if (r == EOK)
            core_fill_stat(core, ino, &inode, out);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_stat_ino(ext4_core_t *core, uint32_t ino,
                       ext4_core_stat_t *out)
{
    struct ext4_inode inode;
    int r;

    if (!core || ino == 0 || !out)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_raw_inode_fill_ino(core->mount_point, ino, &inode);
    if (r == EOK)
        core_fill_stat(core, ino, &inode, out);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_fstat(ext4_core_file_t *f, ext4_core_stat_t *out)
{
    struct ext4_inode inode;
    int r;

    if (!f || !f->core || !out)
        return EINVAL;

    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_fraw_inode_fill(&f->f, &inode);
    if (r == EOK)
        core_fill_stat(core, f->f.inode, &inode, out);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_access(ext4_core_t *core, const char *path, int mask,
                     uid_t actor_uid, gid_t actor_gid,
                     bool use_id_override, uid_t uid_override,
                     gid_t gid_override)
{
    char p[CORE_PATH_MAX];
    uint32_t ino = 0;
    struct ext4_inode inode;
    struct ext4_sblock *sb = NULL;
    int r;

    if (!core || !path)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        r = ext4_raw_inode_fill(p, &ino, &inode);
        if (r == EOK)
            ext4_get_sblock(core->mount_point, &sb);
    }
    if (r != EOK) {
        pthread_mutex_unlock(&core->lock);
        pthread_rwlock_unlock(&g_mp_rwlock);
        return r;
    }

    mode_t mode = (mode_t)ext4_inode_get_mode(sb, &inode);
    uid_t iuid = (uid_t)ext4_inode_get_uid(&inode);
    gid_t igid = (gid_t)ext4_inode_get_gid(&inode);
    bool ro = core->read_only;
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (mask == F_OK)
        return 0;
    if ((mask & W_OK) && ro)
        return EROFS;

    if (use_id_override) {
        iuid = uid_override;
        igid = gid_override;
        if (actor_uid != 0) {
            actor_uid = uid_override;
            actor_gid = gid_override;
        }
    }

    if (actor_uid == 0) {
        if ((mask & X_OK) && !S_ISDIR(mode) && !(mode & 0111))
            return EACCES;
        return 0;
    }

    int shift = (iuid == actor_uid) ? 6 : ((igid == actor_gid) ? 3 : 0);
    if ((mask & R_OK) && !((mode >> shift) & 04))
        return EACCES;
    if ((mask & W_OK) && !((mode >> shift) & 02))
        return EACCES;
    if ((mask & X_OK) && !((mode >> shift) & 01))
        return EACCES;
    return 0;
}

static int core_readdir_dir_locked(ext4_core_t *core, ext4_dir *dir,
                                   ext4_core_dir_cb cb, void *ctx)
{
    const ext4_direntry *de;
    int rc = 0;

    while ((de = ext4_dir_entry_next(dir)) != NULL) {
        char name[256];
        size_t n;
        ext4_core_stat_t st;

        if (de->name_length == 0)
            continue;
        n = de->name_length < 255 ? de->name_length : 255;
        memcpy(name, de->name, n);
        name[n] = '\0';
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (strncmp(name, ".ext4mac_open_", 14) == 0)
            continue;

        struct ext4_inode inode;
        if (de->inode != 0 &&
            ext4_raw_inode_fill_ino(core->mount_point, de->inode,
                                    &inode) == EOK) {
            core_fill_stat(core, de->inode, &inode, &st);
        } else {
            memset(&st, 0, sizeof(st));
        }

        if (cb(ctx, name, &st) != 0) {
            rc = 1; /* caller requested stop */
            break;
        }
    }
    return rc;
}

int ext4_core_readdir(ext4_core_t *core, const char *path,
                      ext4_core_dir_cb cb, void *ctx)
{
    char p[CORE_PATH_MAX];
    ext4_dir dir;
    int r;

    if (!core || !path || !cb)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        r = ext4_dir_open(&dir, p);
        if (r == EOK) {
            r = core_readdir_dir_locked(core, &dir, cb, ctx);
            ext4_dir_close(&dir);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_readdir_ino(ext4_core_t *core, uint32_t ino,
                          ext4_core_dir_cb cb, void *ctx)
{
    ext4_dir dir;
    int r;

    if (!core || ino == 0 || !cb)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_dir_open_ino(&dir, core->mount_point, ino);
    if (r == EOK) {
        r = core_readdir_dir_locked(core, &dir, cb, ctx);
        ext4_dir_close(&dir);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_opendir(ext4_core_t *core, const char *path,
                      ext4_core_dir_t **out)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path || !out)
        return EINVAL;

    ext4_core_dir_t *d = calloc(1, sizeof(*d));
    if (!d)
        return ENOMEM;
    d->core = core;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        r = ext4_dir_open(&d->dir, p);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (r != EOK) {
        free(d);
        return r;
    }
    *out = d;
    return 0;
}

int ext4_core_opendir_ino(ext4_core_t *core, uint32_t ino,
                          ext4_core_dir_t **out)
{
    int r;

    if (!core || ino == 0 || !out)
        return EINVAL;

    ext4_core_dir_t *d = calloc(1, sizeof(*d));
    if (!d)
        return ENOMEM;
    d->core = core;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_dir_open_ino(&d->dir, core->mount_point, ino);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (r != EOK) {
        free(d);
        return r;
    }
    *out = d;
    return 0;
}

int ext4_core_readdir_next(ext4_core_dir_t *d, char *name_out, size_t max)
{
    if (!d || !d->core || !name_out || max == 0)
        return -EINVAL;

    ext4_core_t *core = d->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    const ext4_direntry *de;
    int found = 0;
    while ((de = ext4_dir_entry_next(&d->dir)) != NULL) {
        if (de->name_length == 0)
            continue;
        char name[256];
        size_t len = de->name_length < 255 ? de->name_length : 255;
        memcpy(name, de->name, len);
        name[len] = '\0';
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (strncmp(name, ".ext4mac_open_", 14) == 0)
            continue;
        snprintf(name_out, max, "%s", name);
        found = 1;
        break;
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return found;
}

void ext4_core_dir_rewind(ext4_core_dir_t *d)
{
    if (!d || !d->core)
        return;
    ext4_core_t *core = d->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    ext4_dir_entry_rewind(&d->dir);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
}

int ext4_core_closedir(ext4_core_dir_t *d)
{
    if (!d)
        return EINVAL;
    ext4_core_t *core = d->core;
    int r = 0;
    if (core) {
        pthread_rwlock_rdlock(&g_mp_rwlock);
        pthread_mutex_lock(&core->lock);
        r = ext4_dir_close(&d->dir);
        pthread_mutex_unlock(&core->lock);
        pthread_rwlock_unlock(&g_mp_rwlock);
    }
    free(d);
    return r;
}

int ext4_core_statfs(ext4_core_t *core, ext4_core_statfs_t *out)
{
    struct ext4_mount_stats stats;
    struct ext4_sblock *sb = NULL;
    uint64_t reserved = 0;
    int r;

    if (!core || !out)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_mount_point_stats(core->mount_point, &stats);
    if (r == EOK)
        ext4_get_sblock(core->mount_point, &sb);
    if (r == EOK && sb) {
        reserved = ext4_get32(sb, reserved_blocks_count_lo);
        if (ext4_sb_feature_incom(sb, EXT4_FINCOM_64BIT))
            reserved |= (uint64_t)ext4_get32(sb,
                                             reserved_blocks_count_hi) << 32;
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    if (r != EOK)
        return r;

    memset(out, 0, sizeof(*out));
    out->total_blocks = stats.blocks_count;
    out->free_blocks = stats.free_blocks_count;
    out->available_blocks = (stats.free_blocks_count > reserved)
                            ? stats.free_blocks_count - reserved : 0;
    out->total_inodes = stats.inodes_count;
    out->free_inodes = stats.free_inodes_count;
    out->block_size = stats.block_size;
    snprintf(out->volume_name, sizeof(out->volume_name), "%s",
             core->volume_name);
    return 0;
}

static int core_posix_to_lw(int posix_flags)
{
    int acc = posix_flags & O_ACCMODE;
    int flags = O_RDONLY;
    if (acc == O_RDWR || acc == O_WRONLY) {
        flags = O_RDWR;
        if (posix_flags & O_TRUNC)
            flags |= O_TRUNC;
        if (posix_flags & O_APPEND)
            flags |= O_APPEND;
    }
    if (posix_flags & O_CREAT)
        flags |= O_CREAT;
    return flags;
}

int ext4_core_open(ext4_core_t *core, const char *path, int posix_flags,
                   ext4_core_file_t **out)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path || !out)
        return EINVAL;
    if (core->read_only &&
        ((posix_flags & O_ACCMODE) != O_RDONLY || (posix_flags & O_TRUNC)))
        return EROFS;

    ext4_core_file_t *f = calloc(1, sizeof(*f));
    if (!f)
        return ENOMEM;
    f->core = core;
    snprintf(f->path, sizeof(f->path), "%s", path);

    int lw_flags = core_posix_to_lw(posix_flags);

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        uint32_t ino = 0;
        struct ext4_inode inode;
        r = ext4_raw_inode_fill(p, &ino, &inode);
        if (r == EOK)
            r = ext4_fopen2(&f->f, p, lw_flags);
        if (r == EOK) {
            core_open_ino_add_ref(core, f->f.inode);
            if (lw_flags & O_TRUNC) {
                int64_t now_sec;
                uint32_t now_nsec;
                core_now_timespec(&now_sec, &now_nsec);
                if (ext4_ftimes_set(&f->f, false, 0, 0,
                                    true, now_sec, now_nsec,
                                    true, now_sec, now_nsec) != EOK) {
                    ext4_mtime_set_ns(p, now_sec, now_nsec);
                    ext4_ctime_set_ns(p, now_sec, now_nsec);
                }
                core_mark_dirty(core);
            }
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (r != EOK) {
        free(f);
        return r;
    }
    *out = f;
    return 0;
}

int ext4_core_open_ino(ext4_core_t *core, uint32_t ino, int posix_flags,
                       ext4_core_file_t **out)
{
    int r;

    if (!core || ino == 0 || !out)
        return EINVAL;
    if (core->read_only &&
        ((posix_flags & O_ACCMODE) != O_RDONLY || (posix_flags & O_TRUNC)))
        return EROFS;

    ext4_core_file_t *f = calloc(1, sizeof(*f));
    if (!f)
        return ENOMEM;
    f->core = core;

    int lw_flags = core_posix_to_lw(posix_flags);

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_fopen_ino(&f->f, core->mount_point, ino, lw_flags);
    if (r == EOK) {
        core_open_ino_add_ref(core, f->f.inode);
        if (lw_flags & O_TRUNC) {
            int64_t now_sec;
            uint32_t now_nsec;
            core_now_timespec(&now_sec, &now_nsec);
            (void)ext4_ftimes_set(&f->f, false, 0, 0,
                                  true, now_sec, now_nsec,
                                  true, now_sec, now_nsec);
            core_mark_dirty(core);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);

    if (r != EOK) {
        free(f);
        return r;
    }
    *out = f;
    return 0;
}

int ext4_core_read(ext4_core_file_t *f, void *buf, size_t len, uint64_t off,
                   size_t *got)
{
    int r;

    if (!f || !f->core)
        return EINVAL;
    if (got)
        *got = 0;
    if (len == 0)
        return 0;

    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    core_refresh_file_size(core, &f->f, NULL);
    if (off >= f->f.fsize) {
        pthread_mutex_unlock(&core->lock);
        pthread_rwlock_unlock(&g_mp_rwlock);
        return 0; /* at/after EOF: no bytes, no error */
    }
    r = ext4_fseek(&f->f, (int64_t)off, SEEK_SET);
    if (r == EOK) {
        size_t rcnt = 0;
        r = ext4_fread(&f->f, buf, len, &rcnt);
        if (got)
            *got = rcnt;
        if (r == EOK && rcnt > 0 && !core->read_only) {
            int64_t now_sec;
            uint32_t now_nsec;
            core_now_timespec(&now_sec, &now_nsec);
            (void)ext4_ftimes_set(&f->f, true, now_sec, now_nsec,
                                  false, 0, 0, false, 0, 0);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

static int core_write_zero_span_locked(ext4_file *f, uint64_t off, size_t len)
{
    static const char wzeros[4096] = {0};
    int r = ext4_fseek(f, (int64_t)off, SEEK_SET);
    while (r == EOK && len > 0) {
        size_t chunk = len < sizeof(wzeros) ? len : sizeof(wzeros);
        size_t zcnt = 0;
        r = ext4_fwrite(f, wzeros, chunk, &zcnt);
        if (r == EOK && zcnt == 0)
            r = EIO;
        len -= chunk;
    }
    return r;
}

int ext4_core_write(ext4_core_file_t *f, const void *buf, size_t len,
                    uint64_t off, size_t *put)
{
    int r;

    if (!f || !f->core)
        return EINVAL;
    if (put)
        *put = 0;
    if (f->core->read_only)
        return EROFS;
    if (len == 0)
        return 0;

    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    core_refresh_file_size(core, &f->f, NULL);
    if (f->f.flags & O_APPEND)
        off = f->f.fsize;

    uint64_t old_fsize = f->f.fsize;
    if (off > f->f.fsize) {
        /* Sparse extension: leave a hole instead of writing zero blocks. */
        r = ext4_fextend_sparse(&f->f, off);
        if (r != EOK) {
            pthread_mutex_unlock(&core->lock);
            pthread_rwlock_unlock(&g_mp_rwlock);
            return r;
        }
    }

    struct ext4_sblock *sb = NULL;
    ext4_get_sblock(core->mount_point, &sb);
    uint32_t wbs = sb ? ext4_sb_get_block_size(sb) : core->block_size;
    if (wbs == 0)
        wbs = 4096;

    uint64_t wend_pre = off + len;
    bool tail_was_hole = false;
    if ((wend_pre % wbs) != 0) {
        bool tm = true;
        if (ext4_fbmap(&f->f, wend_pre, &tm) == EOK)
            tail_was_hole = !tm;
    }

    if ((off % wbs) != 0) {
        bool mapped = true;
        uint64_t block_start = (off / wbs) * wbs;
        if (ext4_fbmap(&f->f, off, &mapped) == EOK && !mapped &&
            off > block_start) {
            r = core_write_zero_span_locked(&f->f, block_start,
                                            (size_t)(off - block_start));
            if (r != EOK) {
                pthread_mutex_unlock(&core->lock);
                pthread_rwlock_unlock(&g_mp_rwlock);
                return r;
            }
        }
    }

    r = ext4_fseek(&f->f, (int64_t)off, SEEK_SET);
    if (r == EOK) {
        size_t wcnt = 0;
        r = ext4_fwrite(&f->f, buf, len, &wcnt);
        if (put)
            *put = wcnt;
        if (r == EOK) {
            uint64_t wend = off + len;
            if ((wend % wbs) != 0 && tail_was_hole) {
                uint64_t tail_blk = (wend / wbs) * wbs;
                uint64_t new_size = old_fsize > wend ? old_fsize : wend;
                uint64_t tail_end = tail_blk + wbs;
                if (tail_end > new_size)
                    tail_end = new_size;
                if (tail_end > wend) {
                    int sr = core_write_zero_span_locked(&f->f, wend,
                                                         (size_t)(tail_end - wend));
                    if (sr != EOK)
                        r = sr;
                }
            }
        }
        if (r == EOK) {
            int64_t now_sec;
            uint32_t now_nsec;
            core_now_timespec(&now_sec, &now_nsec);
            (void)ext4_ftimes_set(&f->f, false, 0, 0,
                                  true, now_sec, now_nsec,
                                  true, now_sec, now_nsec);
            core_mark_dirty(core);
        }
    }

    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

static int core_truncate_file_locked(ext4_core_t *core, ext4_file *f,
                                     uint64_t size)
{
    core_refresh_file_size(core, f, NULL);
    int r;
    if (size > f->fsize)
        r = ext4_fextend_sparse(f, size);
    else
        r = ext4_ftruncate(f, size);

    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_ftimes_set(f, false, 0, 0,
                              true, now_sec, now_nsec,
                              true, now_sec, now_nsec);
        core_mark_dirty(core);
    }
    return r;
}

int ext4_core_ftruncate(ext4_core_file_t *f, uint64_t size)
{
    if (!f || !f->core)
        return EINVAL;
    if (f->core->read_only)
        return EROFS;

    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    int r = core_truncate_file_locked(core, &f->f, size);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_fallocate(ext4_core_file_t *f, uint64_t off, uint64_t len)
{
    if (!f || !f->core || len == 0)
        return EINVAL;
    if (f->core->read_only)
        return EROFS;
    if ((f->f.flags & O_ACCMODE) == O_RDONLY)
        return EBADF;
    if (off > (uint64_t)INT64_MAX - len)
        return EFBIG;

    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    core_refresh_file_size(core, &f->f, NULL);
    uint64_t want = off + len;
    int r = EOK;

    if (want > f->f.fsize) {
        static const char zeros[65536] = {0};
        uint64_t pos = f->f.fsize;
        r = ext4_fseek(&f->f, (int64_t)f->f.fsize, SEEK_SET);
        while (r == EOK && pos < want) {
            size_t chunk = (want - pos) > sizeof(zeros)
                               ? sizeof(zeros) : (size_t)(want - pos);
            size_t wcnt = 0;
            r = ext4_fwrite(&f->f, zeros, chunk, &wcnt);
            if (r == EOK && wcnt == 0)
                r = EIO;
            pos += wcnt;
        }
    }

    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_ftimes_set(&f->f, false, 0, 0,
                              true, now_sec, now_nsec,
                              true, now_sec, now_nsec);
        core_mark_dirty(core);
    }

    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_file_flush(ext4_core_file_t *f)
{
    if (!f || !f->core)
        return EINVAL;
    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    int r = ext4_cache_flush(core->mount_point);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_file_sync(ext4_core_file_t *f)
{
    return f ? ext4_core_sync(f->core) : EINVAL;
}

int ext4_core_close(ext4_core_file_t *f)
{
    if (!f || !f->core)
        return EINVAL;

    ext4_core_t *core = f->core;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    uint32_t ino = f->f.inode;
    int r = ext4_fclose(&f->f);
    core_open_ino_drop_ref(core, ino);
    (void)ext4_cache_flush(core->mount_point);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    free(f);
    return r;
}

uint32_t ext4_core_file_inode(const ext4_core_file_t *f)
{
    return f ? f->f.inode : 0;
}

uint32_t ext4_core_file_flags(const ext4_core_file_t *f)
{
    return f ? f->f.flags : 0;
}

int ext4_core_pin_ino(ext4_core_t *core, uint32_t ino)
{
    if (!core || ino == 0)
        return EINVAL;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    core_open_ino_t *e = core_open_ino_lookup(core, ino, true);
    int r = e ? 0 : ENOMEM;
    if (e)
        e->pin_cnt++;
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_unpin_ino(ext4_core_t *core, uint32_t ino)
{
    if (!core || ino == 0)
        return EINVAL;
    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    core_open_ino_t *e = core_open_ino_lookup(core, ino, false);
    if (e) {
        if (e->pin_cnt > 0)
            e->pin_cnt--;
        core_open_ino_release_slot_if_idle(e);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return 0;
}

int ext4_core_create_ex(ext4_core_t *core, const char *path, uint32_t mode,
                        int posix_flags, ext4_core_file_t **out)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    r = core_reject_apple_junk(core, path);
    if (r != 0)
        goto Out;

    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));

    struct ext4_sblock *sb = NULL;
    ext4_get_sblock(core->mount_point, &sb);

    uint32_t eino = 0;
    struct ext4_inode einode;
    int exist_r = ext4_raw_inode_fill(p, &eino, &einode);
    if (exist_r == EOK) {
        if (posix_flags & O_EXCL) {
            r = EEXIST;
            goto Out;
        }
        if (sb && ext4_inode_is_type(sb, &einode, EXT4_INODE_MODE_DIRECTORY)) {
            r = EISDIR;
            goto Out;
        }

        ext4_core_file_t *f = calloc(1, sizeof(*f));
        if (!f) {
            r = ENOMEM;
            goto Out;
        }
        f->core = core;
        snprintf(f->path, sizeof(f->path), "%s", path);

        int lw_flags = O_RDWR;
        if (posix_flags & O_TRUNC)
            lw_flags |= O_TRUNC;
        if (posix_flags & O_APPEND)
            lw_flags |= O_APPEND;

        r = ext4_fopen2(&f->f, p, lw_flags);
        if (r == EOK) {
            if (lw_flags & O_TRUNC) {
                int64_t now_sec;
                uint32_t now_nsec;
                core_now_timespec(&now_sec, &now_nsec);
                (void)ext4_ftimes_set(&f->f, false, 0, 0,
                                      true, now_sec, now_nsec,
                                      true, now_sec, now_nsec);
                core_mark_dirty(core);
            }
            if (out) {
                core_open_ino_add_ref(core, f->f.inode);
                *out = f;
            } else {
                (void)ext4_fclose(&f->f);
                free(f);
            }
        } else {
            free(f);
        }
        goto Out;
    }

    ext4_core_file_t *f = calloc(1, sizeof(*f));
    if (!f) {
        r = ENOMEM;
        goto Out;
    }
    f->core = core;
    snprintf(f->path, sizeof(f->path), "%s", path);

    int lw_flags = O_RDWR | O_CREAT;
    if (posix_flags & O_APPEND)
        lw_flags |= O_APPEND;

    r = ext4_fopen2(&f->f, p, lw_flags);
    if (r == EOK) {
        if (mode)
            (void)ext4_mode_set(p, mode);
        if (core->opts.write_id_override)
            (void)ext4_owner_set(p, core->opts.uid_override,
                                 core->opts.gid_override);

        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_ftimes_set(&f->f, true, now_sec, now_nsec,
                              true, now_sec, now_nsec,
                              true, now_sec, now_nsec);
        core_touch_parent_dir(core, p, now_sec, now_nsec);
        core_mark_dirty(core);

        if (out) {
            core_open_ino_add_ref(core, f->f.inode);
            *out = f;
        } else {
            (void)ext4_fclose(&f->f);
            free(f);
        }
    } else {
        free(f);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_create(ext4_core_t *core, const char *path, uint32_t mode,
                     bool directory, bool exclusive, ext4_core_file_t **out)
{
    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    if (!directory) {
        int pflags = O_RDWR | O_CREAT | (exclusive ? O_EXCL : 0);
        return ext4_core_create_ex(core, path, mode, pflags, out);
    }

    char p[CORE_PATH_MAX];
    int r;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    r = core_reject_apple_junk(core, path);
    if (r != 0)
        goto Out;

    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
    {
        uint32_t ino = 0;
        struct ext4_inode inode;
        if (ext4_raw_inode_fill(p, &ino, &inode) == EOK) {
            r = EEXIST;
            goto Out;
        }
    }

    r = ext4_dir_mk(p);
    if (r == EOK) {
        if (mode)
            (void)ext4_mode_set(p, mode);
        if (core->opts.write_id_override)
            (void)ext4_owner_set(p, core->opts.uid_override,
                                 core->opts.gid_override);
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_atime_set_ns(p, now_sec, now_nsec);
        (void)ext4_mtime_set_ns(p, now_sec, now_nsec);
        (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
        core_touch_parent_dir(core, p, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_mknod(ext4_core_t *core, const char *path, uint32_t mode,
                    uint32_t rdev)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    int filetype = EXT4_DE_REG_FILE;
    if (S_ISCHR(mode)) filetype = EXT4_DE_CHRDEV;
    else if (S_ISBLK(mode)) filetype = EXT4_DE_BLKDEV;
    else if (S_ISFIFO(mode)) filetype = EXT4_DE_FIFO;
    else if (S_ISSOCK(mode)) filetype = EXT4_DE_SOCK;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    r = core_reject_apple_junk(core, path);
    if (r != 0)
        goto Out;

    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
    {
        uint32_t ino = 0;
        struct ext4_inode inode;
        if (ext4_raw_inode_fill(p, &ino, &inode) == EOK) {
            r = EEXIST;
            goto Out;
        }
    }

    if (filetype == EXT4_DE_REG_FILE) {
        ext4_file f;
        r = ext4_fopen2(&f, p, O_WRONLY | O_CREAT);
        if (r == EOK)
            (void)ext4_fclose(&f);
    } else {
        r = ext4_mknod(p, filetype, rdev);
    }

    if (r == EOK) {
        (void)ext4_mode_set(p, mode);
        if (core->opts.write_id_override)
            (void)ext4_owner_set(p, core->opts.uid_override,
                                 core->opts.gid_override);
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_atime_set_ns(p, now_sec, now_nsec);
        (void)ext4_mtime_set_ns(p, now_sec, now_nsec);
        (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
        core_touch_parent_dir(core, p, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_unlink(ext4_core_t *core, const char *path, bool directory)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;
    if (core_is_root_path(path))
        return directory ? EBUSY : EISDIR;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));

    struct ext4_sblock *sb = NULL;
    ext4_get_sblock(core->mount_point, &sb);

    uint32_t ino = 0;
    struct ext4_inode inode;
    r = ext4_raw_inode_fill(p, &ino, &inode);
    if (r != EOK)
        goto Out;

    bool is_dir = sb && ext4_inode_is_type(sb, &inode,
                                           EXT4_INODE_MODE_DIRECTORY);

    if (directory) {
        if (!is_dir) {
            r = ENOTDIR;
            goto Out;
        }
        ext4_dir d;
        r = ext4_dir_open(&d, p);
        if (r != EOK)
            goto Out;

        const ext4_direntry *de;
        bool has_entries = false;
        while ((de = ext4_dir_entry_next(&d)) != NULL) {
            if (de->name_length == 0)
                continue;
            if (de->name_length == 1 && de->name[0] == '.')
                continue;
            if (de->name_length == 2 && de->name[0] == '.' &&
                de->name[1] == '.')
                continue;
            has_entries = true;
            break;
        }
        ext4_dir_close(&d);
        if (has_entries) {
            r = ENOTEMPTY;
            goto Out;
        }
        r = ext4_dir_rm(p);
    } else {
        if (is_dir) {
            r = EISDIR;
            goto Out;
        }

        core_open_ino_t *e = core_open_ino_lookup(core, ino, false);
        if (e && (e->open_cnt + e->pin_cnt) > 0 &&
            ext4_inode_get_links_cnt(&inode) <= 1) {
            char hidden[CORE_PATH_MAX];
            snprintf(hidden, sizeof(hidden), "%s.ext4mac_open_%u",
                     core->mount_point, ino);
            snprintf(e->hidden_path, sizeof(e->hidden_path), "%s", hidden);

            r = ext4_frename(p, e->hidden_path);
            if (r == EOK) {
                e->pending_unlink = true;
                int64_t now_sec;
                uint32_t now_nsec;
                core_now_timespec(&now_sec, &now_nsec);
                (void)ext4_times_set_ino(core->mount_point, ino,
                                         false, 0, 0, false, 0, 0,
                                         true, now_sec, now_nsec);
                core_touch_parent_dir(core, p, now_sec, now_nsec);
                core_mark_dirty(core);
            }
            goto Out;
        }

        r = ext4_fremove(p);
        if (r == EOK && ext4_inode_get_links_cnt(&inode) > 1) {
            int64_t now_sec;
            uint32_t now_nsec;
            core_now_timespec(&now_sec, &now_nsec);
            (void)ext4_times_set_ino(core->mount_point, ino,
                                     false, 0, 0, false, 0, 0,
                                     true, now_sec, now_nsec);
        }
    }

    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        core_touch_parent_dir(core, p, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_rename(ext4_core_t *core, const char *from, const char *to)
{
    char pf[CORE_PATH_MAX], pt[CORE_PATH_MAX];
    int r;

    if (!core || !from || !to)
        return EINVAL;
    if (core->read_only)
        return EROFS;
    if (strcmp(from, to) == 0)
        return 0;
    if (core_is_root_path(from))
        return EBUSY;
    if (core_is_root_path(to))
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    r = core_reject_apple_junk(core, to);
    if (r != 0)
        goto Out;

    r = core_to_lw_path(core, from, pf, sizeof(pf));
    if (r != 0)
        goto Out;
    r = core_to_lw_path(core, to, pt, sizeof(pt));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, from, pf, sizeof(pf));
    core_resolve_nfc_or_nfd(core, to, pt, sizeof(pt));

    struct ext4_sblock *sb = NULL;
    ext4_get_sblock(core->mount_point, &sb);

    uint32_t from_ino = 0;
    struct ext4_inode from_inode;
    r = ext4_raw_inode_fill(pf, &from_ino, &from_inode);
    if (r != EOK)
        goto Out;

    bool from_is_dir = sb && ext4_inode_is_type(sb, &from_inode,
                                                EXT4_INODE_MODE_DIRECTORY);
    if (from_is_dir) {
        size_t mp_len = strlen(core->mount_point);
        size_t from_len = strlen(pf);
        while (from_len > mp_len && pf[from_len - 1] == '/')
            pf[--from_len] = '\0';
        if (from_len == mp_len && strcmp(pf, core->mount_point) == 0) {
            r = EINVAL;
            goto Out;
        }
        if (strncmp(pt, pf, from_len) == 0 && pt[from_len] == '/') {
            r = EINVAL;
            goto Out;
        }
    }

    uint32_t to_ino = 0;
    struct ext4_inode to_inode;
    bool to_pinned = false;
    char pinned_path[CORE_PATH_MAX];
    if (!from_is_dir &&
        ext4_raw_inode_fill(pt, &to_ino, &to_inode) == EOK &&
        to_ino != from_ino &&
        !(sb && ext4_inode_is_type(sb, &to_inode, EXT4_INODE_MODE_DIRECTORY)) &&
        ext4_inode_get_links_cnt(&to_inode) <= 1) {
        core_open_ino_t *te = core_open_ino_lookup(core, to_ino, false);
        if (te && (te->open_cnt + te->pin_cnt) > 0) {
            int n = snprintf(pinned_path, sizeof(pinned_path),
                             "%s.ext4mac_open_%u", core->mount_point, to_ino);
            if (n < 0 || (size_t)n >= sizeof(pinned_path)) {
                r = ENAMETOOLONG;
                goto Out;
            }
            r = ext4_flink(pt, pinned_path);
            if (r != EOK)
                goto Out;
            to_pinned = true;
        }
    }

    r = ext4_frename_replace(pf, pt);
    if (r != EOK) {
        if (to_pinned)
            (void)ext4_fremove(pinned_path);
        goto Out;
    }

    if (to_pinned) {
        core_open_ino_t *te = core_open_ino_lookup(core, to_ino, true);
        if (te) {
            te->pending_unlink = true;
            snprintf(te->hidden_path, sizeof(te->hidden_path), "%s",
                     pinned_path);
        }
    }

    int64_t now_sec;
    uint32_t now_nsec;
    core_now_timespec(&now_sec, &now_nsec);
    (void)ext4_ctime_set_ns(pt, now_sec, now_nsec);
    core_touch_parent_dir(core, pf, now_sec, now_nsec);
    core_touch_parent_dir(core, pt, now_sec, now_nsec);
    core_mark_dirty(core);

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_truncate(ext4_core_t *core, const char *path, uint64_t size)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        ext4_file f;
        r = ext4_fopen2(&f, p, O_RDWR);
        if (r == EOK) {
            r = core_truncate_file_locked(core, &f, size);
            (void)ext4_fclose(&f);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_truncate_ino(ext4_core_t *core, uint32_t ino, uint64_t size)
{
    int r;

    if (!core || ino == 0)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    ext4_file f;
    r = ext4_fopen_ino(&f, core->mount_point, ino, O_RDWR);
    if (r == EOK) {
        r = core_truncate_file_locked(core, &f, size);
        (void)ext4_fclose(&f);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_link(ext4_core_t *core, const char *path, const char *new_path)
{
    char p[CORE_PATH_MAX], np[CORE_PATH_MAX];
    int r;

    if (!core || !path || !new_path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_reject_apple_junk(core, new_path);
    if (r != 0)
        goto Out;
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;
    r = core_to_lw_path(core, new_path, np, sizeof(np));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
    r = ext4_flink(p, np);
    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
        core_touch_parent_dir(core, np, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_symlink(ext4_core_t *core, const char *target, const char *path)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !target || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_reject_apple_junk(core, path);
    if (r != 0)
        goto Out;
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
    {
        uint32_t ino = 0;
        struct ext4_inode inode;
        if (ext4_raw_inode_fill(p, &ino, &inode) == EOK) {
            r = EEXIST;
            goto Out;
        }
    }

    r = ext4_fsymlink(target, p);
    if (r == EOK) {
        if (core->opts.write_id_override)
            (void)ext4_owner_set(p, core->opts.uid_override,
                                 core->opts.gid_override);
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_atime_set_ns(p, now_sec, now_nsec);
        (void)ext4_mtime_set_ns(p, now_sec, now_nsec);
        (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
        core_touch_parent_dir(core, p, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_readlink(ext4_core_t *core, const char *path, char *buf,
                       size_t len, size_t *out)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path || !buf || len == 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        size_t rcnt = 0;
        r = ext4_readlink(p, buf, len, &rcnt);
        if (r == EOK && out)
            *out = rcnt;
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_readlink_ino(ext4_core_t *core, uint32_t ino, char *buf,
                           size_t len, size_t *out)
{
    int r;

    if (!core || ino == 0 || !buf || len == 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    struct ext4_sblock *sb = NULL;
    ext4_get_sblock(core->mount_point, &sb);
    struct ext4_inode inode;
    r = ext4_raw_inode_fill_ino(core->mount_point, ino, &inode);
    if (r == EOK && sb &&
        !ext4_inode_is_type(sb, &inode, EXT4_INODE_MODE_SOFTLINK)) {
        r = EINVAL;
    }
    if (r == EOK) {
        ext4_file f;
        r = ext4_fopen_ino(&f, core->mount_point, ino, O_RDONLY);
        if (r == EOK) {
            size_t rcnt = 0;
            r = ext4_fread(&f, buf, len, &rcnt);
            if (r == EOK && out)
                *out = rcnt;
            (void)ext4_fclose(&f);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_chmod(ext4_core_t *core, const char *path, uint32_t mode)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        r = ext4_mode_set(p, mode);
        if (r == EOK) {
            int64_t now_sec;
            uint32_t now_nsec;
            core_now_timespec(&now_sec, &now_nsec);
            (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
            core_mark_dirty(core);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_chmod_ino(ext4_core_t *core, uint32_t ino, uint32_t mode)
{
    int r;

    if (!core || ino == 0)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_mode_set_ino(core->mount_point, ino, mode);
    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_times_set_ino(core->mount_point, ino,
                                 false, 0, 0, false, 0, 0,
                                 true, now_sec, now_nsec);
        core_mark_dirty(core);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_chown(ext4_core_t *core, const char *path, int32_t uid,
                    int32_t gid)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        uint32_t cur_uid = 0, cur_gid = 0;
        r = ext4_owner_get(p, &cur_uid, &cur_gid);
        if (r == EOK) {
            uint32_t nu = (uid == -1) ? cur_uid : (uint32_t)uid;
            uint32_t ng = (gid == -1) ? cur_gid : (uint32_t)gid;
            r = ext4_owner_set(p, nu, ng);
            if (r == EOK) {
                int64_t now_sec;
                uint32_t now_nsec;
                core_now_timespec(&now_sec, &now_nsec);
                (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
                core_mark_dirty(core);
            }
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_chown_ino(ext4_core_t *core, uint32_t ino, int32_t uid,
                        int32_t gid)
{
    int r;

    if (!core || ino == 0)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    struct ext4_inode inode;
    r = ext4_raw_inode_fill_ino(core->mount_point, ino, &inode);
    if (r == EOK) {
        uint32_t nu = (uid == -1) ? ext4_inode_get_uid(&inode) : (uint32_t)uid;
        uint32_t ng = (gid == -1) ? ext4_inode_get_gid(&inode) : (uint32_t)gid;
        r = ext4_owner_set_ino(core->mount_point, ino, nu, ng);
        if (r == EOK) {
            int64_t now_sec;
            uint32_t now_nsec;
            core_now_timespec(&now_sec, &now_nsec);
            (void)ext4_times_set_ino(core->mount_point, ino,
                                     false, 0, 0, false, 0, 0,
                                     true, now_sec, now_nsec);
            core_mark_dirty(core);
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_utimens(ext4_core_t *core, const char *path,
                      int64_t atime_sec, uint32_t atime_nsec,
                      int64_t mtime_sec, uint32_t mtime_nsec)
{
    struct timespec tv[2];
    tv[0].tv_sec = (time_t)atime_sec;
    tv[0].tv_nsec = (long)atime_nsec;
    tv[1].tv_sec = (time_t)mtime_sec;
    tv[1].tv_nsec = (long)mtime_nsec;
    return ext4_core_utimens_ex(core, path, tv);
}

int ext4_core_utimens_ex(ext4_core_t *core, const char *path,
                         const struct timespec tv[2])
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    int64_t now_sec;
    uint32_t now_nsec;
    core_now_timespec(&now_sec, &now_nsec);

    int64_t atime_sec = now_sec;
    uint32_t atime_nsec = now_nsec;
    int64_t mtime_sec = now_sec;
    uint32_t mtime_nsec = now_nsec;
    bool set_at = true, set_mt = true;

    if (tv) {
#ifdef UTIME_NOW
        if (tv[0].tv_nsec == UTIME_OMIT) {
            set_at = false;
        } else if (tv[0].tv_nsec != UTIME_NOW) {
            atime_sec = (int64_t)tv[0].tv_sec;
            atime_nsec = (uint32_t)tv[0].tv_nsec;
        }
        if (tv[1].tv_nsec == UTIME_OMIT) {
            set_mt = false;
        } else if (tv[1].tv_nsec != UTIME_NOW) {
            mtime_sec = (int64_t)tv[1].tv_sec;
            mtime_nsec = (uint32_t)tv[1].tv_nsec;
        }
#else
        atime_sec = (int64_t)tv[0].tv_sec;
        atime_nsec = (uint32_t)tv[0].tv_nsec;
        mtime_sec = (int64_t)tv[1].tv_sec;
        mtime_nsec = (uint32_t)tv[1].tv_nsec;
#endif
    }

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        r = EOK;
        if (set_at)
            r = ext4_atime_set_ns(p, atime_sec, atime_nsec);
        if (r == EOK && set_mt)
            r = ext4_mtime_set_ns(p, mtime_sec, mtime_nsec);
        if (r == EOK)
            r = ext4_ctime_set_ns(p, now_sec, now_nsec);
        if (r == EOK)
            core_mark_dirty(core);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_utimens_ino(ext4_core_t *core, uint32_t ino,
                          bool set_atime, int64_t atime_sec, uint32_t atime_nsec,
                          bool set_mtime, int64_t mtime_sec, uint32_t mtime_nsec)
{
    int r;

    if (!core || ino == 0)
        return EINVAL;
    if (core->read_only)
        return EROFS;

    int64_t now_sec;
    uint32_t now_nsec;
    core_now_timespec(&now_sec, &now_nsec);

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_times_set_ino(core->mount_point, ino,
                           set_atime, atime_sec, atime_nsec,
                           set_mtime, mtime_sec, mtime_nsec,
                           true, now_sec, now_nsec);
    if (r == EOK)
        core_mark_dirty(core);
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

static int core_map_xattr_name(const char *name, char *out, size_t max)
{
    if (!name || name[0] == '\0' || !out || max == 0)
        return EINVAL;

    if (strncmp(name, "user.", 5) == 0 ||
        strncmp(name, "security.", 9) == 0 ||
        strncmp(name, "trusted.", 8) == 0 ||
        strncmp(name, "system.", 7) == 0) {
        int n = snprintf(out, max, "%s", name);
        if (n < 0 || (size_t)n >= max)
            return EINVAL;
        return 0;
    }

    int n = snprintf(out, max, "user.%s", name);
    if (n < 0 || (size_t)n >= max)
        return EINVAL;
    return 0;
}

int ext4_core_xattr_get(ext4_core_t *core, const char *path, const char *name,
                        void *buf, size_t len, size_t *out)
{
    char p[CORE_PATH_MAX];
    char mapped[512];
    int r;

    if (!core || !path || !name)
        return EINVAL;
    if (core_map_xattr_name(name, mapped, sizeof(mapped)) != 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        uint32_t ino = 0;
        struct ext4_inode inode;
        r = ext4_raw_inode_fill(p, &ino, &inode);
        if (r == EOK) {
            size_t sz = 0;
            r = ext4_getxattr(p, mapped, strlen(mapped), buf, len, &sz);
            if (r == EOK && out)
                *out = sz;
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_get_ino(ext4_core_t *core, uint32_t ino, const char *name,
                            void *buf, size_t len, size_t *out)
{
    char mapped[512];
    int r;

    if (!core || ino == 0 || !name)
        return EINVAL;
    if (core_map_xattr_name(name, mapped, sizeof(mapped)) != 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    size_t sz = 0;
    r = ext4_xattr_get_ino(core->mount_point, ino, mapped, strlen(mapped),
                           buf, len, &sz);
    if (r == EOK && out)
        *out = sz;
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_list(ext4_core_t *core, const char *path, void *buf,
                         size_t len, size_t *out)
{
    char p[CORE_PATH_MAX];
    int r;

    if (!core || !path)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        uint32_t ino = 0;
        struct ext4_inode inode;
        r = ext4_raw_inode_fill(p, &ino, &inode);
        if (r == EOK) {
            size_t sz = 0;
            r = ext4_listxattr(p, buf, len, &sz);
            if (r == EOK && out)
                *out = sz;
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_list_ino(ext4_core_t *core, uint32_t ino, void *buf,
                             size_t len, size_t *out)
{
    int r;

    if (!core || ino == 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    size_t sz = 0;
    r = ext4_xattr_list_ino(core->mount_point, ino, buf, len, &sz);
    if (r == EOK && out)
        *out = sz;
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_set_ex(ext4_core_t *core, const char *path, const char *name,
                           const void *value, size_t len, int xattr_flags)
{
    char p[CORE_PATH_MAX];
    char mapped[512];
    int r;

    if (!core || !path || !name)
        return EINVAL;
    if (core->read_only)
        return EROFS;
    if (core_map_xattr_name(name, mapped, sizeof(mapped)) != 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    r = core_reject_apple_junk(core, path);
    if (r != 0)
        goto Out;

    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r != 0)
        goto Out;

    core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
    uint32_t ino = 0;
    struct ext4_inode inode;
    r = ext4_raw_inode_fill(p, &ino, &inode);
    if (r != EOK)
        goto Out;

    if (xattr_flags & (XATTR_CREATE | XATTR_REPLACE)) {
        size_t dummy = 0;
        int gr = ext4_getxattr(p, mapped, strlen(mapped), NULL, 0, &dummy);
        if ((xattr_flags & XATTR_CREATE) && gr == EOK) {
            r = EEXIST;
            goto Out;
        }
        if (xattr_flags & XATTR_REPLACE) {
            if (gr == ENODATA || gr == ENOATTR) {
                r = ENOATTR;
                goto Out;
            }
            if (gr != EOK) {
                r = gr;
                goto Out;
            }
        }
    }

    r = ext4_setxattr(p, mapped, strlen(mapped), value ? value : "", len);
    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_set(ext4_core_t *core, const char *path, const char *name,
                        const void *value, size_t len)
{
    return ext4_core_xattr_set_ex(core, path, name, value, len, 0);
}

int ext4_core_xattr_set_ino(ext4_core_t *core, uint32_t ino, const char *name,
                            const void *value, size_t len, int xattr_flags)
{
    char mapped[512];
    int r;

    if (!core || ino == 0 || !name)
        return EINVAL;
    if (core->read_only)
        return EROFS;
    if (core_map_xattr_name(name, mapped, sizeof(mapped)) != 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);

    if (xattr_flags & (XATTR_CREATE | XATTR_REPLACE)) {
        size_t dummy = 0;
        int gr = ext4_xattr_get_ino(core->mount_point, ino, mapped,
                                    strlen(mapped), NULL, 0, &dummy);
        if ((xattr_flags & XATTR_CREATE) && gr == EOK) {
            r = EEXIST;
            goto Out;
        }
        if (xattr_flags & XATTR_REPLACE) {
            if (gr == ENODATA || gr == ENOATTR) {
                r = ENOATTR;
                goto Out;
            }
            if (gr != EOK) {
                r = gr;
                goto Out;
            }
        }
    }

    r = ext4_xattr_set_ino(core->mount_point, ino, mapped, strlen(mapped),
                           value ? value : "", len);
    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_times_set_ino(core->mount_point, ino,
                                 false, 0, 0, false, 0, 0,
                                 true, now_sec, now_nsec);
        core_mark_dirty(core);
    }

Out:
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_remove(ext4_core_t *core, const char *path,
                           const char *name)
{
    char p[CORE_PATH_MAX];
    char mapped[512];
    int r;

    if (!core || !path || !name)
        return EINVAL;
    if (core->read_only)
        return EROFS;
    if (core_map_xattr_name(name, mapped, sizeof(mapped)) != 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = core_to_lw_path(core, path, p, sizeof(p));
    if (r == 0) {
        core_resolve_nfc_or_nfd(core, path, p, sizeof(p));
        uint32_t ino = 0;
        struct ext4_inode inode;
        r = ext4_raw_inode_fill(p, &ino, &inode);
        if (r == EOK) {
            r = ext4_removexattr(p, mapped, strlen(mapped));
            if (r == EOK) {
                int64_t now_sec;
                uint32_t now_nsec;
                core_now_timespec(&now_sec, &now_nsec);
                (void)ext4_ctime_set_ns(p, now_sec, now_nsec);
                core_mark_dirty(core);
            }
        }
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}

int ext4_core_xattr_remove_ino(ext4_core_t *core, uint32_t ino,
                               const char *name)
{
    char mapped[512];
    int r;

    if (!core || ino == 0 || !name)
        return EINVAL;
    if (core->read_only)
        return EROFS;
    if (core_map_xattr_name(name, mapped, sizeof(mapped)) != 0)
        return EINVAL;

    pthread_rwlock_rdlock(&g_mp_rwlock);
    pthread_mutex_lock(&core->lock);
    r = ext4_xattr_remove_ino(core->mount_point, ino, mapped, strlen(mapped));
    if (r == EOK) {
        int64_t now_sec;
        uint32_t now_nsec;
        core_now_timespec(&now_sec, &now_nsec);
        (void)ext4_times_set_ino(core->mount_point, ino,
                                 false, 0, 0, false, 0, 0,
                                 true, now_sec, now_nsec);
        core_mark_dirty(core);
    }
    pthread_mutex_unlock(&core->lock);
    pthread_rwlock_unlock(&g_mp_rwlock);
    return r;
}
