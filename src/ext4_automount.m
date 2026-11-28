/**
 * @file  ext4_automount.m
 * @brief macOS DiskArbitration background daemon for automatic ext2/3/4 mounting.
 *        Watches for newly connected SD cards, USB drives, and partitions,
 *        and mounts them directly in Finder.
 */

#import <Foundation/Foundation.h>
#import <DiskArbitration/DiskArbitration.h>
#include <os/log.h>
#include <dispatch/dispatch.h>
#include "ext4_probe.h"
#include "ext4_mode.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mount.h>

static os_log_t g_log = NULL;

#define ALOG(fmt, ...) os_log(g_log, fmt, ##__VA_ARGS__)

static DASessionRef g_session = NULL;
static BOOL g_force_read_only = NO;
static NSMutableDictionary<NSString *, NSDictionary *> *g_active_mounts = nil;
static NSMutableSet<NSString *> *g_probing_disks = nil;

static NSString *sanitize_mount_dirname(NSString *label)
{
    if (!label || label.length == 0) {
        return @"EXT4";
    }
    NSString *s = label;
    while ([s hasPrefix:@"/"]) {
        s = [s substringFromIndex:1];
    }
    s = [s stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    if (s.length == 0 || [s isEqualToString:@"."] || [s isEqualToString:@".."]) {
        return @"EXT4";
    }
    return s;
}

static bool path_is_mounted(NSString *mountPoint)
{
    struct statfs *mnts = NULL;
    int count = getmntinfo(&mnts, MNT_NOWAIT);
    const char *path = mountPoint.fileSystemRepresentation;
    if (!path) return false;
    for (int i = 0; i < count; i++) {
        if (strcmp(mnts[i].f_mntonname, path) == 0) {
            return true;
        }
    }
    return false;
}

static void clean_mountpoint(NSString *mountPoint)
{
    if (!mountPoint || mountPoint.length == 0) return;
    /* Only remove empty, unmounted directories; rmdir() fails on non-empty. */
    if (path_is_mounted(mountPoint)) return;
    rmdir(mountPoint.fileSystemRepresentation);
}

static void diskAppearedCallback(DADiskRef disk, void *context)
{
    (void)context;
    const char *bsdName = DADiskGetBSDName(disk);
    if (!bsdName) return;

    NSString *bsdStr = [NSString stringWithUTF8String:bsdName];
    if (g_active_mounts[bsdStr] || [g_probing_disks containsObject:bsdStr]) {
        /* Already mounted or currently being probed */
        return;
    }

    CFDictionaryRef desc = DADiskCopyDescription(disk);
    if (!desc) return;

    NSDictionary *dict = (__bridge_transfer NSDictionary *)desc;

    /* Check if already mounted by macOS or FUSE */
    CFURLRef volURL = (CFURLRef)CFDictionaryGetValue((CFDictionaryRef)dict, kDADiskDescriptionVolumePathKey);
    if (volURL) {
        return;
    }

    /* Skip whole disks if they contain a partition scheme */
    NSNumber *isWhole = dict[(NSString *)kDADiskDescriptionMediaWholeKey];
    NSString *mediaContent = dict[(NSString *)kDADiskDescriptionMediaContentKey];
    if (isWhole && [isWhole boolValue]) {
        if (mediaContent && ([mediaContent containsString:@"partition"] || [mediaContent containsString:@"Scheme"])) {
            return;
        }
    }

    NSString *mediaName = dict[(NSString *)kDADiskDescriptionMediaNameKey];
    NSNumber *isWritable = dict[(NSString *)kDADiskDescriptionMediaWritableKey];
    BOOL readOnly = g_force_read_only || ext4_install_mode_is_read_only() ||
                    (isWritable != nil && ![isWritable boolValue]);

    [g_probing_disks addObject:bsdStr];

    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        ALOG("[ext4-automount] Probing device /dev/%@ ...", bsdStr);

        char devPath[128];
        snprintf(devPath, sizeof(devPath), "/dev/%s", bsdStr.UTF8String);

        ext4_probe_info_t info;
        int ret = -1;
        for (int retry = 0; retry < 4; retry++) {
            ret = ext4_probe_device(devPath, &info);
            if (ret == 0 || ret == -ENODATA) {
                break;
            }
            usleep(250000); /* 250ms delay for diskarbitrationd to release exclusive locks */
        }

        dispatch_async(dispatch_get_main_queue(), ^{
            if (![g_probing_disks containsObject:bsdStr]) {
                /* Disk disappeared while probing */
                return;
            }
            [g_probing_disks removeObject:bsdStr];

            if (ret != 0) {
                if (ret != -ENODATA) {
                    ALOG("[ext4-automount] Probe failed on /dev/%@ (code %d)", bsdStr, ret);
                }
                return;
            }

            if (g_active_mounts[bsdStr]) {
                return;
            }

            ALOG("[ext4-automount] Detected %s filesystem on /dev/%@ (Label: %s, UUID: %s)",
                  info.fs_type_name, bsdStr, info.volume_name, info.uuid_str);

            /* Stand down if something (e.g. ext4.fs via diskarbitrationd)
             * mounted this device while we were probing it. */
            char devPathC[128];
            snprintf(devPathC, sizeof(devPathC), "/dev/%s", bsdStr.UTF8String);
            struct statfs *mnts = NULL;
            int mnt_count = getmntinfo(&mnts, MNT_NOWAIT);
            for (int i = 0; i < mnt_count; i++) {
                if (strcmp(mnts[i].f_mntfromname, devPathC) == 0) {
                    ALOG("[ext4-automount] /dev/%@ was mounted at %s during probe; standing down",
                          bsdStr, mnts[i].f_mntonname);
                    return;
                }
            }

            DADiskRef recheck = DADiskCreateFromBSDName(kCFAllocatorDefault, g_session,
                                                        bsdStr.UTF8String);
            if (recheck) {
                CFDictionaryRef desc2 = DADiskCopyDescription(recheck);
                if (desc2) {
                    CFURLRef vol2 = (CFURLRef)CFDictionaryGetValue(
                        desc2, kDADiskDescriptionVolumePathKey);
                    if (vol2) {
                        ALOG("[ext4-automount] /dev/%@ already has a volume path; standing down",
                              bsdStr);
                        CFRelease(desc2);
                        CFRelease(recheck);
                        return;
                    }
                    CFRelease(desc2);
                }
                CFRelease(recheck);
            }

            NSString *label = [NSString stringWithUTF8String:info.volume_name];
            if (!label || label.length == 0 || [label isEqualToString:@"00000000"]) {
                if (mediaName && mediaName.length > 0) {
                    label = mediaName;
                } else {
                    label = [NSString stringWithFormat:@"EXT4_%@", bsdStr];
                }
            }

            /* Generate unique sanitized mountpoint under /Volumes */
            NSString *dirName = sanitize_mount_dirname(label);
            NSFileManager *fm = [NSFileManager defaultManager];
            NSString *mountPoint = [NSString stringWithFormat:@"/Volumes/%@", dirName];
            int counter = 1;
            while ([fm fileExistsAtPath:mountPoint]) {
                mountPoint = [NSString stringWithFormat:@"/Volumes/%@ %d", dirName, counter++];
            }

            NSError *err = nil;
            if (![fm createDirectoryAtPath:mountPoint withIntermediateDirectories:YES attributes:nil error:&err]) {
                ALOG("[ext4-automount] Failed to create mountpoint %@: %@", mountPoint, err);
                return;
            }

            /* Locate mount_ext4 binary */
            NSString *mountExt4Path = [[NSBundle mainBundle] executablePath];
            mountExt4Path = [mountExt4Path stringByDeletingLastPathComponent];
            mountExt4Path = [mountExt4Path stringByAppendingPathComponent:@"mount_ext4"];

            if (![fm fileExistsAtPath:mountExt4Path]) {
                mountExt4Path = @"/usr/local/bin/mount_ext4";
            }
            if (![fm fileExistsAtPath:mountExt4Path]) {
                mountExt4Path = @"/opt/homebrew/bin/mount_ext4";
            }

            /* Spawn mount_ext4 in foreground mode (-f) so task tracks the running process */
            NSTask *task = [[NSTask alloc] init];
            task.executableURL = [NSURL fileURLWithPath:mountExt4Path];
            NSMutableArray<NSString *> *args = [NSMutableArray array];
            if (readOnly) {
                [args addObject:@"-r"];
            }
            [args addObject:@"-f"];
            [args addObject:@"--volname"];
            [args addObject:label];
            [args addObject:@"--"];
            [args addObject:[NSString stringWithFormat:@"/dev/%@", bsdStr]];
            [args addObject:mountPoint];
            task.arguments = args;

            task.terminationHandler = ^(NSTask *t) {
                pid_t exitedPid = t.processIdentifier;
                dispatch_async(dispatch_get_main_queue(), ^{
                    NSDictionary *entry = g_active_mounts[bsdStr];
                    if (entry && [entry[@"pid"] intValue] == exitedPid) {
                        NSString *mp = entry[@"mountPoint"];
                        [g_active_mounts removeObjectForKey:bsdStr];
                        if (mp) {
                            clean_mountpoint(mp);
                        }
                    }
                });
            };

            NSError *launchErr = nil;
            if (![task launchAndReturnError:&launchErr]) {
                ALOG("[ext4-automount] Failed to launch mount_ext4: %@", launchErr);
                clean_mountpoint(mountPoint);
                return;
            }

            g_active_mounts[bsdStr] = @{
                @"pid": @(task.processIdentifier),
                @"mountPoint": mountPoint
            };
            ALOG("[ext4-automount] Successfully mounted /dev/%@ to %@ (PID %d, %s)",
                  bsdStr, mountPoint, task.processIdentifier, readOnly ? "read-only" : "read-write");
        });
    });
}

