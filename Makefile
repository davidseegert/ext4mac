MACOSX_DEPLOYMENT_TARGET ?= 15.0
MIN_MACOS_FLAG = -mmacosx-version-min=$(MACOSX_DEPLOYMENT_TARGET)

CC ?= clang
CFLAGS ?= -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include $(MIN_MACOS_FLAG)
OBJCFLAGS ?= -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -fobjc-arc $(MIN_MACOS_FLAG)

BUILD_DIR ?= build
BIN_DIR = $(BUILD_DIR)/bin

LWEXT4_SRCS = $(filter-out lwext4/src/._%.c,$(wildcard lwext4/src/*.c))
LWEXT4_OBJS = $(patsubst lwext4/src/%.c,$(BUILD_DIR)/lwext4/%.o,$(LWEXT4_SRCS))

TARGETS = $(BIN_DIR)/mount_ext4 $(BIN_DIR)/ext4-automount $(BIN_DIR)/ext4.util $(BIN_DIR)/newfs_ext4 $(BIN_DIR)/ext4ctl

all: $(TARGETS) bundle

dist: ARCHS = -arch arm64 -arch x86_64
dist: CFLAGS = -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include -arch arm64 -arch x86_64 $(MIN_MACOS_FLAG)
dist: OBJCFLAGS = -O2 -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -fobjc-arc -arch arm64 -arch x86_64 $(MIN_MACOS_FLAG)
dist: clean all
	@echo "Creating standalone distribution package..."
	@rm -rf dist/ext4mac dist/ext4mac-universal.tar.gz
	@mkdir -p dist/ext4mac/bin dist/ext4mac/fs_bundle dist/ext4mac/licenses
	cp $(BIN_DIR)/mount_ext4 dist/ext4mac/bin/
	cp $(BIN_DIR)/ext4-automount dist/ext4mac/bin/
	cp $(BIN_DIR)/ext4.util dist/ext4mac/bin/
	cp $(BIN_DIR)/newfs_ext4 dist/ext4mac/bin/
	cp $(BIN_DIR)/ext4ctl dist/ext4mac/bin/
	cp -R fs_bundle/ext4.fs dist/ext4mac/fs_bundle/
	cp fs_bundle/com.ext4mac.automount.plist dist/ext4mac/fs_bundle/
	cp install.sh uninstall.sh README.md LICENSE dist/ext4mac/
	cp include/fuse/COPYING.LIB dist/ext4mac/licenses/COPYING.LIB
	cp lwext4/LICENSE dist/ext4mac/licenses/LICENSE.lwext4
	cp README.md dist/ext4mac/README.txt
	chmod 755 dist/ext4mac/install.sh dist/ext4mac/uninstall.sh
ifneq ($(strip $(CODESIGN_IDENTITY)),)
	for f in dist/ext4mac/bin/* dist/ext4mac/fs_bundle/ext4.fs/Contents/Resources/*; do \
		codesign --force --options runtime --sign "$(CODESIGN_IDENTITY)" "$$f"; \
	done
	codesign --force --options runtime --sign "$(CODESIGN_IDENTITY)" dist/ext4mac/fs_bundle/ext4.fs
endif
	COPYFILE_DISABLE=1 tar --exclude='._*' --exclude='.DS_Store' -czf dist/ext4mac-universal.tar.gz -C dist ext4mac
	$(MAKE) dist-source
	@echo "Distribution package created in dist/"

dist-source:
	@rm -rf dist/ext4mac-source dist/ext4mac-source.tar.gz
	@mkdir -p dist/ext4mac-source
	COPYFILE_DISABLE=1 tar --exclude='._*' --exclude='.DS_Store' -cf - \
		LICENSE README.md Makefile CMakeLists.txt install.sh uninstall.sh \
		src include fs_bundle/com.ext4mac.automount.plist fs_bundle/ext4.fs/Contents/Info.plist \
		fskit lwext4/LICENSE lwext4/README.md lwext4/CMakeLists.txt lwext4/Makefile \
		lwext4/src lwext4/include lwext4/blockdev \
		| tar -xf - -C dist/ext4mac-source
	COPYFILE_DISABLE=1 tar --exclude='._*' --exclude='.DS_Store' -czf dist/ext4mac-source.tar.gz -C dist ext4mac-source
	@rm -rf dist/ext4mac-source

$(BUILD_DIR)/lwext4/%.o: lwext4/src/%.c
	@mkdir -p $(BUILD_DIR)/lwext4
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/liblwext4.a: $(LWEXT4_OBJS)
	@mkdir -p $(BUILD_DIR)
	ar rcs $@ $^

$(BIN_DIR)/mount_ext4: src/mount_ext4.c src/ext4_fuse.c src/ext4_core.c src/ext4_probe.c src/ext4_mode.c src/blockdev_mac.c $(BUILD_DIR)/liblwext4.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) src/mount_ext4.c src/ext4_fuse.c src/ext4_core.c src/ext4_probe.c src/ext4_mode.c src/blockdev_mac.c $(BUILD_DIR)/liblwext4.a -lpthread -ldl -framework CoreFoundation -framework DiskArbitration -framework SystemConfiguration -framework IOKit -o $@

$(BIN_DIR)/ext4-automount: src/ext4_automount.m src/ext4_probe.c src/ext4_mode.c
	@mkdir -p $(BIN_DIR)
	$(CC) $(OBJCFLAGS) $^ -framework Foundation -framework DiskArbitration -o $@

$(BIN_DIR)/ext4.util: src/ext4_util.c src/ext4_probe.c src/ext4_mode.c src/blockdev_mac.c $(BUILD_DIR)/liblwext4.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) src/ext4_util.c src/ext4_probe.c src/ext4_mode.c src/blockdev_mac.c $(BUILD_DIR)/liblwext4.a -lpthread -framework CoreFoundation -framework DiskArbitration -o $@

$(BIN_DIR)/ext4ctl: src/ext4ctl.c src/ext4_probe.c src/ext4_mode.c
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) src/ext4ctl.c src/ext4_probe.c src/ext4_mode.c -framework CoreFoundation -framework DiskArbitration -o $@

$(BIN_DIR)/newfs_ext4: src/newfs_ext4.c src/ext4_mode.c src/blockdev_mac.c $(BUILD_DIR)/liblwext4.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) src/newfs_ext4.c src/ext4_mode.c src/blockdev_mac.c $(BUILD_DIR)/liblwext4.a -lpthread -o $@

bundle: $(BIN_DIR)/ext4.util $(BIN_DIR)/mount_ext4 $(BIN_DIR)/newfs_ext4
	@mkdir -p fs_bundle/ext4.fs/Contents/Resources
	cp $(BIN_DIR)/ext4.util fs_bundle/ext4.fs/Contents/Resources/ext4.util
	cp $(BIN_DIR)/mount_ext4 fs_bundle/ext4.fs/Contents/Resources/mount_ext4
	cp $(BIN_DIR)/newfs_ext4 fs_bundle/ext4.fs/Contents/Resources/newfs_ext4

test-live: all
	./tests/test_fuse_live.sh

bench: $(BUILD_DIR)/liblwext4.a
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) tests/bench_io.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c \
	    $(BUILD_DIR)/liblwext4.a -lpthread -framework CoreFoundation -framework DiskArbitration \
	    -o $(BIN_DIR)/bench_io
	EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf $(BIN_DIR)/bench_io

fskit-check: $(BUILD_DIR)/liblwext4.a $(BIN_DIR)/newfs_ext4
	./fskit/build.sh

fskit-app: fskit-check

ASAN_DIR = $(BUILD_DIR)/asan
ASAN_CFLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
              -Wall -D_FILE_OFFSET_BITS=64 -Iinclude -Ilwext4/include

test-asan: $(BIN_DIR)/newfs_ext4
	@mkdir -p $(ASAN_DIR)/lwext4 $(ASAN_DIR)/bin
	@for f in lwext4/src/*.c; do \
	    case "$$f" in */._*) continue;; esac; \
	    $(CC) $(ASAN_CFLAGS) -c $$f -o $(ASAN_DIR)/lwext4/$$(basename $$f .c).o || exit 1; \
	done
	@ar rcs $(ASAN_DIR)/liblwext4.a $(ASAN_DIR)/lwext4/*.o
	$(CC) $(ASAN_CFLAGS) tests/test_lwext4_rw.c src/blockdev_mac.c src/ext4_mode.c \
	    $(ASAN_DIR)/liblwext4.a -lpthread -o $(ASAN_DIR)/bin/test_lwext4_rw
	$(CC) $(ASAN_CFLAGS) tests/test_ext4_fuse.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c \
	    $(ASAN_DIR)/liblwext4.a -lpthread -framework CoreFoundation \
	    -framework DiskArbitration -framework IOKit \
	    -o $(ASAN_DIR)/bin/test_ext4_fuse
	$(CC) $(ASAN_CFLAGS) tests/test_stress_fsck.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c \
	    $(ASAN_DIR)/liblwext4.a -lpthread -framework CoreFoundation \
	    -framework DiskArbitration -framework IOKit \
	    -o $(ASAN_DIR)/bin/test_stress_fsck
	$(CC) $(ASAN_CFLAGS) tests/test_corrupt_fuzz.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c \
	    $(ASAN_DIR)/liblwext4.a -lpthread -framework CoreFoundation \
	    -framework DiskArbitration -framework IOKit \
	    -o $(ASAN_DIR)/bin/test_corrupt_fuzz
	$(CC) $(ASAN_CFLAGS) tests/test_ext4_core.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c \
	    $(ASAN_DIR)/liblwext4.a -lpthread -framework CoreFoundation \
	    -framework DiskArbitration -framework IOKit \
	    -o $(ASAN_DIR)/bin/test_ext4_core
	$(CC) $(ASAN_CFLAGS) tests/test_crash_consistency.c src/ext4_core.c src/blockdev_mac.c src/ext4_probe.c src/ext4_mode.c \
	    $(ASAN_DIR)/liblwext4.a -lpthread -framework CoreFoundation \
	    -framework DiskArbitration -framework IOKit \
	    -o $(ASAN_DIR)/bin/test_crash_consistency
	@set -e; \
	for spec in "rw:16:test_lwext4_rw" "fuse:32:test_ext4_fuse" "stress:64:test_stress_fsck" "core:32:test_ext4_core" "crash:32:test_crash_consistency"; do \
	    name=$${spec%%:*}; rest=$${spec#*:}; mb=$${rest%%:*}; bin=$${rest#*:}; \
	    img=/tmp/asan_$$name.img; \
	    dd if=/dev/zero of=$$img bs=1M count=$$mb status=none; \
	    EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf $(BIN_DIR)/newfs_ext4 -v ASAN -t ext4 $$img > /dev/null; \
	    echo "[asan] running $$bin"; \
	    EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf \
	    ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	    UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
	        $(ASAN_DIR)/bin/$$bin $$img > /dev/null; \
	    rm -f $$img; \
	done
	@set -e; \
	dd if=/dev/zero of=/tmp/asan_fuzz.img bs=1M count=16 status=none; \
	EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf $(BIN_DIR)/newfs_ext4 -v ASAN -t ext4 /tmp/asan_fuzz.img > /dev/null; \
	echo "[asan] running test_corrupt_fuzz"; \
	EXT4MAC_CONFIG=/tmp/ext4mac_test_nonexistent.conf \
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
	UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
	    $(ASAN_DIR)/bin/test_corrupt_fuzz /tmp/asan_fuzz.img > /dev/null; \
	rm -f /tmp/asan_fuzz.img
	@echo "Sanitizer test suite passed"

clean:
	rm -rf $(BUILD_DIR) fs_bundle/ext4.fs/Contents/Resources/ext4.util fs_bundle/ext4.fs/Contents/Resources/mount_ext4 fs_bundle/ext4.fs/Contents/Resources/newfs_ext4

install: all
	./install.sh $(if $(MODE),--mode=$(MODE),)

.PHONY: all clean bundle install dist dist-source test-live bench fskit-check fskit-app test-asan
