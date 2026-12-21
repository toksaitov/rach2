/*
 * keyboard.c: a plugin of Xfce's panel, the mark of the keyboard layout in
 * use, EN, RU or KG, which a click moves to the next layout.
 *
 * The layout has one keeper, which the mark asks for the next by SIGUSR1. In
 * a remote desktop it is rdp-session, RACH2_KEYBOARD_PID, which names the
 * layout in use in the file RACH2_KEYBOARD. At the machine it is labwc,
 * LABWC_PID, which Rach2's labwc-layout.patch has take the signal and which
 * tells every client of its seat the layout with the keyboard's modifiers;
 * the layouts' names are those of the keymap it sends, again whenever it
 * changes, or else those of XKB_DEFAULT_LAYOUT, of which labwc makes it.
 */

#include <ctype.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <gdk/gdkwayland.h>
#include <gtk/gtk.h>
#include <libxfce4panel/libxfce4panel.h>
#include <wayland-client.h>

struct mark {
    GtkWidget *label;
    pid_t keeper;          /* the process the signal goes to, or 0 */
    GFile *file;           /* the remote desktop's file, or NULL */
    GFileMonitor *monitor; /* and what reports its changes */
    struct wl_registry *registry; /* at the machine, the seat's objects */
    struct wl_seat *seat;
    struct wl_keyboard *keyboard;
    char **layouts; /* at the machine, the keymap's layouts by xkb's names */
};

/**
 * Show the layout of xkb's `name`, as "ru", by its first two letters in
 * capitals, and US and British English as EN.
 */
static void show(struct mark *m, const char *name)
{
    char text[3] = "?";

    if (strcmp(name, "us") == 0 || strcmp(name, "gb") == 0) {
        strcpy(text, "EN");
    } else if (isalpha((unsigned char)name[0]) && isalpha((unsigned char)name[1])) {
        text[0] = (char)toupper((unsigned char)name[0]);
        text[1] = (char)toupper((unsigned char)name[1]);
    }
    gtk_label_set_text(GTK_LABEL(m->label), text);
}

/** Show the layout that the remote desktop's file names; keep the mark when
 * the file cannot be read. */
static void read_file(struct mark *m)
{
    char *text = NULL;

    if (g_file_load_contents(m->file, NULL, &text, NULL, NULL, NULL)) {
        show(m, g_strstrip(text));
        g_free(text);
    }
}

/** The file was written again, by a rename over it. */
static void file_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                         GFileMonitorEvent event, gpointer data)
{
    (void)monitor;
    (void)file;
    (void)other;
    if (event != G_FILE_MONITOR_EVENT_DELETED)
        read_file(data);
}

/**
 * Return the layouts of the keymap `text`, of `size` bytes, by xkb's names,
 * as a NULL-ended vector for g_strfreev(), or NULL when it does not name
 * them. xkbcommon names the keymap's symbols by the rules' components, with
 * `+` and `:` written as `_`: pc_us_ru_2_kg_3_inet(evdev) is the model's
 * keys, the first layout, then each further layout with its number, then
 * the options' symbols. A variant is in brackets after its layout.
 */
static char **layouts_of(const char *text, uint32_t size)
{
    static const char start[] = "xkb_symbols \"";
    const char *from = g_strstr_len(text, size, start), *end, *p, *word;
    GPtrArray *words, *names;
    int depth = 0;
    guint i, group;

    if (!from)
        return NULL;
    from += sizeof(start) - 1;
    end = memchr(from, '"', size - (gsize)(from - text));
    if (!end)
        return NULL;
    words = g_ptr_array_new_with_free_func(g_free);
    for (word = p = from; p <= end; p++) {
        if (p < end && *p == '(')
            depth++;
        else if (p < end && *p == ')')
            depth--;
        else if (p == end || (depth == 0 && (*p == '_' || *p == '+' || *p == ':'))) {
            g_ptr_array_add(words, g_strndup(word, (gsize)(p - word)));
            word = p + 1;
        }
    }
    names = g_ptr_array_new();
    if (words->len >= 2 && strcmp(g_ptr_array_index(words, 0), "pc") == 0) {
        g_ptr_array_add(names, g_strdup(g_ptr_array_index(words, 1)));
        for (i = 2, group = 2; i + 1 < words->len; i += 2, group++) {
            const char *number = g_ptr_array_index(words, i + 1);

            if (!g_ascii_isdigit(number[0]) || strtoul(number, NULL, 10) != group)
                break;
            g_ptr_array_add(names, g_strdup(g_ptr_array_index(words, i)));
        }
    }
    g_ptr_array_free(words, TRUE);
    if (names->len == 0) {
        g_ptr_array_free(names, TRUE);
        return NULL;
    }
    for (i = 0; i < names->len; i++)
        ((char *)g_ptr_array_index(names, i))[strcspn(g_ptr_array_index(names, i), "(")] = '\0';
    g_ptr_array_add(names, NULL);
    return (char **)g_ptr_array_free(names, FALSE);
}

/** The keymap, at the start and after each change of it, such as labwc's
 * reconfigure with other layouts; the mark takes the layouts' names from it. */
static void keymap(void *data, struct wl_keyboard *keyboard, uint32_t format, int32_t fd,
                   uint32_t size)
{
    struct mark *m = data;
    char *text, **layouts = NULL;

    (void)keyboard;
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
        text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (text != MAP_FAILED) {
            layouts = layouts_of(text, size);
            munmap(text, size);
        }
    }
    close(fd);
    if (layouts) {
        g_strfreev(m->layouts);
        m->layouts = layouts;
        show(m, m->layouts[0]);
    }
}

