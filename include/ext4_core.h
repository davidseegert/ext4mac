/**
 * @file  ext4_core.h
 * @brief Backend-agnostic ext2/3/4 operations shared by the FUSE and FSKit
 *        frontends. All entry points are thread-safe (per-core mutex + rwlock
 *        around global mount-table mutations).
 */

#ifndef EXT4_CORE_H_
#define EXT4_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ext4_core ext4_core_t;
typedef struct ext4_core_file ext4_core_file_t;
typedef struct ext4_core_dir ext4_core_dir_t;

/** Byte-range I/O callbacks for externally owned block devices (FSKit / fault-injection). */
typedef struct {
    void *ctx;
    /* Return 0 on success, negative errno on failure. Must fill `len` bytes. */
    int (*read)(void *ctx, void *buf, uint64_t offset, size_t len);
    int (*write)(void *ctx, const void *buf, uint64_t offset, size_t len);
    /* Optional hardware sync callback; NULL if not applicable. */
    int (*sync)(void *ctx);
} ext4_core_io_t;

typedef struct {
    bool read_only;
    uint64_t part_offset;
    uint64_t part_size;
    bool write_id_override;
    uint32_t uid_override;
    uint32_t gid_override;
    bool block_apple_junk;
    bool normalize_nfc;
    bool enable_flush_thread;
} ext4_core_opts_t;

typedef struct {
    uint64_t ino;
    uint32_t mode;       /* POSIX mode incl. file type bits */
    uint32_t uid;
    uint32_t gid;
    uint32_t nlink;
    uint32_t rdev;
    uint64_t size;
    uint64_t blocks;     /* 512-byte sectors */
    int64_t atime_sec;
    int64_t mtime_sec;
    int64_t ctime_sec;
    uint32_t atime_nsec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
} ext4_core_stat_t;

typedef struct {
    uint64_t total_blocks;
    uint64_t free_blocks;
    uint64_t available_blocks;
    uint64_t total_inodes;
    uint64_t free_inodes;
    uint32_t block_size;
    char volume_name[32];
} ext4_core_statfs_t;

typedef int (*ext4_core_dir_cb)(void *ctx, const char *name,
                                const ext4_core_stat_t *st);

/* Mount/unmount */
ext4_core_t *ext4_core_mount_path(const char *path, bool read_only,
                                  char *err, size_t err_len);
ext4_core_t *ext4_core_mount_path_opts(const char *path,
                                       const ext4_core_opts_t *opts,
                                       char *err, size_t err_len);
ext4_core_t *ext4_core_mount_io(const ext4_core_io_t *io, uint32_t ph_bsize,
                                uint64_t ph_bcnt, bool read_only,
                                char *err, size_t err_len);
ext4_core_t *ext4_core_mount_io_opts(const ext4_core_io_t *io, uint32_t ph_bsize,
                                     uint64_t ph_bcnt,
                                     const ext4_core_opts_t *opts,
                                     char *err, size_t err_len);
void ext4_core_unmount(ext4_core_t *core);
int ext4_core_sync(ext4_core_t *core);
bool ext4_core_is_read_only(const ext4_core_t *core);
const char *ext4_core_volume_name(const ext4_core_t *core);
const char *ext4_core_mount_point(const ext4_core_t *core);
const uint8_t *ext4_core_uuid(const ext4_core_t *core);
const char *ext4_core_uuid_str(const ext4_core_t *core);
uint32_t ext4_core_block_size(const ext4_core_t *core);
bool ext4_core_has_journal(const ext4_core_t *core);
void ext4_core_set_opts(ext4_core_t *core, bool write_id_override,
                        uint32_t uid_override, uint32_t gid_override,
                        bool block_apple_junk, bool normalize_nfc);
bool ext4_core_is_apple_junk_path(const char *path);
int ext4_core_start_flush_thread(ext4_core_t *core);
void ext4_core_stop_flush_thread(ext4_core_t *core);

/* Metadata */
int ext4_core_stat(ext4_core_t *core, const char *path,
                   ext4_core_stat_t *out);
int ext4_core_stat_ino(ext4_core_t *core, uint32_t ino,
                       ext4_core_stat_t *out);
int ext4_core_fstat(ext4_core_file_t *f, ext4_core_stat_t *out);
int ext4_core_access(ext4_core_t *core, const char *path, int mask,
                     uid_t actor_uid, gid_t actor_gid,
                     bool use_id_override, uid_t uid_override,
                     gid_t gid_override);
int ext4_core_readdir(ext4_core_t *core, const char *path,
                      ext4_core_dir_cb cb, void *ctx);
int ext4_core_readdir_ino(ext4_core_t *core, uint32_t ino,
                          ext4_core_dir_cb cb, void *ctx);
int ext4_core_statfs(ext4_core_t *core, ext4_core_statfs_t *out);

/* Streaming directory handle (used by FUSE readdir pagination) */
int ext4_core_opendir(ext4_core_t *core, const char *path,
                      ext4_core_dir_t **out);
