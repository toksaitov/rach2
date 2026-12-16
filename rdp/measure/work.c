/*
 * work.c: the workloads: what each sends to the remote desktop, and what it
 * reads from the pictures that come back.
 */

#include "work.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MS  INT64_C(1000000)
#define SEC INT64_C(1000000000)

/* How long an input may go unanswered. */
#define PATIENCE (10 * SEC)

/* Fewer changed pixels than this are no answer. */
#define ANSWER 12

/* The share of an answer's pixels a correct picture shows. */
#define CORRECT 0.9

/* The similarity at which text counts as sharp. */
#define SHARP 0.99

/* The letters on a line before Enter. */
#define LINE 40

/* The distance between the markers of page.html, in pixels. */
#define PITCH 64

/* A position read again can differ by a pixel; this much is a move. */
#define MOVED 2

static double ms(int64_t from, int64_t to)
{
    return (double)(to - from) / 1e6;
}

/**
 * Wait for what follows an input sent since view_watch, first for a change
 * and then for rest, and take the shots. *rested is 0 when the area still
 * changed at the limit, so that the last shot is no answer at rest, and 1
 * otherwise. Returns NULL after a message.
 */
static struct shot *settle(struct view *v, int64_t quiet, size_t *count, int *rested)
{
    struct shot *shots;

    *rested = 1;
    if (view_change(v, PATIENCE) == 0 && view_rest(v, quiet, PATIENCE) > 0) {
        fprintf(stderr, "measure: rest: the area still changed after %d s\n",
                (int)(PATIENCE / SEC));
        *rested = 0;
    }
    shots = view_take(v, count);
    if (!shots)
        fprintf(stderr, "measure: the connection ended, its size changed or memory ran out\n");
    return shots;
}

/**
 * Count an input whose answer did not come to rest. Returns whether it is
 * one, which is then left out of every time, since its last picture says
 * nothing of what correct or sharp is.
 */
static int unsettled(int rested, struct result *r)
{
    r->asked++;
    if (!rested)
        r->unsettled++;
    return !rested;
}

/**
 * Time one answer. The first shot is the area before the input and the last
 * is the answer at rest, which says what correct is.
 */
static void answer_read(const struct shot *shots, size_t count, int rested, int64_t sent,
                        struct result *r)
{
    const struct plane *before = &shots[0].part[0];
    const struct plane *final = &shots[count - 1].part[0];
    struct area where;
    int shown = 0;
    size_t i;

    if (unsettled(rested, r))
        return;
    if (count < 2 || picture_changed(before, final, &where) < ANSWER)
        return;
    r->answered++;
    /* Whole blocks around the change, for the similarity. */
    where.w += where.x % 8 + 8;
    where.h += where.y % 8 + 8;
    where.x -= where.x % 8;
    where.y -= where.y % 8;
    for (i = 1; i < count; i++) {
        const struct plane *now = &shots[i].part[0];

        if (!shown && picture_share(before, final, now) >= CORRECT) {
            series_add(&r->answer, ms(sent, shots[i].t));
            shown = 1;
        }
        if (shown && picture_ssim(final, now, where) >= SHARP) {
            series_add(&r->sharp, ms(sent, shots[i].t));
            return;
        }
    }
}

/** Begin a measurement in the plan's area, at rest. Returns 0 or -1. */
static int begin(struct view *v, const struct plan *p)
{
    if (view_watch(v, &p->in, 1) != 0) {
        fprintf(stderr, "measure: area: %d,%d,%d,%d is outside the desktop\n", p->in.x, p->in.y,
                p->in.w, p->in.h);
        return -1;
    }
    return 0;
}

int work_point(struct view *view, const struct plan *plan, struct result *r)
{
    size_t i;

    for (i = 0; i < plan->count; i++) {
        struct shot *shots;
        size_t count;
        int64_t sent;
        int rested;

        if (begin(view, plan) != 0)
            return -1;
        /* Steps with no common factor, so that the places spread. */
        sent = view_move(view, plan->in.x + (int)((i + 1) * 197 % (size_t)plan->in.w),
                         plan->in.y + (int)((i + 1) * 131 % (size_t)plan->in.h));
        shots = settle(view, plan->quiet, &count, &rested);
        if (!shots)
            return -1;
        answer_read(shots, count, rested, sent, r);
        shots_free(shots, count);
    }
    return 0;
}

