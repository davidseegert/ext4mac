/**
 * @file  Ext4MacVolume.m
 * @brief Inode-backed FSVolume operations using shared ext4_core.
 */

#import "Ext4MacVolume.h"
#import "Ext4MacItem.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#ifndef ENOATTR
#define ENOATTR 93
#endif

static NSError *posix_error(int code)
{
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
}

static NSError *core_error(int r)
{
    int code = (r < 0) ? -r : r;
    if (code == 0)
        code = EIO;
    return posix_error(code);
}

static FSItemType item_type_from_mode(uint32_t mode)
{
    if (S_ISDIR(mode)) return FSItemTypeDirectory;
    if (S_ISLNK(mode)) return FSItemTypeSymlink;
    if (S_ISREG(mode)) return FSItemTypeFile;
    if (S_ISFIFO(mode)) return FSItemTypeFIFO;
    if (S_ISCHR(mode)) return FSItemTypeCharDevice;
    if (S_ISBLK(mode)) return FSItemTypeBlockDevice;
    if (S_ISSOCK(mode)) return FSItemTypeSocket;
    return FSItemTypeUnknown;
}

static NSString *child_path(NSString *dir, NSString *name)
{
    if (!dir || dir.length == 0 || [dir isEqualToString:@"/"])
        return [@"/" stringByAppendingString:name];
    return [dir stringByAppendingPathComponent:name];
}

static struct timespec ts_from(int64_t sec, uint32_t nsec)
{
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)nsec;
    return ts;
}

static FSItemAttributes *attributes_from_stat(const ext4_core_stat_t *st,
                                              FSItemGetAttributesRequest *req)
{
    FSItemAttributes *a = [[FSItemAttributes alloc] init];
    (void)req;
    a.uid = st->uid;
    a.gid = st->gid;
    a.mode = st->mode;
    a.type = item_type_from_mode(st->mode);
    a.linkCount = st->nlink;
    a.size = st->size;
    a.allocSize = st->blocks * 512;
    a.fileID = (FSItemID)st->ino;
    a.accessTime = ts_from(st->atime_sec, st->atime_nsec);
    a.modifyTime = ts_from(st->mtime_sec, st->mtime_nsec);
    a.changeTime = ts_from(st->ctime_sec, st->ctime_nsec);
    return a;
}

typedef struct {
    __unsafe_unretained FSDirectoryEntryPacker *packer;
    __unsafe_unretained FSItemGetAttributesRequest *req;
    FSDirectoryCookie start_cookie;
    FSDirectoryCookie index;
    BOOL include_dots;
    BOOL stopped;
} ext4_enum_ctx_t;

static int ext4_enum_cb(void *ctxp, const char *name,
                        const ext4_core_stat_t *st)
{
    ext4_enum_ctx_t *c = (ext4_enum_ctx_t *)ctxp;

    c->index++;
    if (c->index <= c->start_cookie)
        return 0;

    FSFileName *fname = [FSFileName nameWithCString:name];
    FSItemAttributes *a = c->req ? attributes_from_stat(st, c->req) : nil;
    if (![c->packer packEntryWithName:fname
                             itemType:item_type_from_mode(st->mode)
                               itemID:(FSItemID)st->ino
                           nextCookie:c->index
                           attributes:a]) {
        c->stopped = YES;
        return 1;
    }
    return 0;
}

@interface Ext4MacVolume ()
@property (nonatomic, assign) ext4_core_t *core;
@property (nonatomic, strong, nullable) FSBlockDeviceResource *resource;
@property (nonatomic, strong) NSMutableDictionary<NSNumber *, Ext4MacItem *> *itemsByInode;
@property (nonatomic, strong) NSLock *itemsLock;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@implementation Ext4MacVolume
#pragma clang diagnostic pop

