// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "osk_runtime.h"

#define MAX_DEVICES 16
#define SCAN_MAX_EVENTS 128
#define LONG_BITS (sizeof(unsigned long) * 8)
#define DELETE_LONG_MS 600
#define STICK_DEADZONE 12000
#define REPEAT_FIRST_MS 240
#define REPEAT_MS 90

enum {
    FAMILY_GENERIC = 0,
    FAMILY_NINTENDO,
    FAMILY_XBOX,
    FAMILY_PLAYSTATION,
};

typedef struct {
    int fd;
    char path[64];
    bool grabbed;
    int family;
    int rt_threshold;
    unsigned char keys_down[(KEY_MAX + 8) / 8];
    int keys_down_count;
    bool guide_down;
    bool select_down;
    bool toggle_latched;
    bool delete_down;
    uint32_t delete_at;
    bool rt_down;
    int hat_x, hat_y;
    int stick_x, stick_y;
    int axis_dir;
    uint32_t axis_next;
} Device;

static Device g_dev[MAX_DEVICES];
static int g_dev_count;
static bool g_grab_held;
static bool g_wait_visible_clear;
static uint32_t g_wait_clear_until;
static bool g_settings_active;
static int g_reported_family = -1;
static uint32_t g_pad_next;
static int g_inotify_fd = -1;
static bool g_rescan;
static uint32_t g_last_scan_ms;
static volatile sig_atomic_t g_stop;

/* Non-gamepad event nodes we already opened and rejected.  Remembering their
 * inode prevents reopening/closing them every scan: each close of an evdev
 * node runs input_close_device() -> synchronize_rcu(), which used to freeze
 * the input daemon for hundreds of milliseconds and made gamepad navigation
 * on the on-screen keyboard feel stuck. */
typedef struct {
    char path[64];
    ino_t ino;
} IgnoredNode;
static IgnoredNode *g_ignored;
static int g_ignored_count;
static int g_ignored_cap;

enum { DIR_NONE = 0, DIR_UP, DIR_DOWN, DIR_LEFT, DIR_RIGHT };

static bool ignored_match(const char *path, ino_t ino)
{
    for (int i = 0; i < g_ignored_count; i++) {
        if (g_ignored[i].ino == ino && strcmp(g_ignored[i].path, path) == 0)
            return true;
    }
    return false;
}

static void ignored_add(const char *path, ino_t ino)
{
    for (int i = 0; i < g_ignored_count; i++) {
        if (strcmp(g_ignored[i].path, path) == 0) {
            g_ignored[i].ino = ino;
            return;
        }
    }
    if (g_ignored_count >= g_ignored_cap) {
        int newcap = g_ignored_cap ? g_ignored_cap * 2 : 32;
        IgnoredNode *n = realloc(g_ignored, (size_t)newcap * sizeof(*n));
        if (!n) return;
        g_ignored = n;
        g_ignored_cap = newcap;
    }
    snprintf(g_ignored[g_ignored_count].path,
             sizeof(g_ignored[g_ignored_count].path), "%s", path);
    g_ignored[g_ignored_count].ino = ino;
    g_ignored_count++;
}

static void inotify_init_watch(void)
{
    g_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_inotify_fd < 0) return;
    if (inotify_add_watch(g_inotify_fd, "/dev/input",
                          IN_CREATE | IN_DELETE | IN_ATTRIB |
                          IN_MOVED_TO | IN_MOVED_FROM) < 0) {
        close(g_inotify_fd);
        g_inotify_fd = -1;
    }
}

static void inotify_drain(void)
{
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (read(g_inotify_fd, buf, sizeof(buf)) > 0) {}
    g_rescan = true;
}

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static bool bit_set(const unsigned long *bits, int code)
{
    return ((bits[code / LONG_BITS] >> (code % LONG_BITS)) & 1UL) != 0;
}

static int detect_family(int fd)
{
    char name[256] = {0};
    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) return FAMILY_GENERIC;
    if (strcasestr(name, "nintendo") || strcasestr(name, "switch") ||
        strcasestr(name, "joy-con") || strcasestr(name, "joycon") ||
        strcasestr(name, "pro controller"))
        return FAMILY_NINTENDO;
    if (strcasestr(name, "xbox") || strcasestr(name, "x-box") ||
        strcasestr(name, "xinput") || strcasestr(name, "microsoft"))
        return FAMILY_XBOX;
    if (strcasestr(name, "playstation") || strcasestr(name, "dualshock") ||
        strcasestr(name, "dualsense") || strcasestr(name, "sony") ||
        strcasestr(name, "ps3") || strcasestr(name, "ps4") ||
        strcasestr(name, "ps5") || strcasestr(name, "wireless controller"))
        return FAMILY_PLAYSTATION;
    return FAMILY_GENERIC;
}

