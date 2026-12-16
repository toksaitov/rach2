/* Open an authorized ScreenCast session and pass its PipeWire remote to a tool. */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define OBJECT "/org/freedesktop/portal/desktop"
#define CAST   "org.freedesktop.portal.ScreenCast"

struct cast_session {
    GDBusConnection *bus;
    GMainLoop *loop;
    char *sender;
    char *handle;
    unsigned serial;
};

struct cast_response {
    GMainLoop *loop;
    GVariant *results;
    guint code;
};

/** Record a response and wake its waiting request. */
static void on_response(GDBusConnection *bus, const gchar *sender, const gchar *path,
                        const gchar *iface, const gchar *signal_name, GVariant *params,
                        gpointer data)
{
    struct cast_response *r = data;

    (void)bus;
    (void)sender;
    (void)path;
    (void)iface;
    (void)signal_name;
    g_variant_get(params, "(u@a{sv})", &r->code, &r->results);
    g_main_loop_quit(r->loop);
}

/** Bound the wait for a portal dialog or a lost backend. */
static gboolean on_timeout(gpointer data)
{
    g_main_loop_quit(data);
    return G_SOURCE_CONTINUE;
}

/** Send a request and collect its Response, subscribing before the method call. */
static GVariant *request(struct cast_session *s, const char *method, GVariantBuilder *options)
{
    struct cast_response r = {.loop = s->loop};
    char token[32];
    char *path;
    GVariant *args, *reply;
    GError *error = NULL;
    guint sub;

    snprintf(token, sizeof(token), "rdp_%u", ++s->serial);
    path = g_strdup_printf("%s/request/%s/%s", OBJECT, s->sender, token);
    sub = g_dbus_connection_signal_subscribe(s->bus, PORTAL, "org.freedesktop.portal.Request",
                                             "Response", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                             on_response, &r, NULL);
    g_variant_builder_add(options, "{sv}", "handle_token", g_variant_new_string(token));
    if (!s->handle)
        args = g_variant_new("(a{sv})", options);
    else if (strcmp(method, "Start") == 0)
        args = g_variant_new("(osa{sv})", s->handle, "", options);
    else
        args = g_variant_new("(oa{sv})", s->handle, options);
    reply = g_dbus_connection_call_sync(s->bus, PORTAL, OBJECT, CAST, method, args,
                                        G_VARIANT_TYPE("(o)"), 0, 10000, NULL, &error);
    if (reply) {
        const char *actual;

        g_variant_get(reply, "(&o)", &actual);
        if (strcmp(path, actual) == 0) {
            guint timer = g_timeout_add_seconds(120, on_timeout, s->loop);

            g_main_loop_run(s->loop);
            g_source_remove(timer);
        }
        g_variant_unref(reply);
    }
    g_dbus_connection_signal_unsubscribe(s->bus, sub);
    g_free(path);
    if (!r.results)
        fprintf(stderr, "rdp-portal: %s: %s\n", method, error ? error->message : "no response");
    g_clear_error(&error);
    if (r.code) {
        fprintf(stderr, "rdp-portal: %s: request refused (%u)\n", method, r.code);
        g_clear_pointer(&r.results, g_variant_unref);
    }
    return r.results;
}

/** Read the portal's cursor modes, preferring separate metadata when offered. */
static guint32 cursor_mode(struct cast_session *s)
{
    GVariant *reply, *value;
    guint32 modes = 1;

    reply = g_dbus_connection_call_sync(s->bus, PORTAL, OBJECT, "org.freedesktop.DBus.Properties",
                                        "Get", g_variant_new("(ss)", CAST, "AvailableCursorModes"),
                                        G_VARIANT_TYPE("(v)"), 0, 5000, NULL, NULL);
    if (reply) {
        g_variant_get(reply, "(v)", &value);
        if (g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32))
            modes = g_variant_get_uint32(value);
        g_variant_unref(value);
        g_variant_unref(reply);
    }
    return (modes & 4) ? 4 : 1;
}