- (instancetype)initWithVolumeID:(FSVolumeIdentifier *)volumeID
                      volumeName:(FSFileName *)volumeName
                            core:(ext4_core_t *)core
                        resource:(FSBlockDeviceResource *_Nullable)resource
{
    self = [super initWithVolumeID:volumeID volumeName:volumeName];
    if (self) {
        _core = core;
        _resource = resource;
        _itemsByInode = [NSMutableDictionary dictionary];
        _itemsLock = [[NSLock alloc] init];
    }
    return self;
}

- (Ext4MacItem *_Nullable)itemForStat:(const ext4_core_stat_t *)st
                              path:(NSString *)path
{
    NSNumber *key = @((uint32_t)st->ino);
    [self.itemsLock lock];
    Ext4MacItem *item = self.itemsByInode[key];
    if (!item) {
        item = [[Ext4MacItem alloc] init];
        item.inode = (uint32_t)st->ino;
        item.itemType = item_type_from_mode(st->mode);
        item.lastKnownPath = path;
        if (ext4_core_pin_ino(self.core, item.inode) == 0)
            item.pinned = YES;
        self.itemsByInode[key] = item;
    } else {
        item.itemType = item_type_from_mode(st->mode);
        if (path)
            item.lastKnownPath = path;
    }
    [self.itemsLock unlock];
    return item;
}

- (Ext4MacItem *_Nullable)itemAtPath:(NSString *)path
{
    ext4_core_stat_t st;
    if (ext4_core_stat(self.core, path.UTF8String, &st) != 0)
        return nil;
    return [self itemForStat:&st path:path];
}

- (void)releaseAllItems
{
    [self.itemsLock lock];
    NSArray<Ext4MacItem *> *all = [self.itemsByInode.allValues copy];
    [self.itemsByInode removeAllObjects];
    [self.itemsLock unlock];

    for (Ext4MacItem *it in all) {
        if (it.cachedFile) {
            ext4_core_close(it.cachedFile);
            it.cachedFile = NULL;
        }
        if (it.pinned) {
            ext4_core_unpin_ino(self.core, it.inode);
            it.pinned = NO;
        }
    }
}

#pragma mark - FSVolumeOperations

- (void)activateWithOptions:(FSTaskOptions *)options
               replyHandler:(void (^)(FSItem *_Nullable rootItem,
                                     NSError *_Nullable error))reply
{
    (void)options;
    Ext4MacItem *root = [self itemAtPath:@"/"];
    if (!root) {
        reply(nil, posix_error(EIO));
        return;
    }
    reply(root, nil);
}

- (void)deactivateWithOptions:(FSDeactivateOptions)options
                  replyHandler:(void (^)(NSError *_Nullable error))reply
{
    (void)options;
    [self releaseAllItems];
    reply(nil);
}

- (void)lookupItemNamed:(FSFileName *)name
            inDirectory:(FSItem *)directory
           replyHandler:(void (^)(FSItem *_Nullable theItem,
                                 FSFileName *_Nullable itemName,
                                 NSError *_Nullable error))reply
{
    Ext4MacItem *dir = (Ext4MacItem *)directory;
    if (![dir isKindOfClass:[Ext4MacItem class]] || !name.string ||
        !dir.lastKnownPath) {
        reply(nil, nil, posix_error(EINVAL));
        return;
    }

    NSString *path = child_path(dir.lastKnownPath, name.string);
    ext4_core_stat_t st;
    int r = ext4_core_stat(self.core, path.UTF8String, &st);
    if (r != 0) {
        reply(nil, nil, core_error(r));
        return;
    }

    Ext4MacItem *item = [self itemForStat:&st path:path];
    reply(item, name, nil);
}

