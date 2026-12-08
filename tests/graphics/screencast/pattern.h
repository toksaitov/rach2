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

/*
 * The position marks, which `pattern -m` draws over the pattern and which a
 * recording keeps through NV12 and H.264's loss, since each is read from the
 * mean luma of a large cell. Five marks of PATTERN_MARK_GRID by
 * PATTERN_MARK_GRID cells of PATTERN_MARK_CELL pixels sit PATTERN_MARK_INSET
 * from each corner and at the centre, each white or black by a code of its
 * own, on a grey border of PATTERN_MARK_BORDER. No code is the same as
 * another's or as any code turned or mirrored, by at least two cells, so a
 * flipped, cropped, scaled or rotated picture puts a wrong code, or none, in
 * some mark's place. The step is a bar of PATTERN_BAR_BITS bits centred
 * PATTERN_MARK_INSET below the top edge, the low bit leftmost: each bit a
 * cell of PATTERN_BAR_CELL pixels, white for 1, above a cell of its
 * complement, so that a bit is read only when the two cells disagree.
 */
#define PATTERN_MARK_CELL   32
#define PATTERN_MARK_GRID   3
#define PATTERN_MARK_SIZE   (PATTERN_MARK_CELL * PATTERN_MARK_GRID)
#define PATTERN_MARK_INSET  32
#define PATTERN_MARK_BORDER 16
#define PATTERN_MARKS       5
#define PATTERN_BAR_BITS    16
#define PATTERN_BAR_CELL    24
#define PATTERN_BAR_WIDTH   (PATTERN_BAR_BITS * PATTERN_BAR_CELL)

/* The least surface that holds the marks and the bar apart, borders and all. */
#define PATTERN_MARK_MIN_W \
    (2 * (PATTERN_MARK_INSET + PATTERN_MARK_SIZE + 2 * PATTERN_MARK_BORDER) + PATTERN_BAR_WIDTH)
#define PATTERN_MARK_MIN_H \
    (3 * PATTERN_MARK_SIZE + 4 * PATTERN_MARK_BORDER + 2 * PATTERN_MARK_INSET)

/* A cell is white when its mean luma is at least PATTERN_WHITE and black when
 * at most PATTERN_BLACK, in full range or in the limited range of video; a
 * bit's two cells must differ by PATTERN_BIT_GAP. */
#define PATTERN_WHITE   168
#define PATTERN_BLACK   88
#define PATTERN_BIT_GAP 64

/* The 0xRRGGBB colours of the marks. */
#define PATTERN_MARK_WHITE 0xffffffu
#define PATTERN_MARK_BLACK 0x000000u
#define PATTERN_MARK_GREY  0x808080u

/**
 * Give the code of mark @i: 0 top left, 1 top right, 2 bottom left, 3 bottom
 * right and 4 the centre. Bit 3 * ROW + COLUMN is set for a white cell.
 */
static inline unsigned pattern_mark_code(int i)
{
    static const unsigned short codes[PATTERN_MARKS] = {483, 125, 169, 83, 166};

    return codes[i];
}

/**
 * Give the top left corner of mark @i of a surface @w by @h in *@x and *@y.
 */
static inline void pattern_mark_origin(int i, unsigned w, unsigned h, unsigned *x, unsigned *y)
{
    unsigned right = w - PATTERN_MARK_INSET - PATTERN_MARK_SIZE;
    unsigned bottom = h - PATTERN_MARK_INSET - PATTERN_MARK_SIZE;

    *x = i == 4 ? (w - PATTERN_MARK_SIZE) / 2 : i & 1 ? right : PATTERN_MARK_INSET;
    *y = i == 4 ? (h - PATTERN_MARK_SIZE) / 2 : i & 2 ? bottom : PATTERN_MARK_INSET;
}

/** Give the left edge of the step's bar on a surface @w wide; its top is
 * PATTERN_MARK_INSET. */
static inline unsigned pattern_bar_left(unsigned w)
{
    return (w - PATTERN_BAR_WIDTH) / 2;
}

/**
 * Give the mean of the middle half, each way, of the square cell of @size
 * pixels at @x, @y of a plane of luma bytes @stride bytes a row.
 */
static inline unsigned pattern_cell_mean(const uint8_t *luma, unsigned stride, unsigned x,
                                         unsigned y, unsigned size)
{
    unsigned i, j, sum = 0, n = size / 2;

    for (j = 0; j < n; j++)
        for (i = 0; i < n; i++)
            sum += luma[(unsigned long)(y + size / 4 + j) * stride + x + size / 4 + i];
    return sum / (n * n);
}

/* What the marks of one frame read. */
struct pattern_marks {
    unsigned found; /* bit I set when mark I has its own code in its place */
    int step_found; /* 1 when every bit of the bar was read */
    uint16_t step;  /* the bar's step, when step_found */
};

/**
 * Read the marks and the step from a frame's luma plane, @w by @h bytes
 * @stride bytes a row, at the places pattern_mark_origin and
 * pattern_bar_left give for a surface of that size. A frame narrower or
 * shorter than the marks need, by up to a cell's quarter, still reads, as a
 * 1366-wide surface does in a recording 1364 wide; any other frame of the
 * wrong size reads no mark in its place.
 */
static inline void pattern_marks_read(const uint8_t *luma, unsigned w, unsigned h, unsigned stride,
                                      struct pattern_marks *out)
{
    unsigned x, y, cx, cy, mean, top, bottom, bar;
    unsigned code;
    int i, k, bad;

    out->found = 0;
    out->step_found = 0;
    out->step = 0;
    if (w < PATTERN_MARK_MIN_W || h < PATTERN_MARK_MIN_H)
        return;
    for (i = 0; i < PATTERN_MARKS; i++) {
        pattern_mark_origin(i, w, h, &x, &y);
        code = 0;
        bad = 0;
        for (k = 0; k < PATTERN_MARK_GRID * PATTERN_MARK_GRID; k++) {
            cx = x + (unsigned)(k % PATTERN_MARK_GRID) * PATTERN_MARK_CELL;
            cy = y + (unsigned)(k / PATTERN_MARK_GRID) * PATTERN_MARK_CELL;
            mean = pattern_cell_mean(luma, stride, cx, cy, PATTERN_MARK_CELL);
            if (mean >= PATTERN_WHITE)
                code |= 1u << k;
            else if (mean > PATTERN_BLACK)
                bad = 1;
        }
        if (!bad && code == pattern_mark_code(i))
            out->found |= 1u << i;
    }
    bar = pattern_bar_left(w);
    for (k = 0; k < PATTERN_BAR_BITS; k++) {
        cx = bar + (unsigned)k * PATTERN_BAR_CELL;
        top = pattern_cell_mean(luma, stride, cx, PATTERN_MARK_INSET, PATTERN_BAR_CELL);
        bottom = pattern_cell_mean(luma, stride, cx, PATTERN_MARK_INSET + PATTERN_BAR_CELL,
                                   PATTERN_BAR_CELL);
        if (top >= bottom + PATTERN_BIT_GAP)
            out->step |= (uint16_t)(1u << k);
        else if (bottom < top + PATTERN_BIT_GAP)
            return;
    }
    out->step_found = 1;
}

#endif
