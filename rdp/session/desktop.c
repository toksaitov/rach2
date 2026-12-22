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
#include "cliptypes.h"
#include "virtual-keyboard-client.h"
#include "wlr-data-control-client.h"
#include "wlr-virtual-pointer-client.h"

/* The programs that may wait for the client's clipboard at once. */
#define PASTES      8
/* How long a program of the desktop's may keep silent while it is read. */
#define SILENT_MS   10000
/* The layouts a keymap holds at most, which is xkb's limit for its groups. */
#define LAYOUTS     4
/* The file in the session's runtime directory that names the layout in use. */
#define KEYBOARD    "rdp-keyboard"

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

    /* The desktop's clipboard, whose one read at a time comes by clipin. */
    uint32_t local;               /* RDP_CLIP_* that its owner offers, */
    const char *mime[CLIP_TYPES]; /* and the type it has each by */
    uint32_t offered, reading;    /* the kinds being noted, and the kind being read */
    struct text incoming;
    int clipin;
    uint32_t heard_ms; /* when clipin last had something */

    /* The client's clipboard, by the types the programs may ask for. */
    uint32_t remote;        /* RDP_CLIP_* it offers, */
    uint32_t ready, wanted; /* those that came, and those to be asked for */
    struct text have[CLIP_TYPES];
    struct {
        int fd; /* -1 when free */
        int type;
        size_t written;
    } paste[PASTES];

    int sound;
    int events;
    struct xkb_context *xkb;
    struct xkb_state *state;
    const char *layout;           /* the client's layout, which chose the keymap */
    char names[LAYOUTS][32];      /* the keymap's layouts by xkb's names, as "ru" */
    char *mark;                   /* the file that names the layout in use, or NULL */
    char *unimap;                 /* the keymap's text, for the second keyboard's, */
    size_t uniat;                 /* the offset of the end of its symbols, */
    xkb_keycode_t unikey;         /* and a key it leaves empty, or 0 for none */
    xkb_layout_index_t shown;     /* the layout it names, or XKB_LAYOUT_INVALID */
    unsigned char down[RDP_KEY_MAX + 1];
    uint32_t buttons;
    int wheel, hwheel; /* Remainders in RDP units, 120 to a notch. */
    uint16_t high_surrogate;
    pid_t resizer;
    unsigned width, height, scale; /* the last ones asked, 0 before any, */
    int again;                     /* asked while wlr-randr ran with others */
    pid_t shower;                  /* asks the screen saver to show what it hides */
    int show;                      /* to be asked once wlr-randr and shower end */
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
    if (!d->keyboard)
        return;
    zwp_virtual_keyboard_v1_modifiers(d->keyboard,
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LOCKED),
        xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_EFFECTIVE));
}

/**
 * Name the layout in use in the file that the panel's mark reads, as xkb
 * names it, when the file names another. The file is replaced whole by a
 * rename, so that a reader never sees a part of it.
 */
static void show_layout(struct desktop *d)
{
    xkb_layout_index_t i = xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_EFFECTIVE);
    char path[PATH_MAX];
    FILE *f;
    int bad;

    if (!d->mark || i == d->shown || i >= LAYOUTS ||
        snprintf(path, sizeof(path), "%s.new", d->mark) >= (int)sizeof(path) ||
        !(f = fopen(path, "we")))
        return;
    bad = fprintf(f, "%s\n", d->names[i]) < 0;
    if (fclose(f) != 0 || bad || rename(path, d->mark) < 0) {
        unlink(path);
        return;
    }
    d->shown = i;
}

