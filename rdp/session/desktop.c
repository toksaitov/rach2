/* Start a private Xfce session and connect its Wayland seat and audio to RDP. */

#define _GNU_SOURCE
#include "desktop.h"

#include <errno.h>

#ifdef RDP_HAVE_DESKTOP
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "keymap.h"
#include "virtual-keyboard-client.h"
#include "wlr-data-control-client.h"
#include "wlr-virtual-pointer-client.h"

#define CLIP_LIMIT (1U << 20)
#define TEXT_MIME "text/plain;charset=utf-8"

struct text {
    char *data;
    size_t len;
};

struct desktop {
    struct rdp_desktop base;
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_seat *seat;
    struct zwp_virtual_keyboard_manager_v1 *keys;
    struct zwp_virtual_keyboard_v1 *keyboard;
    struct zwp_virtual_keyboard_v1 *unicode;
    struct zwlr_virtual_pointer_manager_v1 *pointers;
    struct zwlr_virtual_pointer_v1 *pointer;
    struct zwlr_data_control_manager_v1 *clips;
    struct zwlr_data_control_device_v1 *clipboard;
    struct zwlr_data_control_offer_v1 *offer;
    struct zwlr_data_control_source_v1 *source;
    const char *mime;
    struct text local, remote, incoming;
    int clipin, clipout, sound;
    int remote_ready;
    size_t written;
    int events;
    struct xkb_context *xkb;
    struct xkb_state *state;
    const char *layout;
    unsigned char down[RDP_KEY_MAX + 1];
    uint32_t buttons;
    uint16_t high_surrogate;
    pid_t resizer;
    unsigned width, height; /* The last size requested of wlr-randr. */
};

/** Add an I/O descriptor to the desktop's poll set. */
static int watch(struct desktop *d, int fd, uint32_t events)
{
    struct epoll_event ev = {.events = events, .data.fd = fd};

    return epoll_ctl(d->base.fd, EPOLL_CTL_ADD, fd, &ev);
}

/** Close a watched descriptor, removing it from the poll set. */
static void close_fd(int *fd)
{
    if (*fd >= 0)
        close(*fd);
    *fd = -1;
}

/** Forget text no longer held by a selection or transfer. */
static void clear_text(struct text *t)
{
    free(t->data);
    memset(t, 0, sizeof(*t));
}

/** The Wayland event timestamp in milliseconds. */
static uint32_t event_time(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)now.tv_sec * 1000 + (uint32_t)now.tv_nsec / 1000000;
}

/** Lend the server a keymap in Wayland's format. */
static int set_keymap(struct zwp_virtual_keyboard_v1 *keyboard, const char *map)
{
    size_t len = strlen(map) + 1;
    int fd = memfd_create("rdp-keymap", MFD_CLOEXEC);

    if (fd < 0)
        return -1;
    if (write(fd, map, len) != (ssize_t)len) {
        close(fd);
        return -1;
    }
    zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, len);
    close(fd);
    return 0;
}

/** Send the xkb modifiers, including any locks set by the client. */
static void modifiers(struct desktop *d)
{
    zwp_virtual_keyboard_v1_modifiers(d->keyboard,
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LOCKED),
        xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_EFFECTIVE));
}