static void diskDisappearedCallback(DADiskRef disk, void *context)
{
    (void)context;
    const char *bsdName = DADiskGetBSDName(disk);
    if (!bsdName) return;

    NSString *bsdStr = [NSString stringWithUTF8String:bsdName];
    [g_probing_disks removeObject:bsdStr];

    NSDictionary *entry = g_active_mounts[bsdStr];
    if (entry) {
        pid_t pid = [entry[@"pid"] intValue];
        NSString *mountPoint = entry[@"mountPoint"];
        ALOG("[ext4-automount] Device /dev/%@ disappeared. Force-unmounting %@ and terminating driver PID %d...",
              bsdStr, mountPoint, pid);
        [g_active_mounts removeObjectForKey:bsdStr];

        dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
            if (mountPoint && mountPoint.length > 0) {
                if (unmount(mountPoint.fileSystemRepresentation, MNT_FORCE) != 0) {
                    if (errno != EINVAL && errno != ENOENT) {
                        NSTask *umountTask = [[NSTask alloc] init];
                        umountTask.executableURL = [NSURL fileURLWithPath:@"/sbin/umount"];
                        umountTask.arguments = @[@"-f", mountPoint];
                        if ([umountTask launchAndReturnError:nil]) {
                            [umountTask waitUntilExit];
                        }
                    }
                }
            }

            if (pid > 0) {
                kill(pid, SIGTERM);
                for (int i = 0; i < 10; i++) {
                    if (kill(pid, 0) != 0 && errno == ESRCH) {
                        break;
                    }
                    usleep(100000);
                }
                if (kill(pid, 0) == 0) {
                    kill(pid, SIGKILL);
                }
            }

            if (mountPoint) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    clean_mountpoint(mountPoint);
                });
            }
        });
    }
}