/** Send a Linux key code and keep its modifier state and layout. */
static void desktop_key(struct rdp_desktop *base, unsigned key, int down)
{
    struct desktop *d = (struct desktop *)base;

    if (!d->state || !key || key > RDP_KEY_MAX || d->down[key] == down)
        return;
    d->down[key] = down;
    xkb_state_update_key(d->state, key + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    zwp_virtual_keyboard_v1_key(d->keyboard, event_time(), key, down);
    modifiers(d);
    show_layout(d);
}

/** Return whole wheel steps, keeping any fractional turn for the next event. */
static int wheel_steps(int *rest, int turn)
{
    int total = *rest + turn;

    *rest = total % 120;
    return total / 120;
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
    int vertical = wheel_steps(&d->wheel, p->wheel);
    int horizontal = wheel_steps(&d->hwheel, p->hwheel);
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
    if (vertical || horizontal)
        zwlr_virtual_pointer_v1_axis_source(d->pointer, WL_POINTER_AXIS_SOURCE_WHEEL);
    if (vertical)
        zwlr_virtual_pointer_v1_axis_discrete(d->pointer, now, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                            wl_fixed_from_int(15 * vertical), vertical);
    if (horizontal)
        zwlr_virtual_pointer_v1_axis_discrete(d->pointer, now, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                            wl_fixed_from_int(15 * horizontal), horizontal);
    zwlr_virtual_pointer_v1_frame(d->pointer);
}

/** Release the departed client's held input before the next client takes over. */
static void reset_input(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    struct rdp_msg_pointer p = {0};
    unsigned key;

    if (!d->keyboard)
        return;
    for (key = 1; key <= RDP_KEY_MAX; key++)
        if (d->down[key])
            desktop_key(base, key, 0);
    desktop_pointer(base, &p, 0, 0);
    d->wheel = d->hwheel = 0;
    d->high_surrogate = 0;
}

/**
 * Choose a keymap's layouts: the system's, XKB_DEFAULT_LAYOUT with the
 * variants of XKB_DEFAULT_VARIANT, and after them the client's `layout`
 * when it is not among them, in place of the last when they are LAYOUTS
 * already. Their names go in `names`, and xkb's lists of them and of their
 * variants in `layouts` and `variants`, of `size` bytes, which must hold
 * LAYOUTS names. Returns the index of the client's layout.
 */
static xkb_layout_index_t keymap_layouts(const char *layout, char names[LAYOUTS][32],
                                         char *layouts, char *variants, size_t size)
{
    const char *p = getenv("XKB_DEFAULT_LAYOUT"), *v = getenv("XKB_DEFAULT_VARIANT");
    char kinds[LAYOUTS][32];
    xkb_layout_index_t n, i, first = XKB_LAYOUT_INVALID;
    size_t len, at = 0, vat = 0;

    memset(names, 0, LAYOUTS * sizeof(names[0]));
    for (n = 0; p && *p && n < LAYOUTS; n++) {
        len = strcspn(p, ",");
        snprintf(names[n], sizeof(names[n]), "%.*s", (int)len, p);
        p += len + (p[len] == ',');
        len = v ? strcspn(v, ",") : 0;
        snprintf(kinds[n], sizeof(kinds[n]), "%.*s", (int)len, v ? v : "");
        if (v)
            v += len + (v[len] == ',');
        if (first == XKB_LAYOUT_INVALID && strcmp(names[n], layout) == 0)
            first = n;
    }
    if (first == XKB_LAYOUT_INVALID) {
        first = n < LAYOUTS ? n++ : LAYOUTS - 1;
        snprintf(names[first], sizeof(names[first]), "%s", layout);
        kinds[first][0] = '\0';
    }
    for (i = 0; i < n; i++) {
        at += snprintf(layouts + at, size - at, "%s%s", i ? "," : "", names[i]);
        vat += snprintf(variants + vat, size - vat, "%s%s", i ? "," : "", kinds[i]);
    }
    return first;
}

/**
 * Keep the keymap's `text`, which passes to the desktop, for the second
 * keyboard, which types each character on a key that the keymap leaves
 * empty and the main keyboard never presses. A program such as GTK reads a
 * key's symbol when the key comes, but finds its bindings by key code in the
 * keymap current when it handles the key, which may by then be the second
 * keyboard's; with the main keymap in both, Home or Page Up typed between
 * two characters keeps its meaning. The key is below 256, which X programs
 * under Xwayland can read. Without such a key, or without the end of the
 * symbols in the text, the second keyboard's keymap holds its key alone.
 */
static void keep_keymap(struct desktop *d, struct xkb_keymap *keymap, char *text)
{
    xkb_keycode_t kc, top = xkb_keymap_max_keycode(keymap);
    char *end = NULL, *p;
    int closes = 0;

    free(d->unimap);
    d->unimap = text;
    d->unikey = 0;
    /* The symbols are the text's last section, so they close at the last
     * line "};" but one, the keymap's own. */
    for (p = text + strlen(text); p > text && closes < 2; p--)
        if (p[-1] == '\n' && strncmp(p, "};", 2) == 0 && ++closes == 2)
            end = p;
    if (!end)
        return;
    for (kc = top < 255 ? top : 255; kc > xkb_keymap_min_keycode(keymap) && kc > 8; kc--)
        if (xkb_keymap_key_get_name(keymap, kc) && xkb_keymap_num_layouts_for_key(keymap, kc) == 0) {
            d->uniat = (size_t)(end - text);
            d->unikey = kc;
            return;
        }
}

/**
 * Install the keymap of the system's layouts and the client's `layout`,
 * with XKB_DEFAULT_OPTIONS, such as Alt+Shift to the next layout, and begin
 * on the client's. A client of the layout already chosen keeps the keymap
 * and the layout in use, as one that connects again finds them. The
 * client's layout alone serves when xkb refuses the system's.
 */
static void desktop_layout(struct rdp_desktop *base, const char *layout)
{
    struct desktop *d = (struct desktop *)base;
    char layouts[LAYOUTS * 32], variants[LAYOUTS * 32], names[LAYOUTS][32];
    struct xkb_rule_names rules = {
        .layout = layouts, .variant = variants, .options = getenv("XKB_DEFAULT_OPTIONS")};
    struct xkb_keymap *keymap;
    struct xkb_state *state;
    xkb_layout_index_t first;
    char *text;

    if (d->layout && strcmp(d->layout, layout) == 0)
        return;
    first = keymap_layouts(layout, names, layouts, variants, sizeof(layouts));
    keymap = xkb_keymap_new_from_names(d->xkb, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap || xkb_keymap_num_layouts(keymap) <= first) {
        fprintf(stderr, "rdp-session: keyboard: xkb refuses the layouts %s; %s alone\n",
                layouts, layout);
        xkb_keymap_unref(keymap);
        rules = (struct xkb_rule_names){.layout = layout, .variant = ""};
        memset(names, 0, sizeof(names));
        snprintf(names[0], sizeof(names[0]), "%s", layout);
        first = 0;
        keymap = xkb_keymap_new_from_names(d->xkb, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (!keymap)
            return;
    }
    state = xkb_state_new(keymap);
    text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(keymap);
    if (state && text) {
        reset_input(base);
        if (set_keymap(d->keyboard, text) == 0) {
            xkb_state_update_mask(state, 0, 0, 0, 0, 0, first);
            xkb_state_unref(d->state);
            d->state = state;
            d->layout = layout;
            memcpy(d->names, names, sizeof(names));
            d->shown = XKB_LAYOUT_INVALID;
            state = NULL;
            keep_keymap(d, xkb_state_get_keymap(d->state), text);
            text = NULL;
            modifiers(d);
            show_layout(d);
        }
    }
    xkb_state_unref(state);
    free(text);
}

/** Lock the keymap's next layout, the first after the last, as Alt+Shift does. */
static void desktop_next_layout(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    xkb_layout_index_t n;

    if (!d->state)
        return;
    n = xkb_keymap_num_layouts(xkb_state_get_keymap(d->state));
    xkb_state_update_mask(d->state,
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LOCKED), 0, 0,
        (xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_EFFECTIVE) + 1) % n);
    modifiers(d);
    show_layout(d);
}

