/**
 * blank_hosttest.c: the console's blank, rach2/sys/display/blank.c, against
 * records of the screen, the backlights, the log and the clock.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/bkltimer_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 *
 * The rows: `consoleblank=` sets the time; the text console blanks once
 * that time has passed without a poke, painting the screen black and
 * turning the backlights off, and a poke unblanks both at the next tick;
 * while a DRM master holds the screen the countdown passes the time, a
 * forced blank is asked for and an unblank too, and neither the screen nor
 * a backlight changes and nothing is recorded; once the console has the
 * screen back and the countdown starts again, the blank comes at the time
 * and not before; and under a program's /fb the console blanks at the
 * time with the backlights and the display off, the program's picture not
 * painted over, and the poke's unblank does not draw the console over it;
 * where neither a backlight nor a native display can darken that picture,
 * the console does not blank, forced or at the time, and counts the time
 * again; and the escape's time, an unblank on request and a time of 0 each
 * start or stop the count. Each blank and unblank asks the DRM client for the
 * display off and on.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "display/blank.c"
#include "compat/bkltimer_host.h"

extern int printf(const char *format, ...);

static int failures;

#define CHECK(condition, detail)                      \
    do {                                              \
        if (!(condition)) {                           \
            printf("blank-test: fail: %s\n", detail); \
            failures++;                               \
        }                                             \
    } while (0)

/** Whether string `s` begins with `prefix`. */
static int begins(const char *s, const char *prefix)
{
    while (*prefix != '\0') {
        if (*s++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

/* ---- the kernel's records ---- */

volatile uint64_t kernel_ticks;

/** The tick the rows count, for the timer. */
uint64_t tick_count(void)
{
    return kernel_ticks;
}
gfx_info_t gfx_current;

/* The console's lock; the DRM master's hold of the screen; the boot
 * line's consoleblank= value, NULL for none; and what was asked of the
 * screen, the backlights and the log since a row's reset. */
static int locked, held;
static const char *cmdline_blank;
static int screen_blanks, screen_unblanks, light_offs, light_ons, records, held_unlocked;
static int dark; /* the backlights are off */
static int display_offs, display_ons;
static const char *last_format;

/* Whether a backlight goes dark and whether the DRM client has a native
 * display to turn off; both until a row says otherwise. */
static int can_darken = 1, can_blank = 1;

/** Take the console's lock. */
uint32_t console_lock(void)
{
    CHECK(!locked, "the console's lock is not taken twice");
    locked = 1;
    return 0;
}

/* Whether another processor unblanks the console once the next hold of its lock
 * ends. */
static int unblank_meanwhile;

/** Give the console's lock back. */
void console_unlock(uint32_t flags)
{
    (void)flags;
    CHECK(locked, "the console's lock is held when given back");
    locked = 0;
    if (unblank_meanwhile) {
        unblank_meanwhile = 0;
        console_unblank_now();
    }
}

/** Whether a DRM master holds the screen, read under the console's lock. */
int fb_is_held(void)
{
    if (!locked) {
        held_unlocked++;
    }
    return held;
}

/* Whether another processor's key comes while the screen is painted black,
 * before the console is marked blank. */
static int poke_meanwhile;

/** Record the screen painted black or shown again. */
void textcon_blank(int blank)
{
    CHECK(locked, "the screen is blanked under the console's lock");
    if (blank) {
        if (poke_meanwhile) {
            poke_meanwhile = 0;
            kernel_ticks++;
            console_poke();
        }
        screen_blanks++;
    } else {
        screen_unblanks++;
    }
}

/** Record the backlights turned off or given their levels again. */
void backlight_console_blank(int blank)
{
    CHECK(!locked, "the backlights change outside the console's lock");
    dark = blank;
    if (blank) {
        light_offs++;
    } else {
        light_ons++;
    }
}

/** Record the console's display asked off or on again. */
void drm_client_blank(int blank)
{
    CHECK(!locked, "the display is asked for outside the console's lock");
    if (blank) {
        display_offs++;
    } else {
        display_ons++;
    }
}

/** No backlight to probe. */
void backlight_init(void)
{}

/** Whether a backlight goes dark, as the row says. */
int backlight_can_darken(void)
{
    return can_darken;
}

/** Whether the DRM client can turn a display off, as the row says. */
int drm_client_can_blank(void)
{
    return can_blank;
}

/** No panic here. */
void backlight_panic_unblank(void)
{}

/** Give the row's consoleblank= value. */
int kcmdline_value(const char *key, char *out, unsigned int outlen)
{
    if (cmdline_blank == NULL || !begins(key, "consoleblank") || key[12] != '\0') {
        return 0;
    }
    k_strncpy(out, cmdline_blank, outlen - 1);
    out[outlen - 1] = '\0';
    return 1;
}

/** Record a line of the log by its format. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    CHECK(begins(subsystem, "console") && subsystem[7] == '\0', "the records are the console's");
    records++;
    last_format = format;
}

/* ---- the rows ---- */

/** Forget what the row before asked for. */
static void reset(void)
{
    screen_blanks = screen_unblanks = light_offs = light_ons = records = 0;
    display_offs = display_ons = 0;
    last_format = NULL;
}

/** Let `n` ticks pass and return how many times the timer ran in them. */
static int ticks(unsigned int n)
{
    int ran = 0;

    while (n-- > 0) {
        kernel_ticks++;
        ran += bkl_timers_pass();
    }
    return ran;
}

/** Whether the last record began with `word`. */
static int recorded(const char *word)
{
    return last_format != NULL && begins(last_format, word);
}

/** consoleblank= sets the time, and the text console blanks after it. */
static void row_text_console(void)
{
    cmdline_blank = "5";
    blank_init();
    CHECK(blank_secs == 5 && recorded("blank: after"), "consoleblank=5 sets five seconds");
    console_poke();
    reset();
    ticks(5 * TICK_HZ - 1);
    CHECK(!console_is_blank() && screen_blanks == 0 && light_offs == 0, "no blank before the time");
    ticks(1);
    CHECK(console_is_blank() && screen_blanks == 1 && light_offs == 1 && display_offs == 1 &&
              recorded("blanked"),
          "the screen, the backlights and the display go dark at the time, with a record");
    reset();
    console_poke();
    ticks(1);
    CHECK(!console_is_blank() && screen_unblanks == 1 && light_ons == 1 && display_ons == 1 &&
              recorded("unblanked"),
          "a poke shows the screen, the display and the backlights at the next tick");
}

/** A key that comes on another processor in the middle of a blank, which finds
 * the console not blank yet, lights the screen again. */
static void row_poke_beside_blank(void)
{
    console_poke();
    reset();
    poke_meanwhile = 1;
    ticks(5 * TICK_HZ);
    CHECK(screen_blanks == 1 && !poke_meanwhile, "the console blanks as the key comes");
    CHECK(!console_is_blank() && screen_unblanks == 1 && light_ons == 1 && display_ons == 1,
          "and shows the screen again at once");
}

/** A DRM master's hold leaves the screen and the backlights alone. */
static void row_drm_master(void)
{
    reset();
    held = 1;
    CHECK(ticks(20 * TICK_HZ) <= 4, "under a master the timer runs once in each time");
    CHECK(!console_is_blank() && screen_blanks == 0 && light_offs == 0 && display_offs == 0 &&
              records == 0,
          "no blank past the time while a master holds the screen");
    console_blank_now();
    CHECK(!console_is_blank() && screen_blanks == 0 && light_offs == 0 && records == 0,
          "no forced blank while a master holds the screen");
    console_unblank_now();
    ticks(1);
    CHECK(screen_unblanks == 0 && light_ons == 0 && records == 0,
          "an unblank changes nothing that was not blanked");
    CHECK(held_unlocked == 0, "the hold is read under the console's lock");

    /* The take-back: the console has the screen and its countdown starts. */
    held = 0;
    console_poke();
    ticks(5 * TICK_HZ - 1);
    CHECK(!console_is_blank() && screen_blanks == 0, "no blank before the time after the master");
    ticks(1);
    CHECK(console_is_blank() && screen_blanks == 1 && light_offs == 1,
          "the console blanks at the time once it has the screen back");
    console_poke();
    ticks(1);
}

/** Under a program's /fb the console blanks, as Linux's console in text
 * mode does under a program on /dev/fb0, without painting the program's
 * picture over: the backlights and the display go off, and come on again
 * at a poke with nothing drawn over the picture. */
static void row_fb_owner(void)
{
    reset();
    gfx_current.mode = GFX_MODE_NATIVE;
    console_poke();
    ticks(5 * TICK_HZ - 1);
    CHECK(!console_is_blank() && light_offs == 0, "no blank under /fb before the time");
    ticks(1);
    CHECK(console_is_blank() && screen_blanks == 0 && light_offs == 1 && display_offs == 1 &&
              recorded("blanked"),
          "under /fb the backlights and the display go off at the time, the picture not painted");
    reset();
    console_poke();
    ticks(1);
    CHECK(!console_is_blank() && screen_unblanks == 0 && light_ons == 1 && display_ons == 1 &&
              recorded("unblanked"),
          "a poke lights the program's picture again without drawing the console over it");

    /* A blank that painted the console, then the program takes /fb, which
     * unblanks first (fbdev.c): the console's cells come back once. */
    gfx_current.mode = GFX_MODE_NONE;
    console_blank_now();
    reset();
    console_unblank_now();
    CHECK(!console_is_blank() && screen_unblanks == 1 && light_ons == 1,
          "the console's own blank is undone by drawing it again");
}

/** Under a program's /fb with neither a backlight that goes dark nor a
 * native display, as on QEMU's VGA, nothing would darken the picture: the
 * console does not blank at the time or on request, and counts the time
 * again, so that it never says blank over a picture that shows. */
static void row_fb_undarkened(void)
{
    reset();
    can_darken = can_blank = 0;
    gfx_current.mode = GFX_MODE_NATIVE;
    console_poke();
    ticks(5 * TICK_HZ);
    CHECK(!console_is_blank() && screen_blanks == 0 && light_offs == 0 && display_offs == 0 &&
              recorded("blank: refused"),
          "no blank under /fb that nothing darkens, with a record");
    CHECK(bkl_timer_left(&blank_timer) == 5 * TICK_HZ, "the time counts again from the refusal");
    console_blank_now();
    CHECK(!console_is_blank() && screen_blanks == 0 && light_offs == 0,
          "no forced blank under /fb that nothing darkens");
    can_darken = 1;
    reset();
    console_blank_now();
    CHECK(console_is_blank() && screen_blanks == 0 && light_offs == 1,
          "a backlight that goes dark blanks it");
    console_unblank_now();
    can_blank = 1;
    gfx_current.mode = GFX_MODE_NONE;
}

/** The escape's time counts from the escape, which shows a blank screen; an
 * unblank on request starts the count again; and a time of 0 ends it. */
static void row_times(void)
{
    console_set_blank_time(2);
    ticks(2 * TICK_HZ - 1);
    CHECK(!console_is_blank(), "no blank before the escape's time");
    ticks(1);
    CHECK(console_is_blank(), "and one at it");
    console_set_blank_time(2);
    ticks(1);
    CHECK(!console_is_blank() && recorded("unblanked"), "the escape shows a blank screen");
    ticks(2 * TICK_HZ - 1);
    CHECK(console_is_blank(), "which blanks again");
    console_unblank_now();
    ticks(2 * TICK_HZ - 1);
    CHECK(!console_is_blank(), "an unblank on request counts the time again");
    ticks(1);
    CHECK(console_is_blank(), "to its end");
    console_set_blank_time(0);
    CHECK(ticks(60 * TICK_HZ) == 1 && !console_is_blank(), "a time of 0 stops the timer");
}

/** An unblank on another processor between a blank and its darkening of the
 * backlights leaves them on. */
static void row_unblank_beside_blank(void)
{
    reset();
    unblank_meanwhile = 1;
    console_blank_now();
    CHECK(!console_is_blank() && !dark, "the backlights have the console's newest state");
    CHECK(records == 2, "and both are recorded");
}

int main(void)
{
    row_text_console();
    row_poke_beside_blank();
    row_drm_master();
    row_fb_owner();
    row_fb_undarkened();
    row_times();
    row_unblank_beside_blank();
    if (failures == 0) {
        printf("blank-test: result: pass\n");
    }
    return failures == 0 ? 0 : 1;
}
