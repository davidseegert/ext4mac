/**
 * @file  test_fskit_volume.m
 * @brief In-process functional test for Ext4MacFileSystem + Ext4MacVolume + Ext4MacItem.
 */

#import <Foundation/Foundation.h>
#import <FSKit/FSKit.h>

#import "Ext4MacFileSystem.h"
#import "Ext4MacVolume.h"
#import "Ext4MacItem.h"
#include "ext4_core.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

@interface MockDataBuffer : NSObject
@property (nonatomic, strong) NSMutableData *storage;
- (instancetype)initWithLength:(NSUInteger)len;
- (NSUInteger)length;
- (void *)mutableBytes;
@end

@implementation MockDataBuffer
- (instancetype)initWithLength:(NSUInteger)len
{
    self = [super init];
    if (self) {
        _storage = [NSMutableData dataWithLength:len];
    }
    return self;
}
- (NSUInteger)length { return self.storage.length; }
- (void *)mutableBytes { return self.storage.mutableBytes; }
@end

@interface MockDirPacker : NSObject
@property (nonatomic, strong) NSMutableArray<NSString *> *names;
@property (nonatomic, strong) NSMutableArray<NSNumber *> *types;
@property (nonatomic, strong) NSMutableArray<FSItemAttributes *> *attrs;
@property (nonatomic, assign) NSUInteger maxPerBatch;
@property (nonatomic, assign) NSUInteger batchCount;
@property (nonatomic, assign) FSDirectoryCookie lastCookie;
@end

@implementation MockDirPacker
- (instancetype)initWithMaxPerBatch:(NSUInteger)maxBatch
{
    self = [super init];
    if (self) {
        _names = [NSMutableArray array];
        _types = [NSMutableArray array];
        _attrs = [NSMutableArray array];
        _maxPerBatch = maxBatch;
    }
    return self;
}
- (BOOL)packEntryWithName:(FSFileName *)name
                 itemType:(FSItemType)itemType
                   itemID:(FSItemID)itemID
               nextCookie:(FSDirectoryCookie)nextCookie
               attributes:(FSItemAttributes *_Nullable)attributes
{
    (void)itemID;
    if (self.maxPerBatch > 0 && self.batchCount >= self.maxPerBatch)
        return NO;
    self.batchCount++;
    self.lastCookie = nextCookie;
    [self.names addObject:(name.string ?: @"")];
    [self.types addObject:@(itemType)];
    [self.attrs addObject:(attributes ?: (id)[NSNull null])];
    return YES;
}
@end

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "Usage: %s <ext4_image>\n", argv[0]);
            return 1;
        }
        const char *imgPath = argv[1];
        printf("[test_fskit_volume] Testing FSKit extension on: %s\n", imgPath);

        /* 1. Probe buffer tests */
        {
            uint8_t sb[1024];
            FILE *fp = fopen(imgPath, "rb");
            assert(fp != NULL);
            assert(fseek(fp, 1024, SEEK_SET) == 0);
            assert(fread(sb, 1, sizeof(sb), fp) == sizeof(sb));
            fclose(fp);

            FSProbeResult *res = [Ext4MacFileSystem probeSuperblockBytes:sb];
            assert(res.result == FSMatchResultUsable);
            assert([res.name isEqualToString:@"FSKITVOL"]);
            assert(res.containerID != nil);

            uint8_t bad[1024];
            memset(bad, 0, sizeof(bad));
            assert([Ext4MacFileSystem probeSuperblockBytes:bad].result == FSMatchResultNotRecognized);

            uint8_t ro[1024];
            memcpy(ro, sb, sizeof(ro));
            ro[101] |= 0x01; /* RO_COMPAT QUOTA (0x0100) */
            assert([Ext4MacFileSystem probeSuperblockBytes:ro].result == FSMatchResultUsableButLimited);

            uint8_t inc[1024];
            memcpy(inc, sb, sizeof(inc));
            inc[98] |= 0x01; /* INCOMPAT ENCRYPT (0x10000) */
            assert([Ext4MacFileSystem probeSuperblockBytes:inc].result == FSMatchResultRecognized);
        }

        /* 2. Mount via ext4_core + create Ext4MacVolume */
        char errbuf[256] = {0};
        ext4_core_t *core = ext4_core_mount_path(imgPath, false, errbuf, sizeof(errbuf));
        assert(core != NULL);

        const uint8_t *rawUUID = ext4_core_uuid(core);
        assert(rawUUID != NULL);
        NSUUID *nsUUID = [[NSUUID alloc] initWithUUIDBytes:rawUUID];
        FSVolumeIdentifier *vid = [[FSVolumeIdentifier alloc] initWithUUID:nsUUID];
        Ext4MacVolume *vol = [[Ext4MacVolume alloc] initWithVolumeID:vid
                                                    volumeName:[FSFileName nameWithString:@"FSKITVOL"]
                                                          core:core
                                                      resource:nil];
        assert(vol != nil);

        FSVolumeSupportedCapabilities *caps = vol.supportedVolumeCapabilities;
        assert(caps.supportsPersistentObjectIDs);
        assert(caps.supportsSymbolicLinks);
        assert(caps.supportsHardLinks);
        assert(caps.supportsSparseFiles);
        assert(caps.caseFormat == FSVolumeCaseFormatSensitive);

        FSStatFSResult *sfs = vol.volumeStatistics;
        assert(sfs.totalBlocks > 0 && sfs.freeBlocks <= sfs.totalBlocks);

        /* 3. Activate volume & get root item */
        __block Ext4MacItem *rootItem = nil;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnonnull"
        [vol activateWithOptions:nil replyHandler:^(FSItem *r, NSError *e) {
            assert(e == nil && [r isKindOfClass:[Ext4MacItem class]]);
            rootItem = (Ext4MacItem *)r;
        }];