static bool is_gamepad(int fd)
{
    unsigned long evbit[(EV_MAX + LONG_BITS - 1) / LONG_BITS] = {0};
    unsigned long keybit[(KEY_MAX + LONG_BITS - 1) / LONG_BITS] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbit)), evbit) < 0) return false;
    if (!bit_set(evbit, EV_KEY)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybit)), keybit) < 0) return false;
    return bit_set(keybit, BTN_SOUTH) || bit_set(keybit, BTN_DPAD_UP) ||
           bit_set(keybit, BTN_GAMEPAD);
}

static void scan(void)
{
    for (int i = 0; i < SCAN_MAX_EVENTS && g_dev_count < MAX_DEVICES; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        bool exists = false;
        for (int j = 0; j < g_dev_count; j++)
            if (!strcmp(g_dev[j].path, path)) exists = true;
        if (exists) continue;
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (ignored_match(path, st.st_ino)) continue;
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (!is_gamepad(fd)) {
            close(fd);
            ignored_add(path, st.st_ino);
            continue;
        }
        Device *d = &g_dev[g_dev_count];
        memset(d, 0, sizeof(*d));
        d->fd = fd;
        snprintf(d->path, sizeof(d->path), "%s", path);
        d->grabbed = false;
        d->family = detect_family(fd);
        d->rt_threshold = 12000;
        struct input_absinfo ai;
        if (ioctl(fd, EVIOCGABS(ABS_RZ), &ai) == 0 && ai.maximum > 0)
            d->rt_threshold = ai.maximum / 2;
        g_dev_count++;
    }
}

static void ensure_wayland_display(void)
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

static void runtime_path(const char *suffix, char *out, size_t n)
{
    osk_rt_path(suffix, out, n);
}

static bool pid_alive_named(long pid, const char *exe_name)
{
    if (pid <= 1) return false;
    errno = 0;
    int rc = kill((pid_t)pid, 0);
    if (rc != 0 && errno != EPERM) return false;
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/%ld/cmdline", pid);
    FILE *c = fopen(proc, "r");
    if (c) {
        char cmd[512];
        size_t n = fread(cmd, 1, sizeof(cmd) - 1, c);
        fclose(c);
        cmd[n] = 0;
        if (n == 0) return false; /* zombie or vanished */
        const char *base = strrchr(cmd, '/');
        base = base ? base + 1 : cmd;
        if (strcmp(base, exe_name) != 0) return false; /* PID reused */
    }
    return true;
}

static bool settings_active(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    long pid = 0;
    int rc = fscanf(f, "%ld", &pid);
    fclose(f);
    if (rc != 1 || !pid_alive_named(pid, "armdeck-osk-settings")) {
        unlink(path);
        return false;
    }
    return true;
}

static bool keyboard_visible(void)
{
    char path[600];
    runtime_path("visible", path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char c = 0;
    if (fread(&c, 1, 1, f) != 1) c = 0;
    fclose(f);
    if (c != '1') return false;
    char pid_path[600];
    runtime_path("pid", pid_path, sizeof(pid_path));
    FILE *pf = fopen(pid_path, "r");
    if (!pf) return false;
    long pid = 0;
    int rc = fscanf(pf, "%ld", &pid);
    fclose(pf);
    if (rc != 1 || !pid_alive_named(pid, "armdeck-osk")) return false;
    return true;
}

static void log_cmd(const char *cmd)
{
    const char *path = getenv("ARMDECK_OSK_LOG");
    if (!path || !*path) return;
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%u %s\n", now_ms(), cmd);
    fclose(f);
}

static void send_cmd(const char *cmd)
{
    char path[600];
    runtime_path("sock", path, sizeof(path));
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    log_cmd(cmd);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        char line[64];
        snprintf(line, sizeof(line), "%s\n", cmd);
        (void)send(fd, line, strlen(line), MSG_NOSIGNAL);
    }
    close(fd);
}

static void remove_device(int idx)
{
    if (idx < 0 || idx >= g_dev_count) return;
    if (g_dev[idx].fd >= 0) close(g_dev[idx].fd);
    g_dev[idx] = g_dev[--g_dev_count];
    memset(&g_dev[g_dev_count], 0, sizeof(g_dev[g_dev_count]));
}

static int total_keys_down(void)
{
    int total = 0;
    for (int i = 0; i < g_dev_count; i++)
        total += g_dev[i].keys_down_count;
    return total;
}

