// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "osk_runtime.h"

static volatile sig_atomic_t g_stop;
static pid_t g_child;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    if (g_child > 0) kill(g_child, SIGTERM);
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

static void write_visible_state(const char *value)
{
    char path[700];
    runtime_path("visible", path, sizeof(path));
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        (void)write(fd, value, strlen(value));
        close(fd);
    }
}

static bool proc_cmdline_is(long pid, const char *exe_name)
{
    if (pid <= 1) return false;
    char proc[64];
    snprintf(proc, sizeof(proc), "/proc/%ld/cmdline", pid);
    FILE *c = fopen(proc, "r");
    if (!c) return false;
    char cmd[512];
    size_t n = fread(cmd, 1, sizeof(cmd) - 1, c);
    fclose(c);
    cmd[n] = 0;
    if (n == 0) return false;
    const char *base = strrchr(cmd, '/');
    base = base ? base + 1 : cmd;
    return strcmp(base, exe_name) == 0;
}

static void resolve_osk_binary(char *out, size_t n)
{
    const char *env = getenv("ARMDECK_OSK_BIN");
    if (env && *env) {
        snprintf(out, n, "%s", env);
        return;
    }
    char exe[700];
    ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (len > 0) {
        exe[len] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            char sibling[760];
            snprintf(sibling, sizeof(sibling), "%s/armdeck-osk", exe);
            if (access(sibling, X_OK) == 0) {
                snprintf(out, n, "%s", sibling);
                return;
            }
        }
    }
#ifdef ARMDECK_OSK_BIN_PATH
    snprintf(out, n, "%s", ARMDECK_OSK_BIN_PATH);
#else
    snprintf(out, n, "/usr/local/bin/armdeck-osk");
#endif
}

static void log_line(const char *text)
{
    char path[700];
    runtime_path("supervisor.log", path, sizeof(path));
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char ts[32];
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm);
    dprintf(fd, "%s %s\n", ts, text);
    close(fd);
}

static void stop_existing(void)
{
    char path[700];
    runtime_path("pid", path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return;
    long pid = 0;
    int rc = fscanf(f, "%ld", &pid);
    fclose(f);
    if (rc != 1 || pid <= 1 || !proc_cmdline_is(pid, "armdeck-osk")) {
        unlink(path);
        return;
    }
    if (kill((pid_t)pid, SIGTERM) != 0 && errno == ESRCH) {
        unlink(path);
        return;
    }
    for (int i = 0; i < 20; i++) {
        if (!proc_cmdline_is(pid, "armdeck-osk")) break;
        struct timespec ts = {0, 50000000};
        nanosleep(&ts, NULL);
    }
    /* Re-validate both existence and identity before escalating, so a reused
     * PID or an unrelated armdeck-osk-settings process is never killed. */
    if (proc_cmdline_is(pid, "armdeck-osk"))
        kill((pid_t)pid, SIGKILL);
    unlink(path);
}

static void ensure_runtime_dir(void)
{
    char path[700];
    runtime_path("lock", path, sizeof(path));
    char *slash = strrchr(path, '/');
    if (slash) { *slash = 0; mkdir(path, 0700); }
}

int main(void)
{
    ensure_wayland_display();
    ensure_runtime_dir();
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    char lock_path[700];
    runtime_path("supervisor.lock", lock_path, sizeof(lock_path));
    int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd < 0) return 1;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        return 0;
    }

    stop_existing();
    char osk_bin[760];
    resolve_osk_binary(osk_bin, sizeof(osk_bin));
    int backoff = 1;
    while (!g_stop) {
        write_visible_state("0\n");
        log_line("starting armdeck-osk");
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            execl(osk_bin, "armdeck-osk", (char *)NULL);
            _exit(127);
        }
        if (pid < 0) {
            log_line("fork failed");
            sleep(backoff);
            continue;
        }
        g_child = pid;
        time_t started = time(NULL);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        g_child = 0;
        write_visible_state("0\n");
        if (g_stop) break;
        int secs = (int)(time(NULL) - started);
        char msg[160];
        if (WIFEXITED(status))
            snprintf(msg, sizeof(msg), "armdeck-osk exited code=%d after %ds",
                     WEXITSTATUS(status), secs);
        else if (WIFSIGNALED(status))
            snprintf(msg, sizeof(msg), "armdeck-osk killed signal=%d after %ds",
                     WTERMSIG(status), secs);
        else
            snprintf(msg, sizeof(msg), "armdeck-osk exited after %ds", secs);
        log_line(msg);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            /* Workspace switches close the layer surface and make the
             * keyboard exit cleanly.  Restart it immediately so the next
             * keyboard wake-up is not delayed by the crash backoff. */
            backoff = 1;
            struct timespec fast = {0, 100000000};
            nanosleep(&fast, NULL);
        } else {
            if (secs >= 5) backoff = 1;
            sleep((unsigned)backoff);
            if (backoff < 5) backoff++;
        }
    }
    if (g_child > 0) {
        kill(g_child, SIGTERM);
        waitpid(g_child, NULL, 0);
    }
    write_visible_state("0\n");
    close(lock_fd);
    return 0;
}
