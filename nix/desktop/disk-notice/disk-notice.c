/*
 * disk-notice.c: rach2-disk-notice, which has the desktop show a notice when a
 * volume has little room left, and another when it has next to none, before a
 * program fails to save a file.
 */
#include <inttypes.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>

#include <gio/gio.h>

#define BUS_NAME "org.rach2.DiskNotice"

/* How often the volume is looked at, in seconds. */
#define PERIOD 10

enum level { ROOM, LOW, FULL, LEVELS };

/* A level begins where the free bytes are at most `bytes` and at most one part
 * in `parts` of the volume. LOW's are those of GNOME's settings daemon. */
static const struct {
    uint64_t bytes, parts;
} bounds[LEVELS] = {
    [LOW] = {UINT64_C(1) << 30, 20},
    [FULL] = {UINT64_C(64) << 20, 320},
};

/* The words of each level's notice. A body takes the free bytes, the volume's
 * directory and its size, in this order. */
struct words {
    const char *language;
    const char *title[LEVELS], *body[LEVELS];
};

static const struct words languages[] = {
    {"en",
     {[LOW] = "The disk is almost full", [FULL] = "The disk is full"},
     {[LOW] = "%1$s of %3$s are left on %2$s. Soon programs will not be able to save files. "
              "Delete files that you do not need, and empty the trash.",
      [FULL] = "%1$s of %3$s are left on %2$s. Programs may fail to save files. "
               "Delete files that you do not need, and empty the trash."}},
    {"ru",
     {[LOW] = "На диске мало места", [FULL] = "На диске нет места"},
     {[LOW] = "На %2$s осталось %1$s из %3$s. Скоро программы не смогут сохранять файлы. "
              "Удалите ненужные файлы и очистите корзину.",
      [FULL] = "На %2$s осталось %1$s из %3$s. Программы могут не сохранить файлы. "
               "Удалите ненужные файлы и очистите корзину."}},
    {"ky",
     {[LOW] = "Дискте орун аз калды", [FULL] = "Дискте орун калган жок"},
     {[LOW] = "%2$s ичинде %3$s ичинен %1$s калды. Жакында программалар файлдарды сактай "
              "албай калат. Керексиз файлдарды өчүрүп, себетти тазалаңыз.",
      [FULL] = "%2$s ичинде %3$s ичинен %1$s калды. Программалар файлдарды сактай албай "
               "калышы мүмкүн. Керексиз файлдарды өчүрүп, себетти тазалаңыз."}},
};

struct watch {
    const char *dir;
    GDBusConnection *bus;
    const struct words *words;
    GMainLoop *loop;
    enum level told; /* the level of the last notice */
    guint32 notice;  /* its number at the notification service, or 0 */
};

/**
 * Give the level of a volume of `size` bytes with `room` bytes free, with each
 * bound taken `ease` times.
 */
static enum level level_of(uint64_t room, uint64_t size, uint64_t ease)
{
    enum level level = FULL;

    while (level != ROOM &&
           (room > bounds[level].bytes * ease || room > size / bounds[level].parts * ease))
        level--;
    return level;
}

/** Return the words of the session's first language that has them. */
static const struct words *choose_words(void)
{
    const char *const *name;
    gsize i;

    for (name = g_get_language_names(); *name != NULL; name++)
        for (i = 0; i < G_N_ELEMENTS(languages); i++)
            if (strncmp(*name, languages[i].language, 2) == 0)
                return &languages[i];
    return &languages[0];
}

/**
 * Call `method` of the notification service with `arguments`.
 * @return its answer, which the caller releases, or NULL.
 */
static GVariant *call(struct watch *w, const char *method, GVariant *arguments)
{
    GError *error = NULL;
    GVariant *answer = g_dbus_connection_call_sync(
        w->bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications", method, arguments, NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL,
        &error);

    if (answer == NULL) {
        fprintf(stderr, "rach2-disk-notice: %s: %s\n", method, error->message);
        g_error_free(error);
    }
    return answer;
}

/**
 * Show the notice of `level` in place of the one before it. It is a critical
 * one, which stays until the user closes it.
 * @return whether the service took it.
 */