#pragma clang diagnostic pop
        assert(rootItem != nil && rootItem.inode == 2);

        /* 4. Create directory & file, set/get attributes */
        FSItemSetAttributesRequest *dirReq = [[FSItemSetAttributesRequest alloc] init];
        dirReq.mode = 0755;
        __block Ext4MacItem *subDir = nil;
        [vol createItemNamed:[FSFileName nameWithString:@"fskit_dir"]
                        type:FSItemTypeDirectory
                 inDirectory:rootItem
                  attributes:dirReq
                replyHandler:^(FSItem *it, FSFileName *nm, NSError *e) {
            assert(e == nil && [nm.string isEqualToString:@"fskit_dir"]);
            subDir = (Ext4MacItem *)it;
        }];
        assert(subDir != nil);

        FSItemSetAttributesRequest *fileReq = [[FSItemSetAttributesRequest alloc] init];
        fileReq.mode = 0644;
        __block Ext4MacItem *fileA = nil;
        [vol createItemNamed:[FSFileName nameWithString:@"alpha.txt"]
                        type:FSItemTypeFile
                 inDirectory:subDir
                  attributes:fileReq
                replyHandler:^(FSItem *it, FSFileName *nm, NSError *e) {
            assert(e == nil && [nm.string isEqualToString:@"alpha.txt"]);
            fileA = (Ext4MacItem *)it;
        }];
        assert(fileA != nil);

        /* 5. Open, write, rename-while-open, write again via inode, close, read */
        [vol openItem:fileA withModes:(FSVolumeOpenModesRead | FSVolumeOpenModesWrite)
         replyHandler:^(NSError *e) { assert(e == nil); }];

        NSData *part1 = [@"hello-" dataUsingEncoding:NSUTF8StringEncoding];
        [vol writeContents:part1 toFile:fileA atOffset:0
              replyHandler:^(size_t written, NSError *e) {
            assert(e == nil && written == part1.length);
        }];

        [vol renameItem:fileA
            inDirectory:subDir
                  named:[FSFileName nameWithString:@"alpha.txt"]
              toNewName:[FSFileName nameWithString:@"beta.txt"]
            inDirectory:subDir
               overItem:nil
           replyHandler:^(FSFileName *newName, NSError *e) {
            assert(e == nil && [newName.string isEqualToString:@"beta.txt"]);
        }];

        NSData *part2 = [@"fskit!" dataUsingEncoding:NSUTF8StringEncoding];
        [vol writeContents:part2 toFile:fileA atOffset:6
              replyHandler:^(size_t written, NSError *e) {
            assert(e == nil && written == part2.length);
        }];

        MockDataBuffer *rbuf = [[MockDataBuffer alloc] initWithLength:32];
        [vol readFromFile:fileA offset:0 length:32
               intoBuffer:(FSMutableFileDataBuffer *)rbuf
             replyHandler:^(size_t actuallyRead, NSError *e) {
            assert(e == nil && actuallyRead == 12);
        }];
        assert(memcmp(rbuf.mutableBytes, "hello-fskit!", 12) == 0);

        [vol closeItem:fileA keepingModes:0 replyHandler:^(NSError *e) {
            assert(e == nil);
        }];

        /* Lookup by new name returns the same inode item */
        __block Ext4MacItem *lookedUp = nil;
        [vol lookupItemNamed:[FSFileName nameWithString:@"beta.txt"]
                 inDirectory:subDir
                replyHandler:^(FSItem *it, FSFileName *nm, NSError *e) {
            (void)nm;
            assert(e == nil);
            lookedUp = (Ext4MacItem *)it;
        }];
        assert(lookedUp == fileA);

        /* 6. setAttributes (chmod, chown, size, utimens) */
        FSItemSetAttributesRequest *setReq = [[FSItemSetAttributesRequest alloc] init];
        setReq.mode = 0640;
        setReq.uid = 501;
        setReq.gid = 20;
        setReq.size = 6;
        setReq.modifyTime = (struct timespec){ .tv_sec = 1750000000, .tv_nsec = 123456 };
        [vol setAttributes:setReq onItem:fileA
              replyHandler:^(FSItemAttributes *attrs, NSError *e) {
            assert(e == nil);
            assert((attrs.mode & 0777) == 0640);
            assert(attrs.uid == 501 && attrs.gid == 20);
            assert(attrs.size == 6);
            assert(attrs.modifyTime.tv_sec == 1750000000);
        }];

        /* 7. Xattrs */
        NSData *xval = [@"quarantine-ok" dataUsingEncoding:NSUTF8StringEncoding];
        [vol setXattrNamed:[FSFileName nameWithString:@"com.apple.quarantine"]
                    toData:xval
                    onItem:fileA
                    policy:FSSetXattrPolicyMustCreate
              replyHandler:^(NSError *e) { assert(e == nil); }];

        [vol setXattrNamed:[FSFileName nameWithString:@"com.apple.quarantine"]
                    toData:xval
                    onItem:fileA
                    policy:FSSetXattrPolicyMustCreate
              replyHandler:^(NSError *e) { assert(e != nil && e.code == EEXIST); }];

        [vol getXattrNamed:[FSFileName nameWithString:@"com.apple.quarantine"]
                    ofItem:fileA
              replyHandler:^(NSData *val, NSError *e) {
            assert(e == nil && [val isEqualToData:xval]);
        }];

        [vol listXattrsOfItem:fileA
                 replyHandler:^(NSArray<FSFileName *> *names, NSError *e) {
            assert(e == nil && names.count == 1);
            assert([names[0].string isEqualToString:@"user.com.apple.quarantine"]);
        }];

        [vol setXattrNamed:[FSFileName nameWithString:@"com.apple.quarantine"]
                    toData:nil
                    onItem:fileA
                    policy:FSSetXattrPolicyDelete
              replyHandler:^(NSError *e) { assert(e == nil); }];

        /* 8. Hardlink + Symlink + Directory enumeration (pagination) */
        [vol createLinkToItem:fileA
                        named:[FSFileName nameWithString:@"beta_hard.txt"]
                  inDirectory:subDir
                 replyHandler:^(FSFileName *ln, NSError *e) {
            assert(e == nil && [ln.string isEqualToString:@"beta_hard.txt"]);
        }];

        __block Ext4MacItem *symItem = nil;
        [vol createSymbolicLinkNamed:[FSFileName nameWithString:@"beta_sym"]
                         inDirectory:subDir
                          attributes:[[FSItemSetAttributesRequest alloc] init]
                        linkContents:[FSFileName nameWithString:@"beta.txt"]
                        replyHandler:^(FSItem *it, FSFileName *nm, NSError *e) {
            (void)nm;
            assert(e == nil);
            symItem = (Ext4MacItem *)it;
        }];
        [vol readSymbolicLink:symItem
                 replyHandler:^(FSFileName *contents, NSError *e) {
            assert(e == nil && [contents.string isEqualToString:@"beta.txt"]);
        }];

        /* Paginated enumeration with attributes=nil (1 entry per call) */
        NSMutableArray<NSString *> *enumNames = [NSMutableArray array];
        FSDirectoryCookie cookie = FSDirectoryCookieInitial;
        for (int iter = 0; iter < 16; iter++) {
            MockDirPacker *packer = [[MockDirPacker alloc] initWithMaxPerBatch:1];
            __block BOOL done = NO;
            [vol enumerateDirectory:subDir
                   startingAtCookie:cookie
                           verifier:FSDirectoryVerifierInitial
                providingAttributes:nil
                        usingPacker:(FSDirectoryEntryPacker *)packer
                       replyHandler:^(FSDirectoryVerifier v, NSError *e) {
                (void)v;
                assert(e == nil);
                if (packer.names.count == 0)
                    done = YES;
            }];
            [enumNames addObjectsFromArray:packer.names];
            if (done)
                break;
            cookie = packer.lastCookie;
        }
        assert([enumNames containsObject:@"."]);
        assert([enumNames containsObject:@".."]);
        assert([enumNames containsObject:@"beta.txt"]);
        assert([enumNames containsObject:@"beta_hard.txt"]);
        assert([enumNames containsObject:@"beta_sym"]);

        /* 9. Unlink while pinned + reclaim */
        [vol removeItem:fileA named:[FSFileName nameWithString:@"beta.txt"]
          fromDirectory:subDir replyHandler:^(NSError *e) { assert(e == nil); }];
        [vol removeItem:fileA named:[FSFileName nameWithString:@"beta_hard.txt"]
          fromDirectory:subDir replyHandler:^(NSError *e) { assert(e == nil); }];

        /* Item still pinned until reclaimItem: -> linkCount == 0 */
        [vol getAttributes:[[FSItemGetAttributesRequest alloc] init]
                    ofItem:fileA
              replyHandler:^(FSItemAttributes *attrs, NSError *e) {
            assert(e == nil && attrs.linkCount == 0);
        }];

        [vol reclaimItem:fileA replyHandler:^(NSError *e) { assert(e == nil); }];
        [vol removeItem:symItem named:[FSFileName nameWithString:@"beta_sym"]
          fromDirectory:subDir replyHandler:^(NSError *e) { assert(e == nil); }];
        [vol reclaimItem:symItem replyHandler:^(NSError *e) { assert(e == nil); }];
        [vol removeItem:subDir named:[FSFileName nameWithString:@"fskit_dir"]
          fromDirectory:rootItem replyHandler:^(NSError *e) { assert(e == nil); }];
        [vol reclaimItem:subDir replyHandler:^(NSError *e) { assert(e == nil); }];

        /* 10. Sync, unmount, deactivate */
        [vol synchronizeWithFlags:FSSyncFlagsWait replyHandler:^(NSError *e) {
            assert(e == nil);
        }];
        [vol unmountWithReplyHandler:^{}];
        [vol deactivateWithOptions:0 replyHandler:^(NSError *e) {
            assert(e == nil);
        }];
        [vol reclaimItem:rootItem replyHandler:^(NSError *e) { assert(e == nil); }];

        ext4_core_unmount(core);
        printf("[test_fskit_volume] ALL FSKIT VOLUME TESTS PASSED!\n");
    }
    return 0;
}
