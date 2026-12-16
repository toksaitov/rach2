/*
 * start.h: the session's care of rdp-files, which shows the files of the
 * client that is connected and ends with its connection.
 */

#ifndef RDP_REDIRECT_START_H
#define RDP_REDIRECT_START_H

#include <sys/types.h>

struct rdp_files {
    pid_t pid; /* the one that runs, or 0 */
    int next;  /* the socket of the connection it is to serve after it, or -1 */
};

/** Begin with none. */
void rdp_files_init(struct rdp_files *f);

/** Serve the connection at the other end of `sock`, which is taken. */
void rdp_files_give(struct rdp_files *f, int sock);

/** Reap it when a child ended. */
void rdp_files_reap(struct rdp_files *f);

/** End it and wait until what it showed is gone. */
void rdp_files_stop(struct rdp_files *f);

#endif
