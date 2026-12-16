/*
 * memdesk.c: the desktop drawn in memory: a bar with the user's name, a page
 * of text in Unifont, the marks of the pointer's clicks, and a line of help.
 * Its state is the work a reconnection must find again.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "keymap.h"
#include "memdesk.h"
#include "proto.h"
#include "unifont.h"

#define BAR_H     24
#define HELP_H    24
#define MARGIN    8
#define CELL_W    8 /* Unifont's narrow glyph */
#define LINE_H    18
#define MARK_SIZE 8
#define MAX_MARKS 256
#define MAX_TEXT  65536 /* characters */
#define MAX_CLIP  (1 << 20)

#define COLOR_BG     0xff1d2b3au
#define COLOR_BAR    0xff2f4f6fu
#define COLOR_TEXT   0xffe8e8e8u
#define COLOR_DIM    0xff9aa7b4u
#define COLOR_CARET  0xfff0c040u
#define COLOR_LEFT   0xffe03030u /* the left button's mark: red */
#define COLOR_RIGHT  0xff30c030u /* the right's: green */
#define COLOR_MIDDLE 0xff3060e0u /* the middle's: blue */

/** Where a click left its mark. */
struct mark {
    int32_t x;
    int32_t y;
    uint32_t color;
};

struct memdesk {
    struct rdp_capture *cap;
    unsigned char *font_data;
    struct unifont font;
    int have_font;
    char statedir[PATH_MAX];
    char user[64];
    char layout[16];
    uint32_t *text; /* the page, as code points */
    size_t len;
    struct mark marks[MAX_MARKS];
    int nmarks;
    char *clip; /* the desktop's clipboard, UTF-8 */
    size_t clip_len;
    int shift_l, shift_r, ctrl_l, ctrl_r, caps;
    uint32_t buttons;
    uint32_t high; /* a UTF-16 high surrogate typed, which waits for its low one */
    int tone;
    uint64_t mic_bytes; /* of the client's microphone, received so far */
    uint32_t scale;     /* the client's scale in percent, for the state */
    int events;
};

/** The canvas and its size. */
static uint32_t *canvas(struct memdesk *d, uint32_t *w, uint32_t *h, uint32_t *stride_px)
{
    uint32_t stride;
    uint8_t *p = rdp_memory_pixels(d->cap, w, h, &stride);

    *stride_px = stride / 4;
    return (uint32_t *)p;
}

/** Fill a rectangle, clipped to the canvas. */
static void fill(struct memdesk *d, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color)
{
    uint32_t cw, ch, sp, *px = canvas(d, &cw, &ch, &sp);
    int32_t i, j, x2 = x + w, y2 = y + h;

    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x2 > (int32_t)cw)
        x2 = (int32_t)cw;
    if (y2 > (int32_t)ch)
        y2 = (int32_t)ch;
    for (j = y; j < y2; j++)
        for (i = x; i < x2; i++)
            px[(size_t)j * sp + (size_t)i] = color;
}

/** Mark a rectangle changed. */
static void damage(struct memdesk *d, int32_t x, int32_t y, int32_t w, int32_t h)
{
    struct rdp_rect r = {x, y, w, h};

    rdp_memory_damage(d->cap, &r);
}

/**
 * Draw one character with its top left at (x, y) and return its width; a
 * box when the font has no glyph.
 */
static int glyph(struct memdesk *d, int32_t x, int32_t y, uint32_t code, uint32_t fg)
{
    uint32_t cw, ch, sp, *px = canvas(d, &cw, &ch, &sp);
    const unsigned char *rows = NULL;
    int w = CELL_W, row, col;

    if (d->have_font)
        rows = unifont_glyph(&d->font, code, &w);
    if (!rows) {
        if (code != ' ') {
            fill(d, x + 1, y + 2, w - 2, 1, fg);
            fill(d, x + 1, y + 13, w - 2, 1, fg);
            fill(d, x + 1, y + 2, 1, 12, fg);
            fill(d, x + w - 2, y + 2, 1, 12, fg);
        }
        return w;
    }
    for (row = 0; row < UNIFONT_HEIGHT; row++) {
        int32_t py = y + row;

        if (py < 0 || py >= (int32_t)ch)
            continue;
        for (col = 0; col < w; col++) {
            int32_t pxx = x + col;

            if (pxx < 0 || pxx >= (int32_t)cw)
                continue;
            if (rows[row * (w / 8) + col / 8] & (0x80 >> (col % 8)))
                px[(size_t)py * sp + (size_t)pxx] = fg;
        }
    }
    return w;
}

