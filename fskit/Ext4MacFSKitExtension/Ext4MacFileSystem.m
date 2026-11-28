/**
 * @file  Ext4MacFileSystem.m
 * @brief FSUnaryFileSystem implementation backed by shared ext4_core + ext4_probe.
 */

#import "Ext4MacFileSystem.h"
#import "Ext4MacVolume.h"
#include "ext4_probe.h"

#include <string.h>

static NSMapTable<FSBlockDeviceResource *, NSValue *> *g_core_map;

static void ensure_map(void)
{
    if (!g_core_map) {
        g_core_map = [NSMapTable strongToStrongObjectsMapTable];
    }
}

ext4_core_t *Ext4MacCoreForResource(FSBlockDeviceResource *resource)
{
    @synchronized([Ext4MacFileSystem class]) {
        ensure_map();
        NSValue *v = [g_core_map objectForKey:resource];
        return v ? (ext4_core_t *)v.pointerValue : NULL;
    }
}

void Ext4MacSetCoreForResource(FSBlockDeviceResource *resource, ext4_core_t *core)
{
    @synchronized([Ext4MacFileSystem class]) {
        ensure_map();
        if (core)
            [g_core_map setObject:[NSValue valueWithPointer:core] forKey:resource];
        else
            [g_core_map removeObjectForKey:resource];
    }
}

static int fs_resource_read(void *ctx, void *buf, uint64_t offset, size_t len)
{
    FSBlockDeviceResource *res = (__bridge FSBlockDeviceResource *)ctx;
    NSError *err = nil;
    size_t done = 0;
    while (done < len) {
        size_t n = [res readInto:(uint8_t *)buf + done
                      startingAt:(off_t)(offset + done)
                          length:len - done
                           error:&err];
        if (err || n == 0)
            return -1;
        done += n;
    }
    return 0;
}

static int fs_resource_write(void *ctx, const void *buf, uint64_t offset,
                             size_t len)
{
    FSBlockDeviceResource *res = (__bridge FSBlockDeviceResource *)ctx;
    NSError *err = nil;
    size_t done = 0;
    while (done < len) {
        size_t n = [res writeFrom:(void *)((const uint8_t *)buf + done)
                       startingAt:(off_t)(offset + done)
                           length:len - done
                            error:&err];
        if (err || n == 0)
            return -1;
        done += n;
    }
    return 0;
}

static NSError *posix_error(int code)
{
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
}

@implementation Ext4MacFileSystem

+ (FSProbeResult *)probeSuperblockBytes:(const uint8_t *)sb1024
{
    if (!sb1024)
        return [FSProbeResult notRecognizedProbeResult];

    ext4_probe_info_t info;
    if (ext4_probe_buffer(sb1024, &info) != 0)
        return [FSProbeResult notRecognizedProbeResult];

    NSString *name = @"";
    if (info.volume_name[0] != '\0') {
        NSString *parsed = [NSString stringWithUTF8String:info.volume_name];
        if (parsed)
            name = parsed;
    }

    NSUUID *uuid = [[NSUUID alloc] initWithUUIDBytes:info.uuid_raw];
    FSContainerIdentifier *cid = [[FSContainerIdentifier alloc] initWithUUID:uuid];

    bool req_ro = false;
    if (!ext4_probe_check_support(&info, &req_ro, NULL, 0))
        return [FSProbeResult recognizedProbeResultWithName:name containerID:cid];

    if (req_ro)
        return [FSProbeResult usableButLimitedProbeResultWithName:name containerID:cid];

    return [FSProbeResult usableProbeResultWithName:name containerID:cid];
}

- (void)probeResource:(FSResource *)resource
        replyHandler:(void (^)(FSProbeResult *_Nullable result,
                              NSError *_Nullable error))reply
{
    if (![resource isKindOfClass:[FSBlockDeviceResource class]]) {
        reply([FSProbeResult notRecognizedProbeResult], nil);
        return;
    }

    FSBlockDeviceResource *bd = (FSBlockDeviceResource *)resource;
    NSError *err = nil;

    size_t bsz = (size_t)bd.blockSize;
    if (bsz == 0 || bsz > 65536 || bd.blockCount == 0) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    size_t need = 2048;
    size_t rlen = ((need + bsz - 1) / bsz) * bsz;
    uint8_t *buf = malloc(rlen);
    if (!buf) {
        reply(nil, posix_error(ENOMEM));
        return;
    }
    size_t got = [bd readInto:buf startingAt:0 length:rlen error:&err];
    if (got < need || err) {
        free(buf);
        reply(nil, posix_error(EIO));
        return;
    }

    FSProbeResult *res = [Ext4MacFileSystem probeSuperblockBytes:buf + 1024];
    free(buf);
    reply(res, nil);
}

- (void)loadResource:(FSResource *)resource
             options:(FSTaskOptions *)options
        replyHandler:(void (^)(FSVolume *_Nullable volume,
                               NSError *_Nullable error))reply
{
    if (![resource isKindOfClass:[FSBlockDeviceResource class]]) {
        reply(nil, posix_error(ENOTSUP));
        return;
    }

    BOOL optReadOnly = NO;
    for (NSString *opt in options.taskOptions) {
        if ([opt isEqualToString:@"-r"] || [opt isEqualToString:@"--rdonly"] ||
            [opt isEqualToString:@"ro"]) {
            optReadOnly = YES;
        }
    }

    FSBlockDeviceResource *bd = (FSBlockDeviceResource *)resource;
    ext4_core_io_t io = {
        .ctx = (__bridge void *)bd,
        .read = fs_resource_read,
        .write = fs_resource_write,
        .sync = NULL,
    };

    ext4_core_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.read_only = !bd.writable || optReadOnly;
    opts.enable_flush_thread = !opts.read_only;

    char errbuf[256] = {0};
    ext4_core_t *core = ext4_core_mount_io_opts(&io,
                                                (uint32_t)bd.blockSize,
                                                bd.blockCount, &opts,
                                                errbuf, sizeof(errbuf));
    if (!core) {
        reply(nil, posix_error(EIO));
        return;
    }

    Ext4MacSetCoreForResource(bd, core);
    self.containerStatus = FSContainerStatus.ready;

    NSString *name = [NSString stringWithUTF8String:ext4_core_volume_name(core)];
    if (!name || name.length == 0)
        name = @"EXT4";

    const uint8_t *raw_uuid = ext4_core_uuid(core);
    NSUUID *nsUuid = raw_uuid ? [[NSUUID alloc] initWithUUIDBytes:raw_uuid] : [NSUUID UUID];
    FSVolumeIdentifier *vid = [[FSVolumeIdentifier alloc] initWithUUID:nsUuid];

    Ext4MacVolume *volume = [[Ext4MacVolume alloc] initWithVolumeID:vid
                                                  volumeName:[FSFileName nameWithString:name]
                                                        core:core
                                                    resource:bd];
    reply(volume, nil);
}

- (void)unloadResource:(FSResource *)resource
               options:(FSTaskOptions *)options
          replyHandler:(void (^)(NSError *_Nullable error))reply
{
    (void)options;

    if ([resource isKindOfClass:[FSBlockDeviceResource class]]) {
        FSBlockDeviceResource *bd = (FSBlockDeviceResource *)resource;
        ext4_core_t *core = Ext4MacCoreForResource(bd);
        if (core) {
            ext4_core_unmount(core);
            Ext4MacSetCoreForResource(bd, NULL);
        }
    }
    reply(nil);
}

@end