static void shutdown_daemon(void)
{
    static bool shutting_down = false;
    if (shutting_down)
        return;
    shutting_down = true;

    ALOG("[ext4-automount] Shutting down: unmounting %lu active mount(s)...",
          (unsigned long)g_active_mounts.count);

    for (NSString *bsd in [g_active_mounts.allKeys copy]) {
        NSDictionary *entry = g_active_mounts[bsd];
        NSString *mp = entry[@"mountPoint"];
        pid_t pid = [entry[@"pid"] intValue];

        if (mp && mp.length > 0) {
            if (unmount(mp.fileSystemRepresentation, 0) != 0)
                (void)unmount(mp.fileSystemRepresentation, MNT_FORCE);
        }
        if (pid > 0) {
            kill(pid, SIGTERM);
            for (int i = 0; i < 20; i++) {
                if (kill(pid, 0) != 0 && errno == ESRCH)
                    break;
                usleep(100000);
            }
            if (kill(pid, 0) == 0)
                kill(pid, SIGKILL);
        }
        if (mp)
            clean_mountpoint(mp);
        [g_active_mounts removeObjectForKey:bsd];
    }

    CFRunLoopStop(CFRunLoopGetMain());
}

int main(int argc, const char * argv[])
{
    @autoreleasepool {
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-r") == 0 ||
                strcmp(argv[i], "--ro") == 0 ||
                strcmp(argv[i], "--read-only") == 0) {
                g_force_read_only = YES;
            }
        }

        g_log = os_log_create("com.ext4mac.automount", "daemon");
        ALOG("[ext4-automount] Starting macOS ext4 auto-mount service (mode: %s)...",
             (g_force_read_only || ext4_install_mode_is_read_only()) ? "Read-Only" : "Read & Write");

        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        dispatch_source_t sigterm = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
            dispatch_get_main_queue());
        dispatch_source_t sigint = dispatch_source_create(
            DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0,
            dispatch_get_main_queue());
        dispatch_source_set_event_handler(sigterm, ^{ shutdown_daemon(); });
        dispatch_source_set_event_handler(sigint, ^{ shutdown_daemon(); });
        dispatch_resume(sigterm);
        dispatch_resume(sigint);
        g_active_mounts = [NSMutableDictionary dictionary];
        g_probing_disks = [NSMutableSet set];

        g_session = DASessionCreate(kCFAllocatorDefault);
        if (!g_session) {
            ALOG("[ext4-automount] Failed to create DiskArbitration session.");
            return 1;
        }

        DARegisterDiskAppearedCallback(g_session, NULL, diskAppearedCallback, NULL);
        DARegisterDiskDisappearedCallback(g_session, NULL, diskDisappearedCallback, NULL);

        DASessionScheduleWithRunLoop(g_session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        ALOG("[ext4-automount] Listening for SD card and partition insert events...");

        CFRunLoopRun();

        CFRelease(g_session);
    }
    return 0;
}