/** Ask the portal for one monitor and open its restricted PipeWire descriptor. */
static int open_cast(struct cast_session *s, guint32 *node)
{
    GVariantBuilder options;
    GVariant *result, *streams, *reply, *props;
    GUnixFDList *fds = NULL;
    GError *error = NULL;
    gint32 index;
    int fd = -1;

    s->loop = g_main_loop_new(NULL, FALSE);
    s->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!s->bus) {
        fprintf(stderr, "rdp-portal: session bus: %s\n", error->message);
        g_error_free(error);
        return -1;
    }
    s->sender = g_strdup(g_dbus_connection_get_unique_name(s->bus) + 1);
    g_strdelimit(s->sender, ".", '_');
    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "session_handle_token", g_variant_new_string("rdp"));
    result = request(s, "CreateSession", &options);
    if (!result)
        return -1;
    if (!g_variant_lookup(result, "session_handle", "o", &s->handle))
        g_variant_lookup(result, "session_handle", "s", &s->handle);
    g_variant_unref(result);
    if (!s->handle || !g_variant_is_object_path(s->handle))
        return -1;

    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&options, "{sv}", "types", g_variant_new_uint32(1));
    g_variant_builder_add(&options, "{sv}", "cursor_mode", g_variant_new_uint32(cursor_mode(s)));
    result = request(s, "SelectSources", &options);
    if (!result)
        return -1;
    g_variant_unref(result);

    g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
    result = request(s, "Start", &options);
    if (!result)
        return -1;
    streams = g_variant_lookup_value(result, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    g_variant_unref(result);
    if (!streams || g_variant_n_children(streams) != 1) {
        g_clear_pointer(&streams, g_variant_unref);
        return -1;
    }
    g_variant_get_child(streams, 0, "(u@a{sv})", node, &props);
    g_variant_unref(props);
    g_variant_unref(streams);

    reply = g_dbus_connection_call_with_unix_fd_list_sync(
        s->bus, PORTAL, OBJECT, CAST, "OpenPipeWireRemote", g_variant_new("(oa{sv})", s->handle, NULL),
        G_VARIANT_TYPE("(h)"), 0, 10000, NULL, &fds, NULL, &error);
    if (reply) {
        g_variant_get(reply, "(h)", &index);
        if (fds)
            fd = g_unix_fd_list_get(fds, index, &error);
        g_variant_unref(reply);
    }
    if (fd < 0)
        fprintf(stderr, "rdp-portal: remote descriptor: %s\n", error ? error->message : "missing");
    g_clear_object(&fds);
    g_clear_error(&error);
    return fd;
}

/** Close our portal session after the program has finished using the node. */
static void close_cast(struct cast_session *s)
{
    if (s->bus && s->handle && g_variant_is_object_path(s->handle)) {
        GVariant *result =
            g_dbus_connection_call_sync(s->bus, PORTAL, s->handle, "org.freedesktop.portal.Session",
                                        "Close", NULL, NULL, 0, 2000, NULL, NULL);

        g_clear_pointer(&result, g_variant_unref);
    }
    g_clear_object(&s->bus);
    g_clear_pointer(&s->loop, g_main_loop_unref);
    g_free(s->sender);
    g_free(s->handle);
}

/** Stop the child before closing the session when the wrapper is interrupted. */
static gboolean stop_child(gpointer data)
{
    g_subprocess_force_exit(data);
    return G_SOURCE_CONTINUE;
}

/** Collect the child's exit and stop the loop. */
static void child_done(GObject *child, GAsyncResult *result, gpointer data)
{
    g_subprocess_wait_finish(G_SUBPROCESS(child), result, NULL);
    g_main_loop_quit(data);
}

/** Run TOOL with pipewire and NODE@FD inserted before its other arguments. */
static int run_tool(struct cast_session *s, int fd, guint32 node, const char *mode, char **argv,
                    int argc)
{
    GSubprocessLauncher *launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_INHERIT);
    GSubprocess *child;
    GError *error = NULL;
    guint term, intr;
    char address[64];
    const char **args = g_new0(const char *, (size_t)argc + 3);
    int rc = 1;

    snprintf(address, sizeof(address), "%u@3%s%s", node, *mode ? "," : "", mode);
    args[0] = argv[0];
    args[1] = "pipewire";
    args[2] = address;
    memcpy(args + 3, argv + 1, (size_t)(argc - 1) * sizeof(*args));
    g_subprocess_launcher_take_fd(launcher, fd, 3);
    child = g_subprocess_launcher_spawnv(launcher, args, &error);
    g_object_unref(launcher);
    g_free(args);
    if (!child) {
        fprintf(stderr, "rdp-portal: %s\n", error->message);
        g_error_free(error);
        return rc;
    }
    term = g_unix_signal_add(SIGTERM, stop_child, child);
    intr = g_unix_signal_add(SIGINT, stop_child, child);
    g_subprocess_wait_async(child, NULL, child_done, s->loop);
    g_main_loop_run(s->loop);
    if (g_subprocess_get_if_exited(child))
        rc = g_subprocess_get_exit_status(child);
    g_source_remove(intr);
    g_source_remove(term);
    g_object_unref(child);
    return rc;
}

/** rdp-portal memory|linear|y-tiled TOOL [ARGS ...] */
int main(int argc, char **argv)
{
    struct cast_session s = {0};
    guint32 node;
    int fd, rc = 1;

    if (argc < 3 || (strcmp(argv[1], "memory") && strcmp(argv[1], "linear") &&
                     strcmp(argv[1], "y-tiled"))) {
        fputs("usage: rdp-portal memory|linear|y-tiled tool [args ...]\n", stderr);
        return 2;
    }
    fd = open_cast(&s, &node);
    if (fd >= 0)
        rc = run_tool(&s, fd, node, strcmp(argv[1], "memory") == 0 ? "" : argv[1], argv + 2, argc - 2);
    close_cast(&s);
    return rc;
}