- (void)createItemNamed:(FSFileName *)name
                   type:(FSItemType)type
            inDirectory:(FSItem *)directory
             attributes:(FSItemSetAttributesRequest *)newAttributes
           replyHandler:(void (^)(FSItem *_Nullable newItem,
                                 FSFileName *_Nullable newItemName,
                                 NSError *_Nullable error))reply
{
    Ext4MacItem *dir = (Ext4MacItem *)directory;
    if (![dir isKindOfClass:[Ext4MacItem class]] || !name.string ||
        !dir.lastKnownPath) {
        reply(nil, nil, posix_error(EINVAL));
        return;
    }

    NSString *path = child_path(dir.lastKnownPath, name.string);
    uint32_t mode = [newAttributes isValid:FSItemAttributeMode]
                        ? (uint32_t)(newAttributes.mode & 07777)
                        : (type == FSItemTypeDirectory ? 0755 : 0644);
    int r;

    if (type == FSItemTypeDirectory) {
        r = ext4_core_create(self.core, path.UTF8String,
                             mode, true, true, NULL);
    } else {
        ext4_core_file_t *f = NULL;
        r = ext4_core_create(self.core, path.UTF8String,
                             mode, false, true, &f);
        if (r == 0 && f)
            ext4_core_close(f);
    }
    if (r != 0) {
        reply(nil, nil, core_error(r));
        return;
    }

    Ext4MacItem *item = [self itemAtPath:path];
    if (item && ([newAttributes isValid:FSItemAttributeUID] ||
                 [newAttributes isValid:FSItemAttributeGID])) {
        int32_t uid = [newAttributes isValid:FSItemAttributeUID]
                          ? (int32_t)newAttributes.uid : -1;
        int32_t gid = [newAttributes isValid:FSItemAttributeGID]
                          ? (int32_t)newAttributes.gid : -1;
        (void)ext4_core_chown_ino(self.core, item.inode, uid, gid);
    }
    reply(item, name, item ? nil : posix_error(EIO));
}

- (void)createSymbolicLinkNamed:(FSFileName *)name
                    inDirectory:(FSItem *)directory
                     attributes:(FSItemSetAttributesRequest *)newAttributes
                   linkContents:(FSFileName *)contents
                   replyHandler:(void (^)(FSItem *_Nullable newItem,
                                         FSFileName *_Nullable newItemName,
                                         NSError *_Nullable error))reply
{
    Ext4MacItem *dir = (Ext4MacItem *)directory;
    if (![dir isKindOfClass:[Ext4MacItem class]] || !name.string ||
        !contents.string || !dir.lastKnownPath) {
        reply(nil, nil, posix_error(EINVAL));
        return;
    }

    NSString *path = child_path(dir.lastKnownPath, name.string);
    int r = ext4_core_symlink(self.core, contents.string.UTF8String,
                              path.UTF8String);
    if (r != 0) {
        reply(nil, nil, core_error(r));
        return;
    }

    Ext4MacItem *item = [self itemAtPath:path];
    if (item && ([newAttributes isValid:FSItemAttributeUID] ||
                 [newAttributes isValid:FSItemAttributeGID])) {
        int32_t uid = [newAttributes isValid:FSItemAttributeUID]
                          ? (int32_t)newAttributes.uid : -1;
        int32_t gid = [newAttributes isValid:FSItemAttributeGID]
                          ? (int32_t)newAttributes.gid : -1;
        (void)ext4_core_chown_ino(self.core, item.inode, uid, gid);
    }
    reply(item, name, item ? nil : posix_error(EIO));
}

- (void)createLinkToItem:(FSItem *)item
                   named:(FSFileName *)name
             inDirectory:(FSItem *)directory
            replyHandler:(void (^)(FSFileName *_Nullable linkName,
                                  NSError *_Nullable error))reply
{
    Ext4MacItem *src = (Ext4MacItem *)item;
    Ext4MacItem *dir = (Ext4MacItem *)directory;
    if (![src isKindOfClass:[Ext4MacItem class]] ||
        ![dir isKindOfClass:[Ext4MacItem class]] || !name.string ||
        !src.lastKnownPath || !dir.lastKnownPath) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    NSString *path = child_path(dir.lastKnownPath, name.string);
    int r = ext4_core_link(self.core, src.lastKnownPath.UTF8String,
                           path.UTF8String);
    reply(r == 0 ? name : nil, r == 0 ? nil : core_error(r));
}

