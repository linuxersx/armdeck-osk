// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include "osk.h"
#ifdef __linux__
#include <malloc.h>
#endif
#include "osk_runtime.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"

#define MAX_OUTPUTS 8

typedef struct {
    struct wl_output *obj;
    uint32_t name;
    uint32_t version;
    int width;
    int height;
    int phys_width_mm;
    int phys_height_mm;
    int transform;
    int refresh_hz;
} OutputInfo;

typedef struct {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    uint32_t compositor_version;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_touch *touch;
    struct wl_output *output;
    OutputInfo outputs[MAX_OUTPUTS];
    int output_count;
    int output_w;
    int output_h;
    int output_transform;
    int refresh_hz;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wp_viewporter *viewporter;
    struct wp_fractional_scale_manager_v1 *fractional_scale_mgr;
    struct wl_surface *surface;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *fractional_scale;
    /* Compositor output scale for the surface.  The keyboard keeps its own
     * physical layout: width/height are design pixels (as at scale 1.0),
     * while the layer surface and viewport use logical pixels = design/scale. */
    double view_scale;
    int logical_width, logical_height;
    struct wl_buffer *buffers[1];
    void *shm_data[1];
    size_t shm_size[1];
    bool buffer_busy[1];
    int buffer_index;
    int buffer_width, buffer_height;
    int width, height;
    bool configured;
    bool visible;
    bool running;
    int pointer_key;
    int anim_offset;
    int anim_from;
    int anim_to;
    uint32_t anim_start;
    uint32_t anim_duration;
    bool anim_active;
    bool anim_pending;

    struct zwp_input_method_manager_v2 *im_manager;
    struct zwp_input_method_v2 *im;
    bool im_active;
    uint32_t im_serial;
    uint32_t im_purpose;
    uint32_t im_cursor;
    uint32_t im_anchor;
    bool im_has_surrounding;
    char im_surrounding[4096];
    uint32_t im_mirror_cursor;
    int socket_fd;
    struct { int fd; bool attached; } clients[16];
    int client_count;
    Osk osk;
} OskApp;

static OskApp g_app;

#define CANDIDATE_BAR_H 42

static OskConfig g_cfg;
static OskPalette g_taiji_palette;
static bool g_has_taiji_palette;
static struct timespec g_cfg_mtime;
static uint32_t g_cfg_poll_ms;
static volatile sig_atomic_t g_signal_stop;

static uint32_t g_press_ms;
static int g_press_index = -1;

static uint32_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static void redraw(OskApp *app);
static void create_buffer(OskApp *app);
static void destroy_buffers(OskApp *app);
static void ensure_surface(OskApp *app);
static void destroy_surface(OskApp *app);
static void update_surface_size(OskApp *app);
static void unmap_surface(OskApp *app);
static void start_animation(OskApp *app, int from, int to, uint32_t duration);
static void anim_tick(OskApp *app);
static void apply_input_region(OskApp *app);
static void reload_config(OskApp *app, bool force);
static void apply_theme_command(OskApp *app, const char *args);
static void create_buffer(OskApp *app);
static void show_keyboard(OskApp *app);
static void hide_keyboard(OskApp *app);

static double osk_view_scale(OskApp *app)
{
    double s = app->view_scale;
    if (!(s >= 0.5 && s <= 4.0)) s = 1.0;
    return s;
}

static int fixed_to_design(OskApp *app, wl_fixed_t v)
{
    return (int)lround(wl_fixed_to_double(v) * osk_view_scale(app));
}

static char g_pid_path[700];
static void osk_runtime_path(const char *suffix, char *out, size_t n);

static void remove_pid_file(void)
{
    if (g_pid_path[0]) unlink(g_pid_path);
}

static void mark_hidden_on_exit(void)
{
    char path[700];
    osk_runtime_path("visible", path, sizeof(path));
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) { (void)write(fd, "0\n", 2); close(fd); }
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

static void osk_runtime_path(const char *suffix, char *out, size_t n)
{
    osk_rt_path(suffix, out, n);
}

static void write_visible_state(OskApp *app)
{
    char path[600];
    osk_runtime_path("visible", path, sizeof(path));
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0) {
        const char *v = app->visible ? "1\n" : "0\n";
        (void)write(fd, v, 2);
        close(fd);
    }
}

static void client_remove(OskApp *app, int idx)
{
    if (idx < 0 || idx >= app->client_count) return;
    close(app->clients[idx].fd);
    app->clients[idx] = app->clients[--app->client_count];
}

static void send_clients(OskApp *app, const char *line)
{
    if (!line || !*line) return;
    size_t len = strlen(line);
    for (int i = app->client_count - 1; i >= 0; i--) {
        if (!app->clients[i].attached) continue;
        int fd = app->clients[i].fd;
        ssize_t n = send(fd, line, len, MSG_NOSIGNAL);
        if (n != (ssize_t)len) client_remove(app, i);
    }
}

static void clear_composition_state(OskApp *app, bool reset_rime)
{
    app->osk.preedit[0] = 0;
    app->osk.candidate_count = 0;
    app->osk.candidate_page = 0;
    app->osk.candidate_mode = false;
    app->osk.candidate_focus = 0;
    if (reset_rime && app->osk.rime_ready) osk_rime_reset(&app->osk.rime);
}

static void set_rime_chinese_option(OskApp *app)
{
    if (!app->osk.rime_ready) return;
    osk_rime_set_chinese(&app->osk.rime,
                         app->osk.lang == 1 && !app->osk.numeric);
}

/* Rime and its dictionary data cost several MB even when the keyboard is in
 * English mode.  Load it only when Chinese input is actually requested. */
static void ensure_rime(OskApp *app)
{
    if (!app || app->osk.rime_ready) return;
    if (getenv("ARMDECK_OSK_DISABLE_RIME")) return;
    app->osk.rime_ready = osk_rime_init(&app->osk.rime);
    if (app->osk.rime_ready) set_rime_chinese_option(app);
}

static void set_numeric_mode(OskApp *app, int numeric)
{
    numeric = numeric ? 1 : 0;
    if (app->osk.numeric == numeric) return;
    app->osk.numeric = numeric;
    if (numeric) app->osk.layer = 0;
    g_press_index = -1;
    app->osk.pressed = -1;
    clear_composition_state(app, true);
    set_rime_chinese_option(app);
    if (app->width > 0) osk_layout(&app->osk, app->width, app->height);
    app->osk.focus = 0;
    if (app->surface) apply_input_region(app);
}

static bool purpose_numeric(uint32_t purpose)
{
    /* text-input-v3 content purpose: digits, number, phone, date, time, datetime */
    return purpose == 2 || purpose == 3 || purpose == 4 ||
           purpose == 9 || purpose == 10 || purpose == 11;
}

static bool im_commit_text(OskApp *app, const char *text)
{
    if (!app->im || !app->im_active || !text || !*text) return false;
    zwp_input_method_v2_commit_string(app->im, text);
    zwp_input_method_v2_commit(app->im, app->im_serial);
    return true;
}

static size_t utf8_prev_char_len(const char *s, size_t cursor)
{
    if (!s || cursor == 0) return 0;
    size_t k = 1;
    while (k < cursor && k < 4 &&
           ((unsigned char)s[cursor - k] & 0xC0) == 0x80)
        k++;
    unsigned char lead = (unsigned char)s[cursor - k];
    size_t expect = 1;
    if ((lead & 0x80) == 0) expect = 1;
    else if ((lead & 0xE0) == 0xC0) expect = 2;
    else if ((lead & 0xF0) == 0xE0) expect = 3;
    else if ((lead & 0xF8) == 0xF0) expect = 4;
    else return 1; /* malformed continuation byte */
    if (k != expect) return 1;
    return k;
}

