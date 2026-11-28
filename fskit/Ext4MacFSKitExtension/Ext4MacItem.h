#ifndef EXT4MAC_ITEM_H
#define EXT4MAC_ITEM_H

#import <FSKit/FSKit.h>
#include "ext4_core.h"

NS_ASSUME_NONNULL_BEGIN

/// An FSItem backed by a stable ext4 inode number.
@interface Ext4MacItem : FSItem
@property (nonatomic, assign) uint32_t inode;
@property (nonatomic, assign) FSItemType itemType;
@property (nonatomic, copy, nullable) NSString *lastKnownPath;
@property (nonatomic, assign, nullable) ext4_core_file_t *cachedFile;
@property (nonatomic, assign) NSUInteger openModes;
@property (nonatomic, assign) BOOL pinned;
@end

NS_ASSUME_NONNULL_END

#endif /* EXT4MAC_ITEM_H */
