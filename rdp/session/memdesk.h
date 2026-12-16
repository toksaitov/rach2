/*
 * memdesk.h: the desktop drawn in memory: a page of text the user types,
 * marks the pointer's clicks leave, a clipboard and a tone, which outlive
 * every connection as a real desktop's windows do.
 */

#ifndef RDP_SESSION_MEMDESK_H
#define RDP_SESSION_MEMDESK_H

#include <stdint.h>

#include "capture.h"

struct memdesk;

/* What memdesk_events() reports, as bits. */
#define MEMDESK_COPIED 0x1 /* the desktop's clipboard has new text to offer */
#define MEMDESK_LOGOUT 0x2 /* the user logged out */
#define MEMDESK_TONE   0x4 /* the tone started or stopped */

/**
 * Make a desktop that draws on the memory source `cap`, with the packed
 * Unifont at `font`, or boxes for characters when it cannot be read, and
 * that records its state for the tests under `statedir`, when not NULL.
 * Returns NULL when out of memory.
 */
struct memdesk *memdesk_new(struct rdp_capture *cap, const char *font, const char *statedir,
                            const char *user);

void memdesk_free(struct memdesk *d);

/** Type in the xkb layout `layout` from now on. */
void memdesk_set_layout(struct memdesk *d, const char *layout);

/** A key, by its Linux key code, pressed or released. */
void memdesk_key(struct memdesk *d, unsigned key, int down);

/**
 * A character typed by its code, a UTF-16 unit: the two halves of a
 * surrogate pair, one after the other, are one character.
 */
void memdesk_char(struct memdesk *d, uint32_t code);

/** The pointer at (x, y) with `buttons` held, RDP_BUTTON_*, and the wheel. */
void memdesk_pointer(struct memdesk *d, int32_t x, int32_t y, uint32_t buttons, int32_t wheel);

/** Let go of every key and button held, as when the client leaves. */
void memdesk_reset_input(struct memdesk *d);

/** The client's lock keys, RDP_LOCK_*. */
void memdesk_locks(struct memdesk *d, uint32_t locks);

/**
 * Change the size to the client's and draw again; the scale, in percent, is
 * recorded but the page is drawn at one size. Returns 0 or -errno.
 */
int memdesk_resize(struct memdesk *d, uint32_t width, uint32_t height, uint32_t scale);

/** Set the desktop's clipboard to text from the client, UTF-8. */
void memdesk_paste_source(struct memdesk *d, const char *text, size_t len);

/** The desktop's clipboard, UTF-8, and its length. */
const char *memdesk_clipboard(struct memdesk *d, size_t *len);

/** Count `bytes` more of the client's microphone, which the state records. */
void memdesk_microphone(struct memdesk *d, size_t bytes);

/** Whether the tone plays. */
int memdesk_tone(const struct memdesk *d);

/** What happened since the last call, MEMDESK_* bits. */
int memdesk_events(struct memdesk *d);

#endif
