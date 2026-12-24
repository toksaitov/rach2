/*
 * fbcon.c: the text console on a framebuffer, as fbcon.h describes it.
 *
 * The screen is the console's cells, as many as it holds of the font at the
 * largest whole scale that still gives 80 columns and 24 rows, which
 * `textcon_cols` and `textcon_rows` record; the window of the memory they
 * come from begins at `start`. `drawn` is what each of the screen's cells
 * shows, and a cell is drawn only when the memory's cell differs from it or
 * the cursor came or went. A scroll moves `start` down a line and so draws
 * every cell whose line differs from the one above it, and no blank cell
 * under a blank one.
 *
 * The screen is the loader's framebuffer until a DRM driver's client
 * (sys/drm/drm_client.c) moves the console onto a buffer of its own
 * (`fbcon_attach`); the columns and rows stay those of the first screen, at
 * the largest scale the new one holds. While a DRM master has the screen the
 * console is detached: the cells, the cursor and the picture's state go on
 * changing, and nothing is drawn until it is attached again.
 *
 * The caller holds the console's lock around a byte's work, as vga_text.c
 * says.
 */

#include "fb.h"
#include "fbcon.h"
#include "vga_font.h"
#include "vga_text.h"
#include "../klog.h"
#include "../lib/kstring.h"

#define SCREEN_CELLS (textcon_cols * textcon_rows)
#define GLYPH_WIDTH  8
#define GLYPH_HEIGHT 16

/* The fewest columns and rows a screen gives the console, and a cursor on
 * no cell. */
#define MIN_COLS 80u
#define MIN_ROWS 24u
#define NO_CELL  0xFFFFFFFFu

/* The cursor: the two lines the VGA's text mode underlines a cell with. */
#define CURSOR_FIRST_LINE 13
#define CURSOR_LAST_LINE  14

/* The blank cell, light grey on black, which the screen starts as. */
#define BLANK_CELL 0x0720

bool fbcon_active = false;
uint16_t fbcon_cells[FBCON_CELLS];

/* The sixteen colors of a cell's attribute, in red, green and blue, as the
 * VGA's text palette has them. */
static const uint8_t vga_rgb[16][3] = {
    {0x00, 0x00, 0x00}, {0x00, 0x00, 0xAA}, {0x00, 0xAA, 0x00}, {0x00, 0xAA, 0xAA},
    {0xAA, 0x00, 0x00}, {0xAA, 0x00, 0xAA}, {0xAA, 0x55, 0x00}, {0xAA, 0xAA, 0xAA},
    {0x55, 0x55, 0x55}, {0x55, 0x55, 0xFF}, {0x55, 0xFF, 0x55}, {0x55, 0xFF, 0xFF},
    {0xFF, 0x55, 0x55}, {0xFF, 0x55, 0xFF}, {0xFF, 0xFF, 0x55}, {0xFF, 0xFF, 0xFF}};

/* The screen's geometry and each color as one of its pixels. */
static uint32_t fb_pitch;
static uint32_t fb_width;
static uint32_t fb_height;
static uint32_t fb_bytes;
static uint32_t fb_scale;
static uint32_t grid_left;
static uint32_t grid_top;
static uint32_t pixel[16];

/* The memory's cell the screen starts at and the cursor's, what each screen
 * cell was drawn as, and the screen cell drawn with the cursor, or NO_CELL. */
static uint32_t start;
static uint32_t cursor;
static uint16_t drawn[TEXTCON_COLS_MAX * TEXTCON_ROWS_MAX];
static uint32_t drawn_cursor = NO_CELL;

/* The description of the screen, the loader's or a DRM buffer's, kept for
 * the colors of a picture's palette and for FB_GETINFO. */
static struct boot_framebuffer fb_desc;

/* The kernel's address of the screen's first byte, or NULL for the loader's
 * framebuffer, which `fbcon_window` reaches; whether the console is
 * detached from it, drawing nothing; and whether the screen is gone, so
 * that the native mode has none until the next `fbcon_attach`. */
