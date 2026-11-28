/**
 * @file  mount_ext4.c
 * @brief Command-line mount utility for ext2/ext3/ext4 on macOS.
 */

#include "ext4_probe.h"
#include "ext4_fuse.h"
#include "ext4_mode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <ctype.h>
#include <limits.h>
#ifdef __APPLE__
#include <SystemConfiguration/SystemConfiguration.h>
#endif

/* Exit code used when another process already holds the device lock. */
#define EXIT_DEVICE_BUSY 3

static unsigned long device_lock_hash(const char *s)
{
    unsigned long h = 5381;
    while (*s)
        h = ((h << 5) + h) ^ (unsigned char)*s++;
    return h;
}

/* Takes an exclusive advisory lock for the device/image. Returns the fd on
 * success, -2 when the lock is already held (device busy), -1 on error. */
static int acquire_device_lock(const char *device_path)
{
    char real[PATH_MAX];
    char norm[PATH_MAX];
    const char *id = device_path;

    if (realpath(device_path, real))
        id = real;

    /* Normalize /dev/rdiskXsY -> /dev/diskXsY so raw vs block paths share one lock. */
    if (strncmp(id, "/dev/rdisk", 10) == 0) {
        snprintf(norm, sizeof(norm), "/dev/disk%s", id + 10);
        id = norm;
    }

    const char *dir = (geteuid() == 0) ? "/var/run" : "/tmp";
    char lock_path[PATH_MAX];
    snprintf(lock_path, sizeof(lock_path), "%s/ext4mac.%016lx.lock",
             dir, device_lock_hash(id));

    int fd = open(lock_path, O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        fprintf(stderr, "ext4mac: cannot create lock file %s: %s\n",
                lock_path, strerror(errno));
        return -1;
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int lock_err = errno;
        close(fd);
        if (lock_err == EWOULDBLOCK || lock_err == EAGAIN) {
            fprintf(stderr,
                    "ext4mac: device '%s' is already mounted or being mounted; "
                    "refusing to double-mount\n", device_path);
            return -2;
        }
        fprintf(stderr, "ext4mac: failed to lock %s: %s\n",
                lock_path, strerror(lock_err));
        return -1;
    }

    return fd;
}

static void print_usage(const char *prog)
{
    printf("mount_ext4 - ext2/ext3/ext4 filesystem driver for macOS\n\n");
    printf("Usage:\n");
    printf("  %s [options] <device|image> [mountpoint]\n\n", prog);
    printf("Options:\n");
    printf("  -r, --ro            Mount read-only\n");
    printf("  -w, --rw            Mount read-write (default for clean volumes; rejected in Read-Only install mode)\n");
    printf("  -p, --probe         Probe filesystem metadata and exit\n");
    printf("  -v, --volname <str> Override Finder volume label\n");
    printf("  -d, --debug         Run in foreground with debug output\n");
    printf("      --uid <n>       Present files as and stamp new files with UID <n>\n");
    printf("      --gid <n>       Present files as and stamp new files with GID <n>\n");
    printf("      --preserve-ids  Keep on-disk Linux UID/GID for display and new files\n");
    printf("      --no-apple-metadata  Block macOS clutter (.Spotlight-V100, ._* etc.)\n");
    printf("      --normalize-unicode  Match NFD lookups against NFC Linux filenames\n");
    printf("      --offset <bytes>    Use a filesystem starting at this byte offset\n");
    printf("      --partition <N>     Use partition N (1-based) of an MBR/GPT image\n");
    printf("  -h, --help          Show this help message\n\n");
    printf("Examples:\n");
    printf("  mount_ext4 /dev/disk4s1                     # Auto-detects label and mounts to /Volumes/<Label>\n");
    printf("  mount_ext4 -r /dev/disk4s1 /Volumes/MySD    # Mount read-only\n");
    printf("  mount_ext4 -p /dev/disk4s1                  # Inspect partition details\n");
}

