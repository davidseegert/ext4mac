/**
 * @file  ext4_util.c
 * @brief Apple macOS .fs bundle utility helper (ext4.util).
 *        Interfaces with diskarbitrationd for probing, mounting, and unmounting.
 */

#include "ext4_probe.h"
#include "ext4_mode.h"
#include "blockdev_mac.h"

#include <ext4.h>
#include <ext4_errno.h>
#include <sys/stat.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/loadable_fs.h>

static int wait_status(pid_t pid, int *status)
{
    for (;;) {
        pid_t r = waitpid(pid, status, 0);
        if (r == pid)
            return 0;
        if (r < 0 && errno == EINTR)
            continue;
        return -1;
    }
}

static int run_e2fsck(const char *fsck, const char *mode, const char *dev_path,
                      bool *_done)
{
    if (_done)
        *_done = true;
    pid_t pid = fork();
    if (pid == 0) {
        execl(fsck, fsck, mode, dev_path, (char *)NULL);
        _exit(127);
    }
    if (pid < 0)
        return -1;

    int status = 0;
    if (wait_status(pid, &status) != 0)
        return -1;
    if (!WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

static const char *find_e2fsck(void)
{
    const char *disable = getenv("EXT4_UTIL_DISABLE_E2FSCK");
    if (disable && disable[0] != '\0' && strcmp(disable, "0") != 0)
        return NULL;

    static const char *const candidates[] = {
        "/opt/homebrew/opt/e2fsprogs/sbin/e2fsck",
        "/usr/local/opt/e2fsprogs/sbin/e2fsck",
        "/sbin/e2fsck",
        "/usr/sbin/e2fsck",
        NULL
    };
    struct stat st;
    for (int i = 0; candidates[i]; i++) {
        if (stat(candidates[i], &st) == 0 && (st.st_mode & S_IXUSR))
            return candidates[i];
    }
    return NULL;
}

/* Built-in journal replay + clean unmount using lwext4 itself. */
static int lwext4_recover_device(const char *dev_path)
{
    struct ext4_blockdev *bdev = blockdev_mac_create(dev_path, false);
    if (!bdev)
        return FSUR_IO_FAIL;

    if (ext4_device_register(bdev, "util_dev") != EOK) {
        blockdev_mac_destroy(bdev);
        return FSUR_IO_FAIL;
    }

    int r = ext4_mount("util_dev", "/mp/", false);
    if (r != EOK) {
        ext4_device_unregister("util_dev");
        blockdev_mac_destroy(bdev);
        return FSUR_IO_FAIL;
    }

    if (ext4_is_read_only("/mp/")) {
        /* Unsupported features forced a read-only mount: cannot repair. */
        (void)ext4_umount("/mp/");
        ext4_device_unregister("util_dev");
        blockdev_mac_destroy(bdev);
        return FSUR_IO_FAIL;
    }

    int rec = ext4_recover("/mp/");
    if (rec != EOK && rec != ENOTSUP)
        r = rec;
    else
        r = EOK;

    ext4_cache_flush("/mp/");
    blockdev_mac_sync(bdev);
    if (r == EOK)
        r = ext4_umount("/mp/");   /* marks VALID_FS when clean */
    else
        (void)ext4_umount("/mp/");

    ext4_device_unregister("util_dev");
    blockdev_mac_destroy(bdev);

    return (r == EOK) ? FSUR_IO_SUCCESS : FSUR_IO_FAIL;
}

static void print_usage(const char *prog)
{
    fprintf(stderr, "usage: %s action_arg device_arg [mount_point_arg] [flags]\n", prog);
    fprintf(stderr, "action_arg:\n");
    fprintf(stderr, "  -p (Probe for mounting)\n");
    fprintf(stderr, "  -m (Mount)\n");
    fprintf(stderr, "  -u (Unmount)\n");
    fprintf(stderr, "  -k (Get UUID)\n");
    fprintf(stderr, "  -r, -y (Repair)\n");
    fprintf(stderr, "  -v (Verify)\n");
}

static int is_util_flag(const char *arg, int *read_only)
{
    if (!arg) return 0;

    if (strcmp(arg, "readonly") == 0 || strcmp(arg, "ro") == 0 ||
        strcmp(arg, "rdonly") == 0) {
        if (read_only) *read_only = 1;
        return 1;
    }

    static const char *const flags[] = {
        "removable", "fixed", "writable", "rw",
        "suid", "nosuid", "dev", "nodev",
        "browse", "nobrowse", "owners", "noowners",
        NULL
    };
    for (int i = 0; flags[i]; i++) {
        if (strcmp(arg, flags[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void parse_o_options(const char *opt_str, int *read_only)
{
    if (!opt_str || !read_only) return;
    char *tmp = strdup(opt_str);
    if (!tmp) return;

    char *saveptr = NULL;
    char *tok = strtok_r(tmp, ",", &saveptr);
    while (tok) {
        if (strcmp(tok, "ro") == 0 || strcmp(tok, "readonly") == 0 ||
            strcmp(tok, "rdonly") == 0) {
            *read_only = 1;
        } else if (strcmp(tok, "rw") == 0) {
            *read_only = 0;
        }
        tok = strtok_r(NULL, ",", &saveptr);
    }
    free(tmp);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        print_usage(argv[0]);
        return FSUR_INVAL;
    }

    const char *action = "-m";
    int arg_start = 1;
    if (argv[1][0] == '-') {
        action = argv[1];
        arg_start = 2;
    }

    int read_only = 0;
    const char *pos[2] = { NULL, NULL };
    int pos_count = 0;

    for (int i = arg_start; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-r") == 0 || strcmp(arg, "--ro") == 0) {
            read_only = 1;
        } else if (strcmp(arg, "-w") == 0 || strcmp(arg, "--rw") == 0) {
            read_only = 0;
        } else if (strncmp(arg, "-o", 2) == 0) {
            const char *opt_str = NULL;
            if (arg[2] != '\0') {
                opt_str = arg + 2;
            } else if (i + 1 < argc) {
                opt_str = argv[++i];
            }
            parse_o_options(opt_str, &read_only);
        } else if (arg[0] == '-') {
            /* Ignore unknown dash options */
            continue;
        } else if (is_util_flag(arg, &read_only)) {
            continue;
        } else if (pos_count < 2) {
            pos[pos_count++] = arg;
        }
    }

    const char *device_raw = pos[0];
    const char *mount_point = pos[1];

    /* Mount action (-m, -M, or direct invocation without action flag) */
    if (strcmp(action, "-m") == 0 || strcmp(action, "-M") == 0) {
        if (!device_raw || !mount_point) {
            fprintf(stderr, "ext4.util: Missing device or mount point\n");
            return FSUR_INVAL;
        }
        if (ext4_install_mode_is_read_only()) {
            read_only = 1;
        }

        /* Ensure mount device has /dev/ prefix if needed */
        char mount_dev_path[1024];
        if (device_raw[0] == '/') {
            snprintf(mount_dev_path, sizeof(mount_dev_path), "%s", device_raw);
        } else {
            snprintf(mount_dev_path, sizeof(mount_dev_path), "/dev/%s", device_raw);
        }

        /* Resolve mount_ext4 binary path */
        const char *mount_bin = "/usr/local/bin/mount_ext4";
        if (access(mount_bin, X_OK) != 0) {
            mount_bin = "/Library/Filesystems/ext4.fs/Contents/Resources/mount_ext4";
        }
        if (access(mount_bin, X_OK) != 0) {
            mount_bin = "/opt/homebrew/bin/mount_ext4";
        }

        pid_t pid = fork();
        if (pid == 0) {
            if (read_only) {
                execl(mount_bin, mount_bin, "-r", "--", mount_dev_path, mount_point, NULL);
            } else {
                execl(mount_bin, mount_bin, "--", mount_dev_path, mount_point, NULL);
            }
            _exit(127);
        } else if (pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0);
            return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? FSUR_IO_SUCCESS : FSUR_IO_FAIL;
        }
        return FSUR_IO_FAIL;
    }

    if (!device_raw) {
        print_usage(argv[0]);
        return FSUR_INVAL;
    }

    char dev_path[1024];
    if (device_raw[0] == '/') {
        snprintf(dev_path, sizeof(dev_path), "%s", device_raw);
    } else {
        snprintf(dev_path, sizeof(dev_path), "/dev/%s", device_raw);
    }

    /* Probe action (-p, -P) */
    if (strcmp(action, "-p") == 0 || strcmp(action, "-P") == 0) {
        ext4_probe_info_t info;
        int r = ext4_probe_device(dev_path, &info);
        if (r == 0) {
            /* Output volume name to stdout for DiskArbitration */
            printf("%s\n", info.volume_name);
            return FSUR_RECOGNIZED;
        }
        return FSUR_UNRECOGNIZED;
    }

    /* UUID query (-k) */
    if (strcmp(action, "-k") == 0) {
        ext4_probe_info_t info;
        int r = ext4_probe_device(dev_path, &info);
        if (r == 0) {
            printf("%s", info.uuid_str);
            return FSUR_IO_SUCCESS;
        }
        return FSUR_IO_FAIL;
    }

    /* Verification / Repair action (-v, -r, -y) */
    if (strcmp(action, "-v") == 0) {
        ext4_probe_info_t info;
        int r = ext4_probe_device(dev_path, &info);
        if (r != 0)
            return FSUR_UNRECOGNIZED;

        /* Read-only verification: never modifies the device. */
        const char *fsck = find_e2fsck();
        if (fsck) {
            bool done = false;
            int code = run_e2fsck(fsck, "-fn", dev_path, &done);
            if (done && code == 0)
                return FSUR_IO_SUCCESS;
            /* Any non-zero exit (1 = errors, 4 = errors left uncorrected,
             * etc.) must never be reported as a clean filesystem. */
            if (done)
                return FSUR_IO_UNCLEAN;
        }
        return info.is_clean ? FSUR_IO_SUCCESS : FSUR_IO_UNCLEAN;
    }

    if (strcmp(action, "-r") == 0 || strcmp(action, "-y") == 0) {
        if (ext4_install_mode_is_read_only()) {
            fprintf(stderr,
                    "ext4.util: repair refused (ext4mac is installed in Read-Only mode: %s)\n",
                    ext4_install_mode_config_path());
            return FSUR_IO_FAIL;
        }
        ext4_probe_info_t info;
        int r = ext4_probe_device(dev_path, &info);
        if (r != 0)
            return FSUR_UNRECOGNIZED;

        const char *fsck = find_e2fsck();
        if (fsck) {
            const char *mode = (strcmp(action, "-y") == 0) ? "-y" : "-p";
            bool done = false;
            int code = run_e2fsck(fsck, mode, dev_path, &done);
            if (done && (code == 0 || code == 1))
                return FSUR_IO_SUCCESS;
            if (done)
                return FSUR_IO_FAIL;
        }

        /* No e2fsck: replay the journal with lwext4 and unmount cleanly. */
        return lwext4_recover_device(dev_path);
    }

    /* Unmount action (-u) */
    if (strcmp(action, "-u") == 0) {
        const char *umount_target = mount_point ? mount_point : dev_path;
        pid_t pid = fork();
        if (pid == 0) {
            execl("/sbin/umount", "/sbin/umount", umount_target, NULL);
            _exit(127);
        } else if (pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0);
            return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? FSUR_IO_SUCCESS : FSUR_IO_FAIL;
        }
        return FSUR_IO_FAIL;
    }

    return FSUR_INVAL;
}