static bool im_delete_backspace(OskApp *app)
{
    if (!app->im || !app->im_active) return false;
    if (app->im_has_surrounding) {
        size_t len = strlen(app->im_surrounding);
        size_t cursor = app->im_mirror_cursor;
        if (cursor > len) cursor = len;
        if (cursor > 0) {
            size_t n = utf8_prev_char_len(app->im_surrounding, cursor);
            if (n == 0) n = 1;
            zwp_input_method_v2_delete_surrounding_text(app->im,
                                                        (uint32_t)n, 0);
            zwp_input_method_v2_commit(app->im, app->im_serial);
            return true;
        }
        /* cursor == 0: there is nothing before the cursor to delete via
         * surrounding text; fall through to a plain backspace commit. */
    }
    /* Terminals like Konsole do not expose surrounding text.  A plain
     * backspace byte is handled by the line editor (readline). */
    zwp_input_method_v2_commit_string(app->im, "\b");
    zwp_input_method_v2_commit(app->im, app->im_serial);
    return true;
}

static void commit_text(OskApp *app, const char *text)
{
    if (!text || !*text) return;
    if (im_commit_text(app, text)) return;
    char line[256];
    snprintf(line, sizeof(line), "TEXT %s\n", text);
    send_clients(app, line);
}

static void update_rime_context(OskApp *app)
{
    if (!app->osk.rime_ready) return;
    char pre[OSK_MAX_TEXT] = "";
    char cand[OSK_MAX_CANDIDATES][64] = {{0}};
    int count = 0, page = 0;
    bool last = true;
    if (osk_rime_context(&app->osk.rime, pre, sizeof(pre), cand,
                         OSK_MAX_CANDIDATES, &count, &page, &last)) {
        snprintf(app->osk.preedit, sizeof(app->osk.preedit), "%s", pre);
        app->osk.candidate_count = count;
        app->osk.candidate_page = page;
        for (int i = 0; i < count; i++)
            snprintf(app->osk.candidates[i].text,
                     sizeof(app->osk.candidates[i].text), "%s", cand[i]);
    } else {
        app->osk.preedit[0] = 0;
        app->osk.candidate_count = 0;
    }
    if (app->osk.candidate_focus >= app->osk.candidate_count)
        app->osk.candidate_focus = 0;
    app->osk.candidate_mode = false;
}

static void commit_rime_result(OskApp *app)
{
    if (!app->osk.rime_ready) return;
    char out[OSK_MAX_TEXT] = "";
    if (osk_rime_commit(&app->osk.rime, out, sizeof(out)))
        commit_text(app, out);
    app->osk.preedit[0] = 0;
    app->osk.candidate_count = 0;
    update_rime_context(app);
}

static void rime_text_key(OskApp *app, const char *text)
{
    if (!app->osk.rime_ready || !text || !*text) return;
    int keysym = (unsigned char)tolower((unsigned char)text[0]);
    osk_rime_key(&app->osk.rime, keysym, app->osk.shift);
    update_rime_context(app);
}

static void toggle_language(OskApp *app)
{
    app->osk.lang = app->osk.lang ? 0 : 1;
    clear_composition_state(app, true);
    if (app->osk.lang == 1) ensure_rime(app);
    set_rime_chinese_option(app);
    if (app->width > 0) osk_layout(&app->osk, app->width, app->height);
}

static void toggle_symbols(OskApp *app)
{
    app->osk.layer = app->osk.layer ? 0 : 1;
    clear_composition_state(app, true);
    set_rime_chinese_option(app);
    if (app->width > 0) osk_layout(&app->osk, app->width, app->height);
    app->osk.focus = 0;
}

static void activate_key(OskApp *app, int index)
{
    if (index < 0 || index >= app->osk.key_count) return;
    if (app->osk.lang == 1) ensure_rime(app);
    OskKey *k = &app->osk.keys[index];
    char text[2] = {0};
    switch (k->action) {
        case OSK_KEY_TEXT:
            if (app->osk.numeric) {
                commit_text(app, k->text);
                break;
            }
            if (app->osk.layer == 1) {
                commit_text(app, k->text);
                break;
            }
            text[0] = k->text[0];
            if (app->osk.shift && text[0] >= 'a' && text[0] <= 'z')
                text[0] = (char)(text[0] - 'a' + 'A');
            if (app->osk.lang == 1 && app->osk.rime_ready) {
                bool selected = false;
                if (text[0] >= '1' && text[0] <= '8' &&
                    app->osk.candidate_count > 0) {
                    int idx = text[0] - '1';
                    if (idx < app->osk.candidate_count) {
                        osk_rime_select(&app->osk.rime, idx);
                        commit_rime_result(app);
                        selected = true;
                    }
                }
                if (!selected) rime_text_key(app, text);
            } else if (app->osk.lang == 1) {
                size_t n = strlen(app->osk.preedit);
                if (n + 1 < sizeof(app->osk.preedit)) {
                    app->osk.preedit[n] = k->text[0];
                    app->osk.preedit[n + 1] = 0;
                }
            } else {
                commit_text(app, text);
            }
            break;
        case OSK_KEY_BACKSPACE:
            if (app->osk.numeric) {
                if (!im_delete_backspace(app)) send_clients(app, "BACKSPACE\n");
                break;
            }
            if (app->osk.layer == 1) {
                if (!im_delete_backspace(app)) send_clients(app, "BACKSPACE\n");
                break;
            }
            if (app->osk.lang == 1 && app->osk.rime_ready &&
                (app->osk.preedit[0] || app->osk.candidate_count > 0)) {
                osk_rime_backspace(&app->osk.rime);
                update_rime_context(app);
            } else if (app->osk.lang == 1 && app->osk.preedit[0]) {
                size_t n = strlen(app->osk.preedit);
                app->osk.preedit[n - 1] = 0;
            } else {
                if (!im_delete_backspace(app)) send_clients(app, "BACKSPACE\n");
            }
            break;
        case OSK_KEY_SHIFT:
            app->osk.shift = !app->osk.shift;
            osk_layout(&app->osk, app->width, app->height);
            break;
        case OSK_KEY_ENTER:
            if (app->osk.numeric) {
                if (!im_commit_text(app, "\n")) send_clients(app, "ENTER\n");
                break;
            }
            if (app->osk.layer == 1) {
                if (!im_commit_text(app, "\n")) send_clients(app, "ENTER\n");
                break;
            }
            if (app->osk.lang == 1 && app->osk.rime_ready &&
                (app->osk.preedit[0] || app->osk.candidate_count > 0)) {
                osk_rime_commit_composition(&app->osk.rime);
                commit_rime_result(app);
            } else if (app->osk.lang == 1 && app->osk.preedit[0]) {
                commit_text(app, app->osk.preedit);
                app->osk.preedit[0] = 0;
            } else {
                if (!im_commit_text(app, "\n")) send_clients(app, "ENTER\n");
            }
            break;
        case OSK_KEY_SPACE:
            if (app->osk.lang == 1 && app->osk.rime_ready &&
                app->osk.candidate_count > 0) {
                osk_rime_select(&app->osk.rime, 0);
                commit_rime_result(app);
            } else {
                commit_text(app, " ");
            }
            break;
        case OSK_KEY_LANG:
            toggle_language(app);
            break;
        case OSK_KEY_SYMBOLS:
            toggle_symbols(app);
            break;
        case OSK_KEY_HIDE:
            send_clients(app, "CANCEL\n");
            hide_keyboard(app);
            return;
        case OSK_KEY_CLEAR:
            if (app->im && app->im_active && app->im_has_surrounding &&
                app->im_cursor > 0) {
                zwp_input_method_v2_delete_surrounding_text(app->im,
                                                            app->im_cursor, 0);
                zwp_input_method_v2_commit(app->im, app->im_serial);
            } else {
                send_clients(app, "CLEAR\n");
            }
            break;
    }
    redraw(app);
}