/** Send a Linux key code and keep its modifier state. */
static void desktop_key(struct rdp_desktop *base, unsigned key, int down)
{
    struct desktop *d = (struct desktop *)base;

    if (!d->state || !key || key > RDP_KEY_MAX || d->down[key] == down)
        return;
    d->down[key] = down;
    xkb_state_update_key(d->state, key + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    zwp_virtual_keyboard_v1_key(d->keyboard, event_time(), key, down);
    modifiers(d);
}

/** Use the single private seat for pointer motion, buttons and both wheels. */
static void desktop_pointer(struct rdp_desktop *base, const struct rdp_msg_pointer *p, int w, int h)
{
    static const struct {
        uint32_t bit, code;
    } button[] = {
        {RDP_BUTTON_LEFT, BTN_LEFT}, {RDP_BUTTON_RIGHT, BTN_RIGHT},
        {RDP_BUTTON_MIDDLE, BTN_MIDDLE}, {RDP_BUTTON_X1, BTN_SIDE}, {RDP_BUTTON_X2, BTN_EXTRA},
    };
    struct desktop *d = (struct desktop *)base;
    uint32_t now = event_time();
    size_t i;

    if (w > 0 && h > 0)
        zwlr_virtual_pointer_v1_motion_absolute(d->pointer, now,
            p->x < 0 ? 0 : p->x < w ? p->x : w - 1,
            p->y < 0 ? 0 : p->y < h ? p->y : h - 1, w, h);
    for (i = 0; i < sizeof(button) / sizeof(button[0]); i++)
        if ((d->buttons ^ p->buttons) & button[i].bit)
            zwlr_virtual_pointer_v1_button(d->pointer, now, button[i].code,
                (p->buttons & button[i].bit) != 0);
    d->buttons = p->buttons;
    if (p->wheel || p->hwheel)
        zwlr_virtual_pointer_v1_axis_source(d->pointer, WL_POINTER_AXIS_SOURCE_WHEEL);
    if (p->wheel)
        zwlr_virtual_pointer_v1_axis(d->pointer, now, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                     wl_fixed_from_double(p->wheel / 12.0));
    if (p->hwheel)
        zwlr_virtual_pointer_v1_axis(d->pointer, now, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                     wl_fixed_from_double(p->hwheel / 12.0));
    zwlr_virtual_pointer_v1_frame(d->pointer);
}

/** Release the departed client's held input before the next client takes over. */
static void reset_input(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    struct rdp_msg_pointer p = {0};
    unsigned key;

    for (key = 1; key <= RDP_KEY_MAX; key++)
        if (d->down[key])
            desktop_key(base, key, 0);
    desktop_pointer(base, &p, 0, 0);
    d->high_surrogate = 0;
}

/** Install a new XKB layout for physical keys. */
static void desktop_layout(struct rdp_desktop *base, const char *layout)
{
    struct desktop *d = (struct desktop *)base;
    struct xkb_rule_names rules = {.layout = layout};
    struct xkb_keymap *keymap;
    struct xkb_state *state;
    char *text;

    if (d->layout && strcmp(d->layout, layout) == 0)
        return;
    keymap = xkb_keymap_new_from_names(d->xkb, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap)
        return;
    state = xkb_state_new(keymap);
    text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(keymap);
    if (state && text) {
        reset_input(base);
        if (set_keymap(d->keyboard, text) == 0) {
            xkb_state_unref(d->state);
            d->state = state;
            d->layout = layout;
            state = NULL;
            modifiers(d);
        }
    }
    xkb_state_unref(state);
    free(text);
}

/** Read the requested lock's XKB modifier bit if this keymap names it. */
static xkb_mod_mask_t lock_bit(struct desktop *d, const char *name, int enabled)
{
    xkb_mod_index_t i = xkb_keymap_mod_get_index(xkb_state_get_keymap(d->state), name);

    return enabled && i < sizeof(xkb_mod_mask_t) * CHAR_BIT ? (xkb_mod_mask_t)1 << i : 0;
}

/** Synchronize Caps Lock and Num Lock with the RDP client. */
static void desktop_locks(struct rdp_desktop *base, uint32_t locks)
{
    struct desktop *d = (struct desktop *)base;
    xkb_mod_mask_t mask;

    if (!d->state)
        return;
    mask = lock_bit(d, XKB_MOD_NAME_CAPS, locks & RDP_LOCK_CAPS) |
           lock_bit(d, XKB_MOD_NAME_NUM, locks & RDP_LOCK_NUM);
    xkb_state_update_mask(d->state,
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LATCHED), mask, 0, 0, 0);
    modifiers(d);
}

