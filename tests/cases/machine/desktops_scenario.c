/*
 * desktops_scenario.c: the scenarios of tests/cases/machine.desktops.json, a
 * session of each desktop of vendor/gnu/desktops, the switch between them
 * and their inventory, each case a boot of its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "netcase.h"

/* The guest paths of the probe and its work directory. */
#define WORK  "/tmp/desktops"
#define PROBE WORK "/desktops.py"

/* The colour the probe's client fills the screen with, as the screen dump
 * gives it, and the share of the screen's samples that must show it. */
static const unsigned char colour[3] = {0x1f, 0xa3, 0x5c};
#define COLOUR_PERCENT 99

/* The least share of the screen's pixels, in percent, that differ from the
 * settled screen once the menu has opened. Whisker's menu changes 22% of the
 * 1280x800 screen and fuzzel's 12%; Xfce's panel and dock drawn late, with
 * the desktop's icons moved below the panel, changed 5.4%, and a clock
 * changes less than 1%. */
#define MENU_PERCENT 8

/* The least part of the screen's width, as a divisor, that one colour fills
 * through the middle of the first row for Xfce's panel and of the last row
 * for its dock: 760 and 304 of the 1280 pixels, where a row of the wallpaper,
 * a painting, has 6 alike at most. */
#define BAR_PART 8

/* The area below Xfce's panel that holds the desktop's first icon, the
 * folder Home: the columns left of a tenth of the width, and the rows from a
 * 25th to a quarter of the height. The icon's blue gives it 1101 pixels or
 * more with more blue than red, and the wallpaper, a painting in reds and
 * yellows, gives it none. */
#define ICON_COLUMNS 10
#define ICON_TOP     25
#define ICON_BOTTOM  4
#define ICON_PIXELS  500

/* The word the console's shell receives from the keyboard after the
 * session's end, which etude-guest logs as a line that is no frame. */
static const char *const console_keys[] = {"k", "b", "d", "b", "a", "c", "k"};
#define CONSOLE_WORD "kbdback"

/* What the switch case types in Xfce's terminal, and the kiosk's case in
 * its help's terminal, the way out the help names. */
static const char switch_line[] = "desktopctl switch sway >/tmp/sw.out";
static const char leave_line[] = "desktopctl switch xfce >/tmp/sw.out";

/* The colour of the title line of the kiosk's help, weston-terminal's blue,
 * as the screen dump gives it, and the least number of its pixels that show
 * the line. No text of the console's matches, since the console's blue is
 * the VGA's 0000aa; the line, of the terminal's 14-pixel font across a
 * screen 1280 pixels wide, has some 18000. */
static const unsigned char help_blue[3] = {0x00, 0x00, 0xa8};
#define HELP_BLUE_PIXELS 4000

/* A desktop the cases know: its menu key, as QMP's qcodes pressed
 * together, whether its portal must offer ScreenCast, whether it shows a
 * help when no program is set for it, and whether it is Xfce's, with a panel
 * along the top edge, a dock at the bottom one and icons. A desktop with a
 * menu has a backdrop. A desktop of no entry, such as a scratch directory
 * given a line in the manifest, is checked as the kiosk is but for the help:
 * no menu and no ScreenCast. */
struct desktop {
    const char *name;
    const char *const *menu; /* NULL: the desktop offers no menu */
    int screencast;
    int help;
    int panel;
};

static const char *const super[] = {"meta_l", NULL};
static const char *const super_d[] = {"meta_l", "d", NULL};
static const struct desktop desktops[] = {
    {"xfce", super, 1, 0, 1},
    {"sway", super_d, 1, 0, 0},
    {"kiosk", NULL, 0, 1, 0},
};

/** Boot machine `desktops` as boot `n` into `b`, log in as root, open the
 * guest command channel, and give the guest the probe and the ScreenCast
 * sources. */
