cmake_minimum_required(VERSION 3.10)
set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "Minimum macOS deployment version")
project(ext4mac C OBJC)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -O2 -D_FILE_OFFSET_BITS=64")

# Directories
set(LWEXT4_DIR "${CMAKE_CURRENT_SOURCE_DIR}/lwext4")
include_directories(
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${LWEXT4_DIR}/include"
)

# 1. Build lwext4 library
file(GLOB LWEXT4_SOURCES
    "${LWEXT4_DIR}/src/*.c"
)
list(FILTER LWEXT4_SOURCES EXCLUDE REGEX ".*/\\._.*")

add_library(lwext4 STATIC ${LWEXT4_SOURCES})

# 2. mount_ext4 binary
add_executable(mount_ext4
    src/mount_ext4.c
    src/ext4_fuse.c
    src/ext4_core.c
    src/ext4_probe.c
    src/ext4_mode.c
    src/blockdev_mac.c
)
target_link_libraries(mount_ext4
    lwext4
    pthread
    dl
    "-framework CoreFoundation"
    "-framework DiskArbitration"
    "-framework SystemConfiguration"
    "-framework IOKit"
)

# 3. ext4-automount daemon
add_executable(ext4-automount
    src/ext4_automount.m
    src/ext4_probe.c
    src/ext4_mode.c
)
target_compile_options(ext4-automount PRIVATE -fobjc-arc)
target_link_libraries(ext4-automount
    "-framework Foundation"
    "-framework DiskArbitration"
    "-framework CoreFoundation"
)

# 4. ext4.util helper
add_executable(ext4.util
    src/ext4_util.c
    src/ext4_probe.c
    src/ext4_mode.c
    src/blockdev_mac.c
)
target_link_libraries(ext4.util lwext4
    "-framework CoreFoundation"
    "-framework DiskArbitration"
)

# 5. newfs_ext4 formatter
add_executable(newfs_ext4
    src/newfs_ext4.c
    src/ext4_mode.c
    src/blockdev_mac.c
)
target_link_libraries(newfs_ext4 lwext4
    pthread
)

# 6. ext4ctl management CLI
add_executable(ext4ctl
    src/ext4ctl.c
    src/ext4_probe.c
    src/ext4_mode.c
)
target_link_libraries(ext4ctl
    "-framework CoreFoundation"
    "-framework DiskArbitration"
)

# Copy ext4.util, mount_ext4, and newfs_ext4 into fs_bundle
add_custom_command(TARGET ext4.util POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/fs_bundle/ext4.fs/Contents/Resources"
    COMMAND ${CMAKE_COMMAND} -E copy
            "$<TARGET_FILE:ext4.util>"
            "${CMAKE_CURRENT_SOURCE_DIR}/fs_bundle/ext4.fs/Contents/Resources/ext4.util"
)
add_custom_command(TARGET mount_ext4 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/fs_bundle/ext4.fs/Contents/Resources"
    COMMAND ${CMAKE_COMMAND} -E copy
            "$<TARGET_FILE:mount_ext4>"
            "${CMAKE_CURRENT_SOURCE_DIR}/fs_bundle/ext4.fs/Contents/Resources/mount_ext4"
)
add_custom_command(TARGET newfs_ext4 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/fs_bundle/ext4.fs/Contents/Resources"
    COMMAND ${CMAKE_COMMAND} -E copy
            "$<TARGET_FILE:newfs_ext4>"
            "${CMAKE_CURRENT_SOURCE_DIR}/fs_bundle/ext4.fs/Contents/Resources/newfs_ext4"
)