int work_type(struct view *view, const struct plan *plan, struct result *r)
{
    size_t i;

    for (i = 0; i < plan->count; i++) {
        struct shot *shots;
        size_t count;
        int64_t sent;
        int rested;

        if (i % LINE == 0) {
            if (begin(view, plan) != 0)
                return -1;
            view_key(view, '\n');
            shots = settle(view, plan->quiet, &count, &rested);
            if (!shots)
                return -1;
            shots_free(shots, count);
        }
        if (begin(view, plan) != 0)
            return -1;
        sent = view_key(view, (char)('a' + i * 7 % 26));
        shots = settle(view, plan->quiet, &count, &rested);
        if (!shots)
            return -1;
        answer_read(shots, count, rested, sent, r);
        shots_free(shots, count);
    }
    return 0;
}

/** Find a marker in the plan's area with the desktop at rest. */
static int marker_first(struct view *v, const struct plan *p, struct marker *m)
{
    struct shot *shots;
    size_t count;
    struct area all = {0, 0, p->in.w, p->in.h};
    int found;

    if (begin(v, p) != 0)
        return -1;
    view_rest(v, p->quiet, PATIENCE);
    shots = view_take(v, &count);
    found = shots ? marker_find(&shots[count - 1].part[0], all, 0, m) : -1;
    if (found != 0)
        fprintf(stderr, "measure: marker: none in the area; is the fixture shown at 100%%?\n");
    shots_free(shots, count);
    return found;
}

/** How far down page.html is scrolled, from any marker of its column. */
static int scrolled(const struct plane *p, const struct marker *column, long *at)
{
    struct area strip = {column->x - column->cell / 2, 0, column->cell, p->h};
    struct marker m;

    if (marker_find(p, strip, column->cell, &m) != 0)
        return -1;
    *at = (long)m.value * PITCH - m.y;
    return 0;
}

/**
 * Read one scroll: its first moved picture, the frames of its motion and,
 * from the picture that first stands at the end, the time to sharp text.
 */
static int scroll_read(const struct shot *shots, size_t count, int rested, int64_t sent,
                       const struct marker *column, const struct plan *plan, struct result *r)
{
    const struct plane *final = &shots[count - 1].part[0];
    struct area all = {0, 0, plan->in.w, plan->in.h};
    struct place *places;
    size_t seen = 0;
    size_t stop;
    size_t i;

    if (unsettled(rested, r))
        return 0;
    places = malloc(count * sizeof(*places));
    if (!places)
        return -1;
    for (i = 0; i < count; i++) {
        places[seen].t = shots[i].t;
        if (scrolled(&shots[i].part[0], column, &places[seen].at) == 0)
            seen++;
        else
            r->unread++;
    }
    for (i = 1; i < seen && labs(places[i].at - places[0].at) < MOVED; i++)
        continue;
    if (i < seen) {
        r->answered++;
        series_add(&r->answer, ms(sent, places[i].t));
        motion_add(&r->motion, places, seen, MOVED, 0, 0);
        for (stop = seen - 1; stop > 0 && labs(places[stop - 1].at - places[seen - 1].at) < MOVED;)
            stop--;
        for (i = 0; i < count; i++) {
            if (shots[i].t >= places[stop].t &&
                picture_ssim(final, &shots[i].part[0], all) >= SHARP) {
                series_add(&r->text, ms(places[stop].t, shots[i].t));
                break;
            }
        }
    }
    free(places);
    return 0;
}

int work_scroll(struct view *view, const struct plan *plan, struct result *r)
{
    int x = plan->in.x + plan->in.w / 2;
    int y = plan->in.y + plan->in.h / 2;
    struct marker column;
    size_t i;

    view_move(view, x, y);
    if (marker_first(view, plan, &column) != 0)
        return -1;
    for (i = 0; i < plan->count; i++) {
        struct shot *shots;
        size_t count;
        int64_t sent = 0;
        int k;
        int status;
        int rested;

        if (begin(view, plan) != 0)
            return -1;
        for (k = 0; k < plan->rate; k++) {
            int64_t t = view_wheel(view, x, y, i % 2 == 0);

            sent = k == 0 ? t : sent;
            view_until(view, sent + (k + 1) * SEC / plan->rate);
        }
        shots = settle(view, plan->quiet, &count, &rested);
        if (!shots)
            return -1;
        status = scroll_read(shots, count, rested, sent, &column, plan, r);
        shots_free(shots, count);
        if (status != 0)
            return -1;
    }
    return 0;
}

