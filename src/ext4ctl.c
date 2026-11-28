/**
 * @file  ext4ctl.c
 * @brief Management and diagnostics CLI for the macOS ext2/3/4 driver.
 */

#include "ext4_probe.h"
#include "ext4_mode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/mount.h>

static void usage(void)
{
    printf("ext4ctl - ext4mac management and diagnostics\n\n");
    printf("Usage: ext4ctl <command> [options]\n\n");
    printf("Commands:\n");
    printf("  status           Show mounted ext4 volumes (mount point, mode, PID)\n");
    printf("  mode             Show active installation mode (Read & Write or Read-Only)\n");
    printf("  eject <mnt|--all> [--force]  Flush and unmount ext4 volume(s)\n");
    printf("  doctor           Check the installation health (FUSE, binaries, daemon)\n");
    printf("  --help           Show this help\n");
}

static bool is_ext4mac_mount(const struct statfs *m)
{
    return strncmp(m->f_mntfromname, "ext4mac:", 8) == 0 ||
           strncmp(m->f_fstypename, "ext4", 4) == 0;
}

static pid_t find_mount_pid_in_dir(const char *dir, const char *mntonname)
{
    DIR *d = opendir(dir);
    if (!d)
        return -1;

    struct dirent *de;
    pid_t found = -1;
    while ((de = readdir(d)) != NULL) {
        size_t nlen = strlen(de->d_name);
        if (strncmp(de->d_name, "ext4mac.", 8) != 0 ||
            nlen < 14 || strcmp(de->d_name + nlen - 5, ".lock") != 0)
            continue;

        char lp[1024];
        snprintf(lp, sizeof(lp), "%s/%s", dir, de->d_name);
        FILE *f = fopen(lp, "r");
        if (!f)
            continue;
        long pid_l = 0;
        char mp[1024];
        if (fscanf(f, "%ld\t%1023[^\n]", &pid_l, mp) == 2 &&
            strcmp(mp, mntonname) == 0 && pid_l > 0) {
            pid_t p = (pid_t)pid_l;
            if (kill(p, 0) == 0 || errno == EPERM)
                found = p;
        }
        fclose(f);
        if (found > 0)
            break;
    }
    closedir(d);
    return found;
}

static pid_t find_mount_pid(const char *mntonname)
{
    pid_t p = find_mount_pid_in_dir("/var/run", mntonname);
    if (p > 0)
        return p;
    return find_mount_pid_in_dir("/tmp", mntonname);
}

static int cmd_mode(void)
{
    ext4_install_mode_t mode = ext4_install_mode_get();
    printf("Install mode: %s\n", ext4_install_mode_name(mode));
    printf("Config file : %s\n", ext4_install_mode_config_path());
    printf("To change mode, re-run: sudo ./install.sh\n");
    return 0;
}

static int cmd_status(void)
{
    struct statfs *mnts = NULL;
    int count = getmntinfo(&mnts, MNT_NOWAIT);
    int shown = 0;

    printf("Install mode: %s\n", ext4_install_mode_name(ext4_install_mode_get()));
    printf("Mounted ext4 volumes:\n");
    for (int i = 0; i < count; i++) {
        if (!is_ext4mac_mount(&mnts[i]))
            continue;

        const char *mode = (mnts[i].f_flags & MNT_RDONLY) ? "ro" : "rw";
        pid_t pid = find_mount_pid(mnts[i].f_mntonname);
        char pidbuf[32];
        if (pid > 0)
            snprintf(pidbuf, sizeof(pidbuf), "%d", (int)pid);
        else
            snprintf(pidbuf, sizeof(pidbuf), "-");

        printf("  %-30s  mode=%-2s  pid=%-7s  type=%-8s  from=%s\n",
               mnts[i].f_mntonname, mode, pidbuf, mnts[i].f_fstypename,
               mnts[i].f_mntfromname);
        shown++;
    }

    if (!shown)
        printf("  (none)\n");

    return 0;
}

static int eject_one(const char *mountpoint, bool force)
{
    /* Flush filesystem buffers through the OS before unmounting. */
    sync();

    if (unmount(mountpoint, force ? MNT_FORCE : 0) == 0) {
        printf("ext4ctl: ejected %s\n", mountpoint);
        return 0;
    }

    fprintf(stderr, "ext4ctl: failed to eject %s: %s\n",
            mountpoint, strerror(errno));
    return 1;
}

static int cmd_eject(int argc, char **argv)
{
    bool force = false;
    const char *target = NULL;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0)
            force = true;
        else if (!target)
            target = argv[i];
    }

    if (!target) {
        fprintf(stderr, "ext4ctl: eject requires a mount point or --all\n");
        return 1;
    }

    if (strcmp(target, "--all") == 0) {
        struct statfs *mnts = NULL;
        int count = getmntinfo(&mnts, MNT_NOWAIT);
        int rc = 0;
        for (int i = 0; i < count; i++) {
            if (is_ext4mac_mount(&mnts[i]))
                rc |= eject_one(mnts[i].f_mntonname, force);
        }
        return rc;
    }

    return eject_one(target, force);
}

