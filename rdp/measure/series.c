/*
 * series.c: quantiles of measured values, and frames, intervals and freezes
 * from positions in time.
 */

#include "series.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Intervals longer than these, in milliseconds, are a freeze and a stop. */
#define FREEZE 250.0
#define STOP   1000.0

void series_add(struct series *s, double value)
{
    if (s->count == s->room) {
        size_t room = s->room ? s->room * 2 : 256;
        double *grown = realloc(s->value, room * sizeof(*grown));

        if (!grown) {
            s->broken = 1;
            return;
        }
        s->value = grown;
        s->room = room;
    }
    s->value[s->count++] = value;
}

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

double series_quantile(const struct series *s, double q)
{
    double *sorted;
    double value;
    size_t rank;

    if (s->count == 0)
        return 0.0;
    sorted = malloc(s->count * sizeof(*sorted));
    if (!sorted)
        return NAN;
    memcpy(sorted, s->value, s->count * sizeof(*sorted));
    qsort(sorted, s->count, sizeof(*sorted), by_value);
    rank = (size_t)ceil(q * (double)s->count);
    rank = rank < 1 ? 1 : rank;
    rank = rank > s->count ? s->count : rank;
    value = sorted[rank - 1];
    free(sorted);
    return value;
}

void series_free(struct series *s)
{
    free(s->value);
    memset(s, 0, sizeof(*s));
}

/** Add the time from one frame to the next, and what it counts as. */
static void gap_add(struct motion *m, int64_t from, int64_t to)
{
    double gap = (double)(to - from) / 1e6;

    series_add(&m->interval, gap);
    m->span += gap;
    if (gap > STOP)
        m->stops++;
    else if (gap > FREEZE)
        m->freezes++;
}

void motion_add(struct motion *m, const struct place *places, size_t count, long least,
                int64_t until)
{
    int64_t last;
    long at;
    size_t seen = 0;
    size_t i;

    if (count == 0)
        return;
    at = places[0].at;
    last = places[0].t;
    for (i = 1; i < count; i++) {
        if (labs(places[i].at - at) < least)
            continue;
        if (seen)
            gap_add(m, last, places[i].t);
        at = places[i].at;
        last = places[i].t;
        seen++;
    }
    m->frames += seen;
    if ((double)(until - last) / 1e6 > FREEZE)
        gap_add(m, last, until);
}