static void handle_command(OskApp *app, const char *cmd)
{
    if (!strcmp(cmd, "show")) { show_keyboard(app); return; }
    else if (!strcmp(cmd, "hide")) { hide_keyboard(app); return; }
    else if (!strcmp(cmd, "reload")) { reload_config(app, true); return; }
    else if (!strcmp(cmd, "clear")) { send_clients(app, "CLEAR\n"); return; }
    else if (!strncmp(cmd, "text ", 5)) {
        commit_text(app, cmd + 5);
        if (app->visible) redraw(app);
        return;
    }
    else if (!strncmp(cmd, "theme ", 6)) { apply_theme_command(app, cmd + 6); return; }
    else if (!strncmp(cmd, "pad ", 4)) {
        const char *p = cmd + 4;
        app->osk.pad_family = !strcmp(p, "nintendo") ? 1 :
                              !strcmp(p, "xbox") ? 2 :
                              !strcmp(p, "playstation") ? 3 : 0;
        if (app->visible) redraw(app);
        return;
    }
    else if (!strcmp(cmd, "cand_next") || !strcmp(cmd, "cand_prev")) {
        if (app->osk.candidate_count > 0) {
            if (!app->osk.candidate_mode) {
                app->osk.candidate_mode = true;
                app->osk.candidate_focus = 0;
            } else if (!strcmp(cmd, "cand_next")) {
                app->osk.candidate_focus =
                    (app->osk.candidate_focus + 1) % app->osk.candidate_count;
            } else {
                app->osk.candidate_focus =
                    (app->osk.candidate_focus + app->osk.candidate_count - 1) %
                    app->osk.candidate_count;
            }
            if (app->visible) redraw(app);
        }
        return;
    }
    else if (!strcmp(cmd, "toggle")) {
        if (app->visible) hide_keyboard(app); else show_keyboard(app);
        return;
    } else if (!strcmp(cmd, "up")) osk_move_focus(&app->osk, 0, -1);
    else if (!strcmp(cmd, "down")) osk_move_focus(&app->osk, 0, 1);
    else if (!strcmp(cmd, "left")) osk_move_focus(&app->osk, -1, 0);
    else if (!strcmp(cmd, "right")) osk_move_focus(&app->osk, 1, 0);
    else if (!strcmp(cmd, "confirm")) {
        if (app->osk.candidate_mode && app->osk.candidate_count > 0 &&
            app->osk.rime_ready) {
            int idx = app->osk.candidate_focus;
            if (idx < 0 || idx >= app->osk.candidate_count) idx = 0;
            osk_rime_select(&app->osk.rime, idx);
            commit_rime_result(app);
            app->osk.candidate_mode = false;
            app->osk.candidate_focus = 0;
            if (app->visible) redraw(app);
            return;
        }
        activate_key(app, app->osk.focus);
        return;
    }
    else if (!strcmp(cmd, "cancel")) {
        send_clients(app, "CANCEL\n");
        hide_keyboard(app);
        return;
    }
    else if (!strcmp(cmd, "backspace")) {
        int i = app->osk.focus;
        for (int k = 0; k < app->osk.key_count; k++)
            if (app->osk.keys[k].action == OSK_KEY_BACKSPACE) { i = k; break; }
        activate_key(app, i);
        return;
    }
    else if (!strcmp(cmd, "space")) commit_text(app, " ");
    else if (!strcmp(cmd, "enter")) {
        int i = app->osk.focus;
        for (int k = 0; k < app->osk.key_count; k++)
            if (app->osk.keys[k].action == OSK_KEY_ENTER) { i = k; break; }
        activate_key(app, i);
        return;
    }
    else if (!strcmp(cmd, "numeric") || !strcmp(cmd, "alpha")) {
        int numeric = !strcmp(cmd, "numeric") ? 1 : 0;
        set_numeric_mode(app, numeric);
    }
    else if (!strcmp(cmd, "lang")) {
        toggle_language(app);
    }
    else if (!strcmp(cmd, "symbols")) {
        toggle_symbols(app);
    }
    if (app->visible) redraw(app);
}

static void socket_event(OskApp *app)
{
    for (;;) {
        int fd = accept4(app->socket_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        if (app->client_count < (int)(sizeof(app->clients) / sizeof(app->clients[0]))) {
            app->clients[app->client_count].fd = fd;
            app->clients[app->client_count].attached = false;
            app->client_count++;
        } else {
            close(fd);
        }
    }
}

/* Keep every accepted connection in the poll set for its whole lifetime.
 * A client may send attach/show once and then hide/show many times later;
 * dropping the fd after the first read made later show/hide commands never
 * arrive, so the keyboard could not reappear after being collapsed. */
static void client_read(OskApp *app, int idx)
{
    if (idx < 0 || idx >= app->client_count) return;
    int fd = app->clients[idx].fd;
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (n <= 0) {
        client_remove(app, idx);
        return;
    }
    buf[n] = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\r\n", &save); line;
         line = strtok_r(NULL, "\r\n", &save)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;
        if (!strcmp(p, "attach")) {
            app->clients[idx].attached = true;
        } else {
            handle_command(app, p);
        }
    }
}

static void shm_format(void *data, struct wl_shm *shm, uint32_t format)
{
    (void)data; (void)shm; (void)format;
}

static const struct wl_shm_listener shm_listener = { shm_format };

static int find_output_index(OskApp *app, struct wl_output *output)
{
    for (int i = 0; i < app->output_count; i++)
        if (app->outputs[i].obj == output) return i;
    return -1;
}

static void apply_primary_output(OskApp *app)
{
    if (app->output_count > 0) {
        OutputInfo *o = &app->outputs[0];
        app->output = o->obj;
        app->output_w = o->width > 0 ? o->width : 1280;
        app->output_h = o->height > 0 ? o->height : 720;
        app->output_transform = o->transform;
        app->refresh_hz = o->refresh_hz;
    } else {
        app->output = NULL;
        app->output_w = 1280;
        app->output_h = 720;
        app->output_transform = WL_OUTPUT_TRANSFORM_NORMAL;
        app->refresh_hz = 0;
    }
}

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform)
{
    (void)x; (void)y; (void)subpixel; (void)make; (void)model;
    OskApp *app = data;
    int idx = find_output_index(app, output);
    if (idx < 0) return;
    OutputInfo *o = &app->outputs[idx];
    o->phys_width_mm = pw;
    o->phys_height_mm = ph;
    o->transform = transform;
    if (idx == 0) app->output_transform = transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    OskApp *app = data;
    int idx = find_output_index(app, output);
    if (idx < 0) return;
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        OutputInfo *o = &app->outputs[idx];
        o->width = width;
        o->height = height;
        if (refresh > 0) o->refresh_hz = (int)((refresh + 500) / 1000);
        if (idx == 0) {
            app->output_w = width;
            app->output_h = height;
            if (refresh > 0) app->refresh_hz = o->refresh_hz;
        }
    }
}

static void output_done(void *data, struct wl_output *output) { (void)data; (void)output; }
static void output_scale(void *data, struct wl_output *output, int32_t factor)
{ (void)data; (void)output; (void)factor; }

