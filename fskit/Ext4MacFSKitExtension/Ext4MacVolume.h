#ifndef EXT4MAC_VOLUME_H
#define EXT4MAC_VOLUME_H

#import <FSKit/FSKit.h>
#include "ext4_core.h"

NS_ASSUME_NONNULL_BEGIN

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface Ext4MacVolume : FSVolume <FSVolumeOperations,
                                  FSVolumeOpenCloseOperations,
                                  FSVolumeReadWriteOperations,
                                  FSVolumeXattrOperations>
#pragma clang diagnostic pop

- (instancetype)initWithVolumeID:(FSVolumeIdentifier *)volumeID
                      volumeName:(FSFileName *)volumeName
                            core:(ext4_core_t *)core
                        resource:(FSBlockDeviceResource *_Nullable)resource;

@end

NS_ASSUME_NONNULL_END

#endif /* EXT4MAC_VOLUME_H */