/** The pointer's path in one drag: where it was sent, and when. */
struct path {
    struct place *step;
    size_t count;
};

/**
 * Read one drag. A picture's lag is the time since the pointer first was
 * where the window now is; the window may stand a pixel or two short.
 */
static int drag_read(const struct shot *shots, size_t count, int rested, const struct path *path,
                     int cell, struct result *r)
{
    struct place *places;
    long end = path->step[path->count - 1].at;
    long way = end < 0 ? -1 : 1;
    long last = 0;
    int home = 0;
    size_t seen = 0;
    size_t k;
    size_t i;

    if (unsettled(rested, r))
        return 0;
    places = malloc(count * sizeof(*places));
    if (!places)
        return -1;
    for (i = 0; i < count; i++) {
        const struct plane *p = &shots[i].part[0];
        struct area row = {0, p->h / 2 - cell, p->w, 1};
        struct marker m;

        if (marker_find(p, row, cell, &m) != 0) {
            r->unread++;
            continue;
        }
        home = seen ? home : m.x;
        places[seen].t = shots[i].t;
        places[seen].at = m.x - home;
        if (labs(places[seen].at - last) >= MOVED) {
            if (last == 0) {
                r->answered++;
                series_add(&r->answer, ms(path->step[0].t, places[seen].t));
            }
            last = places[seen].at;
            for (k = 0; k < path->count && path->step[k].at * way < last * way - MOVED; k++)
                continue;
            if (k < path->count)
                series_add(&r->lag, ms(path->step[k].t, places[seen].t));
        }
        seen++;
    }
    motion_add(&r->motion, places, seen, MOVED, 0, 0);
    if (seen && labs(places[seen - 1].at - end) > r->miss)
        r->miss = (int)labs(places[seen - 1].at - end);
    free(places);
    return 0;
}

/**
 * Drag the window over `far` pixels in one second, at an even speed, and
 * release it. Fills in the path, relative to where the pointer began.
 */
static void drag_move(struct view *v, const struct plan *p, int from, int far, struct path *path)
{
    int64_t start = view_now();
    int k;

    path->count = 0;
    for (k = 1; k <= p->rate; k++) {
        int at = from + far * k / p->rate;
        struct place *step = &path->step[path->count++];

        step->t = view_move(v, at, p->grab_y);
        step->at = at - from;
        view_until(v, start + k * SEC / p->rate);
    }
}

int work_drag(struct view *view, const struct plan *plan, struct result *r)
{
    struct marker home;
    struct path path;
    struct area band;
    int far;
    size_t i;
    int status = 0;

    if (marker_first(view, plan, &home) != 0)
        return -1;
    /* A band around the marker's middle, over the area's whole width. */
    band.x = plan->in.x;
    band.w = plan->in.w;
    band.h = home.cell * 6;
    band.y = plan->in.y + home.y - home.cell * 2;
    far = plan->in.w - (home.x + home.cell * MARKER_CELLS) - 2 * home.cell;
    if (far < 100) {
        fprintf(stderr, "measure: drag: no room for the window to the right of its marker\n");
        return -1;
    }
    path.step = malloc((size_t)plan->rate * sizeof(*path.step));
    if (!path.step)
        return -1;
    for (i = 0; i < plan->count && status == 0; i++) {
        int right = i % 2 == 0;
        int from = plan->grab_x + (right ? 0 : far);
        struct shot *shots;
        size_t count;
        int rested;

        view_move(view, from, plan->grab_y);
        view_button(view, from, plan->grab_y, 1);
        view_until(view, view_now() + 200 * MS);
        if (view_watch(view, &band, 1) != 0) {
            fprintf(stderr, "measure: drag: the window is too near the area's edge\n");
            status = -1;
            break;
        }
        drag_move(view, plan, from, right ? far : -far, &path);
        shots = settle(view, plan->quiet, &count, &rested);
        view_button(view, from + (right ? far : -far), plan->grab_y, 0);
        status = shots ? drag_read(shots, count, rested, &path, home.cell, r) : -1;
        shots_free(shots, count);
    }
    free(path.step);
    return status;
}

