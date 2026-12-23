/* A test without sockets: fd.c's copy of a table asks for a socket's reference
 * (rach2/sys/network/socket/socket.h), and no descriptor here is one. */
#include "network/socket/socket.h"

/** Stop the test: no row has a socket. */
void socket_ref(struct socket *sock)
{
    if (sock) {
        __builtin_trap();
    }
}