/** The keyboard came to a window of the panel's; the mark takes no notice. */
static void enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                  struct wl_surface *surface, struct wl_array *keys)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
    (void)keys;
}

/** It left that window. */
static void leave(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                  struct wl_surface *surface)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)surface;
}

/** A key for the panel's window, which GTK's own keyboard of the seat serves. */
static void key(void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
                uint32_t code, uint32_t state)
{
    (void)data;
    (void)keyboard;
    (void)serial;
    (void)time;
    (void)code;
    (void)state;
}

/** labwc's keyboard changed its modifiers or its layout, `group`, which
 * labwc tells every client whether or not its window has the keyboard. */
static void modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                      uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
    struct mark *m = data;

    (void)keyboard;
    (void)serial;
    (void)depressed;
    (void)latched;
    (void)locked;
    show(m, group < g_strv_length(m->layouts) ? m->layouts[group] : "");
}

/** The keyboard's repeat, of which the mark takes no notice either. */
static void repeat_info(void *data, struct wl_keyboard *keyboard, int32_t rate, int32_t delay)
{
    (void)data;
    (void)keyboard;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = keymap,
    .enter = enter,
    .leave = leave,
    .key = key,
    .modifiers = modifiers,
    .repeat_info = repeat_info,
};

/** Take the seat's keyboard while it has one. */
static void capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    struct mark *m = data;

    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !m->keyboard) {
        m->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(m->keyboard, &keyboard_listener, m);
    } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && m->keyboard) {
        wl_keyboard_release(m->keyboard);
        m->keyboard = NULL;
    }
}

/** The seat's name, which the mark does not need. */
static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = capabilities,
    .name = seat_name,
};

/** Bind the first seat, at version 4, whose keyboard reports repeat_info. */
static void global(void *data, struct wl_registry *registry, uint32_t name, const char *iface,
                   uint32_t version)
{
    struct mark *m = data;

    if (!m->seat && strcmp(iface, wl_seat_interface.name) == 0 && version >= 4) {
        m->seat = wl_registry_bind(registry, name, &wl_seat_interface, 4);
        wl_seat_add_listener(m->seat, &seat_listener, m);
    }
}

/** A global went away; the mark keeps its seat until the panel ends. */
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

/** The process that the variable `name` names, when its command is `comm`,
 * or 0, so that a variable left from another session signals nobody. */
static pid_t keeper(const char *name, const char *comm)
{
    const char *value = g_getenv(name);
    long pid = value ? strtol(value, NULL, 10) : 0;
    char path[64], *text = NULL;
    pid_t found = 0;

    snprintf(path, sizeof(path), "/proc/%ld/comm", pid);
    if (pid > 1 && g_file_get_contents(path, &text, NULL, NULL) &&
        strcmp(g_strstrip(text), comm) == 0)
        found = (pid_t)pid;
    g_free(text);
    return found;
}

/** Ask the keeper for the next layout; the mark shows it once it is in use. */
static void clicked(GtkButton *button, gpointer data)
{
    struct mark *m = data;

    (void)button;
    if (m->keeper > 0)
        kill(m->keeper, SIGUSR1);
}

/** The panel removes the mark. */
static void free_data(XfcePanelPlugin *plugin, gpointer data)
{
    struct mark *m = data;

    (void)plugin;
    g_clear_object(&m->monitor);
    g_clear_object(&m->file);
    if (m->keyboard)
        wl_keyboard_release(m->keyboard);
    if (m->seat)
        wl_seat_destroy(m->seat);
    if (m->registry)
        wl_registry_destroy(m->registry);
    g_strfreev(m->layouts);
    g_free(m);
}

/** Make the mark: a button with the layout's two letters. */
static void construct(XfcePanelPlugin *plugin)
{
    struct mark *m = g_new0(struct mark, 1);
    const char *path = g_getenv("RACH2_KEYBOARD"), *layouts = g_getenv("XKB_DEFAULT_LAYOUT");
    GdkDisplay *display = gdk_display_get_default();
    GtkWidget *button = xfce_panel_create_button();

    m->label = gtk_label_new("");
    gtk_container_add(GTK_CONTAINER(button), m->label);
    gtk_widget_set_tooltip_text(button, xfce_panel_plugin_get_comment(plugin));
    gtk_container_add(GTK_CONTAINER(plugin), button);
    xfce_panel_plugin_add_action_widget(plugin, button);
    xfce_panel_plugin_set_small(plugin, TRUE);
    g_signal_connect(button, "clicked", G_CALLBACK(clicked), m);
    g_signal_connect(plugin, "free-data", G_CALLBACK(free_data), m);
    if (path) {
        m->keeper = keeper("RACH2_KEYBOARD_PID", "rdp-session");
        m->file = g_file_new_for_path(path);
        m->monitor = g_file_monitor_file(m->file, G_FILE_MONITOR_NONE, NULL, NULL);
        if (m->monitor)
            g_signal_connect(m->monitor, "changed", G_CALLBACK(file_changed), m);
        read_file(m);
    } else if (GDK_IS_WAYLAND_DISPLAY(display)) {
        /* labwc begins on the first layout and tells its changes. */
        m->keeper = keeper("LABWC_PID", "labwc");
        m->layouts = g_strsplit(layouts && *layouts ? layouts : "us", ",", -1);
        show(m, m->layouts[0]);
        m->registry = wl_display_get_registry(gdk_wayland_display_get_wl_display(display));
        wl_registry_add_listener(m->registry, &registry_listener, m);
    }
    gtk_widget_show_all(button);
}

XFCE_PANEL_PLUGIN_REGISTER(construct);