static void booted(struct net_case *u, struct net_boot *b, unsigned n)
{
    const char *const unpack[] = {"/bin/sh", "-c",
                                  "set -e; mkdir -p " WORK "/screencast; tar -C " WORK
                                  "/screencast -xf " WORK "/screencast.tar",
                                  NULL};
    const char *const mkdir[] = {"/bin/mkdir", "-p", WORK, NULL};
    char password[128];
    struct net_run r;

    net_secret(u, "demo-password", password, sizeof(password));
    if (net_ok(u))
        net_boot(b, u, "desktops", n, NULL);
    net_seen(b, "ext2: root: /dev/disk0p1");
    if (net_login(b, "root", password, "# ") == ETUDE_OK && etude_guest_open(b->m) != ETUDE_OK)
        net_fail(u, "the desktops guest command channel did not open");
    net_guest(u, b->m, mkdir, NULL, NULL, "mkdir", &r);
    net_run_free(&r);
    if (net_ok(u) &&
        etude_guest_put(b->m, etude_artifact(u->c, "desktops-probe"), PROBE, "0755") != ETUDE_OK)
        net_fail(u, "the probe did not reach the guest");
    if (net_ok(u) && etude_guest_put(b->m, etude_artifact(u->c, "screencast-sources"),
                                     WORK "/screencast.tar", "0644") != ETUDE_OK)
        net_fail(u, "the ScreenCast sources did not reach the guest");
    net_guest(u, b->m, unpack, NULL, NULL, "unpack", &r);
    if (net_ok(u) && !net_exited0(&r))
        net_fail(u, "the ScreenCast sources did not unpack; see unpack.err");
    net_run_free(&r);
}

/** Run the probe's subcommand `command` with `arg`, or none when it is
 * NULL, as evidence `id`. Give the output, which the caller frees, when it
 * exited 0 with `token` in it, or NULL. */
static char *probe_run(struct net_case *u, struct net_boot *b, const char *id, const char *command,
                       const char *arg, const char *token)
{
    const char *argv[] = {"/usr/bin/python3", "-I", PROBE, command, arg, NULL};
    struct net_run r;
    char *out = NULL;

    net_guest(u, b->m, argv, NULL, NULL, id, &r);
    if (net_ok(u) && net_exited0(&r) && r.out != NULL && strstr(r.out, token) != NULL) {
        out = r.out;
        r.out = NULL;
    }
    net_run_free(&r);
    return out;
}

/** Run the probe's subcommand as probe_run does, and report assertion `id`
 * by its output. Give the output, which the caller frees, or NULL when the
 * assertion failed. */
static char *probe(struct net_case *u, struct net_boot *b, const char *id, const char *command,
                   const char *arg, const char *token)
{
    char *out = probe_run(u, b, id, command, arg, token);

    net_assert(u, id, out != NULL, "%s %s gave no \"%s\"; see %s and %s.err", PROBE, command, token,
               id, id);
    return out;
}

/** Send QMP's `execute` with `arguments`, failing the case on an error. */
static void qmp(struct net_case *u, struct net_boot *b, const char *execute, const char *arguments)
{
    char *reply = NULL;

    if (net_ok(u) && etude_qmp(b->m, execute, arguments, &reply) != ETUDE_OK)
        net_fail(u, "QMP %s %s: %s", execute, arguments, reply != NULL ? reply : "no reply");
    free(reply);
}

/** Press the keys of `keys`, QMP's qcodes ended by NULL, together, and
 * release them. */
static void chord(struct net_case *u, struct net_boot *b, const char *const keys[])
{
    char arguments[256];
    size_t n;
    unsigned i;

    n = (size_t)snprintf(arguments, sizeof(arguments), "{\"keys\": [");
    for (i = 0; keys[i] != NULL && n < sizeof(arguments); i++)
        n += (size_t)snprintf(arguments + n, sizeof(arguments) - n,
                              "%s{\"type\": \"qcode\", \"data\": \"%s\"}", i ? ", " : "", keys[i]);
    if (n < sizeof(arguments))
        snprintf(arguments + n, sizeof(arguments) - n, "]}");
    qmp(u, b, "send-key", arguments);
}

/** Press and release one key, qcode `key`, with Shift when `shift` is set. */
static void key(struct net_case *u, struct net_boot *b, const char *key, int shift)
{
    const char *keys[3];

    keys[0] = shift ? "shift" : key;
    keys[1] = shift ? key : NULL;
    keys[2] = NULL;
    chord(u, b, keys);
}

/** Type `text`, of lowercase and uppercase letters, digits, spaces and
 * the characters " >/.-_", on a US keyboard, and press Return after it. */
static void type(struct net_case *u, struct net_boot *b, const char *text)
{
    static const struct {
        char c;
        const char *qcode;
        int shift;
    } marks[] = {{' ', "spc", 0}, {'>', "dot", 1},   {'/', "slash", 0},
                 {'.', "dot", 0}, {'-', "minus", 0}, {'_', "minus", 1}};
    char letter[2];
    unsigned i;

    for (; *text != '\0' && net_ok(u); text++) {
        letter[1] = '\0';
        if (*text >= 'a' && *text <= 'z') {
            letter[0] = *text;
            key(u, b, letter, 0);
        } else if (*text >= 'A' && *text <= 'Z') {
            letter[0] = (char)(*text - 'A' + 'a');
            key(u, b, letter, 1);
        } else if (*text >= '0' && *text <= '9') {
            letter[0] = *text;
            key(u, b, letter, 0);
        } else {
            for (i = 0; i < sizeof(marks) / sizeof(marks[0]) && marks[i].c != *text; i++)
                ;
            if (i == sizeof(marks) / sizeof(marks[0]))
                net_fail(u, "the scenario cannot type '%c'", *text);
            else
                key(u, b, marks[i].qcode, marks[i].shift);
        }
    }
    key(u, b, "ret", 0);
}