/** Read the requested lock's XKB modifier bit if this keymap names it. */
static xkb_mod_mask_t lock_bit(struct desktop *d, const char *name, int enabled)
{
    xkb_mod_index_t i = xkb_keymap_mod_get_index(xkb_state_get_keymap(d->state), name);

    return enabled && i < sizeof(xkb_mod_mask_t) * CHAR_BIT ? (xkb_mod_mask_t)1 << i : 0;
}

/** Synchronize Caps Lock and Num Lock with the RDP client, keeping the layout. */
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
        xkb_state_serialize_mods(d->state, XKB_STATE_MODS_LATCHED), mask,
        xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_DEPRESSED),
        xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_LATCHED),
        xkb_state_serialize_layout(d->state, XKB_STATE_LAYOUT_LOCKED));
    modifiers(d);
    show_layout(d);
}

/**
 * Type a Unicode scalar on a second virtual keyboard, independent of layout
 * and of the modifiers held on the first, on the key that keep_keymap()
 * chose, or alone in a keymap of its own.
 */
static void desktop_unicode(struct rdp_desktop *base, uint32_t code)
{
    static const char format[] =
        "xkb_keymap { xkb_keycodes { minimum=8; maximum=255; <K> = 9; };"
        " xkb_types { type \"ONE_LEVEL\" { modifiers=None; map[None]=Level1; }; };"
        " xkb_compatibility {}; xkb_symbols { key <K> { [ U%04X ] }; }; };";
    struct desktop *d = (struct desktop *)base;
    char own[sizeof(format) + 8], *text = own;
    const char *name;
    uint32_t now = event_time(), key = 1;
    size_t size;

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
    /* A client may send its Enter as a line feed, whose keysym means nothing
     * to most programs, the lock's prompt among them. */
    if (code == '\n')
        code = '\r';
    name = d->unikey && d->state ?
        xkb_keymap_key_get_name(xkb_state_get_keymap(d->state), d->unikey) : NULL;
    size = name ? strlen(d->unimap) + strlen(name) + 32 : 0;
    if (name && (text = malloc(size))) {
        memcpy(text, d->unimap, d->uniat);
        snprintf(text + d->uniat, size - d->uniat, "\tkey <%s> { [ U%04X ] };\n%s", name,
                 (unsigned)code, d->unimap + d->uniat);
        key = d->unikey - 8;
    } else {
        text = own;
        snprintf(own, sizeof(own), format, (unsigned)code);
    }
    if (set_keymap(d->unicode, text) == 0) {
        zwp_virtual_keyboard_v1_key(d->unicode, now, key, WL_KEYBOARD_KEY_STATE_PRESSED);
        zwp_virtual_keyboard_v1_key(d->unicode, now, key, WL_KEYBOARD_KEY_STATE_RELEASED);
    }
    if (text != own)
        free(text);
}