/** Type a Unicode scalar on a second virtual keyboard, independent of layout. */
static void desktop_unicode(struct rdp_desktop *base, uint32_t code)
{
    static const char format[] =
        "xkb_keymap { xkb_keycodes { minimum=8; maximum=255; <K> = 9; };"
        " xkb_types { type \"ONE_LEVEL\" { modifiers=None; map[None]=Level1; }; };"
        " xkb_compatibility {}; xkb_symbols { key <K> { [ U%04X ] }; }; };";
    struct desktop *d = (struct desktop *)base;
    char text[sizeof(format) + 8];
    uint32_t now = event_time();

    if (code >= 0xd800 && code <= 0xdbff) {
        d->high_surrogate = code;
        return;
    }
    if (code >= 0xdc00 && code <= 0xdfff)
        code = d->high_surrogate ?
            0x10000 + ((d->high_surrogate - 0xd800) << 10) + code - 0xdc00 : 0;
    d->high_surrogate = 0;
    if (!code || code > 0x10ffff)
        return;
    snprintf(text, sizeof(text), format, code);
    if (set_keymap(d->unicode, text) == 0) {
        zwp_virtual_keyboard_v1_key(d->unicode, now, 1, WL_KEYBOARD_KEY_STATE_PRESSED);
        zwp_virtual_keyboard_v1_key(d->unicode, now, 1, WL_KEYBOARD_KEY_STATE_RELEASED);
    }
}

/** Run the output manager on the private display with the latest requested size. */
static void desktop_resize(struct rdp_desktop *base, unsigned width, unsigned height)
{
    struct desktop *d = (struct desktop *)base;
    char mode[32];

    if (width < 200 || height < 200 || width > 8192 || height > 8192)
        return;
    width &= ~1U;
    if (d->resizer > 0) {
        d->width = width;
        d->height = height;
        return;
    }
    d->width = d->height = 0;
    snprintf(mode, sizeof(mode), "%ux%u", width, height);
    d->resizer = fork();
    if (d->resizer == 0) {
        execlp("wlr-randr", "wlr-randr", "--output", "HEADLESS-1", "--custom-mode", mode,
               (char *)NULL);
        _exit(127);
    }
}

/** Reap a resize helper and apply any request that replaced its size. */
static int desktop_children(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    siginfo_t info = {0};

    if (waitid(P_PID, base->launcher, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid)
        return 1;
    if (d->resizer > 0 && waitpid(d->resizer, NULL, WNOHANG) == d->resizer) {
        d->resizer = 0;
        if (d->width)
            desktop_resize(base, d->width, d->height);
    }
    return 0;
}

/** Prefer UTF-8 whenever the local selection offers text. */
static void offer_type(void *data, struct zwlr_data_control_offer_v1 *offer, const char *mime)
{
    struct desktop *d = data;

    (void)offer;
    if (strcmp(mime, TEXT_MIME) == 0)
        d->mime = TEXT_MIME;
    else if (!d->mime && strcmp(mime, "text/plain") == 0)
        d->mime = "text/plain";
}

static const struct zwlr_data_control_offer_v1_listener offer_listener = {.offer = offer_type};

/** Begin discovering the format of the new selection. */
static void data_offer(void *data, struct zwlr_data_control_device_v1 *device,
                       struct zwlr_data_control_offer_v1 *offer)
{
    struct desktop *d = data;

    (void)device;
    if (d->offer)
        zwlr_data_control_offer_v1_destroy(d->offer);
    d->offer = offer;
    d->mime = NULL;
    zwlr_data_control_offer_v1_add_listener(offer, &offer_listener, d);
}

/** Fetch selection text over a pipe without waiting for its owner. */
static void selection(void *data, struct zwlr_data_control_device_v1 *device,
                      struct zwlr_data_control_offer_v1 *offer)
{
    struct desktop *d = data;
    int p[2];

    (void)device;
    close_fd(&d->clipin);
    clear_text(&d->incoming);
    clear_text(&d->local);
    if (d->source || !offer || !d->mime || pipe2(p, O_CLOEXEC) < 0)
        return;
    if (fcntl(p[0], F_SETFL, O_NONBLOCK) == 0 && watch(d, p[0], EPOLLIN) == 0) {
        d->clipin = p[0];
        zwlr_data_control_offer_v1_receive(offer, d->mime, p[1]);
    } else {
        close(p[0]);
    }
    close(p[1]);
}

/** The compositor can revoke its clipboard object at shutdown. */
static void clipboard_finished(void *data, struct zwlr_data_control_device_v1 *device)
{
    struct desktop *d = data;

    zwlr_data_control_device_v1_destroy(device);
    d->clipboard = NULL;
}

static const struct zwlr_data_control_device_v1_listener clipboard_listener = {
    .data_offer = data_offer,
    .selection = selection,
    .finished = clipboard_finished,
};

/** Serve the remote selection to an application when it pastes. */
static void source_send(void *data, struct zwlr_data_control_source_v1 *source,
                        const char *mime, int fd)
{
    struct desktop *d = data;

    (void)source;
    (void)mime;
    close_fd(&d->clipout);
    d->written = 0;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        (d->remote_ready && watch(d, fd, EPOLLOUT) < 0))
        close(fd);
    else
        d->clipout = fd;
}

