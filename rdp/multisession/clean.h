/*
 * clean.h: leaving nothing of a session behind.
 */

#ifndef RDP_MULTISESSION_CLEAN_H
#define RDP_MULTISESSION_CLEAN_H

#include <pwd.h>

/** Take away every file system mounted under `dir`, whatever uses it. */
void clean_mounts(const char *dir);

/**
 * End the processes of this process's login session but this one: by SIGTERM,
 * and by SIGKILL those left after some seconds. Does nothing outside a
 * session's own scope.
 */
void clean_processes(void);

/** Remove the directory `dir` of the user's and all in it, as that user and
 * without entering another file system. */
void clean_directory(const struct passwd *pw, const char *dir);

#endif
