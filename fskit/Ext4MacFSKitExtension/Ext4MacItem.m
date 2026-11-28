#import "Ext4MacItem.h"

@implementation Ext4MacItem

- (void)dealloc
{
    if (_cachedFile) {
        ext4_core_close(_cachedFile);
        _cachedFile = NULL;
    }
}

@end