/** Give up the selection after another application has taken it. */
static void source_cancel(void *data, struct zwlr_data_control_source_v1 *source)
{
    struct desktop *d = data;

    if (source == d->source) {
        d->source = NULL;
        d->remote_ready = 0;
        close_fd(&d->clipout);
        clear_text(&d->remote);
    }
    zwlr_data_control_source_v1_destroy(source);
}

static const struct zwlr_data_control_source_v1_listener source_listener = {
    .send = source_send,
    .cancelled = source_cancel,
};

/** Claim the selection before the client has sent its advertised text. */
static void desktop_clip_offer(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;

    if (!d->clipboard)
        return;
    if (d->source)
        source_cancel(d, d->source);
    d->source = zwlr_data_control_manager_v1_create_data_source(d->clips);
    zwlr_data_control_source_v1_add_listener(d->source, &source_listener, d);
    zwlr_data_control_source_v1_offer(d->source, TEXT_MIME);
    zwlr_data_control_source_v1_offer(d->source, "text/plain");
    zwlr_data_control_device_v1_set_selection(d->clipboard, d->source);
}

/** Complete a remote selection and wake an application already pasting it. */
static void desktop_paste(struct rdp_desktop *base, const char *text, size_t len)
{
    struct desktop *d = (struct desktop *)base;
    char *copy;

    if (!d->source || d->remote_ready || len > CLIP_LIMIT)
        return;
    copy = malloc(len + 1);
    if (!copy)
        len = 0;
    if (len)
        memcpy(copy, text, len);
    d->remote = (struct text){copy, len};
    d->remote_ready = 1;
    if (d->clipout >= 0 && watch(d, d->clipout, EPOLLOUT) < 0)
        close_fd(&d->clipout);
}

/** Return the current complete local clipboard text, owned by the desktop. */
static const char *desktop_clipboard(struct rdp_desktop *base, size_t *len)
{
    struct desktop *d = (struct desktop *)base;

    *len = d->local.len;
    return d->local.data;
}

/** Accumulate the local selection up to the protocol's text limit. */
static void read_selection(struct desktop *d)
{
    char buf[8192], *text;
    ssize_t n = read(d->clipin, buf, sizeof(buf));

    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n > 0 && d->incoming.len + (size_t)n <= CLIP_LIMIT) {
        text = realloc(d->incoming.data, d->incoming.len + (size_t)n);
        if (text) {
            memcpy(text + d->incoming.len, buf, (size_t)n);
            d->incoming.data = text;
            d->incoming.len += (size_t)n;
            return;
        }
    }
    close_fd(&d->clipin);
    if (n == 0) {
        d->local = d->incoming;
        d->incoming = (struct text){0};
        d->events |= RDP_DESKTOP_CLIP;
    }
    clear_text(&d->incoming);
}