/** Dump the screen into evidence `name` and give its path, or NULL after
 * failing the case. */
static const char *screen(struct net_case *u, struct net_boot *b, const char *name)
{
    char args[4400], text[4200];
    const char *path;

    if (!net_ok(u))
        return NULL;
    path = etude_evidence(u->c, name);
    if (path == NULL || net_json_text(u, path, text, sizeof(text)) == NULL)
        return NULL;
    snprintf(args, sizeof(args), "{\"filename\": \"%s\"}", text);
    qmp(u, b, "screendump", args);
    return net_ok(u) ? path : NULL;
}

/** Read the P6 picture of 8-bit samples at `path`: give its pixels, from
 * malloc, and its size in `*w` and `*h`, or NULL when it is none. */
static unsigned char *picture(const char *path, unsigned *w, unsigned *h)
{
    FILE *f = fopen(path, "rb");
    unsigned max = 0;
    unsigned char *px = NULL;
    size_t n;

    if (f == NULL)
        return NULL;
    if (fscanf(f, "P6 %u %u %u", w, h, &max) == 3 && max == 255 && fgetc(f) != EOF && *w > 0 &&
        *h > 0 && *w <= 16384 && *h <= 16384) {
        n = (size_t)*w * *h * 3;
        px = malloc(n);
        if (px != NULL && fread(px, 1, n, f) != n) {
            free(px);
            px = NULL;
        }
    }
    fclose(f);
    return px;
}

/** Report assertion `draw`: the screen dump `path` is `width` by `height`,
 * the size the probe's client was drawn at, and at least COLOUR_PERCENT of
 * its samples, one pixel in 16 each way, show the client's colour. */
static void judge_colour(struct net_case *u, const char *path, unsigned width, unsigned height)
{
    unsigned w = 0, h = 0, x, y;
    unsigned long seen = 0, same = 0;
    unsigned char *px = path != NULL ? picture(path, &w, &h) : NULL;
    const unsigned char *p;

    if (px != NULL)
        for (y = 8; y < h; y += 16)
            for (x = 8; x < w; x += 16) {
                p = px + ((size_t)y * w + x) * 3;
                seen++;
                same += memcmp(p, colour, 3) == 0;
            }
    net_assert(u, "draw",
               px != NULL && w == width && h == height && seen > 0 &&
                   same * 100 >= seen * COLOUR_PERCENT,
               "the screen dump is %ux%u with %lu of %lu samples of the colour %02x%02x%02x; the "
               "client drew %ux%u; see draw.ppm",
               w, h, same, seen, colour[0], colour[1], colour[2], width, height);
    free(px);
}

/** Give how many pixels of the P6 picture at `path` show the colour `rgb`,
 * and in `*total`, unless it is NULL, how many it has; 0 for both when it
 * is none. */
static unsigned long pixels_of(const char *path, const unsigned char rgb[3], unsigned long *total)
{
    unsigned w = 0, h = 0;
    unsigned long n = 0;
    unsigned char *px = picture(path, &w, &h);
    size_t i;

    if (px != NULL)
        for (i = 0; i < (size_t)w * h; i++)
            n += memcmp(px + i * 3, rgb, 3) == 0;
    if (total != NULL)
        *total = px != NULL ? (unsigned long)w * h : 0;
    free(px);
    return n;
}

/** Give how many pixels differ between the P6 pictures at `a` and `b`, and
 * in `*total` how many each has; 0 for both when either is none or their
 * sizes differ. */
static unsigned long pixels_changed(const char *a, const char *b, unsigned long *total)
{
    unsigned wa = 0, ha = 0, wb = 0, hb = 0;
    unsigned char *pa = picture(a, &wa, &ha), *pb = picture(b, &wb, &hb);
    unsigned long n = 0;
    size_t i;

    *total = 0;
    if (pa != NULL && pb != NULL && wa == wb && ha == hb) {
        *total = (unsigned long)wa * ha;
        for (i = 0; i < (size_t)wa * ha; i++)
            n += memcmp(pa + i * 3, pb + i * 3, 3) != 0;
    }
    free(pa);
    free(pb);
    return n;
}

/** Give how many pixels in a row through the middle of row `y` of `px`, `w`
 * wide, have the middle one's colour. */