/**
 * Run the output manager on the private display: turn the output on, at the
 * size and scale last asked. Nothing in the session removes or renames it.
 */
static void set_output(struct desktop *d)
{
    char mode[32], factor[16];

    d->again = 0;
    snprintf(mode, sizeof(mode), "%ux%u", d->width, d->height);
    snprintf(factor, sizeof(factor), "%u.%02u", d->scale / 100, d->scale % 100);
    d->resizer = fork();
    if (d->resizer == 0) {
        execlp("wlr-randr", "wlr-randr", "--output", "HEADLESS-1", "--custom-mode", mode, "--scale",
               factor, "--on", (char *)NULL);
        _exit(127);
    }
}

/**
 * Give the output the latest requested size and scale, the scale in percent:
 * a client at 200 sees the desktop's text and windows at twice their size. A
 * scale outside RDP_SCALE_NONE to RDP_SCALE_MAX is taken as RDP_SCALE_NONE.
 */
static void desktop_resize(struct rdp_desktop *base, unsigned width, unsigned height,
                           unsigned scale)
{
    struct desktop *d = (struct desktop *)base;

    if (width < 200 || height < 200 || width > 8192 || height > 8192)
        return;
    d->width = width & ~1U;
    d->height = height;
    d->scale = scale < RDP_SCALE_NONE || scale > RDP_SCALE_MAX ? RDP_SCALE_NONE : scale;
    if (d->resizer > 0)
        d->again = 1;
    else
        set_output(d);
}

/** Turn the output on; a resize that runs does so too. */
static void desktop_wake(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;

    if (d->resizer <= 0)
        set_output(d);
}

/** Name the launcher, rdp-xfce beside this program, in `path` of PATH_MAX bytes. */
static int launcher_path(char *path)
{
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX - 1);
    char *slash;

    if (n < 0)
        return -errno;
    path[n] = '\0';
    slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + sizeof("/rdp-xfce") > PATH_MAX)
        return -ENOENT;
    strcpy(slash, "/rdp-xfce");
    return 0;
}

/**
 * Have the launcher ask the desktop's screen saver, on the desktop's own bus,
 * to show what it hides, once the output has the size last asked, since the
 * lock's prompt keeps the size it opens with.
 */
static void ask_saver(struct desktop *d)
{
    char path[PATH_MAX];

    if (!d->show || d->resizer > 0 || d->shower > 0)
        return;
    d->show = 0;
    if (launcher_path(path) < 0)
        return;
    d->shower = fork();
    if (d->shower == 0) {
        sigset_t none;

        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        execl(path, "rdp-xfce", "show", (char *)NULL);
        _exit(127);
    }
}

/** Show a client that took the desktop the lock's prompt, or the desktop. */
static void desktop_show(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;

    d->show = 1;
    ask_saver(d);
}

/** Report the launcher's RDP_BYE_* reason, or service the helpers and return zero. */
static int desktop_children(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    siginfo_t info = {0};

    /* Keep the launcher for desktop_close(), which signals its process group. */
    if (waitid(P_PID, base->launcher, &info, WEXITED | WNOHANG | WNOWAIT) < 0)
        return RDP_BYE_ERROR;
    if (info.si_pid)
        return info.si_code == CLD_EXITED && info.si_status == 0 ? RDP_BYE_LOGOUT : RDP_BYE_ERROR;
    if (d->resizer > 0 && waitpid(d->resizer, NULL, WNOHANG) == d->resizer) {
        d->resizer = 0;
        if (d->again)
            set_output(d);
    }
    if (d->shower > 0 && waitpid(d->shower, NULL, WNOHANG) == d->shower)
        d->shower = 0;
    ask_saver(d);
    return 0;
}