/** Drain the remote selection a pipeful at a time. */
static void write_selection(struct desktop *d)
{
    ssize_t n;

    if (d->written == d->remote.len) {
        close_fd(&d->clipout);
        return;
    }
    n = write(d->clipout, d->remote.data + d->written, d->remote.len - d->written);

    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n > 0)
        d->written += (size_t)n;
    if (n <= 0 || d->written == d->remote.len)
        close_fd(&d->clipout);
}

/** Bind only the private seat and the interfaces the bridge uses. */
static void global(void *data, struct wl_registry *registry, uint32_t name, const char *iface,
                   uint32_t version)
{
    struct desktop *d = data;

    (void)version;
    if (!d->seat && strcmp(iface, wl_seat_interface.name) == 0)
        d->seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
    else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0)
        d->keys = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    else if (strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0)
        d->pointers = wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
    else if (strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0)
        d->clips = wl_registry_bind(registry, name, &zwlr_data_control_manager_v1_interface, 1);
}

/** The session ends when its only compositor stops. */
static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = global,
    .global_remove = global_remove,
};

/** Flush input and handle currently readable Wayland, clipboard and audio events. */
static int desktop_dispatch(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    int wayland = wl_display_get_fd(d->display);
    struct epoll_event ev[4];
    struct epoll_event io = {.events = EPOLLIN, .data.fd = wayland};
    int n, i;
    n = epoll_wait(base->fd, ev, 4, 0);
    if (n < 0)
        return errno == EINTR ? 0 : -errno;
    d->events = 0;
    for (i = 0; i < n; i++) {
        int fd = ev[i].data.fd;

        if (fd == wayland && (ev[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) &&
            wl_display_dispatch(d->display) < 0)
            return -EPIPE;
        if (fd == d->clipin)
            read_selection(d);
        else if (fd == d->clipout)
            write_selection(d);
        else if (fd == d->sound)
            d->events |= RDP_DESKTOP_AUDIO;
    }
    if (wl_display_flush(d->display) < 0) {
        if (errno != EAGAIN)
            return -EPIPE;
        io.events |= EPOLLOUT;
    }
    if (epoll_ctl(base->fd, EPOLL_CTL_MOD, wayland, &io) < 0)
        return -errno;
    return d->events;
}

/** Read available interleaved signed 16-bit stereo PCM. */
static ssize_t desktop_audio(struct rdp_desktop *base, void *buf, size_t len)
{
    struct desktop *d = (struct desktop *)base;
    ssize_t n = read(d->sound, buf, len);

    if (!n)
        close_fd(&d->sound);
    return n;
}

/** End the desktop and its children, then discard the bridges. */
static void desktop_close(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;

    if (base->capture)
        base->capture->ops->close(base->capture);
    if (base->launcher > 0) {
        kill(-base->launcher, SIGTERM);
        waitpid(base->launcher, NULL, 0);
    }
    if (d->resizer > 0) {
        kill(d->resizer, SIGTERM);
        waitpid(d->resizer, NULL, 0);
    }
    if (d->display)
        wl_display_disconnect(d->display);
    close_fd(&base->fd);
    close_fd(&d->sound);
    close_fd(&d->clipin);
    close_fd(&d->clipout);
    clear_text(&d->local);
    clear_text(&d->remote);
    clear_text(&d->incoming);
    xkb_state_unref(d->state);
    xkb_context_unref(d->xkb);
    free(d);
}

static const struct rdp_desktop_ops desktop_ops = {
    .close = desktop_close,
    .dispatch = desktop_dispatch,
    .children = desktop_children,
    .layout = desktop_layout,
    .key = desktop_key,
    .unicode = desktop_unicode,
    .locks = desktop_locks,
    .pointer = desktop_pointer,
    .resize = desktop_resize,
    .reset_input = reset_input,
    .clipboard = desktop_clipboard,
    .clip_offer = desktop_clip_offer,
    .paste = desktop_paste,
    .audio = desktop_audio,
};

/** Launch the compositor as a separate group with sound on its stdout. */
static int launch(struct desktop *d)
{
    char path[PATH_MAX], *slash;
    int p[2];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);

    if (n < 0)
        return -errno;
    path[n] = '\0';
    slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + sizeof("/rdp-xfce") > sizeof(path))
        return -ENOENT;
    strcpy(slash, "/rdp-xfce");
    if (pipe2(p, O_CLOEXEC) < 0)
        return -errno;
    d->base.launcher = fork();
    if (d->base.launcher == 0) {
        sigset_t none;

        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        setpgid(0, 0);
        if (dup2(p[1], STDOUT_FILENO) < 0)
            _exit(127);
        execl(path, "rdp-xfce", (char *)NULL);
        perror("rdp-session: rdp-xfce");
        _exit(127);
    }
    close(p[1]);
    d->sound = p[0];
    if (d->base.launcher < 0)
        return -errno;
    setpgid(d->base.launcher, d->base.launcher);
    if (fcntl(d->sound, F_SETFL, O_NONBLOCK) < 0 || watch(d, d->sound, EPOLLIN) < 0)
        return -errno;
    return 0;
}

