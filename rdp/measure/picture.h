/*
 * picture.h: what rdp-measure reads from a picture: how much of an answer it
 * shows, how near its text is to the text at rest, and the fixtures' markers.
 */

#ifndef RDP_MEASURE_PICTURE_H
#define RDP_MEASURE_PICTURE_H

#include <stddef.h>
#include <stdint.h>

/** A rectangle of the desktop, in pixels from its top left corner. */
struct area {
    int x;
    int y;
    int w;
    int h;
};

/** A picture of brightness, one byte a pixel, rows `stride` bytes apart. */
struct plane {
    const uint8_t *data;
    int w;
    int h;
    int stride;
};

/*
 * A marker is a row of MARKER_CELLS square cells, dark for 1 and light for 0,
 * MARKER_TALL cells high, with a light border: 8 cells of MARKER_GUARD, the
 * number's 16 bits and the 8 bits of its check, each the high bit first. A
 * cell is 8 to 32 pixels wide, so that a marker survives a picture coded at a
 * low rate. page.html and clip.c draw them.
 */
#define MARKER_CELLS 32
#define MARKER_TALL  2
#define MARKER_GUARD 0xE5u

/** A marker found: its number, and where its top left corner is. */
struct marker {
    int value;
    int x;
    int y;
    int cell; /* a cell's width in pixels */
};

/** The marker's 32 bits for `value`, the first cell in the high bit. */
uint32_t marker_bits(unsigned value);

/*
 * The clip that clip.c draws: CLIP_FRAMES frames at CLIP_FPS a second, each
 * with its number from 0 in its markers. A player that loops it shows frame 0
 * after the last.
 */
#define CLIP_FPS    30
#define CLIP_FRAMES (60 * CLIP_FPS)

/**
 * How many frames the clip went forward from the frame numbered `from` to the
 * one numbered `to`, across its loop: 1 for the next frame and 0 for the same
 * one. A step of more than half the clip is one back, and gives -1.
 */
int clip_ahead(int from, int to);

/**
 * Find the first marker, from the top and then from the left, whose corner is
 * inside `in`. `cell` is the width of its cells, or 0 to try each width the
 * fixtures use. Returns 0 with *out filled, or -1 when there is none.
 */
int marker_find(const struct plane *p, struct area in, int cell, struct marker *out);

/** The pixels in which two pictures of one size differ by more than noise. */
size_t picture_changed(const struct plane *a, const struct plane *b, struct area *bounds);

/**
 * How much of a change a picture shows: of the pixels that differ between
 * `before` and `final`, the share that is nearer to `final` in `now`, 0 to 1.
 */
double picture_share(const struct plane *before, const struct plane *final,
                     const struct plane *now);

/**
 * The structural similarity of `now` to `ref` inside `in`, over the blocks of
 * 8 by 8 pixels in which `ref` has ink, 1 when they are the same. Blank
 * blocks are left out, since they would hide blurred text in an average.
 */
double picture_ssim(const struct plane *ref, const struct plane *now, struct area in);

#endif