/** Note each type of the selection that has a kind, the better of two. */
static void offer_type(void *data, struct zwlr_data_control_offer_v1 *offer, const char *mime)
{
    struct desktop *d = data;
    int i = clip_type_find(mime);

    (void)offer;
    if (i < 0)
        return;
    d->offered |= clip_types[i].kind;
    d->mime[i] = clip_types[i].mime;
}

static const struct zwlr_data_control_offer_v1_listener offer_listener = {.offer = offer_type};

/** Begin discovering the formats of the new selection. */
static void data_offer(void *data, struct zwlr_data_control_device_v1 *device,
                       struct zwlr_data_control_offer_v1 *offer)
{
    struct desktop *d = data;

    (void)device;
    if (d->offer)
        zwlr_data_control_offer_v1_destroy(d->offer);
    d->offer = offer;
    d->offered = 0;
    memset(d->mime, 0, sizeof(d->mime));
    zwlr_data_control_offer_v1_add_listener(offer, &offer_listener, d);
}

/** End the read of the desktop's clipboard; `keep` what came of it. */
static void end_fetch(struct desktop *d, int keep)
{
    close_fd(&d->clipin);
    if (!keep)
        clear_text(&d->incoming);
    if (d->reading)
        d->events |= RDP_DESKTOP_FETCHED;
    d->reading = 0;
}

static void trim_remote(struct desktop *d, uint32_t keep);
static void publish_remote(struct desktop *d);

/** Restore the client's offer on a new device if the clipboard is unowned. */
static void selection(void *data, struct zwlr_data_control_device_v1 *device,
                      struct zwlr_data_control_offer_v1 *offer)
{
    struct desktop *d = data;