static const struct wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale
};

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *surface,
                            uint32_t serial, uint32_t width, uint32_t height)
{
    OskApp *app = data;
    if (surface != app->layer_surface) return;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    double s = osk_view_scale(app);
    app->logical_width = (int)width;
    app->logical_height = (int)height;
    app->width = (int)lround((double)width * s);
    app->height = (int)lround((double)height * s);
    if (app->width < 1) app->width = 1;
    if (app->height < 1) app->height = 1;
    app->configured = true;
    osk_layout(&app->osk, app->width, app->height);
    if (app->visible) apply_input_region(app);
    if (app->viewport && app->logical_width > 0 && app->logical_height > 0)
        wp_viewport_set_destination(app->viewport, app->logical_width,
                                    app->logical_height);
    if (app->visible) {
        if (app->anim_pending) {
            app->anim_pending = false;
            if (g_cfg.animate && g_cfg.anim_ms > 0)
                start_animation(app, app->height, 0, (uint32_t)g_cfg.anim_ms);
            else
                app->anim_offset = 0;
        }
        create_buffer(app);
        redraw(app);
    } else if (app->anim_active) {
        create_buffer(app);
        redraw(app);
    }
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *surface)
{
    OskApp *app = data;
    if (surface != app->layer_surface) return;
    app->running = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    layer_configure, layer_closed
};