static void reset_device_activity(Device *d)
{
    d->hat_x = 0;
    d->hat_y = 0;
    d->stick_x = 0;
    d->stick_y = 0;
    d->axis_dir = DIR_NONE;
    d->axis_next = 0;
    d->delete_down = false;
    d->delete_at = 0;
    d->rt_down = false;
}

static void reset_all_activity(void)
{
    for (int i = 0; i < g_dev_count; i++) reset_device_activity(&g_dev[i]);
}

static void grab_all(bool grab)
{
    for (int i = 0; i < g_dev_count; i++) {
        if (g_dev[i].fd < 0) continue;
        int mode = grab ? 1 : 0;
        int rc = ioctl(g_dev[i].fd, EVIOCGRAB, mode);
        if (rc == 0)
            g_dev[i].grabbed = grab;
        else if (!grab)
            g_dev[i].grabbed = false;
    }
}

static void sync_grab(bool file_visible)
{
    uint32_t now = now_ms();
    if (g_wait_visible_clear) {
        if (!file_visible || (int32_t)(now - g_wait_clear_until) >= 0)
            g_wait_visible_clear = false;
        else {
            if (g_grab_held) {
                grab_all(false);
                g_grab_held = false;
            }
            return;
        }
    }
    if (!file_visible) reset_all_activity();
    if (file_visible != g_grab_held) {
        if (file_visible && total_keys_down() > 0)
            return;
        grab_all(file_visible);
        g_grab_held = file_visible;
    }
}

static int device_index_for_fd(int fd)
{
    for (int i = 0; i < g_dev_count; i++)
        if (g_dev[i].fd == fd) return i;
    return -1;
}

/* Face buttons follow the Linux evdev positional layout:
 *   BTN_SOUTH = bottom, BTN_EAST = right, BTN_NORTH = top, BTN_WEST = left.
 * The printed labels differ per family:
 *   Nintendo: B=bottom, A=right, X=top, Y=left
 *   Xbox:     A=bottom, B=right, Y=top, X=left
 *   PS:       cross=bottom, circle=right, triangle=top, square=left
 * The on-screen keyboard uses confirm = A/cross, cancel = B/circle,
 * matching Taiji's own controller mapping (backend.c).  Nintendo therefore
 * swaps confirm/cancel relative to the other families; do not use printed
 * labels on the evdev codes here (BTN_EAST is A on Switch, B on Xbox).
 */
static const char *face_cmd(int code, int family)
{
    if (family == FAMILY_NINTENDO) {
        switch (code) {
            case BTN_SOUTH: return "cancel";    /* printed B, bottom */
            case BTN_EAST:  return "confirm";   /* printed A, right */
            case BTN_WEST:  return "backspace"; /* printed Y, left */
            case BTN_NORTH: return "space";     /* printed X, top */
        }
    } else {
        switch (code) {
            case BTN_SOUTH: return "confirm";   /* bottom: A / cross */
            case BTN_EAST:  return "cancel";    /* right: B / circle */
            case BTN_WEST:  return "backspace"; /* left: X / square */
            case BTN_NORTH: return "space";     /* top: Y / triangle */
        }
    }
    return NULL;
}

static int delete_code_for_family(int family)
{
    (void)family;
    return BTN_WEST;
}

static int axis_direction(const Device *d)
{
    if (d->hat_x < 0) return DIR_LEFT;
    if (d->hat_x > 0) return DIR_RIGHT;
    if (d->hat_y < 0) return DIR_UP;
    if (d->hat_y > 0) return DIR_DOWN;

    int ax = d->stick_x < 0 ? -d->stick_x : d->stick_x;
    int ay = d->stick_y < 0 ? -d->stick_y : d->stick_y;
    if (ax > STICK_DEADZONE && ax >= ay)
        return d->stick_x < 0 ? DIR_LEFT : DIR_RIGHT;
    if (ay > STICK_DEADZONE)
        return d->stick_y < 0 ? DIR_UP : DIR_DOWN;
    return DIR_NONE;
}

static const char *dir_cmd(int dir)
{
    switch (dir) {
        case DIR_UP: return "up";
        case DIR_DOWN: return "down";
        case DIR_LEFT: return "left";
        case DIR_RIGHT: return "right";
        default: return NULL;
    }
}

static int current_family(void)
{
    for (int i = 0; i < g_dev_count; i++)
        if (g_dev[i].family != FAMILY_GENERIC) return g_dev[i].family;
    return FAMILY_GENERIC;
}