static volatile uint8_t *screen_base;
static int detached;
static int gone;

/* The rows of pixels stored to since `fbcon_take_damage` last took them,
 * from `damage_top` up to `damage_end`; none while they are equal. */
static uint32_t damage_top;
static uint32_t damage_end;

/*
 * The program that holds /fb (vga_gfx.c) has the screen to itself while
 * `gfx_on`: at the native mode, which it writes itself, while `native_on`,
 * and otherwise as the 320x200 picture this file draws. For the picture:
 * each of its 256 colors as one of the screen's pixels, its size and the
 * place of its top left corner on the screen, and one of its lines drawn at
 * that width, which is copied to each row of the screen it covers.
 */
#define GFX_WIDTH      320u
#define GFX_HEIGHT     200u
#define GFX_LINE_BYTES 16384u
static int gfx_on;
static int native_on;
static int blank_on; /* the console is blank: no cell is drawn */
static uint32_t gfx_pixel[256];
static uint32_t gfx_width;  /* the picture's pixels on the screen, across */
static uint32_t gfx_height; /* and down, at 320:200 */
static uint32_t gfx_left;
static uint32_t gfx_top;
static uint8_t gfx_line[GFX_LINE_BYTES];

/** Color `v`, from 0 to 255, in a field of `bits` bits at bit `shift`. */
static uint32_t color_field(uint32_t v, uint32_t shift, uint32_t bits)
{
    if (bits == 0 || shift + bits > 32) {
        return 0;
    }
    return (bits > 8 ? v << (bits - 8) : v >> (8 - bits)) << shift;
}

/** The palette entry nearest to color `c`, or `c` itself with no palette,
 * since the VGA's default palette begins with the text colors. */