static int cfg_clamp(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void surface_geometry_design(OskApp *app, int *w, int *h,
                                    uint32_t *anchor, int *mx, int *my)
{
    int ow = app->output_w > 0 ? app->output_w : 1280;
    int oh = app->output_h > 0 ? app->output_h : 720;
    /* wl_output reports the untransformed panel mode.  With a rotated output
     * (90/270) the compositor's logical surface is the other way round. */
    int tr = app->output_transform;
    if (tr == WL_OUTPUT_TRANSFORM_90 || tr == WL_OUTPUT_TRANSFORM_270 ||
        tr == WL_OUTPUT_TRANSFORM_FLIPPED_90 ||
        tr == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
        int tmp = ow;
        ow = oh;
        oh = tmp;
    }
    if (g_cfg.mode == OSK_MODE_FLOATING) {
        int fx = cfg_clamp(g_cfg.float_x, 0, 70);
        int fy = cfg_clamp(g_cfg.float_y, 0, 80);
        int fw = cfg_clamp(g_cfg.float_w, 30, 100);
        int fh = cfg_clamp(g_cfg.float_h, 20, 70);
        if (fx + fw > 100) fw = 100 - fx;
        if (fy + fh > 100) fh = 100 - fy;
        *w = ow * fw / 100;
        *h = oh * fh / 100;
        *anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                  ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
        *mx = ow * fx / 100;
        *my = oh * fy / 100;
    } else {
        int pct = cfg_clamp(g_cfg.height_pct, 25, 65);
        *w = ow;
        *h = oh * pct / 100;
        if (*h < 120) *h = 120;
        *anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                  ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                  ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
        *mx = 0;
        *my = 0;
    }
    if (app->osk.show_candidates) {
        int extra = app->osk.candidate_height > 0 ? app->osk.candidate_height
                                                  : CANDIDATE_BAR_H;
        *h += extra;
        if (*h > oh) *h = oh;
        if (g_cfg.mode == OSK_MODE_FLOATING) {
            *my -= extra;
            if (*my < 0) *my = 0;
        }
    }
}

/* Layer-shell sizes and margins use logical output coordinates.  The keyboard
 * keeps its design size in physical pixels (cancel the compositor's output
 * scale for third-party apps), so divide by the surface scale here. */
static void surface_geometry(OskApp *app, int *w, int *h, uint32_t *anchor,
                             int *mx, int *my)
{
    int dw = 0, dh = 0, dmx = 0, dmy = 0;
    surface_geometry_design(app, &dw, &dh, anchor, &dmx, &dmy);
    double s = osk_view_scale(app);
    bool fill_w = (*anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) &&
                  (*anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    *w = fill_w ? 0 : (int)lround((double)dw / s);
    *h = (int)lround((double)dh / s);
    if (*h < 1) *h = 1;
    *mx = (int)lround((double)dmx / s);
    *my = (int)lround((double)dmy / s);
}

static void update_surface_size(OskApp *app)
{
    if (!app->layer_surface || !app->surface) return;
    int w = 0, h = 0, mx = 0, my = 0;
    uint32_t anchor = 0;
    surface_geometry(app, &w, &h, &anchor, &mx, &my);
    zwlr_layer_surface_v1_set_size(app->layer_surface, (uint32_t)w, (uint32_t)h);
    zwlr_layer_surface_v1_set_margin(app->layer_surface,
        g_cfg.mode == OSK_MODE_FLOATING ? my : 0,
        0,
        0,
        g_cfg.mode == OSK_MODE_FLOATING ? mx : 0);
    wl_surface_commit(app->surface);
    if (app->display) wl_display_flush(app->display);
}

static void apply_input_region(OskApp *app)
{
    if (!app->surface || !app->compositor) return;
    if (!app->visible) {
        struct wl_region *empty = wl_compositor_create_region(app->compositor);
        if (empty) {
            wl_surface_set_input_region(app->surface, empty);
            wl_region_destroy(empty);
        }
        return;
    }
    double s = osk_view_scale(app);
    int lw = app->logical_width > 0 ? app->logical_width
                                    : (int)lround((double)app->width / s);
    int lh = app->logical_height > 0 ? app->logical_height
                                     : (int)lround((double)app->height / s);
    if (lw <= 0 || lh <= 0) return;
    int top = 0;
    if (!app->osk.numeric && app->osk.show_candidates) {
        top = app->osk.candidate_height > 0 ? app->osk.candidate_height
                                            : CANDIDATE_BAR_H;
    }
    top = (int)lround((double)top / s);
    if (top < 0 || top >= lh) top = 0;
    int body_h = lh - top;
    if (body_h <= 0) return;

    struct wl_region *region = wl_compositor_create_region(app->compositor);
    if (!region) return;
    if (app->osk.layout != OSK_LAYOUT_SPLIT || app->osk.layer == 1) {
        wl_region_add(region, 0, top, lw, body_h);
    } else {
        int gap = lw * (g_cfg.split_gap > 0 ? g_cfg.split_gap : 12) / 100;
        int mid = lw / 2;
        int lr = mid - gap / 2;
        int rl = mid + gap / 2;
        if (lr < 1) lr = 1;
        if (rl > lw - 1) rl = lw - 1;
        wl_region_add(region, 0, top, lr, body_h);
        wl_region_add(region, rl, top, lw - rl, body_h);
    }
    wl_surface_set_input_region(app->surface, region);
    wl_region_destroy(region);
}

static void osk_apply_config(OskApp *app, bool set_language)
{
    app->osk.layout = g_cfg.layout;
    app->osk.margin = g_cfg.margin;
    app->osk.gap = g_cfg.gap;
    app->osk.radius = g_cfg.radius;
    app->osk.split_gap = g_cfg.split_gap;
    app->osk.font_scale = g_cfg.font_scale;
    app->osk.show_candidates = g_cfg.show_candidates;
    app->osk.candidate_height = g_cfg.candidate_height;
    if (set_language) {
        app->osk.lang = g_cfg.default_lang ? 1 : 0;
        clear_composition_state(app, true);
    }
    set_rime_chinese_option(app);
    const OskPalette *ov = (g_has_taiji_palette && !g_cfg.lock_theme)
                               ? &g_taiji_palette : NULL;
    osk_palette_resolve(&app->osk.theme, &g_cfg, ov);
    if (app->configured) {
        osk_layout(&app->osk, app->width, app->height);
        apply_input_region(app);
    }
}

static void config_mtime(struct timespec *out)
{
    memset(out, 0, sizeof(*out));
    char path[700];
    osk_config_path(path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0) *out = st.st_mtim;
}

static void reload_config(OskApp *app, bool force)
{
    uint32_t now_ms = mono_ms();
    if (!force) {
        if (g_cfg_poll_ms && (int32_t)(now_ms - g_cfg_poll_ms) < 250)
            return;
        g_cfg_poll_ms = now_ms ? now_ms : 1u;
    } else {
        g_cfg_poll_ms = now_ms ? now_ms : 1u;
    }
    struct timespec m;
    config_mtime(&m);
    if (!force && m.tv_sec == g_cfg_mtime.tv_sec &&
        m.tv_nsec == g_cfg_mtime.tv_nsec)
        return;
    g_cfg_mtime = m;
    OskConfig old = g_cfg;
    osk_config_load(&g_cfg);
    bool geometry = old.mode != g_cfg.mode ||
                    old.height_pct != g_cfg.height_pct ||
                    old.float_x != g_cfg.float_x ||
                    old.float_y != g_cfg.float_y ||
                    old.float_w != g_cfg.float_w ||
                    old.float_h != g_cfg.float_h;
    osk_apply_config(app, !app->visible);
    if (geometry && app->surface) {
        destroy_surface(app);
        ensure_surface(app);
    } else if (app->surface) {
        update_surface_size(app);
        if (app->visible) redraw(app);
    }
}

static bool parse_hex_color(const char *text, uint32_t *out)
{
    if (!text || !out) return false;
    if (*text == '#') text++;
    size_t len = strlen(text);
    if (len != 6 && len != 8) return false;
    for (size_t i = 0; i < len; i++) {
        if (!isxdigit((unsigned char)text[i])) return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long v = strtoul(text, &end, 16);
    if (errno == ERANGE || !end || *end || (size_t)(end - text) != len)
        return false;
    *out = len == 6 ? (0xFF000000u | (uint32_t)v) : (uint32_t)v;
    return true;
}

/* theme <preset> <bg> <surface> <card> <card_soft> <elevated> <text>
 *       <text2> <text3> <accent> <accent2> <border> <border_focus> <light> */
static void apply_theme_command(OskApp *app, const char *args)
{
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", args ? args : "");
    char *save = NULL;
    char *tok = strtok_r(copy, " \t", &save);
    int n = 0;
    uint32_t colors[12];
    if (tok) {
        /* First token is the preset index; it is informational. */
        tok = strtok_r(NULL, " \t", &save);
    }
    while (tok && n < 12) {
        if (!parse_hex_color(tok, &colors[n])) return;
        n++;
        tok = strtok_r(NULL, " \t", &save);
    }
    if (n < 12) return;
    bool light = false;
    if (tok) {
        if (!strcmp(tok, "1") || !strcmp(tok, "true") ||
            !strcmp(tok, "yes") || !strcmp(tok, "on"))
            light = true;
        else if (!strcmp(tok, "0") || !strcmp(tok, "false") ||
                 !strcmp(tok, "no") || !strcmp(tok, "off"))
            light = false;
        else
            return;
    }
    g_taiji_palette.bg = colors[0];
    g_taiji_palette.surface = colors[1];
    g_taiji_palette.card = colors[2];
    g_taiji_palette.card_soft = colors[3];
    g_taiji_palette.elevated = colors[4];
    g_taiji_palette.text = colors[5];
    g_taiji_palette.text2 = colors[6];
    g_taiji_palette.text3 = colors[7];
    g_taiji_palette.accent = colors[8];
    g_taiji_palette.accent2 = colors[9];
    g_taiji_palette.border = colors[10];
    g_taiji_palette.border_focus = colors[11];
    g_taiji_palette.light = light;
    g_taiji_palette.name = "desktop";
    g_has_taiji_palette = true;
    osk_apply_config(app, false);
    if (app->visible) redraw(app);
}

static void destroy_buffers(OskApp *app)
{
    for (int i = 0; i < 1; i++) {
        if (app->buffers[i]) { wl_buffer_destroy(app->buffers[i]); app->buffers[i] = NULL; }
        if (app->shm_data[i]) {
            munmap(app->shm_data[i], app->shm_size[i]);
            app->shm_data[i] = NULL;
            app->shm_size[i] = 0;
        }
        app->buffer_busy[i] = false;
    }
    app->buffer_index = 0;
    app->buffer_width = 0;
    app->buffer_height = 0;
}

static void destroy_surface(OskApp *app)
{
    destroy_buffers(app);
    if (app->layer_surface) {
        zwlr_layer_surface_v1_destroy(app->layer_surface);
        app->layer_surface = NULL;
    }
    if (app->fractional_scale) {
        wp_fractional_scale_v1_destroy(app->fractional_scale);
        app->fractional_scale = NULL;
    }
    if (app->viewport) {
        wp_viewport_destroy(app->viewport);
        app->viewport = NULL;
    }
    if (app->surface) {
        wl_surface_destroy(app->surface);
        app->surface = NULL;
    }
    app->configured = false;
    app->logical_width = 0;
    app->logical_height = 0;
    app->width = 0;
    app->height = 0;
}

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *obj,
                            uint32_t scale)
{
    (void)obj;
    OskApp *app = data;
    if (!scale) return;
    double s = (double)scale / 120.0;
    if (s < 0.5) s = 0.5;
    if (s > 4.0) s = 4.0;
    if (fabs(s - app->view_scale) < 0.005) return;
    app->view_scale = s;
    if (app->layer_surface && app->surface)
        update_surface_size(app);
}

static const struct wp_fractional_scale_v1_listener fractional_scale_listener = {
    preferred_scale,
};

static void ensure_surface(OskApp *app)
{
    if (app->surface || !app->compositor || !app->layer_shell) return;
    int w = 0, h = 0, mx = 0, my = 0;
    uint32_t anchor = 0;
    surface_geometry(app, &w, &h, &anchor, &mx, &my);
    app->surface = wl_compositor_create_surface(app->compositor);
    if (app->viewporter) {
        app->viewport = wp_viewporter_get_viewport(app->viewporter, app->surface);
    }
    if (app->fractional_scale_mgr && app->viewport) {
        app->fractional_scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(
                app->fractional_scale_mgr, app->surface);
        if (app->fractional_scale) {
            wp_fractional_scale_v1_add_listener(app->fractional_scale,
                                                &fractional_scale_listener, app);
        }
    }
    app->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app->layer_shell, app->surface, app->output, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
        "armdeck-osk");
    zwlr_layer_surface_v1_set_anchor(app->layer_surface, anchor);
    zwlr_layer_surface_v1_set_size(app->layer_surface, (uint32_t)w, (uint32_t)h);
    zwlr_layer_surface_v1_set_margin(app->layer_surface,
        g_cfg.mode == OSK_MODE_FLOATING ? my : 0,
        0,
        g_cfg.mode == OSK_MODE_FLOATING ? 0 : 0,
        g_cfg.mode == OSK_MODE_FLOATING ? mx : 0);
    zwlr_layer_surface_v1_set_exclusive_zone(app->layer_surface, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(app->layer_surface,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_add_listener(app->layer_surface, &layer_listener, app);
    wl_surface_commit(app->surface);
}

static void buffer_release(void *data, struct wl_buffer *buffer)
{
    OskApp *app = data;
    for (int i = 0; i < 1; i++)
        if (app->buffers[i] == buffer) app->buffer_busy[i] = false;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void create_buffer(OskApp *app)
{
    if (app->width <= 0 || app->height <= 0) return;
    int stride = app->width * 4;
    size_t size = (size_t)stride * app->height;
    if (app->shm_data[0] &&
        app->buffer_width == app->width &&
        app->buffer_height == app->height &&
        app->shm_size[0] == size)
        return;
    destroy_buffers(app);
    for (int i = 0; i < 1; i++) {
        int fd = memfd_create("armdeck-osk", MFD_CLOEXEC);
        if (fd < 0) { destroy_buffers(app); return; }
        if (ftruncate(fd, (off_t)size) != 0) { close(fd); destroy_buffers(app); return; }
        void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) { close(fd); destroy_buffers(app); return; }
        struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
        struct wl_buffer *buffer = wl_shm_pool_create_buffer(
            pool, 0, app->width, app->height, stride, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        if (!buffer) {
            munmap(data, size);
            destroy_buffers(app);
            return;
        }
        app->shm_data[i] = data;
        app->shm_size[i] = size;
        app->buffers[i] = buffer;
        app->buffer_busy[i] = false;
        wl_buffer_add_listener(buffer, &buffer_listener, app);
    }
    app->buffer_index = 0;
    app->buffer_width = app->width;
    app->buffer_height = app->height;
}

static int acquire_buffer(OskApp *app)
{
    (void)app;
    return 0;
}

static void present_buffer(OskApp *app, int idx)
{
    if (!app->surface || !app->buffers[idx]) return;
    if (app->viewport && app->logical_width > 0 && app->logical_height > 0)
        wp_viewport_set_destination(app->viewport, app->logical_width,
                                    app->logical_height);
    wl_surface_attach(app->surface, app->buffers[idx], 0, 0);
    if (app->compositor_version >= 4)
        wl_surface_damage_buffer(app->surface, 0, 0, app->width, app->height);
    else
        wl_surface_damage(app->surface, 0, 0, app->width, app->height);
    wl_surface_commit(app->surface);
    wl_display_flush(app->display);
    app->buffer_busy[idx] = true;
    app->buffer_index = 0;
}

static void unmap_surface(OskApp *app)
{
    if (!app->surface) return;
    wl_surface_attach(app->surface, NULL, 0, 0);
    wl_surface_commit(app->surface);
    if (app->display) wl_display_flush(app->display);
}

static void start_animation(OskApp *app, int from, int to, uint32_t duration)
{
    app->anim_from = from;
    app->anim_to = to;
    app->anim_offset = from;
    app->anim_start = mono_ms();
    app->anim_duration = duration;
    app->anim_active = duration > 0 && from != to;
    if (!app->anim_active) app->anim_offset = to;
}

static void anim_tick(OskApp *app)
{
    if (!app->anim_active) return;
    uint32_t now = mono_ms();
    uint32_t elapsed = now - app->anim_start;
    float t = app->anim_duration ? (float)elapsed / (float)app->anim_duration : 1.0f;
    if (t > 1.0f) t = 1.0f;
    float e = 1.0f - powf(1.0f - t, 3.0f);
    float v = (float)app->anim_from +
              (float)(app->anim_to - app->anim_from) * e;
    app->anim_offset = (int)(v + 0.5f);
    if (t >= 1.0f) {
        app->anim_active = false;
        app->anim_offset = app->anim_to;
        if (!app->visible) redraw(app);
    }
    if (app->anim_active || app->visible) redraw(app);
}

static void redraw(OskApp *app)
{
    if (!app->surface || !app->buffers[0] || !app->shm_data[0]) return;
    int idx = acquire_buffer(app);
    if (!app->shm_data[idx]) return;
    cairo_surface_t *cs = cairo_image_surface_create_for_data(
        (unsigned char *)app->shm_data[idx], CAIRO_FORMAT_ARGB32,
        app->width, app->height, app->width * 4);
    cairo_t *cr = cairo_create(cs);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    if (app->anim_offset > 0)
        cairo_translate(cr, 0, app->anim_offset);
    osk_draw(&app->osk, cr);
    cairo_destroy(cr);
    cairo_surface_flush(cs);
    cairo_surface_destroy(cs);
    present_buffer(app, idx);
}

static void show_keyboard(OskApp *app)
{
    bool was_visible = app->visible;
    reload_config(app, false);
    ensure_surface(app);
    if (app->osk.lang == 1) ensure_rime(app);
    if (!was_visible) {
        clear_composition_state(app, true);
        set_rime_chinese_option(app);
    }
    app->visible = true;
    write_visible_state(app);
    if (!app->surface) return;
    apply_input_region(app);
    if (app->configured) {
        create_buffer(app);
        if (!was_visible) {
            if (g_cfg.animate && g_cfg.anim_ms > 0)
                start_animation(app, app->anim_active ? app->anim_offset
                                                       : app->height,
                                0, (uint32_t)g_cfg.anim_ms);
            else {
                app->anim_active = false;
                app->anim_offset = 0;
            }
        }
        redraw(app);
    } else {
        app->anim_pending = true;
        app->anim_offset = 0;
    }
}

static void hide_keyboard(OskApp *app)
{
    app->visible = false;
    clear_composition_state(app, true);
    g_press_index = -1;
    app->osk.pressed = -1;
    app->pointer_key = -1;
    write_visible_state(app);
    if (!app->configured || !app->surface) return;
    struct wl_region *empty = wl_compositor_create_region(app->compositor);
    if (empty) {
        wl_surface_set_input_region(app->surface, empty);
        wl_region_destroy(empty);
    }
    if (g_cfg.animate && g_cfg.anim_ms > 0) {
        start_animation(app, app->anim_active ? app->anim_offset : 0,
                        app->height, (uint32_t)g_cfg.anim_ms);
        redraw(app);
    } else {
        /* Keep the layer surface mapped with a fully transparent frame.
         * Unmapping and remapping the same zwlr_layer_surface_v1 triggers a
         * protocol error on this compositor, killing the keyboard process and
         * delaying the next wake-up behind the supervisor restart. */
        app->anim_active = false;
        app->anim_offset = app->height;
        redraw(app);
    }
}

static void release_key(OskApp *app, int idx)
{
    if (idx < 0 || idx >= app->osk.key_count) {
        g_press_index = -1;
        redraw(app);
        return;
    }
    if (idx == g_press_index &&
        app->osk.keys[idx].action == OSK_KEY_BACKSPACE &&
        mono_ms() - g_press_ms >= 600) {
        send_clients(app, "CLEAR\n");
        g_press_index = -1;
        redraw(app);
        return;
    }
    g_press_index = -1;
    activate_key(app, idx);
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
    (void)p; (void)serial; (void)surface; (void)sx; (void)sy;
    OskApp *app = data;
    app->pointer_key = -1;
}
static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *surface)
{
    (void)p; (void)serial; (void)surface;
    OskApp *app = data;
    app->pointer_key = -1;
    if (app->osk.pressed >= 0) {
        app->osk.pressed = -1;
        g_press_index = -1;
        redraw(app);
    }
}
static void pointer_motion(void *data, struct wl_pointer *p, uint32_t time,
                           wl_fixed_t sx, wl_fixed_t sy)
{
    (void)p; (void)time;
    OskApp *app = data;
    int idx = osk_hit(&app->osk, fixed_to_design(app, sx),
                      fixed_to_design(app, sy));
    if (idx < 0 || idx >= app->osk.key_count) idx = -1;
    app->pointer_key = idx;
    if (idx >= 0) app->osk.focus = idx;
    if (app->osk.pressed >= 0 && idx != app->osk.pressed) {
        app->osk.pressed = idx;
        redraw(app);
    }
}
static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t time, uint32_t button, uint32_t state)
{
    (void)p; (void)serial; (void)time;
    OskApp *app = data;
    if (button != BTN_LEFT) return;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        int idx = app->pointer_key;
        if (idx < 0 || idx >= app->osk.key_count) return;
        app->osk.focus = idx;
        app->osk.pressed = idx;
        g_press_index = idx;
        g_press_ms = mono_ms();
        redraw(app);
    } else {
        int idx = app->osk.pressed;
        app->osk.pressed = -1;
        release_key(app, idx);
    }
}
static void pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{ (void)data; (void)p; (void)time; (void)axis; (void)value; }
static void pointer_frame(void *data, struct wl_pointer *p) { (void)data; (void)p; }
static void pointer_axis_source(void *data, struct wl_pointer *p, uint32_t source)
{ (void)data; (void)p; (void)source; }
static void pointer_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{ (void)data; (void)p; (void)time; (void)axis; }
static void pointer_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis, int32_t discrete)
{ (void)data; (void)p; (void)axis; (void)discrete; }