static unsigned run_of(const unsigned char *px, unsigned w, unsigned y)
{
    const unsigned char *row = px + (size_t)y * w * 3, *middle = row + (size_t)(w / 2) * 3;
    unsigned left = w / 2, right = w / 2 + 1;

    while (left > 0 && memcmp(row + (size_t)(left - 1) * 3, middle, 3) == 0)
        left--;
    while (right < w && memcmp(row + (size_t)right * 3, middle, 3) == 0)
        right++;
    return right - left;
}

/** Give whether `px`, `w` by `h`, shows Xfce's panel along its top edge, its
 * dock in the middle of the bottom one, each a bar of one colour, and the
 * first icon. A last row of one colour from end to end is no dock. */
static int panel_shown(const unsigned char *px, unsigned w, unsigned h)
{
    unsigned dock = run_of(px, w, h - 1), x, y;
    unsigned long blue = 0;
    const unsigned char *p;

    for (y = h / ICON_TOP; y < h / ICON_BOTTOM; y++)
        for (x = 0; x < w / ICON_COLUMNS; x++) {
            p = px + ((size_t)y * w + x) * 3;
            blue += p[2] > p[0];
        }
    return run_of(px, w, 0) >= w / BAR_PART && dock >= w / BAR_PART && dock < w &&
           blue >= ICON_PIXELS;
}

/** Give whether the P6 picture at `path` shows the desktop drawn: its
 * backdrop in the bottom-right corner, which nothing else covers and which
 * is black until the backdrop comes, and, when `panel` is set, Xfce's panel,
 * dock and icons. */
static int desktop_shown(const char *path, int panel)
{
    static const unsigned char black[3] = {0, 0, 0};
    unsigned w = 0, h = 0;
    unsigned char *px = picture(path, &w, &h);
    int shown;

    shown = px != NULL && memcmp(px + ((size_t)w * h - 1) * 3, black, 3) != 0 &&
            (!panel || panel_shown(px, w, h));
    free(px);
    return shown;
}

/** Give whether the files at `a` and `b` hold the same bytes. */
static int same_file(const char *a, const char *b)
{
    FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
    int c, d, same = f != NULL && g != NULL;

    while (same) {
        c = fgetc(f);
        d = fgetc(g);
        same = c == d;
        if (c == EOF)
            break;
    }
    if (f != NULL)
        fclose(f);
    if (g != NULL)
        fclose(g);
    return same;
}

/** Wait half a second between two screen dumps, which only spaces QMP's
 * requests: what follows waits for what the dumps show. */
static void pause_half(void)
{
    const struct timespec half = {0, 500000000L};

    nanosleep(&half, NULL);
}

/** Dump the screen every half second, into the evidence `NAME-a.ppm` and
 * `NAME-b.ppm` in turn, until two dumps in a row are the same, fewer than
 * half of their pixels show the colour client's colour, which the compositor
 * removes from the screen only after the draw step has ended the client, and
 * they show the desktop drawn, with what `panel` adds, and give the last
 * one's path in `settled`, of `size` bytes; the step's bound ends a wait for
 * a screen that never settles.
 *
 * A window or a menu opened earlier can lose the keyboard. labwc 0.8.3 gives
 * it to each surface that asks for it on demand as that surface is mapped,
 * and Xfce's panel, its dock and the window of its icons all ask. A window
 * that loses it so still reads active to every other client, so only the
 * screen tells when the last of them has come. */
static void settle(struct net_case *u, struct net_boot *b, const char *name, int panel,
                   char *settled, size_t size)
{
    const char *path;
    char last[4096] = "", file[64];
    unsigned long total;
    unsigned n;

    for (n = 0; net_ok(u); n++) {
        if (n > 0)
            pause_half();
        snprintf(file, sizeof(file), "%s-%c.ppm", name, n % 2 ? 'b' : 'a');
        path = screen(u, b, file);
        if (path == NULL || strlen(path) >= sizeof(last) || strlen(path) >= size)
            return;
        if (n > 0 && same_file(last, path) && pixels_of(path, colour, &total) * 2 < total &&
            desktop_shown(path, panel)) {
            strcpy(settled, path);
            return;
        }
        strcpy(last, path);
    }
}

/** Dump the screen every half second, into the evidence `menu-open-a.ppm`
 * and `menu-open-b.ppm` in turn, until two dumps in a row are the same and
 * differ from the settled screen `before` in at least MENU_PERCENT of their
 * pixels: the menu drawn whole, its surface given the keyboard when it was
 * mapped. A lesser change, such as the panel's clock, is not taken for the
 * menu, which a loaded guest may not have mapped yet; the step's bound ends
 * a wait for a menu that never opens. */