- (void)renameItem:(FSItem *)item
       inDirectory:(FSItem *)sourceDirectory
             named:(FSFileName *)sourceName
         toNewName:(FSFileName *)destinationName
       inDirectory:(FSItem *)destinationDirectory
          overItem:(FSItem *_Nullable)overItem
      replyHandler:(void (^)(FSFileName *_Nullable newName,
                            NSError *_Nullable error))reply
{
    (void)overItem;
    Ext4MacItem *srcDir = (Ext4MacItem *)sourceDirectory;
    Ext4MacItem *dstDir = (Ext4MacItem *)destinationDirectory;
    if (![srcDir isKindOfClass:[Ext4MacItem class]] ||
        ![dstDir isKindOfClass:[Ext4MacItem class]] ||
        !sourceName.string || !destinationName.string ||
        !srcDir.lastKnownPath || !dstDir.lastKnownPath) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    NSString *from = child_path(srcDir.lastKnownPath, sourceName.string);
    NSString *to = child_path(dstDir.lastKnownPath, destinationName.string);
    int r = ext4_core_rename(self.core, from.UTF8String, to.UTF8String);
    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }

    [self.itemsLock lock];
    if ([item isKindOfClass:[Ext4MacItem class]])
        ((Ext4MacItem *)item).lastKnownPath = to;
    NSString *fromPrefix = [from stringByAppendingString:@"/"];
    for (Ext4MacItem *cached in self.itemsByInode.allValues) {
        if (cached.lastKnownPath &&
            [cached.lastKnownPath hasPrefix:fromPrefix]) {
            NSString *suffix = [cached.lastKnownPath substringFromIndex:from.length];
            cached.lastKnownPath = [to stringByAppendingString:suffix];
        }
    }
    [self.itemsLock unlock];

    reply(destinationName, nil);
}

- (void)removeItem:(FSItem *)item
             named:(FSFileName *)name
     fromDirectory:(FSItem *)directory
      replyHandler:(void (^)(NSError *_Nullable error))reply
{
    (void)item;
    Ext4MacItem *dir = (Ext4MacItem *)directory;
    if (![dir isKindOfClass:[Ext4MacItem class]] || !name.string ||
        !dir.lastKnownPath) {
        reply(posix_error(EINVAL));
        return;
    }

    NSString *path = child_path(dir.lastKnownPath, name.string);
    ext4_core_stat_t st;
    int r = ext4_core_stat(self.core, path.UTF8String, &st);
    if (r != 0) {
        reply(core_error(r));
        return;
    }

    r = ext4_core_unlink(self.core, path.UTF8String, S_ISDIR(st.mode));
    reply(r == 0 ? nil : core_error(r));
}

- (void)getAttributes:(FSItemGetAttributesRequest *)desiredAttributes
               ofItem:(FSItem *)item
         replyHandler:(void (^)(FSItemAttributes *_Nullable attributes,
                               NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    ext4_core_stat_t st;
    int r = ext4_core_stat_ino(self.core, it.inode, &st);
    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }
    reply(attributes_from_stat(&st, desiredAttributes), nil);
}

