#import <Foundation/Foundation.h>
#import <FSKit/FSKit.h>

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        (void)argc;
        (void)argv;
        NSLog(@"Ext4MacFSKit host app: FSKit extension com.ext4mac.fskit.ext4 is bundled in Contents/Extensions/.");
        printf("Ext4MacFSKit host app ready.\n"
               "Enable the extension in System Settings -> General -> Login Items & Extensions -> File Systems,\n"
               "or inspect via: pluginkit -m -v -i com.ext4mac.fskit.ext4\n");
    }
    return 0;
}