int ext4_core_opendir_ino(ext4_core_t *core, uint32_t ino,
                          ext4_core_dir_t **out);
int ext4_core_readdir_next(ext4_core_dir_t *d, char *name_out, size_t max);
void ext4_core_dir_rewind(ext4_core_dir_t *d);
int ext4_core_closedir(ext4_core_dir_t *d);

/* Files */
int ext4_core_open(ext4_core_t *core, const char *path, int posix_flags,
                   ext4_core_file_t **out);
int ext4_core_open_ino(ext4_core_t *core, uint32_t ino, int posix_flags,
                       ext4_core_file_t **out);
int ext4_core_read(ext4_core_file_t *f, void *buf, size_t len, uint64_t off,
                   size_t *got);
int ext4_core_write(ext4_core_file_t *f, const void *buf, size_t len,
                    uint64_t off, size_t *put);
int ext4_core_ftruncate(ext4_core_file_t *f, uint64_t size);
int ext4_core_fallocate(ext4_core_file_t *f, uint64_t off, uint64_t len);
int ext4_core_file_flush(ext4_core_file_t *f);
int ext4_core_file_sync(ext4_core_file_t *f);
int ext4_core_close(ext4_core_file_t *f);
uint32_t ext4_core_file_inode(const ext4_core_file_t *f);
uint32_t ext4_core_file_flags(const ext4_core_file_t *f);

/* Inode pinning for FSKit item lifecycle (keeps unlinked-while-open alive until reclaim) */
int ext4_core_pin_ino(ext4_core_t *core, uint32_t ino);
int ext4_core_unpin_ino(ext4_core_t *core, uint32_t ino);

/* Mutations */
int ext4_core_create(ext4_core_t *core, const char *path, uint32_t mode,
                     bool directory, bool exclusive, ext4_core_file_t **out);
int ext4_core_create_ex(ext4_core_t *core, const char *path, uint32_t mode,
                        int posix_flags, ext4_core_file_t **out);
int ext4_core_mknod(ext4_core_t *core, const char *path, uint32_t mode,
                    uint32_t rdev);
int ext4_core_unlink(ext4_core_t *core, const char *path, bool directory);
int ext4_core_rename(ext4_core_t *core, const char *from, const char *to);
int ext4_core_truncate(ext4_core_t *core, const char *path, uint64_t size);
int ext4_core_truncate_ino(ext4_core_t *core, uint32_t ino, uint64_t size);
int ext4_core_link(ext4_core_t *core, const char *path, const char *new_path);
int ext4_core_symlink(ext4_core_t *core, const char *target, const char *path);
int ext4_core_readlink(ext4_core_t *core, const char *path, char *buf,
                       size_t len, size_t *out);
int ext4_core_readlink_ino(ext4_core_t *core, uint32_t ino, char *buf,
                           size_t len, size_t *out);
int ext4_core_chmod(ext4_core_t *core, const char *path, uint32_t mode);
int ext4_core_chmod_ino(ext4_core_t *core, uint32_t ino, uint32_t mode);
int ext4_core_chown(ext4_core_t *core, const char *path, int32_t uid,
                    int32_t gid);
int ext4_core_chown_ino(ext4_core_t *core, uint32_t ino, int32_t uid,
                        int32_t gid);
int ext4_core_utimens(ext4_core_t *core, const char *path,
                      int64_t atime_sec, uint32_t atime_nsec,
                      int64_t mtime_sec, uint32_t mtime_nsec);
int ext4_core_utimens_ex(ext4_core_t *core, const char *path,
                         const struct timespec tv[2]);
int ext4_core_utimens_ino(ext4_core_t *core, uint32_t ino,
                          bool set_atime, int64_t atime_sec, uint32_t atime_nsec,
                          bool set_mtime, int64_t mtime_sec, uint32_t mtime_nsec);

/* Extended attributes */
int ext4_core_xattr_get(ext4_core_t *core, const char *path, const char *name,
                        void *buf, size_t len, size_t *out);
int ext4_core_xattr_get_ino(ext4_core_t *core, uint32_t ino, const char *name,
                            void *buf, size_t len, size_t *out);
int ext4_core_xattr_list(ext4_core_t *core, const char *path, void *buf,
                         size_t len, size_t *out);
int ext4_core_xattr_list_ino(ext4_core_t *core, uint32_t ino, void *buf,
                             size_t len, size_t *out);
int ext4_core_xattr_set(ext4_core_t *core, const char *path, const char *name,
                        const void *value, size_t len);
int ext4_core_xattr_set_ex(ext4_core_t *core, const char *path, const char *name,
                           const void *value, size_t len, int xattr_flags);
int ext4_core_xattr_set_ino(ext4_core_t *core, uint32_t ino, const char *name,
                            const void *value, size_t len, int xattr_flags);
int ext4_core_xattr_remove(ext4_core_t *core, const char *path,
                           const char *name);
int ext4_core_xattr_remove_ino(ext4_core_t *core, uint32_t ino,
                               const char *name);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_CORE_H_ */