static void check(const char *what, bool ok, bool critical, const char *detail)
{
    const char *tag = ok ? "PASS" : (critical ? "FAIL" : "WARN");
    printf("  [%s] %s%s%s\n", tag, what,
           detail && detail[0] ? " - " : "", detail ? detail : "");
}

static bool file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int cmd_doctor(void)
{
    bool ok = true;
    ext4_install_mode_t mode = ext4_install_mode_get();

    printf("ext4mac doctor:\n");

    char mode_detail[512];
    if (mode == EXT4_INSTALL_MODE_RO) {
        snprintf(mode_detail, sizeof(mode_detail), "Read-Only (%s)",
                 ext4_install_mode_config_path());
    } else {
        snprintf(mode_detail, sizeof(mode_detail), "Read & Write");
    }
    check("Install mode", true, false, mode_detail);

    bool fuse = file_exists("/usr/local/lib/libfuse-t.dylib") ||
                file_exists("/opt/homebrew/lib/libfuse-t.dylib") ||
                file_exists("/usr/local/lib/libfuse.2.dylib") ||
                file_exists("/opt/homebrew/lib/libfuse.2.dylib") ||
                file_exists("/usr/local/lib/libosxfuse.2.dylib") ||
                file_exists("/opt/homebrew/lib/libosxfuse.2.dylib");
    check("FUSE runtime available (FUSE-T or macFUSE)", fuse, true,
          fuse ? NULL : "install with: brew install --cask fuse-t");
    if (!fuse)
        ok = false;

    bool mount = file_exists("/usr/local/bin/mount_ext4");
    check("/usr/local/bin/mount_ext4 present", mount, true, NULL);
    if (!mount)
        ok = false;

    bool automount = file_exists("/usr/local/bin/ext4-automount");
    check("/usr/local/bin/ext4-automount present", automount, true, NULL);
    if (!automount)
        ok = false;

    bool util = file_exists("/usr/local/bin/ext4.util");
    check("/usr/local/bin/ext4.util present", util, true, NULL);
    if (!util)
        ok = false;

    bool newfs = file_exists("/usr/local/bin/newfs_ext4");
    if (mode == EXT4_INSTALL_MODE_RO) {
        check("/usr/local/bin/newfs_ext4 disabled in read-only mode", !newfs, false,
              newfs ? "present on disk (blocked at runtime by read-only mode)"
                    : "disabled in read-only mode");
    } else {
        check("/usr/local/bin/newfs_ext4 present", newfs, false, NULL);
    }

    bool fsbundle = file_exists("/Library/Filesystems/ext4.fs/Contents/Info.plist");
    check("ext4.fs filesystem bundle installed", fsbundle, true, NULL);
    if (!fsbundle)
        ok = false;

    bool daemon = file_exists("/Library/LaunchDaemons/com.ext4mac.automount.plist");
    check("com.ext4mac.automount LaunchDaemon installed", daemon, false, NULL);

    bool loaded = (system("launchctl print system/com.ext4mac.automount >/dev/null 2>&1") == 0);
    check("com.ext4mac.automount LaunchDaemon loaded", loaded, false,
          loaded ? NULL : "run: sudo launchctl bootstrap system /Library/LaunchDaemons/com.ext4mac.automount.plist");

    bool e2fsck = file_exists("/opt/homebrew/opt/e2fsprogs/sbin/e2fsck") ||
                  file_exists("/usr/local/opt/e2fsprogs/sbin/e2fsck") ||
                  file_exists("/usr/local/sbin/e2fsck") ||
                  file_exists("/opt/homebrew/sbin/e2fsck") ||
                  file_exists("/sbin/fsck.ext4");
    check("e2fsck available (optional, for repair)", e2fsck, false, NULL);

    printf("Result: %s\n", ok ? "system looks healthy" :
           "issues found (see failures/warnings above)");
    return ok ? 0 : 3;
}

int main(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "help") == 0) {
        usage();
        return argc < 2 ? 1 : 0;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "status") == 0)
        return cmd_status();
    if (strcmp(cmd, "mode") == 0)
        return cmd_mode();
    if (strcmp(cmd, "doctor") == 0)
        return cmd_doctor();
    if (strcmp(cmd, "eject") == 0)
        return cmd_eject(argc - 2, argv + 2);

    fprintf(stderr, "ext4ctl: unknown command '%s'\n\n", cmd);
    usage();
    return 1;
}