static uint32_t nearest_index(const struct boot_framebuffer *fb, uint32_t c)
{
    uint32_t i, best = c, best_d = 0xFFFFFFFFu;

    for (i = 0; i < fb->colors; i++) {
        int dr = (int)fb->palette[i][0] - vga_rgb[c][0];
        int dg = (int)fb->palette[i][1] - vga_rgb[c][1];
        int db = (int)fb->palette[i][2] - vga_rgb[c][2];
        uint32_t d = (uint32_t)(dr * dr + dg * dg + db * db);

        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

/** The screen's first byte to draw at, or NULL while nothing may be drawn:
 * the console is detached or the screen cannot be reached. */
static volatile uint8_t *screen(void)
{
    if (detached) {
        return NULL;
    }
    return screen_base ? screen_base : fbcon_window();
}

/** Store the pixel `v` at `p`, in as many bytes as the screen's pixel has. */
static void put_pixel(volatile uint8_t *p, uint32_t v)
{
    switch (fb_bytes) {
    case 4:
        *(volatile uint32_t *)(uintptr_t)p = v;
        break;
    case 3:
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        break;
    case 2:
        *(volatile uint16_t *)(uintptr_t)p = (uint16_t)v;
        break;
    default:
        *p = (uint8_t)v;
        break;
    }
}

/** Add the rows of pixels from `top` up to `end` to the damage. */
static void damage_rows(uint32_t top, uint32_t end)
{
    if (top >= end) {
        return;
    }
    if (damage_top == damage_end) {
        damage_top = top;
        damage_end = end;
        return;
    }
    damage_top = top < damage_top ? top : damage_top;
    damage_end = end > damage_end ? end : damage_end;
}

/** Draw screen cell `i` as `cell` shows it, underlined when the cursor is
 * on it; nothing for a cell past the screen's edge, which a screen smaller
 * than the grid leaves out. */
static void draw_cell(volatile uint8_t *base, uint32_t i, uint16_t cell, int with_cursor)
{
    const uint8_t *rows = vga_font_all[cell & 0xFF].rows;
    uint32_t fg = pixel[(cell >> 8) & 0xF];
    uint32_t bg = pixel[(cell >> 12) & 0xF];
    uint32_t left = grid_left + (i % textcon_cols) * GLYPH_WIDTH * fb_scale;
    uint32_t top = grid_top + (i / textcon_cols) * GLYPH_HEIGHT * fb_scale;
    volatile uint8_t *line = base + top * fb_pitch + left * fb_bytes;
    uint32_t r, s, c, t;

    if (left + GLYPH_WIDTH * fb_scale > fb_width || top + GLYPH_HEIGHT * fb_scale > fb_height) {
        return;
    }
    damage_rows(top, top + GLYPH_HEIGHT * fb_scale);
    for (r = 0; r < GLYPH_HEIGHT; r++) {
        uint32_t bits = rows[r];

        if (with_cursor && r >= CURSOR_FIRST_LINE && r <= CURSOR_LAST_LINE) {
            bits = 0xFF;
        }
        for (s = 0; s < fb_scale; s++, line += fb_pitch) {
            volatile uint8_t *p = line;

            for (c = 0; c < GLYPH_WIDTH; c++) {
                uint32_t v = (bits & (0x80u >> c)) ? fg : bg;

                for (t = 0; t < fb_scale; t++, p += fb_bytes) {
                    put_pixel(p, v);
                }
            }
        }
    }
}

/**
 * Draw screen cell `i` if the memory's cell or the cursor changed there. The
 * cursor is drawn on one cell at a time: one drawn with it elsewhere is drawn
 * again without it first, since a redraw of the screen can reach the
 * cursor's new cell before its old one.
 */
static void refresh(volatile uint8_t *base, uint32_t i)
{
    uint32_t at = start + i;
    uint16_t cell = at < FBCON_CELLS ? fbcon_cells[at] : BLANK_CELL;
    int want_cursor = cursor == at;
    uint32_t was;

    if (drawn[i] == cell && (drawn_cursor == i) == want_cursor) {
        return;
    }
    if (want_cursor && drawn_cursor != i && drawn_cursor != NO_CELL) {
        was = drawn_cursor;
        drawn_cursor = NO_CELL;
        draw_cell(base, was, drawn[was], 0);
    }
    draw_cell(base, i, cell, want_cursor);
    drawn[i] = cell;
    if (want_cursor) {
        drawn_cursor = i;
    } else if (drawn_cursor == i) {
        drawn_cursor = NO_CELL;
    }
}

/** Whether the console can draw on the screen `fb`: direct color at 8 to
 * 32 bits a pixel or indexed color at 8, with a pitch that holds a row. */
static int screen_usable(const struct boot_framebuffer *fb)
{
    if (fb->type == BOOT_FB_RGB) {
        if (fb->bpp < 8 || fb->bpp > 32) {
            return 0;
        }
    } else if (fb->type != BOOT_FB_INDEXED || fb->bpp != 8) {
        return 0;
    }
    return fb->width != 0 && fb->height != 0 && fb->width <= fb->pitch / ((fb->bpp + 7u) / 8u);
}

/**
 * Take `fb` as the screen's geometry and colors, for the grid of
 * `textcon_cols` by `textcon_rows` cells: the largest whole scale at which
 * the grid fits, at least 1, and the grid centered, or from the top left
 * corner when even scale 1 does not fit, the cells past the edge left out.
 */
static void set_geometry(const struct boot_framebuffer *fb)
{
    uint32_t i, grid_w, grid_h;

    fb_bytes = (fb->bpp + 7) / 8;
    for (fb_scale = 1; textcon_cols * GLYPH_WIDTH * (fb_scale + 1) <= fb->width &&
                       textcon_rows * GLYPH_HEIGHT * (fb_scale + 1) <= fb->height;
         fb_scale++) {
    }
    fb_desc = *fb;
    fb_pitch = fb->pitch;
    fb_width = fb->width;
    fb_height = fb->height;
    grid_w = textcon_cols * GLYPH_WIDTH * fb_scale;
    grid_h = textcon_rows * GLYPH_HEIGHT * fb_scale;
    grid_left = grid_w < fb_width ? (fb_width - grid_w) / 2 : 0;
    grid_top = grid_h < fb_height ? (fb_height - grid_h) / 2 : 0;
    for (i = 0; i < 16; i++) {
        if (fb->type == BOOT_FB_RGB) {
            pixel[i] = color_field(vga_rgb[i][0], fb->red_shift, fb->red_bits) |
                       color_field(vga_rgb[i][1], fb->green_shift, fb->green_bits) |
                       color_field(vga_rgb[i][2], fb->blue_shift, fb->blue_bits);
        } else {
            pixel[i] = nearest_index(fb, i);
        }
    }
}

int fbcon_init(const struct boot_framebuffer *fb)
{
    volatile uint8_t *base;
    uint32_t i, col, row, scale;

    if (!screen_usable(fb) || fb->width / GLYPH_WIDTH < MIN_COLS ||
        fb->height / GLYPH_HEIGHT < MIN_ROWS) {
        return -1;
    }
    base = fbcon_window();
    if (base == NULL) {
        return -1;
    }
    for (scale = 1; fb->width / (GLYPH_WIDTH * (scale + 1)) >= MIN_COLS &&
                    fb->height / (GLYPH_HEIGHT * (scale + 1)) >= MIN_ROWS;
         scale++) {
    }
    textcon_cols = fb->width / (GLYPH_WIDTH * scale);
    textcon_rows = fb->height / (GLYPH_HEIGHT * scale);
    if (textcon_cols > TEXTCON_COLS_MAX) {
        textcon_cols = TEXTCON_COLS_MAX;
    }
    if (textcon_rows > TEXTCON_ROWS_MAX) {
        textcon_rows = TEXTCON_ROWS_MAX;
    }
    set_geometry(fb);
    screen_base = NULL;

    for (row = 0; row < fb_height; row++) {
        volatile uint8_t *p = base + row * fb_pitch;

        for (col = 0; col < fb_width; col++, p += fb_bytes) {
            put_pixel(p, pixel[0]);
        }
    }
    for (i = 0; i < FBCON_CELLS; i++) {
        fbcon_cells[i] = BLANK_CELL;
    }
    for (i = 0; i < SCREEN_CELLS; i++) {
        drawn[i] = BLANK_CELL;
    }
    start = 0;
    cursor = 0;
    drawn_cursor = NO_CELL;
    fbcon_active = true;
    klog(KLOG_INFO, "console", "framebuffer: %dx%d, %d bits a pixel; the font at %dx, %dx%d cells",
         (int)fb_width, (int)fb_height, (int)fb->bpp, (int)fb_scale, (int)textcon_cols,
         (int)textcon_rows);
    return 0;
}

void fbcon_stored(uint32_t at)
{
    volatile uint8_t *base;

    if (!fbcon_active || gfx_on || blank_on || at < start || at >= start + SCREEN_CELLS) {
        return;
    }
    base = screen();
    if (base != NULL) {
        refresh(base, at - start);
    }
}

void fbcon_set_start(uint32_t cell)
{
    volatile uint8_t *base;
    uint32_t i;

    start = cell;
    base = screen();
    if (!fbcon_active || gfx_on || blank_on || base == NULL) {
        return;
    }
    for (i = 0; i < SCREEN_CELLS; i++) {
        refresh(base, i);
    }
}

void fbcon_set_cursor(uint32_t cell)
{
    volatile uint8_t *base;
    uint32_t was = drawn_cursor;

    cursor = cell;
    base = screen();
    if (!fbcon_active || gfx_on || blank_on || base == NULL) {
        return;
    }
    if (was != NO_CELL) {
        refresh(base, was);
    }
    if (cell >= start && cell < start + SCREEN_CELLS) {
        refresh(base, cell - start);
    }
}

/** Paint the whole screen color 0, black, and mark every cell drawn blank,
 * which a blank cell on black is. */
static void clear_screen(volatile uint8_t *base)
{
    uint32_t row, col, i;

    damage_rows(0, fb_height);
    for (row = 0; row < fb_height; row++) {
        volatile uint8_t *p = base + row * fb_pitch;

        for (col = 0; col < fb_width; col++, p += fb_bytes) {
            put_pixel(p, pixel[0]);
        }
    }
    for (i = 0; i < SCREEN_CELLS; i++) {
        drawn[i] = BLANK_CELL;
    }
    drawn_cursor = NO_CELL;
}

/** The pixel of the 8-bit red, green and blue `rgb` on this screen: its
 * fields, or the nearest entry of an indexed screen's palette. */
static uint32_t rgb_pixel(const uint8_t *rgb)
{
    uint32_t i, best = 0, best_d = 0xFFFFFFFFu;

    if (fb_desc.type == BOOT_FB_RGB) {
        return color_field(rgb[0], fb_desc.red_shift, fb_desc.red_bits) |
               color_field(rgb[1], fb_desc.green_shift, fb_desc.green_bits) |
               color_field(rgb[2], fb_desc.blue_shift, fb_desc.blue_bits);
    }
    for (i = 0; i < fb_desc.colors; i++) {
        int dr = (int)fb_desc.palette[i][0] - rgb[0];
        int dg = (int)fb_desc.palette[i][1] - rgb[1];
        int db = (int)fb_desc.palette[i][2] - rgb[2];
        uint32_t d = (uint32_t)(dr * dr + dg * dg + db * db);

        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

/** Place the 320x200 picture on the screen: its size and its top left
 * corner, as fbcon_gfx_begin says. */
static void gfx_place(void)
{
    if (fb_width * GFX_HEIGHT >= fb_height * GFX_WIDTH) {
        gfx_height = fb_height;
        gfx_width = gfx_height * GFX_WIDTH / GFX_HEIGHT;
    } else {
        gfx_width = fb_width;
        gfx_height = gfx_width * GFX_HEIGHT / GFX_WIDTH;
    }
    if (gfx_width * fb_bytes > GFX_LINE_BYTES) {
        gfx_width = GFX_LINE_BYTES / fb_bytes;
        gfx_height = gfx_width * GFX_HEIGHT / GFX_WIDTH;
    }
    gfx_left = (fb_width - gfx_width) / 2;
    gfx_top = (fb_height - gfx_height) / 2;
}

void fbcon_gfx_begin(void)
{
    volatile uint8_t *base = screen();
    uint32_t i;

    if (!fbcon_active) {
        return;
    }
    gfx_place();
    for (i = 0; i < 256; i++) {
        gfx_pixel[i] = pixel[i < 16 ? i : 0];
    }
    gfx_on = 1;
    native_on = 0;
    if (base != NULL) {
        clear_screen(base);
    }
}

int fbcon_screen(struct fb_screen *s)
{
    if (!fbcon_active) {
        return -1;
    }
    k_memset(s, 0, sizeof(*s));
    s->width = fb_width;
    s->height = fb_height;
    s->pitch = fb_pitch;
    s->bpp = fb_desc.bpp;
    if (fb_desc.type == BOOT_FB_RGB) {
        s->kind = FB_KIND_RGB;
        s->red.offset = fb_desc.red_shift;
        s->red.width = fb_desc.red_bits;
        s->green.offset = fb_desc.green_shift;
        s->green.width = fb_desc.green_bits;
        s->blue.offset = fb_desc.blue_shift;
        s->blue.width = fb_desc.blue_bits;
    } else {
        s->kind = FB_KIND_INDEXED;
    }
    return 0;
}

volatile uint8_t *fbcon_native_begin(void)
{
    volatile uint8_t *base = screen_base ? screen_base : fbcon_window();

    if (!fbcon_active || gone || base == NULL || fb_desc.type != BOOT_FB_RGB ||
        (fb_desc.bpp != 15 && fb_desc.bpp != 16 && fb_desc.bpp != 24 && fb_desc.bpp != 32)) {
        return NULL;
    }
    gfx_on = 1;
    native_on = 1;
    if (!detached) {
        clear_screen(base);
    }
    return base;
}

void fbcon_gfx_palette(const uint8_t *rgb)
{
    uint32_t i;

    for (i = 0; i < 256; i++) {
        gfx_pixel[i] = rgb_pixel(rgb + 3 * i);
    }
}

/** The first of the picture's rows on the screen that shows its line `line`
 * or a later one: row r shows line r * 200 / height. */
static uint32_t gfx_row_of(uint32_t line)
{
    return (line * gfx_height + GFX_HEIGHT - 1) / GFX_HEIGHT;
}

void fbcon_gfx_lines(const uint8_t *pixels, uint32_t first, uint32_t count)
{
    volatile uint8_t *base = screen();
    uint32_t line, col, row = gfx_row_of(first), n = gfx_width * fb_bytes;

    if (!gfx_on || native_on || base == NULL) {
        return;
    }
    damage_rows(gfx_top + row, gfx_top + gfx_row_of(first + count));
    for (line = first; line < first + count; line++) {
        uint32_t end = gfx_row_of(line + 1);
        const uint8_t *src = pixels + line * GFX_WIDTH;
        uint8_t *q = gfx_line;
        uint32_t c = 0, r = 0;

        if (row >= end) {
            continue;
        }
        /* Its column `col` shows c = col * 320 / width; r is the remainder. */
        for (col = 0; col < gfx_width; col++, q += fb_bytes) {
            put_pixel(q, gfx_pixel[src[c]]);
            for (r += GFX_WIDTH; r >= gfx_width; r -= gfx_width) {
                c++;
            }
        }
        for (; row < end; row++) {
            k_memcpy((void *)(uintptr_t)(base + (gfx_top + row) * fb_pitch + gfx_left * fb_bytes),
                     gfx_line, n);
        }
    }
}

void fbcon_gfx_end(void)
{
    volatile uint8_t *base = screen();
    uint32_t i;

    if (!gfx_on) {
        return;
    }
    gfx_on = 0;
    native_on = 0;
    if (base != NULL) {
        clear_screen(base);
        for (i = 0; i < SCREEN_CELLS; i++) {
            refresh(base, i);
        }
    }
}

void fbcon_blank(int blank)
{
    volatile uint8_t *base = screen();
    uint32_t i;

    if (!fbcon_active || (blank != 0) == blank_on) {
        return;
    }
    blank_on = blank != 0;
    if (gfx_on || base == NULL) {
        return;
    }
    clear_screen(base);
    if (!blank_on) {
        for (i = 0; i < SCREEN_CELLS; i++) {
            refresh(base, i);
        }
    }
}

void fbcon_detach(int forget)
{
    detached = 1;
    if (forget) {
        screen_base = NULL;
        gone = 1;
    }
}

int fbcon_attach(const struct boot_framebuffer *fb, volatile uint8_t *base)
{
    uint32_t i;
    int was_active = fbcon_active;

    if (!screen_usable(fb) || (base == NULL && fbcon_window() == NULL)) {
        return -1;
    }
    set_geometry(fb);
    screen_base = base;
    detached = 0;
    gone = 0;
    if (gfx_on) {
        gfx_place();
    }
    if (!was_active) {
        for (i = 0; i < FBCON_CELLS; i++) {
            fbcon_cells[i] = BLANK_CELL;
        }
        start = 0;
        cursor = NO_CELL;
        fbcon_active = true;
    }
    base = screen();
    clear_screen(base);
    if (!gfx_on && !blank_on) {
        for (i = 0; i < SCREEN_CELLS; i++) {
            refresh(base, i);
        }
    }
    if (!was_active) {
        textcon_sync();
    }
    return 0;
}

uint32_t fbcon_scale(void)
{
    return fbcon_active ? fb_scale : 0;
}

void fbcon_damage(uint32_t offset, uint32_t len)
{
    if (len == 0 || fb_pitch == 0) {
        return;
    }
    damage_rows(offset / fb_pitch, (offset + len - 1) / fb_pitch + 1);
}

int fbcon_take_damage(uint32_t *top, uint32_t *end)
{
    if (damage_top == damage_end) {
        return 0;
    }
    *top = damage_top;
    *end = damage_end < fb_height ? damage_end : fb_height;
    damage_top = damage_end = 0;
    return *top < *end;
}