static const struct wl_pointer_listener pointer_listener = {
    pointer_enter, pointer_leave, pointer_motion, pointer_button,
    pointer_axis, pointer_frame, pointer_axis_source, pointer_axis_stop,
    pointer_axis_discrete
};

static void touch_down(void *data, struct wl_touch *t, uint32_t serial,
                       uint32_t time, struct wl_surface *surface, int32_t id,
                       wl_fixed_t sx, wl_fixed_t sy)
{
    (void)t; (void)serial; (void)time; (void)surface;
    OskApp *app = data;
    int idx = osk_hit(&app->osk, fixed_to_design(app, sx),
                      fixed_to_design(app, sy));
    if (idx >= 0) {
        app->osk.focus = idx;
        app->osk.pressed = idx;
        g_press_index = idx;
        g_press_ms = mono_ms();
        redraw(app);
    }
    (void)id;
}
static void touch_up(void *data, struct wl_touch *t, uint32_t serial,
                     uint32_t time, int32_t id)
{
    (void)t; (void)serial; (void)time; (void)id;
    OskApp *app = data;
    int idx = app->osk.pressed;
    app->osk.pressed = -1;
    release_key(app, idx);
}
static void touch_motion(void *data, struct wl_touch *t, uint32_t time,
                         int32_t id, wl_fixed_t sx, wl_fixed_t sy)
{ (void)data; (void)t; (void)time; (void)id; (void)sx; (void)sy; }
static void touch_frame(void *data, struct wl_touch *t) { (void)data; (void)t; }
static void touch_cancel(void *data, struct wl_touch *t)
{
    (void)t; OskApp *app = data;
    app->osk.pressed = -1;
    g_press_index = -1;
    redraw(app);
}
static void touch_shape(void *data, struct wl_touch *t, int32_t id, wl_fixed_t major, wl_fixed_t minor)
{ (void)data; (void)t; (void)id; (void)major; (void)minor; }
static void touch_orientation(void *data, struct wl_touch *t, int32_t id, wl_fixed_t orientation)
{ (void)data; (void)t; (void)id; (void)orientation; }