static const char *family_name(int family)
{
    switch (family) {
        case FAMILY_NINTENDO: return "nintendo";
        case FAMILY_XBOX: return "xbox";
        case FAMILY_PLAYSTATION: return "playstation";
        default: return "none";
    }
}

static void report_family(bool force)
{
    int fam = current_family();
    uint32_t now = now_ms();
    if (!force && fam == g_reported_family && (int32_t)(now - g_pad_next) < 0)
        return;
    char line[32];
    snprintf(line, sizeof(line), "pad %s", family_name(fam));
    send_cmd(line);
    g_reported_family = fam;
    g_pad_next = now + 2000;
}

static void axis_tick(void)
{
    bool blocked = g_settings_active || !keyboard_visible() || !g_grab_held;
    uint32_t now = now_ms();
    for (int i = 0; i < g_dev_count; i++) {
        Device *d = &g_dev[i];
        if (blocked) {
            d->axis_dir = DIR_NONE;
            continue;
        }
        int dir = axis_direction(d);
        if (dir == DIR_NONE) {
            d->axis_dir = DIR_NONE;
            continue;
        }
        if (dir != d->axis_dir) {
            d->axis_dir = dir;
            send_cmd(dir_cmd(dir));
            d->axis_next = now + REPEAT_FIRST_MS;
        } else if ((int32_t)(now - d->axis_next) >= 0) {
            send_cmd(dir_cmd(dir));
            d->axis_next = now + REPEAT_MS;
        }
    }
}

static void handle_abs(Device *d, const struct input_event *ev)
{
    if (ev->code == ABS_HAT0X) d->hat_x = ev->value;
    else if (ev->code == ABS_HAT0Y) d->hat_y = ev->value;
    else if (ev->code == ABS_X) d->stick_x = ev->value;
    else if (ev->code == ABS_Y) d->stick_y = ev->value;
    else if (ev->code == ABS_RZ) {
        int rt_threshold = d->rt_threshold;
        if (rt_threshold < 1) rt_threshold = 12000;
        if (ev->value >= rt_threshold && !d->rt_down) {
            d->rt_down = true;
            if (!g_settings_active && keyboard_visible()) send_cmd("enter");
        } else if (ev->value < rt_threshold / 2) {
            d->rt_down = false;
        }
    }
}

static void handle_key(Device *d, const struct input_event *ev)
{
    if (ev->code == BTN_MODE || ev->code == KEY_HOME) {
        if (ev->value == 1) d->guide_down = true;
        else if (ev->value == 0) { d->guide_down = false; d->toggle_latched = false; }
        return;
    }
    if (ev->code == BTN_SELECT) {
        if (ev->value == 1) d->select_down = true;
        else if (ev->value == 0) { d->select_down = false; d->toggle_latched = false; }
    }
    if (g_settings_active) return;
    if (!keyboard_visible()) {
        if (d->guide_down && d->select_down && !d->toggle_latched) {
            d->toggle_latched = true;
            send_cmd("toggle");
        }
        return;
    }

    int family = d->family;
    int delete_code = delete_code_for_family(family);
    if (ev->code == delete_code) {
        if (ev->value == 1) {
            d->delete_down = true;
            d->delete_at = now_ms();
        } else if (ev->value == 0 && d->delete_down) {
            d->delete_down = false;
            uint32_t held = now_ms() - d->delete_at;
            send_cmd(held >= DELETE_LONG_MS ? "clear" : "backspace");
        }
        return;
    }

    if (ev->value != 1) return;

    const char *cmd = face_cmd(ev->code, family);
    if (cmd) {
        if (!strcmp(cmd, "cancel")) {
            /* Release the gamepad BEFORE any socket round-trip so an A
             * pressed immediately after B is never swallowed by the grab. */
            grab_all(false);
            g_grab_held = false;
            g_wait_visible_clear = true;
            g_wait_clear_until = now_ms() + 120;
        }
        send_cmd(cmd);
        return;
    }

    switch (ev->code) {
        case BTN_DPAD_UP: send_cmd("up"); break;
        case BTN_DPAD_DOWN: send_cmd("down"); break;
        case BTN_DPAD_LEFT: send_cmd("left"); break;
        case BTN_DPAD_RIGHT: send_cmd("right"); break;
        case BTN_TR2: send_cmd("enter"); break;
        case BTN_SELECT: send_cmd("lang"); break;
        case BTN_TL: send_cmd("cand_prev"); break;
        case BTN_TR: send_cmd("cand_next"); break;
        default: break;
    }
}