/** Draw an ASCII string from (x, y); returns the x after it. */
static int32_t string(struct memdesk *d, int32_t x, int32_t y, const char *s, uint32_t fg)
{
    while (*s)
        x += glyph(d, x, y, (unsigned char)*s++, fg);
    return x;
}

/** Draw the bar with the user's name and the layout. */
static void draw_bar(struct memdesk *d)
{
    uint32_t w, h, sp;
    char line[160];

    canvas(d, &w, &h, &sp);
    fill(d, 0, 0, (int32_t)w, BAR_H, COLOR_BAR);
    snprintf(line, sizeof(line), "Rach2 memory desktop - %s - keyboard %s", d->user, d->layout);
    string(d, MARGIN, 4, line, COLOR_TEXT);
    damage(d, 0, 0, (int32_t)w, BAR_H);
}

/** Draw the line of help at the bottom. */
static void draw_help(struct memdesk *d)
{
    uint32_t w, h, sp;

    canvas(d, &w, &h, &sp);
    fill(d, 0, (int32_t)h - HELP_H, (int32_t)w, HELP_H, COLOR_BAR);
    string(d, MARGIN, (int32_t)h - HELP_H + 4,
           "Ctrl+C copies the page, Ctrl+V pastes, F5 plays a tone, Ctrl+Shift+Q logs out",
           COLOR_DIM);
    damage(d, 0, (int32_t)h - HELP_H, (int32_t)w, HELP_H);
}

/** Draw a click's mark. */
static void draw_mark(struct memdesk *d, const struct mark *m)
{
    fill(d, m->x - MARK_SIZE / 2, m->y - MARK_SIZE / 2, MARK_SIZE, MARK_SIZE, m->color);
    damage(d, m->x - MARK_SIZE / 2, m->y - MARK_SIZE / 2, MARK_SIZE, MARK_SIZE);
}

/** Draw the page, its caret and the marks over it. */
static void draw_page(struct memdesk *d)
{
    uint32_t w, h, sp;
    int32_t x = MARGIN, y = BAR_H + MARGIN, bottom;
    size_t i;
    int k;

    canvas(d, &w, &h, &sp);
    bottom = (int32_t)h - HELP_H - LINE_H;
    fill(d, 0, BAR_H, (int32_t)w, (int32_t)h - BAR_H - HELP_H, COLOR_BG);
    for (i = 0; i < d->len && y <= bottom; i++) {
        uint32_t c = d->text[i];
        int adv = CELL_W;

        if (c == '\n') {
            x = MARGIN;
            y += LINE_H;
            continue;
        }
        if (d->have_font && c != ' ') {
            int gw;

            if (unifont_glyph(&d->font, c, &gw))
                adv = gw;
        }
        if (x + adv > (int32_t)w - MARGIN) {
            x = MARGIN;
            y += LINE_H;
            if (y > bottom)
                break;
        }
        glyph(d, x, y, c == '\t' ? ' ' : c, COLOR_TEXT);
        x += adv;
    }
    if (y <= bottom)
        fill(d, x, y, 2, UNIFONT_HEIGHT, COLOR_CARET);
    for (k = 0; k < d->nmarks; k++)
        draw_mark(d, &d->marks[k]);
    damage(d, 0, BAR_H, (int32_t)w, (int32_t)h - BAR_H - HELP_H);
}

/** Encode code point `c` as UTF-8 into `out`; returns the bytes. */
static int utf8(uint32_t c, char *out)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xc0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3f));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xe0 | c >> 12);
        out[1] = (char)(0x80 | ((c >> 6) & 0x3f));
        out[2] = (char)(0x80 | (c & 0x3f));
        return 3;
    }
    out[0] = (char)(0xf0 | c >> 18);
    out[1] = (char)(0x80 | ((c >> 12) & 0x3f));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3f));
    out[3] = (char)(0x80 | (c & 0x3f));
    return 4;
}

/**
 * Write `len` bytes to `name` under the state directory, through a rename;
 * a file that cannot be written whole is removed and the old one kept.
 */