static void opened(struct net_case *u, struct net_boot *b, const char *before)
{
    const char *path;
    char last[4096] = "";
    unsigned long changed, total;
    unsigned n;

    for (n = 0; net_ok(u); n++) {
        pause_half();
        path = screen(u, b, n % 2 ? "menu-open-b.ppm" : "menu-open-a.ppm");
        if (path == NULL || strlen(path) >= sizeof(last))
            return;
        if (n > 0 && same_file(last, path)) {
            changed = pixels_changed(before, path, &total);
            if (total > 0 && changed * 100 >= total * MENU_PERCENT) {
                printf("desktops: menu: opened: %lu of %lu pixels changed\n", changed, total);
                fflush(stdout);
                return;
            }
        }
        strcpy(last, path);
    }
}

/* A guest command that waits for input from the machine. */
struct driven {
    const char *id;          /* its evidence */
    const char *const *argv; /* the command */
    const char *before;      /* the text it prints when it waits for first(), or NULL */
    void (*first)(struct net_case *u, struct net_boot *b); /* the input before ready */
    const char *ready; /* the text it prints when it waits for input */
    void (*input)(struct net_case *u, struct net_boot *b); /* the input */
    const char *token;                                     /* the text of its success */
};

/** Start the command of `d`, wait for its texts and give the machine their
 * inputs, collect the command, and give whether it exited 0 with its
 * token. */
static int driven(struct net_case *u, struct net_boot *b, const struct driven *d)
{
    struct etude_guest_result result;
    struct net_run r;
    const char *path;
    int started = 0, held;

    memset(&r, 0, sizeof(r));
    if (net_ok(u)) {
        started = etude_guest_start(b->m, d->argv, NULL, NULL) == ETUDE_OK;
        if (!started)
            net_fail(u, "%s did not start", d->argv[1]);
    }
    if (net_ok(u) && d->before != NULL) {
        if (etude_guest_output_wait(b->m, d->before) != ETUDE_OK)
            net_fail(u, "%s never printed \"%s\"", d->id, d->before);
        else
            d->first(u, b);
    }
    if (net_ok(u) && etude_guest_output_wait(b->m, d->ready) != ETUDE_OK)
        net_fail(u, "%s never printed \"%s\"", d->id, d->ready);
    if (net_ok(u))
        d->input(u, b);
    if (started && etude_guest_finish(b->m, !net_ok(u), d->id, &result) == ETUDE_OK) {
        path = etude_evidence(u->c, d->id);
        r.end = result.termination;
        r.out = net_file(path != NULL ? path : "");
    }
    held = net_ok(u) && r.out != NULL && net_exited0(&r) && strstr(r.out, d->token) != NULL;
    net_run_free(&r);
    return held;
}

/** Press Ctrl+J, which ends any partial line, then the word and Ctrl+J
 * again, so that the console's reader reads the word as a line of its
 * own. */
static void console_input(struct net_case *u, struct net_boot *b)
{
    static const char *const newline[] = {"ctrl", "j", NULL};
    unsigned i;

    chord(u, b, newline);
    for (i = 0; i < sizeof(console_keys) / sizeof(console_keys[0]); i++)
        key(u, b, console_keys[i], 0);
    chord(u, b, newline);
}

/** Type a word on the machine's keyboard and give whether the console's
 * reader, etude-guest, received it, as evidence `keyboard`. The word is
 * typed while a guest command waits for it in etude-guest's log, a command
 * that says nothing until then, so that no frame of the channel crosses
 * the console while the keys come. */
static int keyboard(struct net_case *u, struct net_boot *b)
{
    static const char *const seen[] = {"/bin/sh", "-c",
                                       "w='not a frame: " CONSOLE_WORD
                                       "'; l=/tmp/etude-guest/guest.log; "
                                       "echo 'desktops: console: waiting for the word'; "
                                       "until grep -q \"$w\" $l; do sleep 0.1; done; "
                                       "echo \"desktops: result: keyboard: $(grep -c \"$w\" $l)\"",
                                       NULL};
    static const struct driven word = {"keyboard",
                                       seen,
                                       NULL,
                                       NULL,
                                       "desktops: console: waiting for the word",
                                       console_input,
                                       "desktops: result: keyboard: 1"};

    return driven(u, b, &word);
}

/** Dump the screen every half second, into the evidence `NAME-a.ppm` and
 * `NAME-b.ppm` in turn, until two dumps in a row are the same and show the
 * title line of the kiosk's help, at least HELP_BLUE_PIXELS of help_blue,
 * and give whether they did. The console's text before the kiosk's first
 * frame and the kiosk's black before the terminal's show none of it; the
 * step's bound ends a wait for a help that never shows. */
