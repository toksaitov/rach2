/*
 * pattern.h: the moving pattern's encoding of a step number in pixels, which
 * the test client draws and the ScreenCast consumer reads back.
 */
#ifndef SCREENCAST_PATTERN_H
#define SCREENCAST_PATTERN_H

#include <stdint.h>

/*
 * The surface is a checkerboard of PATTERN_CELL by PATTERN_CELL squares.
 * Every square encodes the same 16-bit step: a square of the first kind is
 * (low byte, high byte, check) in red, green and blue, and one of the second
 * kind the complement of the first's red and green with a different check.
 * A pixel is read as a step only when the pixel PATTERN_CELL to its right,
 * in the neighbouring square, is of the other kind and gives the same step,
 * so a flat colour of the desktop around a window is never taken for one.
 */
#define PATTERN_CELL 32

/*
 * The decoder samples one pixel in PATTERN_STRIDE in each direction, so the
 * neighbouring square is PATTERN_CELL / PATTERN_STRIDE samples to the right.
 */
#define PATTERN_STRIDE    8
#define PATTERN_NEIGHBOUR (PATTERN_CELL / PATTERN_STRIDE)

/* The fewest agreeing samples that make a step: an area of 64 by 64. */
#define PATTERN_MIN_VOTES 64

/** Return the check byte of a step's low and high bytes. */
static inline uint8_t pattern_check(uint8_t lo, uint8_t hi)
{
    return (uint8_t)(lo * 73u + hi * 151u + 0x3cu);
}

/**
 * Return the 0xRRGGBB colour of a step in a square of kind @kind (0 or 1).
 */
static inline uint32_t pattern_colour(uint16_t step, int kind)
{
    uint8_t lo = (uint8_t)step, hi = (uint8_t)(step >> 8);
    uint8_t c = pattern_check(lo, hi);

    if (kind)
        return (uint32_t)(lo ^ 0xffu) << 16 | (uint32_t)(hi ^ 0xffu) << 8 | (uint32_t)(c ^ 0xa5u);
    return (uint32_t)lo << 16 | (uint32_t)hi << 8 | c;
}

/**
 * Read a pixel's colour as a step.
 *
 * Returns the kind of square (0 or 1) and stores the step in @step, or
 * returns -1 when the colour encodes no step.
 */
static inline int pattern_classify(uint8_t r, uint8_t g, uint8_t b, uint16_t *step)
{
    if (b == pattern_check(r, g)) {
        *step = (uint16_t)(r | g << 8);
        return 0;
    }
    if (b == (pattern_check(r ^ 0xffu, g ^ 0xffu) ^ 0xa5u)) {
        *step = (uint16_t)((r ^ 0xffu) | (g ^ 0xffu) << 8);
        return 1;
    }
    return -1;
}

/* The result of reading the pattern from a frame's samples. */
struct pattern_reading {
    int found;       /* 1 when a step had PATTERN_MIN_VOTES votes */
    uint16_t step;   /* the step with the most votes */
    unsigned votes;  /* its votes */
    unsigned others; /* votes for any other step: a torn frame has some */
};

/**
 * Read the step from a grid of samples.
 *
 * @rgb points at the first sample's colour bytes; samples are @pixel bytes
 * apart and rows @stride bytes apart, @w by @h of them. Green is always the
 * second byte; @order is 0 when red is the first and 1 when blue is, so a
 * caller with a padding byte first passes a pointer one byte on.
 */
static inline void pattern_read(const uint8_t *rgb, unsigned w, unsigned h, unsigned pixel,
                                unsigned stride, int order, struct pattern_reading *out)
{
    /* At most a few distinct steps appear in one frame. */
    enum { SLOTS = 8 };
    uint16_t steps[SLOTS];
    unsigned votes[SLOTS];
    unsigned used = 0, x, y, i, best = 0, total = 0;
    int ri = order ? 2 : 0, bi = order ? 0 : 2;

    for (y = 0; y < h; y++) {
        const uint8_t *row = rgb + (unsigned long)y * stride;
        for (x = 0; x + PATTERN_NEIGHBOUR < w; x++) {
            const uint8_t *p = row + (unsigned long)x * pixel;
            const uint8_t *q = p + (unsigned long)PATTERN_NEIGHBOUR * pixel;
            uint16_t s, t;
            int a = pattern_classify(p[ri], p[1], p[bi], &s);
            int b;

            if (a < 0)
                continue;
            b = pattern_classify(q[ri], q[1], q[bi], &t);
            if (b < 0 || b == a || s != t)
                continue;
            total++;
            for (i = 0; i < used && steps[i] != s; i++)
                ;
            if (i == used) {
                if (used == SLOTS)
                    continue;
                steps[used] = s;
                votes[used++] = 0;
            }
            votes[i]++;
        }
    }
    out->found = 0;
    out->step = 0;
    out->votes = 0;
    for (i = 0; i < used; i++)
        if (votes[i] > votes[best])
            best = i;
    if (used) {
        out->step = steps[best];
        out->votes = votes[best];
        out->found = votes[best] >= PATTERN_MIN_VOTES;
    }
    out->others = total - out->votes;
}

#endif
