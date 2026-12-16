/*
 * view.h: a remote desktop as its user has it: a picture that changes, a
 * keyboard and a pointer. rdp-measure reads and drives any desktop through
 * it; view.c is an RDP client built on FreeRDP.
 */

#ifndef RDP_MEASURE_VIEW_H
#define RDP_MEASURE_VIEW_H

#include "picture.h"

#include <stddef.h>
#include <stdint.h>

/** The most areas of the desktop watched at once. */
#define VIEW_AREAS 2

/**
 * The watched areas as one update left them. `t` is CLOCK_MONOTONIC in
 * nanoseconds, when the client had decoded the update and could show it.
 */
struct shot {
    int64_t t;
    struct plane part[VIEW_AREAS];
    uint8_t *pixels; /* what the parts point into */
};

/** What carried the pictures of a connection. */
struct view_codec {
    const char *name;
    unsigned long pictures;
};

#define VIEW_CODECS 16

/** The facts of a connection for the record. It holds no name or address. */
struct view_facts {
    int width;
    int height;
    const char *client;
    const char *transport;
    unsigned long long bytes_in;
    unsigned long long bytes_out;
    int ncodecs;
    struct view_codec codec[VIEW_CODECS];
};

struct view;

/** CLOCK_MONOTONIC in nanoseconds, the clock of every time here. */
int64_t view_now(void);

/**
 * Connect with FreeRDP's own options in argv[1] and on, and wait for the
 * first picture. A password that the options leave out is asked for on the
 * terminal. Returns the view, or NULL after a message on stderr.
 */
struct view *view_open(int argc, char **argv);

/** Disconnect and free the view. */
void view_close(struct view *view);

/** Fill in the facts as they stand. */
void view_facts(struct view *view, struct view_facts *facts);

/**
 * Begin to keep a shot of the areas at every update that changes them. The
 * first shot is the areas as they are now. Forgets the shots kept before.
 * Returns 0, or -1 when an area is outside the desktop.
 */
int view_watch(struct view *view, const struct area *areas, int count);

/**
 * Wait until the watched areas have changed since view_watch. Returns 0, 1
 * when they have not within `limit` nanoseconds, or -1 when the connection
 * has ended.
 */
int view_change(struct view *view, int64_t limit);

/**
 * Wait until the watched areas have not changed for `quiet` nanoseconds,
 * counted from this call at the earliest, or until `limit` has passed.
 * Returns 0 at rest, 1 at the limit, or -1 when the connection has ended.
 */
int view_rest(struct view *view, int64_t quiet, int64_t limit);

/** Wait until the time `t`. Returns 0, or -1 when the connection has ended. */
int view_until(struct view *view, int64_t t);

/**
 * Stop watching and hand over the shots, oldest first. The caller frees them
 * with shots_free. Returns NULL when some are missing, because the connection
 * ended, the desktop's size changed or memory ran out.
 */
struct shot *view_take(struct view *view, size_t *count);

/** Free what view_take returned. */
void shots_free(struct shot *shots, size_t count);

/*
 * Input. Each call returns the time just before the event was sent, or -1
 * when it could not be sent.
 */

/** Press and release a key: 'a' to 'z', or '\n' for Enter. */
int64_t view_key(struct view *view, char key);

/** Move the pointer. */
int64_t view_move(struct view *view, int x, int y);

/** Press the left button, or release it. */
int64_t view_button(struct view *view, int x, int y, int down);

/** Turn the wheel by one notch over a point, towards the user when down. */
int64_t view_wheel(struct view *view, int x, int y, int down);

/**
 * The desktop in colour, three bytes a pixel, red first, rows without gaps.
 * The caller frees it. NULL when memory ran out.
 */
uint8_t *view_colour(struct view *view, int *width, int *height);

#endif
