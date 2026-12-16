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

/** Add a time with no new picture to the span, and count it as a freeze. */
static void still_add(struct motion *m, int64_t from, int64_t to)
{
    double still = (double)(to - from) / 1e6;

    m->span += still;
    if (still > STOP)
        m->stops++;
    else if (still > FREEZE)
        m->freezes++;
}

void motion_add(struct motion *m, const struct place *places, size_t count, long least,
                int64_t from, int64_t until)
{
    int64_t last;
    long at;
    size_t seen = 0;
    size_t i;

    if (count == 0) {
        if (until > from)
            still_add(m, from, until);
        return;
    }
    at = places[0].at;
    last = until && from < places[0].t ? from : places[0].t;
    for (i = 1; i < count; i++) {
        if (labs(places[i].at - at) < least)
            continue;
        if (seen)
            series_add(&m->interval, (double)(places[i].t - last) / 1e6);
        if (seen || until)
            still_add(m, last, places[i].t);
        at = places[i].at;
        last = places[i].t;
        seen++;
    }
    m->frames += seen;
    m->steps += until ? seen : seen ? seen - 1 : 0;
    if (until > last)
        still_add(m, last, until);
}
