/*
 * check.c: rdp-measure's reading of pictures and times, on pictures and
 * times made here whose answers are known.
 */

#include "picture.h"
#include "series.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 640
#define H 360

static int failures;

/** Print a check's result and count it when it failed. */
static void check(int ok, const char *what)
{
    printf("measure-check: %s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok)
        failures++;
}

/** Fill a picture with noise of a mean and a spread, the same each time. */
static void noise(uint8_t *p, int mean, int spread)
{
    unsigned seed = 7;
    size_t i;

    for (i = 0; i < (size_t)W * H; i++) {
        seed = seed * 1103515245u + 12345u;
        p[i] = (uint8_t)(mean - spread / 2 + (int)((seed >> 16) % (unsigned)spread));
    }
}

/** Draw a marker with its light border. */
static void draw(uint8_t *p, int x, int y, int cell, unsigned value)
{
    uint32_t bits = marker_bits(value);
    int i;
    int j;

    for (j = -cell; j < cell * (MARKER_TALL + 1); j++) {
        for (i = -cell; i < cell * (MARKER_CELLS + 1); i++) {
            int in = j >= 0 && j < cell * MARKER_TALL && i >= 0 && i < cell * MARKER_CELLS;
            int dark = in && (bits >> (MARKER_CELLS - 1 - i / cell) & 1u);

            p[(y + j) * W + x + i] = dark ? 20 : 235;
        }
    }
}

/** Blur a picture by the mean of 3 by 3 pixels, as a poor codec might. */
static void blur(const uint8_t *from, uint8_t *to)
{
    int x;
    int y;
    int i;

    memcpy(to, from, (size_t)W * H);
    for (y = 1; y < H - 1; y++) {
        for (x = 1; x < W - 1; x++) {
            int sum = 0;

            for (i = 0; i < 9; i++)
                sum += from[(y + i / 3 - 1) * W + x + i % 3 - 1];
            to[y * W + x] = (uint8_t)(sum / 9);
        }
    }
}

/**
 * Check that a marker is read with its number, place and cell size, sharp and
 * blurred, at three sizes, and that noise has none. `a` and `b` are scratch
 * pictures of W by H.
 */
static void check_markers(uint8_t *a, uint8_t *b)
{
    static const int cells[] = {8, 10, 16};
    struct plane sharp = {a, W, H, W};
    struct plane soft = {b, W, H, W};
    struct area all = {0, 0, W, H};
    struct marker m;
    unsigned value;
    size_t k;
    int good = 1;
    int near = 1;

    for (k = 0; k < 3; k++) {
        for (value = 0; value < 65536; value += 4369) {
            noise(a, 120, 40);
            draw(a, 37, 101, cells[k], value);
            blur(a, b);
            if (marker_find(&sharp, all, 0, &m) != 0 || m.value != (int)value || m.x != 37 ||
                m.y != 101 || m.cell != cells[k])
                good = 0;
            if (marker_find(&soft, all, cells[k], &m) != 0 || m.value != (int)value ||
                abs(m.x - 37) > 1 || abs(m.y - 101) > 1)
                near = 0;
        }
    }
    check(good, "a marker's number, place and cells");
    check(near, "a blurred marker, within a pixel");
    noise(a, 128, 255);
    check(marker_find(&sharp, all, 0, &m) != 0, "no marker in noise");
}

/**
 * Check what changed between two pictures, the share of the change that a
 * third shows, and the structural similarity of a picture with itself, with a
 * blur of it and with a block of it lost. `a`, `b` and `c` are scratch
 * pictures of W by H.
 */
static void check_pictures(uint8_t *a, uint8_t *b, uint8_t *c)
{
    struct plane before = {a, W, H, W};
    struct plane final = {b, W, H, W};
    struct plane now = {c, W, H, W};
    struct area where;
    struct area all = {0, 0, W, H};
    int y;

    memset(a, 200, (size_t)W * H);
    memcpy(b, a, (size_t)W * H);
    for (y = 50; y < 70; y++)
        memset(b + y * W + 100, 20, 30);
    memcpy(c, a, (size_t)W * H);
    for (y = 50; y < 60; y++)
        memset(c + y * W + 100, 30, 30);
    check(picture_changed(&before, &final, &where) == 600 && where.x == 100 && where.y == 50 &&
              where.w == 30 && where.h == 20,
          "what changed and where");
    check(fabs(picture_share(&before, &final, &now) - 0.5) < 1e-9, "half an answer is half");
    check(picture_ssim(&final, &final, all) == 1.0, "a picture is like itself");
    blur(b, c);
    check(picture_ssim(&final, &now, all) < 0.99, "a blurred edge is not sharp");
    memset(c, 200, (size_t)W * H);
    check(picture_ssim(&final, &now, all) < 0.5, "a lost block is unlike");
}

/**
 * Check the quantiles of a series and the frames, freezes and stops of a
 * motion, watched from its first new picture and over a whole time.
 */
static void check_times(void)
{
    /* Frames 40 ms apart, then gaps of 300 ms and of 1200 ms. */
    static const int at_ms[] = {0, 100, 140, 180, 480, 520, 1720, 1760};
    /* A picture that stands for 3 s before the frames come. */
    static const int late_ms[] = {0, 3000, 3040, 3080};
    struct place places[8];
    struct motion m;
    struct series s;
    int i;

    memset(&s, 0, sizeof(s));
    memset(&m, 0, sizeof(m));
    for (i = 100; i > 0; i--)
        series_add(&s, i);
    check(series_quantile(&s, 0.5) == 50 && series_quantile(&s, 0.95) == 95 &&
              series_quantile(&s, 0.99) == 99 && series_quantile(&s, 1.0) == 100,
          "quantiles by the nearest rank");
    for (i = 0; i < 8; i++) {
        places[i].t = at_ms[i] * INT64_C(1000000);
        places[i].at = i * 10;
    }
    motion_add(&m, places, 8, 2, 0, 0);
    check(m.frames == 7 && m.steps == 6 && m.interval.count == 6 && fabs(m.span - 1660.0) < 1e-6,
          "frames and the time they span");
    check(m.freezes == 1 && m.stops == 1, "a freeze and a stop");
    series_free(&m.interval);
    memset(&m, 0, sizeof(m));
    for (i = 0; i < 8; i++)
        places[i].at = i % 2;
    motion_add(&m, places, 8, 2, 0, 0);
    check(m.frames == 0, "a pixel's wavering is no motion");
    motion_add(&m, places, 8, 1, 0, INT64_C(5000000000));
    check(m.stops == 2 && m.freezes == 1 && fabs(m.span - 5000.0) < 1e-6,
          "a stop that lasts to the end");
    check(m.frames == 7 && m.steps == 7 && m.interval.count == 6,
          "a stop at the end is no frame and no interval");
    series_free(&m.interval);
    memset(&m, 0, sizeof(m));
    for (i = 0; i < 4; i++) {
        places[i].t = late_ms[i] * INT64_C(1000000);
        places[i].at = i;
    }
    motion_add(&m, places, 4, 1, 0, INT64_C(3100000000));
    check(m.stops == 1 && m.freezes == 0 && fabs(m.span - 3100.0) < 1e-6,
          "a stop before the first new picture");
    check(m.frames == 3 && m.steps == 3 && m.interval.count == 2,
          "a stop before the first is no interval");
    series_free(&m.interval);
    memset(&m, 0, sizeof(m));
    motion_add(&m, places + 1, 3, 1, 0, INT64_C(3100000000));
    check(m.stops == 1 && m.frames == 2 && fabs(m.span - 3100.0) < 1e-6,
          "the time before the first usable picture is watched");
    series_free(&m.interval);
    memset(&m, 0, sizeof(m));
    motion_add(&m, places, 0, 1, INT64_C(100000000), INT64_C(1500000000));
    check(m.stops == 1 && m.frames == 0 && fabs(m.span - 1400.0) < 1e-6,
          "no usable picture is one stop over the time watched");
    series_free(&s);
}

/** Check the steps of the looping clip, across its end too. */
static void check_clip(void)
{
    check(clip_ahead(5, 6) == 1 && clip_ahead(6, 6) == 0 && clip_ahead(5, 9) == 4,
          "the clip's steps forward");
    check(clip_ahead(CLIP_FRAMES - 2, 1) == 3 && clip_ahead(CLIP_FRAMES - 1, 0) == 1,
          "the clip's steps across its loop");
    check(clip_ahead(6, 5) == -1 && clip_ahead(1, CLIP_FRAMES - 2) == -1,
          "the clip's steps back");
}

/**
 * Run the checks. Exits 0 when all passed, 1 when one failed, 2 without memory.
 */
int main(void)
{
    uint8_t *a = malloc((size_t)W * H);
    uint8_t *b = malloc((size_t)W * H);
    uint8_t *c = malloc((size_t)W * H);

    if (!a || !b || !c) {
        fprintf(stderr, "measure-check: out of memory\n");
        return 2;
    }
    check_markers(a, b);
    check_pictures(a, b, c);
    check_times();
    check_clip();
    free(a);
    free(b);
    free(c);
    printf("measure-check: %s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
