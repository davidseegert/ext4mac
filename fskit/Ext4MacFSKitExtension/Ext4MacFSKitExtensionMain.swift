import FSKit

@main
struct Ext4MacFSKitExtension: UnaryFileSystemExtension {
    let fileSystem = Ext4MacFileSystem()
}