static void write_state_file(struct memdesk *d, const char *name, const char *data, size_t len)
{
    char path[PATH_MAX + 32], tmp[PATH_MAX + 48];
    size_t done = 0;
    ssize_t n;
    int fd, ok;

    snprintf(path, sizeof(path), "%s/%s", d->statedir, name);
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    while (done < len) {
        n = write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        done += (size_t)n;
    }
    ok = done == len;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0)
        unlink(tmp);
}

/** The page as UTF-8, in a buffer of malloc(3). */
static char *page_utf8(const struct memdesk *d, size_t *len)
{
    char *s = malloc(d->len * 4 + 1);
    size_t i, n = 0;

    if (!s)
        return NULL;
    for (i = 0; i < d->len; i++)
        n += (size_t)utf8(d->text[i], s + n);
    s[n] = '\0';
    *len = n;
    return s;
}

/**
 * Record the state for the tests: the page in rdp-memory.text, the rest a
 * line each in rdp-memory.state.
 */
static void save_state(struct memdesk *d)
{
    char state[MAX_MARKS * 40 + 256];
    size_t len, n;
    char *page;
    int k;

    if (!d->statedir[0])
        return;
    page = page_utf8(d, &len);
    if (page) {
        write_state_file(d, "rdp-memory.text", page, len);
        free(page);
    }
    n = (size_t)snprintf(state, sizeof(state),
                         "layout %s\ntone %d\nclipboard %zu\nmicrophone %llu\nscale %u\nmarks %d\n",
                         d->layout, d->tone, d->clip_len, (unsigned long long)d->mic_bytes,
                         (unsigned)d->scale, d->nmarks);
    for (k = 0; k < d->nmarks && n < sizeof(state) - 40; k++)
        n += (size_t)snprintf(state + n, sizeof(state) - n, "mark %d %d %08x\n", (int)d->marks[k].x,
                              (int)d->marks[k].y, (unsigned)d->marks[k].color);
    write_state_file(d, "rdp-memory.state", state, n);
}

/** The arrow pointer, drawn: a black outline filled white. */
static void set_arrow(struct memdesk *d)
{
    enum { AW = 12, AH = 19 };
    static uint32_t px[AW * AH];
    int x, y;

    for (y = 0; y < AH; y++) {
        for (x = 0; x < AW; x++) {
            int inside = x <= y && x < AW && y < 16 - (x > 8 ? (x - 8) * 2 : 0);
            int edge = inside && (x == 0 || x == y || y == 15 - (x > 8 ? (x - 8) * 2 : 0));

            px[y * AW + x] = !inside ? 0 : edge ? 0xff000000u : 0xffffffffu;
        }
    }
    rdp_memory_cursor(d->cap, 0, 0, 1, px, AW, AH, 0, 0);
}

/** Read the packed Unifont, or keep boxes. */
static void load_font(struct memdesk *d, const char *path)
{
    struct stat st;
    int fd;

    if (!path)
        return;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < (64 << 20)) {
        d->font_data = malloc((size_t)st.st_size);
        if (d->font_data && read(fd, d->font_data, (size_t)st.st_size) == st.st_size &&
            unifont_open(&d->font, d->font_data, (unsigned long)st.st_size) == 0)
            d->have_font = 1;
    }
    close(fd);
    if (!d->have_font) {
        free(d->font_data);
        d->font_data = NULL;
        fprintf(stderr, "rdp-session: %s: not a packed Unifont; drawing boxes\n", path);
    }
}

/** Make the desktop and draw it. */
struct memdesk *memdesk_new(struct rdp_capture *cap, const char *font, const char *statedir,
                            const char *user)
{
    struct memdesk *d = calloc(1, sizeof(*d));

    if (!d)
        return NULL;
    d->text = malloc(MAX_TEXT * sizeof(*d->text));
    if (!d->text) {
        free(d);
        return NULL;
    }
    d->cap = cap;
    snprintf(d->user, sizeof(d->user), "%s", user ? user : "?");
    snprintf(d->layout, sizeof(d->layout), "us");
    d->scale = RDP_SCALE_NONE;
    if (statedir)
        snprintf(d->statedir, sizeof(d->statedir), "%s", statedir);
    load_font(d, font);
    set_arrow(d);
    draw_bar(d);
    draw_page(d);
    draw_help(d);
    save_state(d);
    return d;
}

