/*
 * series.h: lists of measured values, their quantiles, and the motion that a
 * list of positions in time shows.
 */

#ifndef RDP_MEASURE_SERIES_H
#define RDP_MEASURE_SERIES_H

#include <stddef.h>
#include <stdint.h>

/** Values in the order they were measured. All zero is an empty one. */
struct series {
    double *value;
    size_t count;
    size_t room;
    int broken; /* a value was lost for want of memory */
};

/** Add a value. */
void series_add(struct series *s, double value);

/**
 * The value below or at which the share `q` of the values lie, by the
 * nearest rank, so that it is always a value that was measured. 0 when the
 * series is empty.
 */
double series_quantile(const struct series *s, double q);

/** Free the values. */
void series_free(struct series *s);

/** Where something stood in one picture. */
struct place {
    int64_t t;
    long at;
};

/** The motion seen in a list of pictures. Times are milliseconds. */
struct motion {
    size_t frames;          /* pictures in which the position was new */
    double span;            /* the time from the first of them to the last */
    struct series interval; /* the time from each to the next */
    size_t freezes;         /* intervals over 250 ms and up to a second */
    size_t stops;           /* intervals over a second */
};

/**
 * Add the motion in places[0..count) to *m, where a position is new when it
 * is at least `least` away from the last new one. The first place counts as
 * the position before the motion. When the motion went on until the time
 * `until`, a freeze that lasted to its end counts too; 0 when it ended with
 * the last place.
 */
void motion_add(struct motion *m, const struct place *places, size_t count, long least,
                int64_t until);

#endif