/** Open the private display and install its input and clipboard devices. */
static int connect_desktop(struct desktop *d)
{
    const struct rdp_capture_ops *capture = rdp_capture_find("wayland");
    unsigned i;

    if (!capture || setenv("WAYLAND_DISPLAY", "wayland-0", 1) < 0)
        return -ENOTSUP;
    for (i = 0; i < 200; i++) {
        if (desktop_children(&d->base))
            return -EPIPE;
        d->display = wl_display_connect(NULL);
        if (d->display)
            break;
        usleep(50000);
    }
    if (!d->display)
        return -ETIMEDOUT;
    d->registry = wl_display_get_registry(d->display);
    wl_registry_add_listener(d->registry, &registry_listener, d);
    if (wl_display_roundtrip(d->display) < 0 || !d->seat || !d->keys || !d->pointers || !d->clips)
        return -ENOTSUP;
    d->keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(d->keys, d->seat);
    d->unicode = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(d->keys, d->seat);
    d->pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(d->pointers, d->seat);
    d->clipboard = zwlr_data_control_manager_v1_get_data_device(d->clips, d->seat);
    zwlr_data_control_device_v1_add_listener(d->clipboard, &clipboard_listener, d);
    desktop_layout(&d->base, "us");
    if (!d->state || watch(d, wl_display_get_fd(d->display), EPOLLIN) < 0)
        return -EIO;
    return capture->open("default+cursor", &d->base.capture);
}

/** Start the private Xfce session and open the bridges to its compositor. */
int rdp_desktop_start(struct rdp_desktop **out)
{
    struct desktop *d = calloc(1, sizeof(*d));
    int err;

    if (!d)
        return -ENOMEM;
    d->base.ops = &desktop_ops;
    d->sound = d->clipin = d->clipout = -1;
    d->base.fd = epoll_create1(EPOLL_CLOEXEC);
    d->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    err = d->base.fd < 0 || !d->xkb ? -ENOMEM : launch(d);
    if (!err)
        err = connect_desktop(d);
    if (err < 0) {
        desktop_close(&d->base);
        return err;
    }
    *out = &d->base;
    return 0;
}
#else
/** Report when the server was built without the desktop's libraries. */
int rdp_desktop_start(struct rdp_desktop **out)
{
    (void)out;
    return -ENOTSUP;
}
#endif