/** Count the microphone's bytes; the state is written at the first and then
 * once a second's worth, 96000 bytes, has come. */
void memdesk_microphone(struct memdesk *d, size_t bytes)
{
    uint64_t before = d->mic_bytes;

    d->mic_bytes += bytes;
    if (before == 0 || before / 96000 != d->mic_bytes / 96000)
        save_state(d);
}

/** Free the desktop. */
void memdesk_free(struct memdesk *d)
{
    if (!d)
        return;
    free(d->text);
    free(d->clip);
    free(d->font_data);
    free(d);
}

/** Type in another layout. */
void memdesk_set_layout(struct memdesk *d, const char *layout)
{
    snprintf(d->layout, sizeof(d->layout), "%s", rdp_layout_known(layout) ? layout : "us");
    draw_bar(d);
    save_state(d);
}

/**
 * Add characters to the page, one Unicode scalar each: a surrogate or a code
 * past U+10FFFF, which UTF-8 cannot carry, goes in as U+FFFD.
 */
static void insert(struct memdesk *d, const uint32_t *codes, size_t n)
{
    size_t i;

    if (n > MAX_TEXT - d->len)
        n = MAX_TEXT - d->len;
    for (i = 0; i < n; i++)
        d->text[d->len++] =
            (codes[i] >= 0xd800 && codes[i] <= 0xdfff) || codes[i] > 0x10ffff ? 0xfffd : codes[i];
}

/** Paste the clipboard's text at the end of the page. */
static void paste(struct memdesk *d)
{
    const unsigned char *p = (const unsigned char *)d->clip;
    const unsigned char *end = p + d->clip_len;

    while (p < end && d->len < MAX_TEXT) {
        uint32_t c = *p++;
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;

        c &= more == 3 ? 0x07 : more == 2 ? 0x0f : more == 1 ? 0x1f : 0x7f;
        while (more-- && p < end)
            c = c << 6 | (*p++ & 0x3f);
        if (c == '\r')
            continue;
        insert(d, &c, 1);
    }
}

/** Copy the page to the desktop's clipboard. */
static void copy(struct memdesk *d)
{
    size_t len;
    char *page = page_utf8(d, &len);

    if (!page)
        return;
    free(d->clip);
    d->clip = page;
    d->clip_len = len;
    d->events |= MEMDESK_COPIED;
}

/** Act on a key pressed with Ctrl held. */
static void ctrl_key(struct memdesk *d, unsigned key, int shift)
{
    if (key == 46) /* C */
        copy(d);
    else if (key == 47) /* V */
        paste(d);
    else if (key == 16 && shift) /* Q */
        d->events |= MEMDESK_LOGOUT;
}

/** A key went down or up. */
void memdesk_key(struct memdesk *d, unsigned key, int down)
{
    int shift, ctrl;
    uint32_t c;

    switch (key) {
    case RDP_KEY_LEFTSHIFT:
        d->shift_l = down;
        return;
    case RDP_KEY_RIGHTSHIFT:
        d->shift_r = down;
        return;
    case RDP_KEY_LEFTCTRL:
        d->ctrl_l = down;
        return;
    case RDP_KEY_RIGHTCTRL:
        d->ctrl_r = down;
        return;
    default:
        break;
    }
    if (!down)
        return;
    shift = d->shift_l || d->shift_r;
    ctrl = d->ctrl_l || d->ctrl_r;
    if (key == RDP_KEY_CAPSLOCK) {
        d->caps = !d->caps;
        return;
    }
    if (ctrl) {
        ctrl_key(d, key, shift);
    } else if (key == RDP_KEY_F5) {
        d->tone = !d->tone;
        d->events |= MEMDESK_TONE;
    } else if (key == RDP_KEY_BACKSPACE) {
        if (d->len)
            d->len--;
    } else if (key == RDP_KEY_ENTER || key == RDP_KEY_KPENTER) {
        c = '\n';
        insert(d, &c, 1);
    } else if (key == RDP_KEY_TAB) {
        c = '\t';
        insert(d, &c, 1);
    } else {
        c = rdp_key_char(d->layout, key, shift);
        if (!c)
            return;
        if (d->caps) {
            uint32_t other = rdp_key_char(d->layout, key, !shift);

            /* Caps Lock swaps the case of a letter: a Latin one, or a
             * Cyrillic one, whose key types Cyrillic shifted too. */
            if (((c | 0x20) >= 'a' && (c | 0x20) <= 'z') || (c >= 0x400 && other >= 0x400))
                c = other;
        }
        insert(d, &c, 1);
    }
    draw_page(d);
    save_state(d);
}

