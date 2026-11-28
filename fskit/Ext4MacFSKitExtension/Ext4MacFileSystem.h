#ifndef EXT4MAC_FILESYSTEM_H
#define EXT4MAC_FILESYSTEM_H

#import <FSKit/FSKit.h>
#include "ext4_core.h"

NS_ASSUME_NONNULL_BEGIN

@interface Ext4MacFileSystem : FSUnaryFileSystem <FSUnaryFileSystemOperations>

/// Probe a 1024-byte ext2/3/4 superblock buffer and return an FSProbeResult.
+ (FSProbeResult *)probeSuperblockBytes:(const uint8_t *)sb1024;

@end

/// Bridging helpers so Swift/ObjC code can share the mounted core instance.
ext4_core_t *_Nullable Ext4MacCoreForResource(FSBlockDeviceResource *resource);
void Ext4MacSetCoreForResource(FSBlockDeviceResource *resource, ext4_core_t *_Nullable core);

NS_ASSUME_NONNULL_END

#endif /* EXT4MAC_FILESYSTEM_H */