static const struct wl_touch_listener touch_listener = {
    touch_down, touch_up, touch_motion, touch_frame, touch_cancel,
    touch_shape, touch_orientation
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    OskApp *app = data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app->pointer) {
        app->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(app->pointer, &pointer_listener, app);
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !app->touch) {
        app->touch = wl_seat_get_touch(seat);
        wl_touch_add_listener(app->touch, &touch_listener, app);
    }
}
static void seat_name(void *data, struct wl_seat *seat, const char *name)
{ (void)data; (void)seat; (void)name; }
static const struct wl_seat_listener seat_listener = { seat_capabilities, seat_name };

static void im_activate(void *data, struct zwp_input_method_v2 *im)
{
    (void)im;
    OskApp *app = data;
    app->im_active = true;
    app->im_has_surrounding = false;
    app->im_surrounding[0] = 0;
    app->im_cursor = 0;
    app->im_mirror_cursor = 0;
    app->im_anchor = 0;
    clear_composition_state(app, true);
    int numeric = purpose_numeric(app->im_purpose) ? 1 : 0;
    set_numeric_mode(app, numeric);
    set_rime_chinese_option(app);
    if (app->width > 0) {
        osk_layout(&app->osk, app->width, app->height);
        if (app->osk.focus >= app->osk.key_count) app->osk.focus = 0;
    }
    show_keyboard(app);
}

static void im_deactivate(void *data, struct zwp_input_method_v2 *im)
{
    (void)im;
    OskApp *app = data;
    app->im_active = false;
    app->im_purpose = 0;
    set_numeric_mode(app, 0);
    clear_composition_state(app, true);
    set_rime_chinese_option(app);
    if (app->width > 0) osk_layout(&app->osk, app->width, app->height);
    hide_keyboard(app);
}

static void im_surrounding_text(void *data, struct zwp_input_method_v2 *im,
                                const char *text, uint32_t cursor,
                                uint32_t anchor)
{
    (void)im;
    OskApp *app = data;
    const char *src = text ? text : "";
    size_t total = strlen(src);
    size_t cur = cursor <= total ? cursor : total;
    size_t anc = anchor <= total ? anchor : total;
    size_t cap = sizeof(app->im_surrounding) - 1;
    app->im_cursor = (uint32_t)cur;
    app->im_anchor = (uint32_t)anc;
    if (total <= cap) {
        memcpy(app->im_surrounding, src, total + 1);
        app->im_mirror_cursor = (uint32_t)cur;
    } else {
        /* Keep the tail of the prefix ending at the cursor so UTF-8
         * backspace still sees the correct characters without corrupting
         * cursor byte offsets. */
        size_t keep = cur < cap ? cur : cap;
        size_t start = cur - keep;
        while (start < cur && ((unsigned char)src[start] & 0xC0) == 0x80)
            start++;
        size_t n = cur - start;
        memcpy(app->im_surrounding, src + start, n);
        app->im_surrounding[n] = 0;
        app->im_mirror_cursor = (uint32_t)n;
    }
    app->im_has_surrounding = true;
}

static void im_text_change_cause(void *data, struct zwp_input_method_v2 *im,
                                 uint32_t cause)
{
    (void)data; (void)im; (void)cause;
}

static void im_content_type(void *data, struct zwp_input_method_v2 *im,
                            uint32_t hint, uint32_t purpose)
{
    (void)im;
    (void)hint;
    OskApp *app = data;
    app->im_purpose = purpose;
    int numeric = purpose_numeric(purpose) ? 1 : 0;
    set_numeric_mode(app, numeric);
    if (app->visible) {
        apply_input_region(app);
        redraw(app);
    }
}

static void im_done(void *data, struct zwp_input_method_v2 *im)
{
    (void)im;
    OskApp *app = data;
    app->im_serial++;
}

static void im_unavailable(void *data, struct zwp_input_method_v2 *im)
{
    (void)im;
    OskApp *app = data;
    app->im_active = false;
    app->im_purpose = 0;
    set_numeric_mode(app, 0);
    clear_composition_state(app, true);
    set_rime_chinese_option(app);
    if (app->width > 0) osk_layout(&app->osk, app->width, app->height);
    hide_keyboard(app);
}

static const struct zwp_input_method_v2_listener im_listener = {
    im_activate,
    im_deactivate,
    im_surrounding_text,
    im_text_change_cause,
    im_content_type,
    im_done,
    im_unavailable,
};

