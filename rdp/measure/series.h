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
    size_t steps;           /* of them, those that came inside `span` */
    double span;            /* the time the motion was watched */
    struct series interval; /* the time from each new picture to the next */
    size_t freezes;         /* times with no new picture, over 250 ms and up to a second */
    size_t stops;           /* times with no new picture over a second */
};

/**
 * Add the motion in places[0..count) to *m, where a position is new when it
 * is at least `least` away from the last new one. The first place counts as
 * the position before the motion. With `until` 0 the motion is watched from
 * its first new picture to its last, since the wait before the first is the
 * input's delay, and `from` is not used. Otherwise it is watched from the time
 * `from`, at or before the first place, to the time `until`, and the times
 * with no new picture before the first and after the last count as freezes
 * too; neither is an interval between two pictures. With no place at all the
 * whole of that time is one. The rate of new pictures is steps / span.
 */
void motion_add(struct motion *m, const struct place *places, size_t count, long least,
                int64_t from, int64_t until);

#endif
