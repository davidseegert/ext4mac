/**
 * @file  ext4_mode.c
 * @brief System-wide installation mode policy (Read & Write vs Read-Only).
 */

#include "ext4_mode.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

const char *ext4_install_mode_config_path(void)
{
    if (!issetugid()) {
        const char *env = getenv("EXT4MAC_CONFIG");
        if (env && env[0] != '\0')
            return env;
    }
    return EXT4MAC_CONFIG_PATH;
}

ext4_install_mode_t ext4_install_mode_get(void)
{
    const char *path = ext4_install_mode_config_path();
    FILE *f = fopen(path, "r");
    if (!f) {
        if (errno == ENOENT)
            return EXT4_INSTALL_MODE_RW;
        fprintf(stderr,
                "ext4mac: warning: cannot open %s (%s); failing safe to Read-Only mode\n",
                path, strerror(errno));
        return EXT4_INSTALL_MODE_RO;
    }

    char line[512];
    bool found_mode = false;
    ext4_install_mode_t result = EXT4_INSTALL_MODE_RO;

    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p))
            p++;
        if (*p == '\0' || *p == '#')
            continue;

        size_t len = strlen(p);
        while (len > 0 && isspace((unsigned char)p[len - 1]))
            p[--len] = '\0';

        if (strncmp(p, "mode", 4) == 0) {
            char *q = p + 4;
            while (*q && isspace((unsigned char)*q))
                q++;
            if (*q != '=')
                continue;
            q++;
            while (*q && isspace((unsigned char)*q))
                q++;

            if (strcasecmp(q, "rw") == 0 ||
                strcasecmp(q, "read-write") == 0 ||
                strcasecmp(q, "readwrite") == 0) {
                found_mode = true;
                result = EXT4_INSTALL_MODE_RW;
            } else if (strcasecmp(q, "ro") == 0 ||
                       strcasecmp(q, "read-only") == 0 ||
                       strcasecmp(q, "readonly") == 0) {
                found_mode = true;
                result = EXT4_INSTALL_MODE_RO;
            } else {
                fprintf(stderr,
                        "ext4mac: warning: invalid mode '%s' in %s; failing safe to Read-Only mode\n",
                        q, path);
                fclose(f);
                return EXT4_INSTALL_MODE_RO;
            }
        }
    }

    fclose(f);

    if (!found_mode) {
        fprintf(stderr,
                "ext4mac: warning: no mode= entry found in %s; failing safe to Read-Only mode\n",
                path);
        return EXT4_INSTALL_MODE_RO;
    }

    return result;
}

bool ext4_install_mode_is_read_only(void)
{
    return ext4_install_mode_get() == EXT4_INSTALL_MODE_RO;
}

const char *ext4_install_mode_name(ext4_install_mode_t mode)
{
    return (mode == EXT4_INSTALL_MODE_RO) ? "Read-Only" : "Read & Write";
}