static int help_shown(struct net_case *u, struct net_boot *b, const char *name)
{
    const char *path;
    char last[4096] = "", file[64];
    unsigned n;

    for (n = 0; net_ok(u); n++) {
        if (n > 0)
            pause_half();
        snprintf(file, sizeof(file), "%s-%c.ppm", name, n % 2 ? 'b' : 'a');
        path = screen(u, b, file);
        if (path == NULL || strlen(path) >= sizeof(last))
            return 0;
        if (n > 0 && same_file(last, path) && pixels_of(path, help_blue, NULL) >= HELP_BLUE_PIXELS)
            return 1;
        strcpy(last, path);
    }
    return 0;
}

/** The help the kiosk shows when switched to with no program set, as
 * assertion `help`: the probe finds weston-terminal running the user's
 * shell after the help's text, and the screen shows the text. */
static void help(struct net_case *u, struct net_boot *b)
{
    char *out = probe_run(u, b, "help", "help", NULL, "desktops: result: help: ");
    int shown = out != NULL && help_shown(u, b, "help");

    net_assert(u, "help", shown,
               "the kiosk showed no help; see help, help.err, help-a.ppm and help-b.ppm");
    free(out);
}

/** Wait for the kiosk's help to show again, as the way out's first input. */
static void help_again(struct net_case *u, struct net_boot *b)
{
    if (!help_shown(u, b, "leave") && net_ok(u))
        net_fail(u, "the kiosk's help did not show again; see leave-a.ppm and leave-b.ppm");
}

/** Type the way out in the help's terminal and dump the screen into the
 * evidence `leave-typed.ppm`. */
static void type_leave(struct net_case *u, struct net_boot *b)
{
    type(u, b, leave_line);
    (void)screen(u, b, "leave-typed.ppm");
}

/** Start the kiosk again, wait for its help on the screen and type there
 * the way out the help names, as assertion `leave`: the image's default
 * desktop serves and the kiosk's generation has ended. */
static void leave(struct net_case *u, struct net_boot *b)
{
    static const char *const argv[] = {"/usr/bin/python3", "-I", PROBE, "leave", NULL};
    static const struct driven from_help = {"leave",
                                            argv,
                                            "desktops: ready: help",
                                            help_again,
                                            "desktops: ready: type",
                                            type_leave,
                                            "desktops: result: leave: accepted "};

    net_assert(u, "leave", driven(u, b, &from_help),
               "desktopctl switch xfce from the kiosk's help did not reach Xfce; see leave");
}

/** Start the session again and end it by its own logout, or by its
 * compositor's TERM in a desktop that has none, as assertion `logout`. */
static void logout(struct net_case *u, struct net_boot *b)
{
    free(probe(u, b, "logout", "logout", NULL, "desktops: result: logout: "));
}

/** Once the session's menu can take its key and the screen has settled,
 * open the menu of `d` by its key, once the screen shows it drawn whole
 * type Foot and Return, and report assertion `menu` by foot's toplevel; in
 * a desktop of no menu, press Super, type the same, and report that no foot
 * runs. Xfce's panel shows the menu for the key only once it has loaded
 * all its plugins, which can be after the draw step, and keys typed before
 * the menu is mapped reach no surface. A menu that opens with the panel's
 * first frame closes again when the dock is drawn, half a second later, so
 * the key waits for the whole desktop on the screen. The probe's wait for
 * the panel is copied to the output for the record. In the kiosk the keys
 * wait for its help to show again after the draw step's client, and the name
 * reaches the shell of the help, which finds no such command. */
static void menu(struct net_case *u, struct net_boot *b, const struct desktop *d)
{
    char saved[4096], *out;

    if (d->menu == NULL) {
        if (d->help && !help_shown(u, b, "menu") && net_ok(u))
            net_fail(u, "the kiosk's help did not show again; see menu-a.ppm and menu-b.ppm");
        key(u, b, "meta_l", 0);
        type(u, b, "Foot");
        free(probe(u, b, "menu", "nomenu", NULL, "desktops: result: menu: none"));
        return;
    }
    out = probe_run(u, b, "menukey", "menukey", NULL, "desktops: result: menukey: ");
    if (out == NULL) {
        net_assert(u, "menu", 0,
                   "the menu of %s never became ready for its key; see menukey and "
                   "menukey.err",
                   d->name);
        return;
    }
    fputs(out, stdout);
    fflush(stdout);
    free(out);
    saved[0] = '\0';
    settle(u, b, "menu", d->panel, saved, sizeof(saved));
    if (!net_ok(u) || saved[0] == '\0')
        return;
    chord(u, b, d->menu);
    opened(u, b, saved);
    type(u, b, "Foot");
    free(probe(u, b, "menu", "menu", "foot", "desktops: result: menu: foot toplevel"));
}

