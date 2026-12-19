/*
 * become.h: the last step of starting a user's session, which rdpd takes
 * itself or leaves to rdp-login.
 */

#ifndef RDP_MULTISESSION_BECOME_H
#define RDP_MULTISESSION_BECOME_H

#include <pwd.h>

/** Close every descriptor from `low` up, in a child before exec. */
void rdp_close_from(int low);

/**
 * In the child of a new session: become the user for good, with `lfd`, the
 * session's listening socket, on 3, and run `program`, rdp-session, for
 * `desktop`. Its environment is `runtime` as the runtime directory, what
 * every login has, the caller's XKB_DEFAULT_* variables, the system's
 * keyboards, its RDP_RENDER_NODE, and those of `more`, which may be NULL,
 * that are not among them. Does not return.
 */
void rdp_session_become(const struct passwd *pw, int lfd, const char *runtime, const char *program,
                        const char *desktop, char **more) __attribute__((noreturn));

#endif