    (void)device;
    end_fetch(d, 0);
    if (!offer && d->offer) {
        zwlr_data_control_offer_v1_destroy(d->offer);
        d->offer = NULL;
    }
    if (!d->source && d->remote) {
        if (offer)
            trim_remote(d, 0);
        else
            publish_remote(d);
    }
    d->local = d->source || !offer ? 0 : d->offered;
    if (!d->source)
        d->events |= RDP_DESKTOP_CLIP;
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

/** Close the pipes of the programs that wait for `kinds`. */
static void end_pastes(struct desktop *d, uint32_t kinds)
{
    int i;

    for (i = 0; i < PASTES; i++)
        if (d->paste[i].fd >= 0 && (clip_types[d->paste[i].type].kind & kinds))
            close_fd(&d->paste[i].fd);
}

/** A program pastes the client's clipboard: ask for the kind it wants, or go
 * on to give it what came before. */
static void source_send(void *data, struct zwlr_data_control_source_v1 *source,
                        const char *mime, int fd)
{
    struct desktop *d = data;
    int type = clip_type_find(mime), i;
    uint32_t kind = type < 0 ? 0 : clip_types[type].kind;

    for (i = 0; i < PASTES && d->paste[i].fd >= 0; i++)
        ;
    if (source != d->source || !(kind & d->remote) || i == PASTES ||
        fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        ((d->ready & kind) && watch(d, fd, EPOLLOUT) < 0)) {
        close(fd);
        return;
    }
    d->paste[i].fd = fd;
    d->paste[i].type = type;
    d->paste[i].written = 0;
    if (!(d->ready & kind)) {
        d->wanted |= kind;
        d->events |= RDP_DESKTOP_WANTED;
    }
}

/** Keep only these kinds of the client's clipboard and their pastes. */
static void trim_remote(struct desktop *d, uint32_t keep)
{
    int i;

    end_pastes(d, ~keep);
    for (i = 0; i < CLIP_TYPES; i++)
        if (!(clip_types[i].kind & keep))
            clear_text(&d->have[i]);
    d->remote &= keep;
    d->ready &= keep;
    d->wanted &= keep;
}

/** Give up the selection after another program has taken it. */
static void source_cancel(void *data, struct zwlr_data_control_source_v1 *source)
{
    struct desktop *d = data;

    if (source == d->source) {
        d->source = NULL;
        trim_remote(d, 0);
    }
    zwlr_data_control_source_v1_destroy(source);
}

static const struct zwlr_data_control_source_v1_listener source_listener = {
    .send = source_send,
    .cancelled = source_cancel,
};

/** Claim the selection with a fresh source for the client's current offer. */
static void publish_remote(struct desktop *d)
{
    int i;

    if (d->source) {
        zwlr_data_control_source_v1_destroy(d->source);
        d->source = NULL;
    }
    if (!d->clipboard || !d->remote)
        return;
    d->source = zwlr_data_control_manager_v1_create_data_source(d->clips);
    if (!d->source)
        return;
    zwlr_data_control_source_v1_add_listener(d->source, &source_listener, d);
    for (i = 0; i < CLIP_TYPES; i++)
        if (clip_types[i].kind & d->remote)
            zwlr_data_control_source_v1_offer(d->source, clip_types[i].mime);
    zwlr_data_control_device_v1_set_selection(d->clipboard, d->source);
}

/** Claim the selection for the kinds the client has, before any of it comes. */
static void desktop_clip_offer(struct rdp_desktop *base, uint32_t kinds)
{
    struct desktop *d = (struct desktop *)base;

    trim_remote(d, 0);
    d->remote = kinds;
    publish_remote(d);
}

/** The kinds to ask the client for, which this forgets. */
static uint32_t desktop_clip_wanted(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    uint32_t wanted = d->wanted;

    d->wanted = 0;
    return wanted;
}

/** One kind of the client's clipboard came: give it to the programs that wait. */
static void desktop_paste(struct rdp_desktop *base, uint32_t kind, const char *data, size_t len)
{
    struct desktop *d = (struct desktop *)base;
    int i;

    if (!(d->remote & kind) || (d->ready & kind))
        return;
    for (i = 0; i < CLIP_TYPES; i++)
        if (clip_types[i].kind == kind)
            d->have[i].data = clip_type_make(i, data, len, &d->have[i].len);
    d->ready |= kind;
    for (i = 0; i < PASTES; i++)
        if (d->paste[i].fd >= 0 && clip_types[d->paste[i].type].kind == kind &&
            watch(d, d->paste[i].fd, EPOLLOUT) < 0)
            close_fd(&d->paste[i].fd);
}

/** The kinds the desktop's programs copied. */
static uint32_t desktop_clipboard(struct rdp_desktop *base)
{
    return ((struct desktop *)base)->local;
}

/** Read one kind of the desktop's clipboard over a pipe, without waiting for
 * the program that owns it. */
static void desktop_clip_fetch(struct rdp_desktop *base, uint32_t kind)
{
    struct desktop *d = (struct desktop *)base;
    int p[2], i, type = -1;

    end_fetch(d, 0);
    d->reading = kind;
    for (i = CLIP_TYPES - 1; i >= 0; i--)
        if (clip_types[i].kind == kind && d->mime[i])
            type = i;
    if (!(d->local & kind) || type < 0 || pipe2(p, O_CLOEXEC) < 0) {
        end_fetch(d, 0);
        return;
    }
    if (fcntl(p[0], F_SETFL, O_NONBLOCK) == 0 && watch(d, p[0], EPOLLIN) == 0) {
        d->clipin = p[0];
        d->heard_ms = event_time();
        zwlr_data_control_offer_v1_receive(d->offer, d->mime[type], p[1]);
    } else {
        close(p[0]);
        end_fetch(d, 0);
    }
    close(p[1]);
}

/** Give what the last read brought to the caller. */
static char *desktop_clip_data(struct rdp_desktop *base, size_t *len)
{
    struct desktop *d = (struct desktop *)base;
    char *data = d->incoming.data;

    *len = d->incoming.len;
    d->incoming = (struct text){0};
    return data;
}

/** Keep the client's text and picture if they came, and nothing else of its
 * clipboard. */
static void desktop_clip_left(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    uint32_t keep = d->ready & (RDP_CLIP_TEXT | RDP_CLIP_IMAGE);

    if (d->remote == keep)
        return;
    trim_remote(d, keep);
    if (d->source)
        publish_remote(d);
}

/** Accumulate the desktop's clipboard up to what its kind may have. */
static void read_selection(struct desktop *d)
{
    static char buf[65536];
    char *data;
    ssize_t n = read(d->clipin, buf, sizeof(buf));

    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    d->heard_ms = event_time();
    if (n > 0 && d->incoming.len + (size_t)n <= clip_limit(d->reading)) {
        data = realloc(d->incoming.data, d->incoming.len + (size_t)n);
        if (data) {
            memcpy(data + d->incoming.len, buf, (size_t)n);
            d->incoming.data = data;
            d->incoming.len += (size_t)n;
            return;
        }
    }
    if (n > 0)
        fprintf(stderr, "rdp-session: clipboard: what the desktop copied is too large\n");
    end_fetch(d, n == 0);
}

/** Give a program the client's clipboard a pipeful at a time. */
static void write_selection(struct desktop *d, int i)
{
    const struct text *t = &d->have[d->paste[i].type];
    ssize_t n = 0;

    if (d->paste[i].written < t->len) {
        n = write(d->paste[i].fd, t->data + d->paste[i].written, t->len - d->paste[i].written);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
    }
    if (n > 0)
        d->paste[i].written += (size_t)n;
    if (n <= 0 || d->paste[i].written == t->len)
        close_fd(&d->paste[i].fd);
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
    int n, i, k, events;

    n = epoll_wait(base->fd, ev, 4, 0);
    if (n < 0)
        return errno == EINTR ? 0 : -errno;
    for (i = 0; i < n; i++) {
        int fd = ev[i].data.fd;

        if (fd == wayland && (ev[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)) &&
            wl_display_dispatch(d->display) < 0)
            return -EPIPE;
        if (fd == d->clipin)
            read_selection(d);
        else if (fd == d->sound)
            d->events |= RDP_DESKTOP_AUDIO;
        for (k = 0; k < PASTES; k++)
            if (fd == d->paste[k].fd)
                write_selection(d, k);
    }
    if (d->clipin >= 0 && event_time() - d->heard_ms > SILENT_MS)
        end_fetch(d, 0);
    if (wl_display_flush(d->display) < 0) {
        if (errno != EAGAIN)
            return -EPIPE;
        io.events |= EPOLLOUT;
    }
    if (epoll_ctl(base->fd, EPOLL_CTL_MOD, wayland, &io) < 0)
        return -errno;
    events = d->events;
    d->events = 0;
    return events;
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

/** Drop the compositor bridges and open clipboard pipes, keeping the client's offer. */
static void disconnect(struct desktop *d)
{
    void *proxies[] = {d->source, d->offer, d->clipboard, d->clips, d->pointer, d->pointers,
                       d->unicode, d->keyboard, d->keys, d->seat, d->registry};
    unsigned i;

    if (d->base.capture)
        d->base.capture->ops->close(d->base.capture);
    d->base.capture = NULL;
    end_fetch(d, 0);
    end_pastes(d, ~0u);
    d->wanted = 0;
    d->events &= RDP_DESKTOP_FETCHED;
    for (i = 0; i < sizeof(proxies) / sizeof(proxies[0]); i++)
        if (proxies[i])
            wl_proxy_destroy(proxies[i]);
    if (d->display)
        wl_display_disconnect(d->display);
    d->display = NULL;
    d->registry = NULL;
    d->seat = NULL;
    d->keys = NULL;
    d->keyboard = d->unicode = NULL;
    d->pointers = NULL;
    d->pointer = NULL;
    d->clips = NULL;
    d->clipboard = NULL;
    d->offer = NULL;
    d->source = NULL;
    d->local = d->offered = 0;
}

/** End the desktop and its children, then discard the bridges. */
static void desktop_close(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;

    if (base->capture)
        base->capture->ops->close(base->capture);
    base->capture = NULL;
    if (base->launcher > 0) {
        kill(-base->launcher, SIGTERM);
        waitpid(base->launcher, NULL, 0);
    }
    if (d->resizer > 0) {
        kill(d->resizer, SIGTERM);
        waitpid(d->resizer, NULL, 0);
    }
    if (d->shower > 0) {
        kill(d->shower, SIGTERM);
        waitpid(d->shower, NULL, 0);
    }
    disconnect(d);
    trim_remote(d, 0);
    close_fd(&base->fd);
    close_fd(&d->sound);
    if (d->mark)
        unlink(d->mark);
    free(d->mark);
    free(d->unimap);
    xkb_state_unref(d->state);
    xkb_context_unref(d->xkb);
    free(d);
}

/** Launch the compositor as a separate group with sound on its stdout. */
static int launch(struct desktop *d)
{
    char path[PATH_MAX];
    int p[2], err = launcher_path(path);

    if (err < 0)
        return err;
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

/**
 * Give a new virtual keyboard the keymap in use, with the layout and the
 * locks as they are and no key held. Returns 0 or -1.
 */
static int restore_keymap(struct desktop *d)
{
    char *text = xkb_keymap_get_as_string(xkb_state_get_keymap(d->state),
                                          XKB_KEYMAP_FORMAT_TEXT_V1);
    int err = text ? set_keymap(d->keyboard, text) : -1;
    unsigned key;

    free(text);
    for (key = 1; key <= RDP_KEY_MAX; key++)
        if (d->down[key])
            xkb_state_update_key(d->state, key + 8, XKB_KEY_UP);
    memset(d->down, 0, sizeof(d->down));
    d->buttons = 0;
    modifiers(d);
    return err;
}

/** Open the private display and install its devices, trying up to attempts times. */
static int connect_desktop(struct desktop *d, unsigned attempts)
{
    const struct rdp_capture_ops *capture = rdp_capture_find("wayland");
    unsigned i;

    if (!capture || setenv("WAYLAND_DISPLAY", "wayland-0", 1) < 0)
        return -ENOTSUP;
    for (i = 0; i < attempts; i++) {
        if (desktop_children(&d->base))
            return -EPIPE;
        d->display = wl_display_connect(NULL);
        if (d->display)
            break;
        if (i + 1 < attempts)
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
    if (!d->keyboard || !d->unicode || !d->pointer || !d->clipboard)
        return -ENOMEM;
    zwlr_data_control_device_v1_add_listener(d->clipboard, &clipboard_listener, d);
    if (d->state && restore_keymap(d) < 0)
        return -EIO;
    if (!d->state)
        desktop_layout(&d->base, "us");
    if (!d->state || watch(d, wl_display_get_fd(d->display), EPOLLIN) < 0)
        return -EIO;
    return capture->open("default+cursor", &d->base.capture);
}

/** Connect to the compositor anew after it dropped the session. */
static int desktop_reconnect(struct rdp_desktop *base)
{
    struct desktop *d = (struct desktop *)base;
    int err;

    disconnect(d);
    err = connect_desktop(d, 1);
    if (err < 0)
        disconnect(d);
    return err;
}

static const struct rdp_desktop_ops desktop_ops = {
    .close = desktop_close,
    .dispatch = desktop_dispatch,
    .children = desktop_children,
    .layout = desktop_layout,
    .next_layout = desktop_next_layout,
    .key = desktop_key,
    .unicode = desktop_unicode,
    .locks = desktop_locks,
    .pointer = desktop_pointer,
    .resize = desktop_resize,
    .wake = desktop_wake,
    .show = desktop_show,
    .reconnect = desktop_reconnect,
    .reset_input = reset_input,
    .clipboard = desktop_clipboard,
    .clip_fetch = desktop_clip_fetch,
    .clip_data = desktop_clip_data,
    .clip_offer = desktop_clip_offer,
    .clip_wanted = desktop_clip_wanted,
    .paste = desktop_paste,
    .clip_left = desktop_clip_left,
    .audio = desktop_audio,
};

/**
 * Tell the desktop's programs, by RACH2_KEYBOARD, the file that names the
 * layout in use, which the panel's mark shows, and, by RACH2_KEYBOARD_PID,
 * this process, which moves to the next layout on SIGUSR1. Without a
 * runtime directory there is no file.
 */
static void keyboard_mark(struct desktop *d)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    char pid[24];

    d->shown = XKB_LAYOUT_INVALID;
    if (!runtime || asprintf(&d->mark, "%s/" KEYBOARD, runtime) < 0) {
        d->mark = NULL;
        return;
    }
    snprintf(pid, sizeof(pid), "%ld", (long)getpid());
    setenv("RACH2_KEYBOARD", d->mark, 1);
    setenv("RACH2_KEYBOARD_PID", pid, 1);
}

/** Start the private Xfce session and open the bridges to its compositor. */
int rdp_desktop_start(struct rdp_desktop **out)
{
    struct desktop *d = calloc(1, sizeof(*d));
    int err, i;

    if (!d)
        return -ENOMEM;
    d->base.ops = &desktop_ops;
    d->sound = d->clipin = -1;
    /* The size of wlroots' headless output until a client gives its own. */
    d->width = 1280;
    d->height = 720;
    d->scale = RDP_SCALE_NONE;
    for (i = 0; i < PASTES; i++)
        d->paste[i].fd = -1;
    keyboard_mark(d);
    d->base.fd = epoll_create1(EPOLL_CLOEXEC);
    d->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    err = d->base.fd < 0 || !d->xkb ? -ENOMEM : launch(d);
    if (!err)
        err = connect_desktop(d, 200);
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