static void sanitize_mount_name(const char *in, char *out, size_t max)
{
    if (!out || max == 0) return;
    if (!in) {
        snprintf(out, max, "EXT4");
        return;
    }
    while (*in == '/') in++;
    size_t i = 0;
    while (in[i] != '\0' && i + 1 < max) {
        out[i] = (in[i] == '/') ? '_' : in[i];
        i++;
    }
    out[i] = '\0';
    if (out[0] == '\0' || strcmp(out, ".") == 0 || strcmp(out, "..") == 0) {
        snprintf(out, max, "EXT4");
    }
}

int main(int argc, char **argv)
{
    /* ext4-automount ignores SIGTERM/SIGINT and uses GCD sources; reset to
     * default disposition so libfuse installs its unmount signal handlers. */
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);

    bool read_only = false;
    bool force_rw = false;
    bool requested_rw = false;
    bool probe_only = false;
    bool debug = false;
    bool foreground = false;
    bool preserve_ids = false;
    bool block_apple_junk = false;
    bool normalize_nfc = false;
    uint64_t part_offset = 0;
    uint64_t part_size = 0;
    int part_num = 0;
    bool lock_test = false;
    bool custom_uid = false;
    bool custom_gid = false;
    uid_t opt_uid = 0;
    gid_t opt_gid = 0;
    const char *custom_volname = NULL;
    char *allocated_volname = NULL;

    static struct option long_options[] = {
        {"ro",          no_argument,       0, 'r'},
        {"rw",          no_argument,       0, 'w'},
        {"probe",       no_argument,       0, 'p'},
        {"volname",     required_argument, 0, 'v'},
        {"foreground",  no_argument,       0, 'f'},
        {"debug",       no_argument,       0, 'd'},
        {"uid",         required_argument, 0, 1000},
        {"gid",         required_argument, 0, 1001},
        {"preserve-ids", no_argument,      0, 1002},
        {"offset",      required_argument, 0, 1006},
        {"partition",   required_argument, 0, 1007},
        {"no-apple-metadata", no_argument, 0, 1004},
        {"normalize-unicode", no_argument, 0, 1005},
        {"lock-test",   no_argument,       0, 1003},
        {"help",        no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "rwpo:v:fdh", long_options, NULL)) != -1) {
        switch (opt) {
            case 'r':
                read_only = true;
                force_rw = false;
                requested_rw = false;
                break;
            case 'w':
                read_only = false;
                force_rw = true;
                requested_rw = true;
                break;
            case 'p':
                probe_only = true;
                break;
            case 'f':
                foreground = true;
                break;
            case 'o': {
                /* Parse comma-separated -o options */
                char *opts = strdup(optarg);
                if (opts) {
                    char *saveptr = NULL;
                    char *tok = strtok_r(opts, ",", &saveptr);
                    while (tok) {
                        if (strcmp(tok, "ro") == 0 || strcmp(tok, "rdonly") == 0) {
                            read_only = true;
                            force_rw = false;
                            requested_rw = false;
                        } else if (strcmp(tok, "rw") == 0) {
                            read_only = false;
                            requested_rw = true;
                        } else if (strncmp(tok, "volname=", 8) == 0) {
                            free(allocated_volname);
                            allocated_volname = strdup(tok + 8);
                            custom_volname = allocated_volname;
                        } else if (strncmp(tok, "uid=", 4) == 0) {
                            opt_uid = (uid_t)strtoul(tok + 4, NULL, 10);
                            custom_uid = true;
                        } else if (strncmp(tok, "gid=", 4) == 0) {
                            opt_gid = (gid_t)strtoul(tok + 4, NULL, 10);
                            custom_gid = true;
                        } else if (strcmp(tok, "preserve_ids") == 0 ||
                                   strcmp(tok, "preserve-ids") == 0) {
                            preserve_ids = true;
                        } else if (strcmp(tok, "noappledouble") == 0 ||
                                   strcmp(tok, "noapplexattr") == 0 ||
                                   strcmp(tok, "no-apple-metadata") == 0) {
                            block_apple_junk = true;
                        } else if (strcmp(tok, "nfc") == 0 ||
                                   strcmp(tok, "normalize-unicode") == 0) {
                            normalize_nfc = true;
                        }
                        tok = strtok_r(NULL, ",", &saveptr);
                    }
                    free(opts);
                }
                break;
            }
            case 'v':
                free(allocated_volname);
                allocated_volname = NULL;
                custom_volname = optarg;
                break;
            case 'd':
                debug = true;
                break;
            case 1000:
                opt_uid = (uid_t)strtoul(optarg, NULL, 10);
                custom_uid = true;
                break;
            case 1001:
                opt_gid = (gid_t)strtoul(optarg, NULL, 10);
                custom_gid = true;
                break;
            case 1002:
                preserve_ids = true;
                break;
            case 1003:
                lock_test = true;
                break;
            case 1004:
                block_apple_junk = true;
                break;
            case 1005:
                normalize_nfc = true;
                break;
            case 1006: {
                char *endp = NULL;
                if (!optarg || optarg[0] == '-' || optarg[0] == '+' ||
                    optarg[0] == ' ' || optarg[0] == '\t' ||
                    optarg[0] == '\0' || !isdigit((unsigned char)optarg[0])) {
                    fprintf(stderr, "ext4mac: invalid --offset value\n");
                    free(allocated_volname);
                    return 1;
                }
                errno = 0;
                unsigned long long v = strtoull(optarg, &endp, 0);
                if (errno != 0 || !endp || *endp != '\0' ||
                    v > (unsigned long long)INT64_MAX) {
                    fprintf(stderr, "ext4mac: invalid --offset value '%s'\n",
                            optarg);
                    free(allocated_volname);
                    return 1;
                }
                part_offset = (uint64_t)v;
                break;
            }
            case 1007: {
                char *endp = NULL;
                if (!optarg || optarg[0] == '-' || optarg[0] == '\0') {
                    fprintf(stderr, "ext4mac: invalid --partition value\n");
                    free(allocated_volname);
                    return 1;
                }
                errno = 0;
                long v = strtol(optarg, &endp, 10);
                if (errno != 0 || !endp || *endp != '\0' || v < 1 || v > 128) {
                    fprintf(stderr, "ext4mac: invalid --partition value '%s'\n",
                            optarg);
                    free(allocated_volname);
                    return 1;
                }
                part_num = (int)v;
                break;
            }
            case 'h':
                print_usage(argv[0]);
                free(allocated_volname);
                return 0;
            default:
                /* Ignore unknown flags passed by diskarbitrationd */
                break;
        }
    }

    if (optind >= argc) {
        fprintf(stderr, "Error: Missing device or image file.\n\n");
        print_usage(argv[0]);
        free(allocated_volname);
        return 1;
    }

    const char *device_path = argv[optind++];
    char *mount_point = (optind < argc) ? argv[optind] : NULL;

    if (lock_test) {
        /* Used by the test-suite to verify lock contention. */
        int lfd = acquire_device_lock(device_path);
        if (lfd == -2) {
            free(allocated_volname);
            return EXIT_DEVICE_BUSY;
        }
        if (lfd < 0) {
            free(allocated_volname);
            return 1;
        }
        printf("ext4mac: device lock acquired for '%s'\n", device_path);
        sleep(1);
        close(lfd);
        free(allocated_volname);
        return 0;
    }

    /* Resolve partition number (1-based) inside whole-disk images. */
    if (part_num > 0) {
        uint64_t p_off = 0, p_sz = 0;
        int pr = ext4_find_partition(device_path, part_num, &p_off, &p_sz);
        if (pr != 0) {
            fprintf(stderr, "ext4mac: partition %d not found on '%s' (%d)\n",
                    part_num, device_path, pr);
            free(allocated_volname);
            return 1;
        }
        part_offset = p_off;
        part_size = p_sz;
    }

    /* Probe filesystem */
    ext4_probe_info_t probe_info;
    int r = ext4_probe_device_at(device_path, part_offset, &probe_info);
    if (r != 0) {
        if (r == -EACCES || r == -EPERM) {
            fprintf(stderr, "Permission denied opening '%s'.\n"
                            "macOS disk device nodes require root privileges: please run with sudo:\n"
                            "  sudo %s %s\n", device_path, argv[0], device_path);
        } else if (r == -EBUSY) {
            fprintf(stderr, "Device '%s' is busy or currently held exclusively by another process.\n", device_path);
        } else {
            fprintf(stderr, "Error: Could not find valid ext2/ext3/ext4 filesystem on '%s' (code %d)\n",
                    device_path, r);
        }
        free(allocated_volname);
        return 1;
    }

    if (probe_only) {
        ext4_probe_print(&probe_info);
        free(allocated_volname);
        return 0;
    }

    bool system_ro = ext4_install_mode_is_read_only();
    if (system_ro) {
        if (requested_rw) {
            fprintf(stderr,
                    "ext4mac: refusing read-write mount because ext4mac is installed in Read-Only mode (%s).\n"
                    "Re-run install.sh and select Read & Write mode to enable writes.\n",
                    ext4_install_mode_config_path());
            free(allocated_volname);
            return 1;
        }
        read_only = true;
        force_rw = false;
    }

    /* Prevent concurrent mounts of the same device/image (ext4.fs vs
     * ext4-automount race, or two manual mounts). Held until process exit. */
    int lock_fd = acquire_device_lock(device_path);
    if (lock_fd == -2) {
        free(allocated_volname);
        return EXIT_DEVICE_BUSY;
    }
    if (lock_fd < 0) {
        free(allocated_volname);
        return 1;
    }

    {
        bool requires_ro = false;
        char reason[512];
        if (!ext4_probe_check_support(&probe_info, &requires_ro, reason, sizeof(reason))) {
            fprintf(stderr, "ext4mac: cannot mount '%s': %s\n", device_path, reason);
            close(lock_fd);
            free(allocated_volname);
            return 1;
        }
        if (requires_ro && !read_only) {
            fprintf(stderr,
                    "ext4mac: WARNING: %s; falling back to a read-only mount.\n",
                    reason);
            read_only = true;
        }
    }

    if (probe_info.used_backup_sb) {
        fprintf(stderr,
                "ext4mac: WARNING: primary superblock is missing; using a backup "
                "superblock. Mounting read-only until the filesystem is repaired "
                "(run fsck.ext4).\n");
        read_only = true;
    }

    const char *volname = custom_volname ? custom_volname : probe_info.volume_name;

    /* Check if media is write-protected or read-only and automatically fall back */
    if (!read_only && !force_rw) {
        int test_fd = open(device_path, O_RDWR);
        if (test_fd < 0 && (errno == EROFS || errno == EPERM || errno == EACCES)) {
            printf("ext4mac: Device '%s' is write-protected or read-only (%s); mounting read-only.\n",
                   device_path, strerror(errno));
            read_only = true;
        } else if (test_fd >= 0) {
            close(test_fd);
        }
    }

    /* Auto-generate mount point under /Volumes if not specified */
    char auto_mount_point[512];
    bool created_mount_point = false;
    if (!mount_point) {
        char safe_name[256];
        sanitize_mount_name(volname, safe_name, sizeof(safe_name));
        snprintf(auto_mount_point, sizeof(auto_mount_point), "/Volumes/%s", safe_name);
        int counter = 1;
        struct stat st_check;
        while (stat(auto_mount_point, &st_check) == 0) {
            snprintf(auto_mount_point, sizeof(auto_mount_point), "/Volumes/%s %d", safe_name, counter++);
        }
        mount_point = auto_mount_point;
    }

    /* Ensure mount point directory exists */
    struct stat st;
    if (stat(mount_point, &st) != 0) {
        if (mkdir(mount_point, 0755) != 0) {
            perror("mkdir mountpoint");
            fprintf(stderr, "Error: Could not create mount point directory '%s'\n", mount_point);
            close(lock_fd);
            free(allocated_volname);
            return 1;
        }
        created_mount_point = true;
    }

    /* Determine user ownership for Finder / macOS permissions.
     * If running under sudo or launchd, check SUDO_UID / SUDO_GID or console user. */
    uid_t target_uid = getuid();
    gid_t target_gid = getgid();

    const char *sudo_uid_str = getenv("SUDO_UID");
    const char *sudo_gid_str = getenv("SUDO_GID");
    if (sudo_uid_str && sudo_gid_str) {
        uid_t suid = (uid_t)atoi(sudo_uid_str);
        gid_t sgid = (gid_t)atoi(sudo_gid_str);
        if (suid > 0) {
            target_uid = suid;
            target_gid = sgid;
        }
    } else if (target_uid == 0) {
        /* If running as root (e.g. from launchd daemon), query active console user */
        SCDynamicStoreRef ds = SCDynamicStoreCreate(NULL, CFSTR("ext4mac"), NULL, NULL);
        if (ds) {
            uid_t console_uid = 0;
            gid_t console_gid = 0;
            CFStringRef consoleUser = SCDynamicStoreCopyConsoleUser(ds, &console_uid, &console_gid);
            if (consoleUser) {
                if (console_uid > 0) {
                    target_uid = console_uid;
                    target_gid = console_gid;
                }
                CFRelease(consoleUser);
            }
            CFRelease(ds);
        }
    }

    /* Set up FUSE configuration */
    ext4_fuse_config_t config;
    memset(&config, 0, sizeof(config));
    config.device_path = device_path;
    config.mount_point = mount_point;
    config.volume_name = volname;
    config.read_only = read_only;
    config.force_rw = force_rw;
    config.block_apple_junk = block_apple_junk;
    config.normalize_nfc = normalize_nfc;
    config.part_offset = part_offset;
    config.part_size = part_size;
    config.debug = debug;
    config.foreground = foreground;
    /* Display mapping: show files as the invoking/console user unless asked
     * to preserve on-disk Linux IDs. On-disk stamping is opt-in only, so
     * mounting a Linux rootfs never rewrites its ownership metadata. */
    if (preserve_ids) {
        config.use_id_override = false;
        config.write_id_override = false;
        config.uid_override = target_uid;
        config.gid_override = target_gid;
    } else {
        if (custom_uid)
            target_uid = opt_uid;
        if (custom_gid)
            target_gid = opt_gid;
        config.use_id_override = true;
        config.write_id_override = (custom_uid || custom_gid);
        config.uid_override = target_uid;
        config.gid_override = target_gid;
    }

    printf("====================================================\n");
    printf(" ext4mac: %s filesystem detected\n", probe_info.fs_type_name);
    printf(" Volume : %s\n", volname);
    printf(" UUID   : %s\n", probe_info.uuid_str);
    printf(" Size   : %.2f GB\n", (double)probe_info.total_size_bytes / (1024*1024*1024));
    printf(" Mode   : %s\n", config.read_only ? (system_ro ? "Read-Only (system read-only mode)" : "Read-Only") : "Read-Write");
    printf(" Mount  : %s\n", mount_point);
    printf("====================================================\n");

    if (read_only && !probe_info.is_clean) {
        fprintf(stderr,
                "ext4mac: WARNING: filesystem was not unmounted cleanly "
                "(dirty superblock). Journal recovery will NOT run in "
                "read-only mode; run a full read-write mount with e2fsck "
                "before writing to this volume.\n");
    }

    /* Record PID and mount point inside the lock file for ext4ctl status. */
    if (ftruncate(lock_fd, 0) == 0 && lseek(lock_fd, 0, SEEK_SET) == 0)
        dprintf(lock_fd, "%d\t%s\n", (int)getpid(), mount_point);

    int ret = ext4_fuse_main(&config, argc, argv);
    close(lock_fd);
    if (created_mount_point) {
        rmdir(mount_point);
    }
    free(allocated_volname);
    return ret;
}

