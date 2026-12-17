/*
 * probe.h: what the parts of rdp-probe share.
 */

#ifndef RDP_PROBE_H
#define RDP_PROBE_H

#include <stdint.h>

#include <freerdp/client/cliprdr.h>
#include <freerdp/freerdp.h>

/* rdp-probe.c */

/** Report a failed check and exit 1. */
void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));

/**
 * Serve the connection until `done` says so or `ms` pass. Returns 1 when
 * done, 0 at the time, -1 when the connection ended.
 */
int pump(int (*done)(const void *), const void *arg, uint64_t ms);

/** The time a check gives what it waits for: argument `i`, or ever with -p. */
uint64_t limit(char **w, int n, int i);

/* probe-clip.c */

/** The clipboard's channel connected, or went when `clip` is NULL. */
void clip_channel(CliprdrClientContext *clip);

/** Set the client's clipboard text before announcing its formats. */
void clip_text(const char *value);

void cmd_clip(char **w, int n);
void cmd_clip_image(char **w, int n);
void cmd_clip_files(char **w, int n);
void cmd_clip_read(char **w, int n);
void cmd_expect_clip(char **w, int n);
void cmd_expect_image(char **w, int n);
void cmd_expect_offer(char **w, int n);
void cmd_expect_refusal(char **w, int n);
void cmd_paste_files(char **w, int n);

#endif
