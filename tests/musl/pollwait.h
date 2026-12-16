/* Observe a probe process sleeping in poll. */
#ifndef TESTS_MUSL_POLLWAIT_H
#define TESTS_MUSL_POLLWAIT_H

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/** Read process `pid`'s wait channel. Returns 1 for a poll sleep, 0 for
 * another state, or -1 when the channel could not be read. */
static int asleep_in_poll(pid_t pid)
{
    char path[64], name[128];
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/wchan", (int)pid);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    n = read(fd, name, sizeof(name) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    name[n] = '\0';
    return strstr(name, "poll") != NULL;
}

#endif