static void ensure_input_method(OskApp *app)
{
    if (app->im || !app->im_manager || !app->seat) return;
    app->im = zwp_input_method_manager_v2_get_input_method(app->im_manager,
                                                            app->seat);
    if (app->im)
        zwp_input_method_v2_add_listener(app->im, &im_listener, app);
}

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version)
{
    OskApp *app = data;
    if (!strcmp(interface, wl_compositor_interface.name)) {
        if (app->compositor) return;
        uint32_t bound = version < 4 ? version : 4;
        app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                           bound);
        app->compositor_version = bound;
    } else if (!strcmp(interface, wl_shm_interface.name)) {
        if (app->shm) return;
        app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
        wl_shm_add_listener(app->shm, &shm_listener, app);
    } else if (!strcmp(interface, wl_seat_interface.name)) {
        if (app->seat) return;
        uint32_t bound = version < 5 ? version : 5;
        app->seat = wl_registry_bind(reg, name, &wl_seat_interface, bound);
        wl_seat_add_listener(app->seat, &seat_listener, app);
        ensure_input_method(app);
    } else if (!strcmp(interface, wl_output_interface.name)) {
        if (app->output_count >= MAX_OUTPUTS) return;
        uint32_t bound = version < 2 ? version : 2;
        struct wl_output *obj = wl_registry_bind(reg, name,
                                                 &wl_output_interface, bound);
        if (!obj) return;
        OutputInfo *o = &app->outputs[app->output_count++];
        memset(o, 0, sizeof(*o));
        o->obj = obj;
        o->name = name;
        o->version = bound;
        wl_output_add_listener(obj, &output_listener, app);
        if (app->output_count == 1) apply_primary_output(app);
    } else if (!strcmp(interface, zwlr_layer_shell_v1_interface.name)) {
        if (app->layer_shell) return;
        app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface,
                                            version < 2 ? version : 2);
    } else if (!strcmp(interface, wp_viewporter_interface.name)) {
        if (app->viewporter) return;
        app->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (!strcmp(interface, wp_fractional_scale_manager_v1_interface.name)) {
        if (app->fractional_scale_mgr) return;
        app->fractional_scale_mgr = wl_registry_bind(reg, name,
            &wp_fractional_scale_manager_v1_interface, 1);
    } else if (!strcmp(interface, zwp_input_method_manager_v2_interface.name)) {
        if (app->im_manager) return;
        app->im_manager = wl_registry_bind(reg, name,
                                           &zwp_input_method_manager_v2_interface, 1);
        ensure_input_method(app);
    }
}
static void destroy_output_proxy(OutputInfo *o)
{
    if (!o || !o->obj) return;
    if (o->version >= 3) wl_output_release(o->obj);
    else wl_output_destroy(o->obj);
    o->obj = NULL;
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)reg;
    OskApp *app = data;
    int idx = -1;
    for (int i = 0; i < app->output_count; i++) {
        if (app->outputs[i].name == name) { idx = i; break; }
    }
    if (idx < 0) return;
    bool was_primary = idx == 0;
    destroy_output_proxy(&app->outputs[idx]);
    for (int i = idx; i < app->output_count - 1; i++)
        app->outputs[i] = app->outputs[i + 1];
    app->output_count--;
    if (was_primary) {
        apply_primary_output(app);
        if (app->surface) {
            destroy_surface(app);
            ensure_surface(app);
        }
    }
}
static const struct wl_registry_listener registry_listener = {
    registry_global, registry_remove
};

static void on_stop_signal(int sig)
{
    (void)sig;
    g_signal_stop = 1;
}

static void install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static int create_socket(OskApp *app)
{
    char path[600];
    osk_runtime_path("sock", path, sizeof(path));
    char dir[600];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = 0; mkdir(dir, 0700); }
    unlink(path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return -1; }
    if (listen(fd, 8) != 0) { close(fd); return -1; }
    app->socket_fd = fd;
    return 0;
}

int main(void)
{
#ifdef __linux__
    /* Many short-lived GTK/Pango/audio threads would otherwise create one
     * 64 MB malloc arena each; keep the arena count small to cut RSS/PSS. */
    mallopt(M_ARENA_MAX, 2);
#endif

    ensure_wayland_display();
    install_signal_handlers();
    OskApp *app = &g_app;
    memset(app, 0, sizeof(*app));
    app->view_scale = 1.0;
    app->socket_fd = -1;
    app->pointer_key = -1;
    signal(SIGPIPE, SIG_IGN);
    app->running = true;
    app->osk.focus = 0;
    app->osk.pressed = -1;
    app->output_w = 1280;
    app->output_h = 720;
    osk_config_load(&g_cfg);
    config_mtime(&g_cfg_mtime);
    osk_apply_config(app, true);
    if (getenv("ARMDECK_OSK_RIME_TEST")) {
        if (!getenv("ARMDECK_OSK_DISABLE_RIME")) {
            app->osk.rime_ready = osk_rime_init(&app->osk.rime);
            if (app->osk.rime_ready) set_rime_chinese_option(app);
        }
        fprintf(stderr, "rime_ready=%d\n", app->osk.rime_ready);
        if (app->osk.rime_ready) osk_rime_selftest(&app->osk.rime);
        if (app->osk.rime_ready) osk_rime_fini(&app->osk.rime);
        return 0;
    }

    app->display = wl_display_connect(NULL);
    if (!app->display) { fprintf(stderr, "armdeck-osk: cannot connect Wayland\n"); return 1; }
    app->registry = wl_display_get_registry(app->display);
    wl_registry_add_listener(app->registry, &registry_listener, app);
    wl_display_roundtrip(app->display);
    wl_display_roundtrip(app->display);
    if (!app->compositor || !app->shm || !app->layer_shell) {
        fprintf(stderr, "armdeck-osk: missing compositor/shm/layer-shell\n");
        return 1;
    }
    ensure_surface(app);
    char lock_path[700];
    osk_runtime_path("lock", lock_path, sizeof(lock_path));
    int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "armdeck-osk: another instance is already running for this display\n");
        close(lock_fd);
        if (app->osk.rime_ready) osk_rime_fini(&app->osk.rime);
        wl_display_disconnect(app->display);
        return 0;
    }
    osk_runtime_path("pid", g_pid_path, sizeof(g_pid_path));
    FILE *pf = fopen(g_pid_path, "w");
    if (pf) { fprintf(pf, "%ld\n", (long)getpid()); fclose(pf); }
    atexit(remove_pid_file);
    atexit(mark_hidden_on_exit);
    app->visible = false;
    write_visible_state(app);
    if (create_socket(app) != 0) {
        fprintf(stderr, "armdeck-osk: warning: control socket unavailable; "
                        "continuing without socket commands\n");
        app->socket_fd = -1;
    }
    wl_display_flush(app->display);

    while (app->running && !g_signal_stop) {
        struct pollfd fds[2 + 16];
        int nfds = 0;
        fds[nfds].fd = wl_display_get_fd(app->display);
        fds[nfds].events = POLLIN;
        nfds++;
        if (app->socket_fd >= 0) {
            fds[nfds].fd = app->socket_fd;
            fds[nfds].events = POLLIN;
            nfds++;
        }
        int client_base = nfds;
        int nclients = app->client_count;
        for (int i = 0; i < nclients; i++) {
            fds[nfds].fd = app->clients[i].fd;
            fds[nfds].events = POLLIN;
            nfds++;
        }
        int hz = app->refresh_hz > 0 ? app->refresh_hz : 60;
        int timeout = app->anim_active ? (1000 / hz) : 1000;
        if (timeout < 1) timeout = 1;
        int pr = poll(fds, (nfds_t)nfds, timeout);
        if (pr < 0) {
            if (errno == EINTR) {
                if (g_signal_stop) break;
                continue;
            }
            break;
        }
        if (g_signal_stop) break;
        reload_config(app, false);
        anim_tick(app);
        if (fds[0].revents & POLLIN) {
            if (wl_display_dispatch(app->display) < 0) break;
        }
        if (app->socket_fd >= 0 && (fds[1].revents & POLLIN)) socket_event(app);
        for (int i = nclients - 1; i >= 0; i--) {
            if (i >= app->client_count) continue;
            if (fds[client_base + i].revents & (POLLIN | POLLHUP | POLLERR))
                client_read(app, i);
        }
        if ((app->visible || app->anim_active) && app->configured) {
            if (!app->buffers[0]) create_buffer(app);
        }
        if (app->display) wl_display_flush(app->display);
    }
    app->visible = false;
    write_visible_state(app);
    if (app->osk.rime_ready) osk_rime_fini(&app->osk.rime);
    if (app->display) wl_display_disconnect(app->display);
    return 0;
}
