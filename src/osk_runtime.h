// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef ARMDECK_OSK_RUNTIME_H
#define ARMDECK_OSK_RUNTIME_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* All components (keyboard, supervisor, input daemon, settings GUI) share the
 * same per-display runtime directory layout:
 *   $XDG_RUNTIME_DIR/armdeck-osk/osk-<WAYLAND_DISPLAY>.<suffix>
 * The legacy unsuffixed settings flag is only accepted as a fallback for old
 * GUI/session launchers. */

static inline void osk_rt_ensure_wayland_display(void)
{
    const char *wd = getenv("WAYLAND_DISPLAY");
    if (wd && *wd) return;
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !*rt) return;
    for (int i = 0; i < 8; i++) {
        char p[700];
        snprintf(p, sizeof(p), "%s/wayland-%d", rt, i);
        if (access(p, F_OK) == 0) {
            setenv("WAYLAND_DISPLAY", strrchr(p, '/') + 1, 1);
            return;
        }
    }
}

static inline void osk_rt_display_suffix(char *safe, size_t n)
{
    const char *wd = getenv("WAYLAND_DISPLAY");
    size_t j = 0;
    if (wd && *wd) {
        for (const char *p = wd; *p && j + 1 < n; p++)
            safe[j++] = (*p == '/' || *p == ' ') ? '_' : *p;
    }
    if (j == 0) snprintf(safe, n, "default");
    else safe[j] = 0;
}

static inline void osk_rt_path(const char *suffix, char *out, size_t n)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char safe[96];
    osk_rt_display_suffix(safe, sizeof(safe));
    snprintf(out, n, "%s/armdeck-osk/osk-%s.%s",
             runtime && *runtime ? runtime : "/tmp", safe, suffix);
}

static inline void osk_rt_dir(char *out, size_t n)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    snprintf(out, n, "%s/armdeck-osk",
             runtime && *runtime ? runtime : "/tmp");
}

static inline void osk_rt_legacy_path(const char *suffix, char *out, size_t n)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    snprintf(out, n, "%s/armdeck-osk/%s",
             runtime && *runtime ? runtime : "/tmp", suffix);
}

static inline void osk_rt_ensure_dir(void)
{
    char dir[700];
    osk_rt_dir(dir, sizeof(dir));
    mkdir(dir, 0700);
}

#endif