/** Draw the client's colour full screen and judge the screen dump, as
 * assertion `draw`. The probe's command keeps the client until the dump is
 * taken and is then cancelled, since etude-guest ends whatever a command
 * leaves when the command ends. */
static void draw(struct net_case *u, struct net_boot *b)
{
    static const char *const argv[] = {"/usr/bin/python3", "-I", PROBE, "draw", NULL};
    struct etude_guest_result result;
    const char *found = NULL, *path;
    char dump[4096] = "", *out = NULL;
    unsigned w = 0, h = 0;
    int started = 0;

    if (net_ok(u)) {
        started = etude_guest_start(b->m, argv, NULL, NULL) == ETUDE_OK;
        if (!started)
            net_fail(u, "the colour client did not start");
    }
    if (net_ok(u) && etude_guest_output_wait(b->m, "desktops: ready: draw") != ETUDE_OK)
        net_fail(u, "the colour client never drew; see colour and colour.err");
    path = net_ok(u) ? screen(u, b, "draw.ppm") : NULL;
    if (path != NULL && strlen(path) < sizeof(dump))
        strcpy(dump, path);
    if (started && etude_guest_finish(b->m, 1, "colour", &result) == ETUDE_OK) {
        path = etude_evidence(u->c, "colour");
        out = net_file(path != NULL ? path : "");
    }
    if (out != NULL)
        found = net_find(out, "desktops: result: draw: ");
    if (dump[0] == '\0' || found == NULL ||
        sscanf(found, "desktops: result: draw: %ux%u", &w, &h) != 2)
        net_assert(u, "draw", 0, "the client drew nothing; see colour and colour.err");
    else
        judge_colour(u, dump, w, h);
    free(out);
}

/** The session of desktop `d`: its start, its help where it has one, a
 * window's colour on the screen, its menu, ScreenCast, one session bus, its
 * ends, and the way out its help names. */
static int session(struct net_case *u, const struct desktop *d)
{
    struct net_boot b;
    char token[96];
    char *out;
    int ended;

    if (net_step(u, "boot") == ETUDE_OK)
        booted(u, &b, 1);
    snprintf(token, sizeof(token), "desktops: result: session: %s generation ", d->name);
    if (net_step(u, "session") == ETUDE_OK)
        free(probe(u, &b, "session", "session", d->name, token));
    if (d->help && net_step(u, "help") == ETUDE_OK)
        help(u, &b);
    if (net_step(u, "draw") == ETUDE_OK)
        draw(u, &b);
    if (net_step(u, "menu") == ETUDE_OK)
        menu(u, &b, d);
    if (net_step(u, "screencast") == ETUDE_OK)
        free(d->screencast ? probe(u, &b, "screencast", "screencast", NULL,
                                   "desktops: result: screencast: frames 60, advancing 60")
                           : probe(u, &b, "screencast", "noscreencast", NULL,
                                   "desktops: result: screencast: none offered"));
    if (net_step(u, "bus") == ETUDE_OK)
        free(probe(u, &b, "bus", "bus", NULL, "desktops: result: bus: "));
    if (net_step(u, "end") == ETUDE_OK) {
        out = probe_run(u, &b, "end", "end", NULL, "desktops: result: end: ");
        ended = out != NULL;
        free(out);
        net_assert(u, "sigusr2", ended && keyboard(u, &b),
                   "SIGUSR2 left a process of uid 1001 or the console without its card or "
                   "keyboard; see end, end.err and keyboard");
        logout(u, &b);
    }
    if (d->help && net_step(u, "leave") == ETUDE_OK)
        leave(u, &b);
    return net_end(u);
}

/** The inventory: the source's desktop directories, the installed ones,
 * desktopctl list and the family's cases. */