- (void)setAttributes:(FSItemSetAttributesRequest *)newAttributes
               onItem:(FSItem *)item
         replyHandler:(void (^)(FSItemAttributes *_Nullable attributes,
                               NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    ext4_core_stat_t before;
    int r = ext4_core_stat_ino(self.core, it.inode, &before);
    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }

    FSItemAttribute consumed = 0;

    if ([newAttributes isValid:FSItemAttributeMode]) {
        if ((newAttributes.mode & 07777) != (before.mode & 07777))
            r = ext4_core_chmod_ino(self.core, it.inode,
                                    newAttributes.mode & 07777);
        if (r == 0)
            consumed |= FSItemAttributeMode;
    }
    if (r == 0 &&
        ([newAttributes isValid:FSItemAttributeUID] ||
         [newAttributes isValid:FSItemAttributeGID])) {
        r = ext4_core_chown_ino(self.core, it.inode,
                                [newAttributes isValid:FSItemAttributeUID]
                                    ? (int32_t)newAttributes.uid : -1,
                                [newAttributes isValid:FSItemAttributeGID]
                                    ? (int32_t)newAttributes.gid : -1);
        if (r == 0) {
            if ([newAttributes isValid:FSItemAttributeUID])
                consumed |= FSItemAttributeUID;
            if ([newAttributes isValid:FSItemAttributeGID])
                consumed |= FSItemAttributeGID;
        }
    }
    if (r == 0 && [newAttributes isValid:FSItemAttributeSize]) {
        if (S_ISREG(before.mode) && newAttributes.size != before.size)
            r = ext4_core_truncate_ino(self.core, it.inode, newAttributes.size);
        if (r == 0)
            consumed |= FSItemAttributeSize;
    }
    if (r == 0 &&
        ([newAttributes isValid:FSItemAttributeAccessTime] ||
         [newAttributes isValid:FSItemAttributeModifyTime])) {
        BOOL has_at = [newAttributes isValid:FSItemAttributeAccessTime];
        BOOL has_mt = [newAttributes isValid:FSItemAttributeModifyTime];
        int64_t at = has_at ? newAttributes.accessTime.tv_sec : 0;
        uint32_t atn = has_at ? (uint32_t)newAttributes.accessTime.tv_nsec : 0;
        int64_t mt = has_mt ? newAttributes.modifyTime.tv_sec : 0;
        uint32_t mtn = has_mt ? (uint32_t)newAttributes.modifyTime.tv_nsec : 0;
        r = ext4_core_utimens_ino(self.core, it.inode,
                                  has_at, at, atn,
                                  has_mt, mt, mtn);
        if (r == 0) {
            if (has_at)
                consumed |= FSItemAttributeAccessTime;
            if (has_mt)
                consumed |= FSItemAttributeModifyTime;
        }
    }
    newAttributes.consumedAttributes = consumed;

    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }

    ext4_core_stat_t after;
    r = ext4_core_stat_ino(self.core, it.inode, &after);
    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }
    reply(attributes_from_stat(&after, nil), nil);
}

- (void)enumerateDirectory:(FSItem *)directory
           startingAtCookie:(FSDirectoryCookie)cookie
                   verifier:(FSDirectoryVerifier)verifier
        providingAttributes:(FSItemGetAttributesRequest *_Nullable)attributes
                usingPacker:(FSDirectoryEntryPacker *)packer
               replyHandler:(void (^)(FSDirectoryVerifier currentVerifier,
                                     NSError *_Nullable error))reply
{
    (void)verifier;
    Ext4MacItem *dir = (Ext4MacItem *)directory;
    if (![dir isKindOfClass:[Ext4MacItem class]]) {
        reply(0, posix_error(EINVAL));
        return;
    }

    BOOL includeDots = (attributes == nil);
    FSDirectoryCookie childStart = cookie;

    if (includeDots) {
        if (cookie == 0) {
            if (![packer packEntryWithName:[FSFileName nameWithCString:"."]
                                 itemType:FSItemTypeDirectory
                                   itemID:(FSItemID)dir.inode
                               nextCookie:1
                               attributes:nil]) {
                reply(1, nil);
                return;
            }
        }
        if (cookie <= 1) {
            FSItemID parentID = (dir.inode == 2) ? FSItemIDParentOfRoot
                                                 : (FSItemID)dir.inode;
            if (![packer packEntryWithName:[FSFileName nameWithCString:".."]
                                 itemType:FSItemTypeDirectory
                                   itemID:parentID
                               nextCookie:2
                               attributes:nil]) {
                reply(2, nil);
                return;
            }
        }
        childStart = (cookie > 2) ? (cookie - 2) : 0;
    }

    ext4_enum_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.packer = packer;
    ctx.req = attributes;
    ctx.start_cookie = childStart;
    ctx.include_dots = includeDots;

    /* Adjust nextCookie emitted by ext4_enum_cb when "." and ".." occupy 1..2. */
    int r;
    if (includeDots) {
        ctx.index = 2;
        ctx.start_cookie = (cookie > 2) ? cookie : 2;
    }
    r = ext4_core_readdir_ino(self.core, dir.inode, ext4_enum_cb, &ctx);

    if (r != 0 && r != 1) {
        reply(0, core_error(r));
        return;
    }
    reply(ctx.index, nil);
}