static void track_key(Device *d, const struct input_event *ev)
{
    if (ev->code > KEY_MAX) return;
    unsigned char mask = (unsigned char)(1u << (ev->code & 7));
    unsigned char *b = &d->keys_down[ev->code >> 3];
    if (ev->value == 1) {
        if (!(*b & mask)) { *b |= mask; d->keys_down_count++; }
    } else if (ev->value == 0) {
        if (*b & mask) { *b &= ~mask; d->keys_down_count--; }
    }
}

static void handle_event(Device *d, const struct input_event *ev)
{
    if (ev->type == EV_ABS) handle_abs(d, ev);
    else if (ev->type == EV_KEY) {
        track_key(d, ev);
        handle_key(d, ev);
    }
}

int main(void)
{
    ensure_wayland_display();
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    char dir[600];
    runtime_path("input.lock", dir, sizeof(dir));
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = 0; mkdir(dir, 0700); }

    char lock_path[700];
    runtime_path("input.lock", lock_path, sizeof(lock_path));
    int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        return 0;
    }

    inotify_init_watch();
    scan();
    g_last_scan_ms = now_ms();
    g_rescan = false;
    char settings_flag[700];
    char legacy_settings_flag[700];
    runtime_path("settings.active", settings_flag, sizeof(settings_flag));
    osk_rt_legacy_path("settings.active", legacy_settings_flag,
                       sizeof(legacy_settings_flag));

    while (!g_stop) {
        bool s1 = settings_active(settings_flag);
        bool s2 = settings_active(legacy_settings_flag);
        g_settings_active = s1 || s2;
        bool vis = keyboard_visible() && !g_settings_active;
        sync_grab(vis);

        struct pollfd fds[MAX_DEVICES + 1];
        int n = 0;
        int ino_idx = -1;
        if (g_inotify_fd >= 0) {
            ino_idx = n;
            fds[n].fd = g_inotify_fd;
            fds[n].events = POLLIN;
            fds[n].revents = 0;
            n++;
        }
        int dev_base = n;
        for (int i = 0; i < g_dev_count; i++) {
            if (g_dev[i].fd < 0) continue;
            fds[n].fd = g_dev[i].fd;
            fds[n].events = POLLIN;
            fds[n].revents = 0;
            n++;
        }
        /* When a stick/hat direction is held, wake exactly at the next
         * repeat deadline instead of adding a 50 ms poll-timeout jitter. */
        int timeout = 50;
        uint32_t now = now_ms();
        if (vis) {
            for (int i = 0; i < g_dev_count; i++) {
                if (g_dev[i].axis_dir == DIR_NONE) continue;
                int32_t rem = (int32_t)(g_dev[i].axis_next - now);
                if (rem < 1) rem = 1;
                if (rem < timeout) timeout = rem;
            }
        }
        int pr = poll(fds, (nfds_t)n, timeout);
        if (pr > 0) {
            if (ino_idx >= 0 && (fds[ino_idx].revents & POLLIN))
                inotify_drain();
            for (int i = dev_base; i < n; i++) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
                    continue;
                bool dead = (fds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
                int di = device_index_for_fd(fds[i].fd);
                if (di < 0) continue;
                if (fds[i].revents & POLLIN) {
                    struct input_event ev;
                    ssize_t r;
                    while ((r = read(fds[i].fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev))
                        handle_event(&g_dev[di], &ev);
                    if (r < 0 && (errno == ENODEV || errno == EBADF)) dead = true;
                }
                if (dead && di < g_dev_count && g_dev[di].fd == fds[i].fd) {
                    remove_device(di);
                    g_rescan = true;
                }
            }
        }

        int old_count = g_dev_count;
        uint32_t rescan_interval = g_inotify_fd >= 0 ? 5000u : 1000u;
        if (g_dev_count < MAX_DEVICES &&
            (g_rescan || (uint32_t)(now_ms() - g_last_scan_ms) >= rescan_interval)) {
            scan();
            g_rescan = false;
            g_last_scan_ms = now_ms();
        }
        if (g_grab_held && g_dev_count > old_count) {
            for (int i = old_count; i < g_dev_count; i++) {
                if (g_dev[i].fd < 0) continue;
                if (ioctl(g_dev[i].fd, EVIOCGRAB, 1) == 0)
                    g_dev[i].grabbed = true;
            }
        }
        if (g_settings_active) {
            g_reported_family = -1;
        } else {
            report_family(false);
        }
        axis_tick();
    }

    grab_all(false);
    for (int i = 0; i < g_dev_count; i++)
        if (g_dev[i].fd >= 0) close(g_dev[i].fd);
    if (g_inotify_fd >= 0) close(g_inotify_fd);
    if (lock_fd >= 0) close(lock_fd);
    free(g_ignored);
    return 0;
}