static int inventory(struct net_case *u)
{
    const char *argv[] = {"/usr/bin/python3", "-I", PROBE, "inventory", WORK "/inventory", NULL};
    struct net_boot b;
    struct net_run r;
    int ran;

    if (net_step(u, "boot") == ETUDE_OK)
        booted(u, &b, 1);
    if (net_ok(u) && etude_guest_put(b.m, etude_artifact(u->c, "desktops-inventory"),
                                     WORK "/inventory", "0644") != ETUDE_OK)
        net_fail(u, "the inventory did not reach the guest");
    memset(&r, 0, sizeof(r));
    if (net_step(u, "inventory") == ETUDE_OK)
        net_guest(u, b.m, argv, NULL, NULL, "inventory", &r);
    ran = net_ok(u) && net_exited0(&r) && r.out != NULL;
    net_assert(u, "installed", ran && strstr(r.out, "desktops: result: installed: same: ") != NULL,
               "/usr/share/rach2/desktops differs from vendor/gnu/desktops; see inventory");
    net_assert(u, "listed", ran && strstr(r.out, "desktops: result: listed: same: ") != NULL,
               "desktopctl list differs from vendor/gnu/desktops; see inventory");
    net_assert(u, "cases", ran && strstr(r.out, "desktops: result: cases: all: ") != NULL,
               "a desktop of vendor/gnu/desktops has no case; see inventory");
    net_run_free(&r);
    return net_end(u);
}

/** Once the screen shows Xfce drawn whole, so that nothing of the desktop
 * takes the keyboard from the terminal later, open the terminal by
 * Super+Return. */
static void open_terminal(struct net_case *u, struct net_boot *b)
{
    static const char *const keys[] = {"meta_l", "ret", NULL};
    char saved[4096];

    settle(u, b, "desktop", 1, saved, sizeof(saved));
    chord(u, b, keys);
}

/** Type the switch's line in the terminal, which the probe has seen take
 * its shell, and dump the screen into the evidence `switch-typed.ppm`. */
static void type_switch(struct net_case *u, struct net_boot *b)
{
    type(u, b, switch_line);
    (void)screen(u, b, "switch-typed.ppm");
}

/** The switch: from Xfce's terminal to Sway, two requests in quick
 * succession, a client stopped before its `ack`, the start at boot and the
 * return to the default. */
static int switching(struct net_case *u)
{
    static const char *const terminal[] = {"/usr/bin/python3", "-I", PROBE, "terminal", NULL};
    static const struct driven from_terminal = {"switch",
                                                terminal,
                                                "desktops: ready: terminal",
                                                open_terminal,
                                                "desktops: ready: type",
                                                type_switch,
                                                "desktops: result: switch: accepted "};
    const char *const sync[] = {"/bin/sync", NULL};
    struct etude_termination end;
    struct net_boot b;
    struct net_run r;

    if (net_step(u, "boot") == ETUDE_OK)
        booted(u, &b, 1);
    if (net_step(u, "terminal") == ETUDE_OK) {
        free(probe(u, &b, "session", "session", "xfce", "desktops: result: session: xfce "));
        net_assert(u, "switch", driven(u, &b, &from_terminal),
                   "desktopctl switch sway from Xfce's terminal did not reach Sway; see switch");
    }
    if (net_step(u, "requests") == ETUDE_OK)
        free(probe(u, &b, "requests", "requests", NULL, "desktops: result: requests: "));
    if (net_step(u, "stopped") == ETUDE_OK)
        free(probe(u, &b, "stopped", "stopped", NULL, "desktops: result: stopped: "));
    if (net_step(u, "enable") == ETUDE_OK) {
        free(probe(u, &b, "enable", "enable", NULL, "desktops: result: enable: "));
        net_guest(u, b.m, sync, NULL, NULL, "sync", &r);
        net_run_free(&r);
        qmp(u, &b, "quit", NULL);
        if (net_ok(u) && etude_wait_end(b.m, &end) != ETUDE_OK)
            net_fail(u, "the first boot did not end");
    }
    if (net_step(u, "reboot") == ETUDE_OK) {
        booted(u, &b, 2);
        free(probe(u, &b, "booted", "booted", "sway", "desktops: result: booted: sway "));
    }
    if (net_step(u, "default") == ETUDE_OK)
        free(probe(u, &b, "default", "default", NULL, "desktops: result: default: "));
    return net_end(u);
}

/**
 * Run the case of `c` by the part of its name after the last dot: the
 * inventory, the switch, or the session of the desktop of that name.
 */
int etude_scenario(struct etude_case *c)
{
    struct net_case u;
    struct desktop other;
    const char *id = etude_case_id(c), *dot = strrchr(id, '.');
    const char *name = dot != NULL ? dot + 1 : id;
    unsigned i;

    net_case(&u, c);
    if (strcmp(name, "inventory") == 0)
        return inventory(&u);
    if (strcmp(name, "switch") == 0)
        return switching(&u);
    for (i = 0; i < sizeof(desktops) / sizeof(desktops[0]); i++)
        if (strcmp(name, desktops[i].name) == 0)
            return session(&u, &desktops[i]);
    other.name = name;
    other.menu = NULL;
    other.screencast = 0;
    other.help = 0;
    other.panel = 0;
    return session(&u, &other);
}