- (void)readSymbolicLink:(FSItem *)item
            replyHandler:(void (^)(FSFileName *_Nullable contents,
                                  NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    char buf[4096];
    size_t out = 0;
    int r = ext4_core_readlink_ino(self.core, it.inode, buf,
                                   sizeof(buf) - 1, &out);
    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }
    buf[out] = '\0';
    reply([FSFileName nameWithCString:buf], nil);
}

#pragma mark - FSVolumeCommonOperations

- (void)mountWithOptions:(FSTaskOptions *)options
            replyHandler:(void (^)(NSError *_Nullable error))reply
{
    (void)options;
    reply(nil);
}

- (void)unmountWithReplyHandler:(void (^)(void))reply
{
    [self releaseAllItems];
    ext4_core_sync(self.core);
    reply();
}

- (void)synchronizeWithFlags:(FSSyncFlags)flags
                replyHandler:(void (^)(NSError *_Nullable error))reply
{
    (void)flags;
    int r = ext4_core_sync(self.core);
    reply(r == 0 ? nil : core_error(r));
}

- (void)reclaimItem:(FSItem *)item
       replyHandler:(void (^)(NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(nil);
        return;
    }

    [self.itemsLock lock];
    Ext4MacItem *mapped = self.itemsByInode[@(it.inode)];
    if (mapped == it)
        [self.itemsByInode removeObjectForKey:@(it.inode)];
    [self.itemsLock unlock];

    if (it.cachedFile) {
        ext4_core_close(it.cachedFile);
        it.cachedFile = NULL;
    }
    if (it.pinned) {
        ext4_core_unpin_ino(self.core, it.inode);
        it.pinned = NO;
    }
    reply(nil);
}

#pragma mark - FSVolumePathConfOperations

- (NSInteger)maximumLinkCount { return 65000; }
- (NSInteger)maximumNameLength { return 255; }
- (NSInteger)maximumXattrSize { return 4096; }
- (uint64_t)maximumFileSize { return UINT64_MAX; }
- (BOOL)truncatesLongNames { return NO; }
- (BOOL)restrictsOwnershipChanges { return NO; }

- (FSVolumeSupportedCapabilities *)supportedVolumeCapabilities
{
    FSVolumeSupportedCapabilities *caps =
        [[FSVolumeSupportedCapabilities alloc] init];
    caps.supportsPersistentObjectIDs = YES;
    caps.supportsSymbolicLinks = YES;
    caps.supportsHardLinks = YES;
    caps.supportsJournal = YES;
    caps.supportsActiveJournal = ext4_core_has_journal(self.core);
    caps.supportsSparseFiles = YES;
    caps.supports2TBFiles = YES;
    caps.caseFormat = FSVolumeCaseFormatSensitive;
    return caps;
}

- (FSStatFSResult *)volumeStatistics
{
    ext4_core_statfs_t sfs;
    FSStatFSResult *r =
        [[FSStatFSResult alloc] initWithFileSystemTypeName:@"ext4"];

    if (ext4_core_statfs(self.core, &sfs) != 0) {
        r.blockSize = 4096;
        return r;
    }

    r.blockSize = (NSInteger)sfs.block_size;
    r.ioSize = (NSInteger)sfs.block_size;
    r.totalBlocks = sfs.total_blocks;
    r.freeBlocks = sfs.free_blocks;
    r.availableBlocks = sfs.available_blocks;
    r.usedBlocks = sfs.total_blocks - sfs.free_blocks;
    r.totalBytes = sfs.total_blocks * sfs.block_size;
    r.freeBytes = sfs.free_blocks * sfs.block_size;
    r.availableBytes = sfs.available_blocks * sfs.block_size;
    r.usedBytes = (sfs.total_blocks - sfs.free_blocks) * sfs.block_size;
    r.totalFiles = sfs.total_inodes;
    r.freeFiles = sfs.free_inodes;
    return r;
}

