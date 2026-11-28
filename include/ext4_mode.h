/**
 * @file  ext4_mode.h
 * @brief System-wide installation mode policy (Read & Write vs Read-Only).
 */

#ifndef EXT4_MODE_H_
#define EXT4_MODE_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EXT4MAC_CONFIG_PATH "/etc/ext4mac.conf"

typedef enum {
    EXT4_INSTALL_MODE_RW = 0,
    EXT4_INSTALL_MODE_RO = 1
} ext4_install_mode_t;

/** Return the active configuration file path (honors EXT4MAC_CONFIG when not setuid/setgid). */
const char *ext4_install_mode_config_path(void);

/** Read the configured installation mode (defaults to RW if config is absent; fails safe to RO). */
ext4_install_mode_t ext4_install_mode_get(void);

/** Convenience helper returning true when Read-Only installation mode is active. */
bool ext4_install_mode_is_read_only(void);

/** Human-readable label for an installation mode. */
const char *ext4_install_mode_name(ext4_install_mode_t mode);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_MODE_H_ */