/** The clip's number in a picture of one of its two markers, or -1. */
static int clip_number(const struct plane *p, int cell)
{
    struct area near = {0, 0, cell * 2, cell * 2};
    struct marker m;

    return marker_find(p, near, cell, &m) == 0 ? m.value : -1;
}

/**
 * Read the frames of the clip from the shots of its two markers, watched
 * from the first shot until the time `until`. Shots whose markers cannot be
 * read count as time with no new frame.
 */
static int video_read(const struct shot *shots, size_t count, int cell, int64_t until,
                      struct result *r)
{
    struct place *places = malloc(count * sizeof(*places));
    size_t seen = 0;
    size_t i;

    if (!places)
        return -1;
    for (i = 0; i < count; i++) {
        int top = clip_number(&shots[i].part[0], cell);
        int bottom = clip_number(&shots[i].part[1], cell);

        if (top < 0 || bottom < 0) {
            r->unread++;
            continue;
        }
        if (top != bottom) {
            r->torn++;
            continue;
        }
        if (seen) {
            int ahead = clip_ahead((int)places[seen - 1].at, top);

            if (ahead == 0)
                continue;
            if (ahead > 1)
                r->skipped += (size_t)(ahead - 1);
        }
        places[seen].t = shots[i].t;
        places[seen].at = top;
        seen++;
    }
    motion_add(&r->motion, places, seen, 1, count ? shots[0].t : until, until);
    free(places);
    return 0;
}

/**
 * Find the clip's two markers in the area as it is now. The clip never
 * rests, so the picture is taken as it comes. Returns 0, 1 when they are not
 * there, or -1 after a message.
 */
static int clip_find(struct view *v, const struct plan *p, struct marker *top,
                     struct marker *bottom)
{
    struct area rest = {0, 0, p->in.w, p->in.h};
    struct shot *shots;
    size_t count;
    int found;

    if (begin(v, p) != 0)
        return -1;
    shots = view_take(v, &count);
    if (!shots) {
        fprintf(stderr, "measure: video: the connection ended\n");
        return -1;
    }
    found = marker_find(&shots[0].part[0], rest, 0, top);
    if (found == 0) {
        rest.y = top->y + top->cell * (MARKER_TALL + 2);
        rest.h = p->in.h - rest.y;
        found = marker_find(&shots[0].part[0], rest, top->cell, bottom);
    }
    shots_free(shots, count);
    return found == 0 ? 0 : 1;
}

int work_video(struct view *view, const struct plan *plan, struct result *r)
{
    int64_t limit = view_now() + PATIENCE;
    struct marker top;
    struct marker bottom;
    struct area strips[2];
    struct shot *shots;
    size_t count;
    int status;

    /* A server's first picture may be an old one. */
    while ((status = clip_find(view, plan, &top, &bottom)) > 0 && view_now() < limit)
        view_until(view, view_now() + 250 * MS);
    if (status > 0)
        fprintf(stderr, "measure: video: the clip's two markers are not in the area\n");
    if (status != 0)
        return -1;
    strips[0].x = plan->in.x + top.x - top.cell / 2;
    strips[0].y = plan->in.y + top.y - top.cell / 2;
    strips[0].w = top.cell * (MARKER_CELLS + 1);
    strips[0].h = top.cell * (MARKER_TALL + 1);
    strips[1] = strips[0];
    strips[1].y = plan->in.y + bottom.y - bottom.cell / 2;
    if (view_watch(view, strips, 2) != 0)
        return -1;
    view_until(view, view_now() + (int64_t)(plan->seconds * 1e9));
    shots = view_take(view, &count);
    if (!shots)
        return -1;
    status = video_read(shots, count, top.cell, view_now(), r);
    shots_free(shots, count);
    return status;
}

void result_free(struct result *r)
{
    series_free(&r->answer);
    series_free(&r->sharp);
    series_free(&r->text);
    series_free(&r->lag);
    series_free(&r->motion.interval);
}