#pragma mark - FSVolumeOpenCloseOperations

- (void)openItem:(FSItem *)item
       withModes:(FSVolumeOpenModes)modes
    replyHandler:(void (^)(NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(posix_error(EINVAL));
        return;
    }

    BOOL wantWrite = (modes & FSVolumeOpenModesWrite) != 0;
    if (wantWrite && ext4_core_is_read_only(self.core)) {
        reply(posix_error(EROFS));
        return;
    }

    [self.itemsLock lock];
    if (it.cachedFile) {
        BOOL hasWrite = (ext4_core_file_flags(it.cachedFile) & O_ACCMODE) != O_RDONLY;
        if (wantWrite && !hasWrite) {
            ext4_core_close(it.cachedFile);
            it.cachedFile = NULL;
        }
    }
    if (!it.cachedFile) {
        ext4_core_file_t *f = NULL;
        int r = ext4_core_open_ino(self.core, it.inode,
                                   wantWrite ? O_RDWR : O_RDONLY, &f);
        if (r != 0) {
            [self.itemsLock unlock];
            reply(core_error(r));
            return;
        }
        it.cachedFile = f;
    }
    it.openModes |= modes;
    [self.itemsLock unlock];
    reply(nil);
}

- (void)closeItem:(FSItem *)item
     keepingModes:(FSVolumeOpenModes)modes
     replyHandler:(void (^)(NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(posix_error(EINVAL));
        return;
    }

    [self.itemsLock lock];
    it.openModes = modes;
    if (modes == 0 && it.cachedFile) {
        ext4_core_close(it.cachedFile);
        it.cachedFile = NULL;
    }
    [self.itemsLock unlock];
    reply(nil);
}

#pragma mark - FSVolumeReadWriteOperations

- (void)readFromFile:(FSItem *)item
              offset:(off_t)offset
              length:(size_t)length
          intoBuffer:(FSMutableFileDataBuffer *)buffer
        replyHandler:(void (^)(size_t actuallyRead,
                              NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(0, posix_error(EINVAL));
        return;
    }

    [self.itemsLock lock];
    ext4_core_file_t *cached = it.cachedFile;
    if (cached) {
        size_t total = 0;
        int rerr = ext4_core_read(cached, [buffer mutableBytes], length,
                                  (uint64_t)offset, &total);
        [self.itemsLock unlock];
        reply(total, rerr == 0 ? nil : core_error(rerr));
        return;
    }
    [self.itemsLock unlock];

    ext4_core_file_t *f = NULL;
    int r = ext4_core_open_ino(self.core, it.inode, O_RDONLY, &f);
    if (r != 0) {
        reply(0, core_error(r));
        return;
    }

    size_t total = 0;
    int rerr = ext4_core_read(f, [buffer mutableBytes], length,
                              (uint64_t)offset, &total);
    ext4_core_close(f);

    reply(total, rerr == 0 ? nil : core_error(rerr));
}

- (void)writeContents:(NSData *)contents
               toFile:(FSItem *)item
             atOffset:(off_t)offset
         replyHandler:(void (^)(size_t actuallyWritten,
                               NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(0, posix_error(EINVAL));
        return;
    }

    [self.itemsLock lock];
    ext4_core_file_t *cached = it.cachedFile;
    if (cached && (ext4_core_file_flags(cached) & O_ACCMODE) != O_RDONLY) {
        size_t put = 0;
        int rerr = ext4_core_write(cached, contents.bytes, contents.length,
                                   (uint64_t)offset, &put);
        [self.itemsLock unlock];
        reply(put, rerr == 0 ? nil : core_error(rerr));
        return;
    }
    [self.itemsLock unlock];

    ext4_core_file_t *f = NULL;
    int r = ext4_core_open_ino(self.core, it.inode, O_RDWR, &f);
    if (r != 0) {
        reply(0, core_error(r));
        return;
    }

    size_t put = 0;
    r = ext4_core_write(f, contents.bytes, contents.length,
                        (uint64_t)offset, &put);
    ext4_core_close(f);

    reply(put, r == 0 ? nil : core_error(r));
}

