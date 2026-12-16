/*
 * work.h: the workloads of rdp-measure and what each measures.
 */

#ifndef RDP_MEASURE_WORK_H
#define RDP_MEASURE_WORK_H

#include "series.h"
#include "view.h"

/** How a workload is to run. */
struct plan {
    size_t count;     /* observations: keys, moves, scrolls or drags */
    struct area in;   /* the part of the desktop it works in */
    int grab_x;       /* drag: where the window is taken hold of */
    int grab_y;
    int64_t quiet;    /* ns without a change that count as rest */
    double seconds;   /* video: how long to watch */
    int rate;         /* scroll: notches a second; drag: moves a second */
};

/** What a workload measured. Times are milliseconds. */
struct result {
    size_t asked;         /* inputs that should have had an answer */
    size_t answered;      /* those that had one */
    size_t unsettled;     /* those whose picture still changed at the limit, left out */
    struct series answer; /* from an input to its first correct picture */
    struct series sharp;  /* from that input until the answer's text is sharp */
    struct series text;   /* from the end of a motion until the text is sharp */
    struct series lag;    /* how far the window is behind the pointer */
    struct motion motion;
    size_t skipped; /* video: frames never shown */
    size_t torn;    /* video: pictures with two frames in them */
    size_t unread;  /* pictures in which the marker could not be read */
    int miss;       /* drag: the most a window ended away from its place */
};

/** A workload's function. Returns 0, or -1 after a message on stderr. */
typedef int work_fn(struct view *view, const struct plan *plan, struct result *r);

/** Move the pointer about and time what follows it. */
work_fn work_point;

/** Type letters, with Enter at each line's end, and time each letter. */
work_fn work_type;

/** Scroll page.html down and up with the wheel. */
work_fn work_scroll;

/** Drag page.html's window from side to side by its title bar. */
work_fn work_drag;

/** Watch the clip that clip.c draws. */
work_fn work_video;

/** Free what a workload measured. */
void result_free(struct result *r);

#endif