static gboolean show(struct watch *w, enum level level, uint64_t room, uint64_t size)
{
    char *left = g_format_size(room), *all = g_format_size(size);
    char *text = g_strdup_printf(w->words->body[level], left, w->dir, all);
    char *body = g_markup_escape_text(text, -1);
    GVariantBuilder hints;
    GVariant *answer;

    g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&hints, "{sv}", "urgency", g_variant_new_byte(2));
    g_variant_builder_add(&hints, "{sv}", "category", g_variant_new_string("device"));
    answer = call(w, "Notify",
                  g_variant_new("(susssasa{sv}i)", "rach2-disk-notice", w->notice, "drive-harddisk",
                                w->words->title[level], body, NULL, &hints, -1));
    if (answer != NULL) {
        g_variant_get(answer, "(u)", &w->notice);
        g_variant_unref(answer);
        printf("rach2-disk-notice: %s: %" PRIu64 " of %" PRIu64 " bytes left\n", w->dir, room,
               size);
        fflush(stdout);
    }
    g_free(body);
    g_free(text);
    g_free(all);
    g_free(left);
    return answer != NULL;
}

/** Take the last notice from the screen, if there is one. */
static void take_back(struct watch *w)
{
    GVariant *answer;

    if (w->notice == 0)
        return;
    answer = call(w, "CloseNotification", g_variant_new("(u)", w->notice));
    if (answer != NULL)
        g_variant_unref(answer);
    w->notice = 0;
}

/**
 * Look at the volume, and show the notice of a level it has reached. A level is
 * over, and its notice taken back, once twice its bound is free, so that a
 * program that writes and removes files at the bound brings one notice.
 */
static gboolean look(gpointer data)
{
    struct watch *w = data;
    struct statvfs st;
    uint64_t room, size;
    enum level level;

    if (statvfs(w->dir, &st) != 0)
        return G_SOURCE_CONTINUE;
    room = (uint64_t)st.f_bavail * st.f_frsize;
    size = (uint64_t)st.f_blocks * st.f_frsize;
    level = level_of(room, size, 1);
    if (level > w->told) {
        if (show(w, level, room, size))
            w->told = level;
        return G_SOURCE_CONTINUE;
    }
    level = level_of(room, size, 2);
    if (level < w->told) {
        w->told = level;
        take_back(w);
    }
    return G_SOURCE_CONTINUE;
}

/** Say whether the kernel's command line has `word`. */
static gboolean boot_line_has(const char *word)
{
    char *line = NULL, **words;
    gboolean has;

    if (!g_file_get_contents("/proc/cmdline", &line, NULL, NULL))
        return FALSE;
    words = g_strsplit_set(line, " \n", -1);
    has = g_strv_contains((const char *const *)words, word);
    g_strfreev(words);
    g_free(line);
    return has;
}

/** Another watch took the name on the session's bus: that one goes on. */
static void name_lost(GDBusConnection *bus, const char *name, gpointer data)
{
    (void)bus;
    (void)name;
    g_main_loop_quit(((struct watch *)data)->loop);
}

int main(int argc, char **argv)
{
    struct watch w = {.dir = argc > 1 ? argv[1] : "/data"};
    GError *error = NULL;
    struct statvfs st;

    setlocale(LC_ALL, "");
    if (argc > 2) {
        fprintf(stderr, "usage: rach2-disk-notice [DIRECTORY]\n");
        return 2;
    }
    if (argc == 1 && boot_line_has("rach2.slot=trialroot")) {
        printf("rach2-disk-notice: a trial of a system shows no notice\n");
        return 0;
    }
    if (statvfs(w.dir, &st) != 0) {
        perror("rach2-disk-notice: statvfs");
        return 1;
    }
    w.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (w.bus == NULL) {
        fprintf(stderr, "rach2-disk-notice: %s\n", error->message);
        g_error_free(error);
        return 1;
    }
    w.words = choose_words();
    w.loop = g_main_loop_new(NULL, FALSE);
    g_bus_own_name_on_connection(
        w.bus, BUS_NAME, G_BUS_NAME_OWNER_FLAGS_ALLOW_REPLACEMENT | G_BUS_NAME_OWNER_FLAGS_REPLACE,
        NULL, name_lost, &w, NULL);
    g_timeout_add_seconds(PERIOD, look, &w);
    g_main_loop_run(w.loop);
    take_back(&w);
    return 0;
}