#pragma mark - FSVolumeXattrOperations

- (void)getXattrNamed:(FSFileName *)name
               ofItem:(FSItem *)item
         replyHandler:(void (^)(NSData *_Nullable value,
                               NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]] || !name.string) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    const char *nm = name.string.UTF8String;
    size_t need = 0;
    int r = ext4_core_xattr_get_ino(self.core, it.inode, nm, NULL, 0, &need);
    if (r != 0) {
        reply(nil, core_error(r == ENODATA ? ENOATTR : r));
        return;
    }

    char *buf = malloc(need ? need : 1);
    if (!buf) {
        reply(nil, posix_error(ENOMEM));
        return;
    }
    size_t out = 0;
    r = ext4_core_xattr_get_ino(self.core, it.inode, nm, buf, need, &out);
    if (r != 0) {
        free(buf);
        reply(nil, core_error(r == ENODATA ? ENOATTR : r));
        return;
    }
    NSData *data = [NSData dataWithBytes:buf length:out];
    free(buf);
    reply(data, nil);
}

- (void)setXattrNamed:(FSFileName *)name
               toData:(NSData *_Nullable)value
               onItem:(FSItem *)item
               policy:(FSSetXattrPolicy)policy
         replyHandler:(void (^)(NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]] || !name.string) {
        reply(posix_error(EINVAL));
        return;
    }

    const char *nm = name.string.UTF8String;
    int r;
    if (policy == FSSetXattrPolicyDelete || value == nil) {
        r = ext4_core_xattr_remove_ino(self.core, it.inode, nm);
        if (r == ENODATA)
            r = ENOATTR;
    } else {
        int flags = 0;
        if (policy == FSSetXattrPolicyMustCreate)
            flags = XATTR_CREATE;
        else if (policy == FSSetXattrPolicyMustReplace)
            flags = XATTR_REPLACE;
        r = ext4_core_xattr_set_ino(self.core, it.inode, nm,
                                    value.bytes ? value.bytes : "",
                                    value.length, flags);
    }
    reply(r == 0 ? nil : core_error(r));
}

- (void)listXattrsOfItem:(FSItem *)item
            replyHandler:(void (^)(NSArray<FSFileName *> *_Nullable value,
                                  NSError *_Nullable error))reply
{
    Ext4MacItem *it = (Ext4MacItem *)item;
    if (![it isKindOfClass:[Ext4MacItem class]]) {
        reply(nil, posix_error(EINVAL));
        return;
    }

    size_t need = 0;
    int r = ext4_core_xattr_list_ino(self.core, it.inode, NULL, 0, &need);
    if (r != 0) {
        reply(nil, core_error(r));
        return;
    }

    char *buf = calloc(1, need + 1);
    if (!buf) {
        reply(nil, posix_error(ENOMEM));
        return;
    }
    size_t out = 0;
    r = ext4_core_xattr_list_ino(self.core, it.inode, buf, need, &out);
    if (r != 0) {
        free(buf);
        reply(nil, core_error(r));
        return;
    }
    if (out > need)
        out = need;
    buf[out] = '\0';

    NSMutableArray<FSFileName *> *names = [NSMutableArray array];
    size_t off = 0;
    while (off < out) {
        const char *nm = buf + off;
        size_t len = strnlen(nm, out - off);
        if (len == 0)
            break;
        [names addObject:[FSFileName nameWithCString:nm]];
        off += len + 1;
    }
    free(buf);
    reply(names, nil);
}

@end