/**
 * A character typed by its code, a UTF-16 unit as RDP sends it: a high
 * surrogate waits for the low one that follows it, and the two are one
 * character; a surrogate without its other half is dropped.
 */
void memdesk_char(struct memdesk *d, uint32_t code)
{
    uint32_t high = d->high;

    d->high = 0;
    if (code >= 0xd800 && code <= 0xdbff) {
        d->high = code;
        return;
    }
    if (code >= 0xdc00 && code <= 0xdfff) {
        if (!high)
            return;
        code = 0x10000 + ((high - 0xd800) << 10) + (code - 0xdc00);
    }
    if (code == '\r')
        code = '\n';
    if (code == '\b') {
        if (d->len)
            d->len--;
    } else if (code >= 0x20 || code == '\n' || code == '\t') {
        insert(d, &code, 1);
    } else {
        return;
    }
    draw_page(d);
    save_state(d);
}

/** Move the pointer; a button that went down leaves a mark. */
void memdesk_pointer(struct memdesk *d, int32_t x, int32_t y, uint32_t buttons, int32_t wheel)
{
    uint32_t pressed = buttons & ~d->buttons;

    (void)wheel;
    d->buttons = buttons;
    rdp_memory_cursor(d->cap, x, y, 1, NULL, 0, 0, 0, 0);
    if (!pressed)
        return;
    if (d->nmarks == MAX_MARKS) {
        memmove(d->marks, d->marks + 1, sizeof(d->marks[0]) * (MAX_MARKS - 1));
        d->nmarks--;
    }
    d->marks[d->nmarks].x = x;
    d->marks[d->nmarks].y = y;
    d->marks[d->nmarks].color = (pressed & RDP_BUTTON_LEFT)    ? COLOR_LEFT
                                : (pressed & RDP_BUTTON_RIGHT) ? COLOR_RIGHT
                                                               : COLOR_MIDDLE;
    draw_mark(d, &d->marks[d->nmarks++]);
    save_state(d);
}

/** Let go of the keys and buttons that the client that left held. */
void memdesk_reset_input(struct memdesk *d)
{
    d->shift_l = d->shift_r = d->ctrl_l = d->ctrl_r = 0;
    d->buttons = 0;
    d->high = 0;
}

/** Take the client's Caps Lock. */
void memdesk_locks(struct memdesk *d, uint32_t locks)
{
    d->caps = (locks & RDP_LOCK_CAPS) != 0;
}

/**
 * Take the client's size and its scale, which the page is drawn at one size
 * for and the state records.
 */
int memdesk_resize(struct memdesk *d, uint32_t width, uint32_t height, uint32_t scale)
{
    int err = d->cap->ops->resize(d->cap, width, height);

    if (err)
        return err;
    if (scale != d->scale && scale >= RDP_SCALE_NONE && scale <= RDP_SCALE_MAX) {
        d->scale = scale;
        save_state(d);
    }
    draw_bar(d);
    draw_page(d);
    draw_help(d);
    return 0;
}

/** Take text the client copied. */
void memdesk_paste_source(struct memdesk *d, const char *text, size_t len)
{
    char *copy_of;

    if (len > MAX_CLIP)
        len = MAX_CLIP;
    copy_of = malloc(len + 1);
    if (!copy_of)
        return;
    memcpy(copy_of, text, len);
    copy_of[len] = '\0';
    free(d->clip);
    d->clip = copy_of;
    d->clip_len = len;
    save_state(d);
}

/** The desktop's clipboard. */
const char *memdesk_clipboard(struct memdesk *d, size_t *len)
{
    *len = d->clip_len;
    return d->clip ? d->clip : "";
}

/** Whether the tone plays. */
int memdesk_tone(const struct memdesk *d)
{
    return d->tone;
}

/** Take and clear what happened. */
int memdesk_events(struct memdesk *d)
{
    int e = d->events;

    d->events = 0;
    if (e & MEMDESK_TONE)
        save_state(d);
    return e;
}
