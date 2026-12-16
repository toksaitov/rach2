/*
 * proto.c: sending and receiving the messages of proto.h over a sequenced
 * packet socket, with the descriptors they carry.
 */

#define _GNU_SOURCE /* MSG_CMSG_CLOEXEC */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "proto.h"

/** Send one packet: the header, the body in two parts, and `nfds` descriptors. */
static int send_packet(int sock, const struct rdp_msg_hdr *hdr, const void *head, size_t hlen,
                       const void *body, size_t len, const int *fds, int nfds)
{
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int) * RDP_MSG_MAX_FDS)];
    } control;
    struct iovec iov[3];
    struct msghdr mh;
    ssize_t n;

    memset(&mh, 0, sizeof(mh));
    iov[0].iov_base = (void *)hdr;
    iov[0].iov_len = sizeof(*hdr);
    iov[1].iov_base = (void *)head;
    iov[1].iov_len = hlen;
    iov[2].iov_base = (void *)body;
    iov[2].iov_len = len;
    mh.msg_iov = iov;
    mh.msg_iovlen = 3;
    if (nfds > 0) {
        struct cmsghdr *cm;

        memset(&control, 0, sizeof(control));
        mh.msg_control = control.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)nfds);
        cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * (size_t)nfds);
    }
    do
        n = sendmsg(sock, &mh, MSG_NOSIGNAL);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return -errno;
    if ((size_t)n != sizeof(*hdr) + hlen + len)
        return -EMSGSIZE;
    return 0;
}

/** Send a message, in pieces when its body is long. */
int rdp_msg_send(int sock, uint32_t type, const void *body, size_t len, const int *fds, int nfds)
{
    const uint8_t *p = body;
    struct rdp_msg_hdr hdr;

    if (nfds < 0 || nfds > RDP_MSG_MAX_FDS)
        return -EINVAL;
    do {
        size_t piece = len > RDP_MSG_MAX_BODY ? RDP_MSG_MAX_BODY : len;
        int err;

        hdr.type = type;
        hdr.flags = piece < len ? RDP_MSG_MORE : 0;
        hdr.len = (uint32_t)piece;
        hdr.nfds = (uint32_t)nfds;
        err = send_packet(sock, &hdr, NULL, 0, p, piece, fds, nfds);
        if (err)
            return err;
        p += piece;
        len -= piece;
        nfds = 0;
    } while (len > 0);
    return 0;
}

/** Send a message whose body begins with `head`, in pieces when it is long. */
int rdp_msg_send_head(int sock, uint32_t type, uint32_t flags, const void *head, size_t hlen,
                      const void *body, size_t len)
{
    const uint8_t *p = body;
    struct rdp_msg_hdr hdr;

    if (hlen > RDP_MSG_MAX_BODY)
        return -EINVAL;
    do {
        size_t piece = len > RDP_MSG_MAX_BODY - hlen ? RDP_MSG_MAX_BODY - hlen : len;
        int err;

        hdr.type = type;
        hdr.flags = piece < len ? RDP_MSG_MORE : flags;
        hdr.len = (uint32_t)(hlen + piece);
        hdr.nfds = 0;
        err = send_packet(sock, &hdr, head, hlen, p, piece, NULL, 0);
        if (err)
            return err;
        p += piece;
        len -= piece;
        hlen = 0;
    } while (len > 0);
    return 0;
}

/** Close every descriptor of a control message, as when it is refused. */
static void close_passed(struct msghdr *mh)
{
    struct cmsghdr *cm;

    for (cm = CMSG_FIRSTHDR(mh); cm; cm = CMSG_NXTHDR(mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t n = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            int fd;
            size_t i;

            for (i = 0; i < n; i++) {
                memcpy(&fd, CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
                close(fd);
            }
        }
    }
}

/** Receive a message, checking its header against what came. */
int rdp_msg_recv(int sock, struct rdp_msg *msg)
{
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int) * RDP_MSG_MAX_FDS)];
    } control;
    struct iovec iov[2];
    struct msghdr mh;
    struct cmsghdr *cm;
    ssize_t n;
    int i, got = 0;

    memset(&mh, 0, sizeof(mh));
    iov[0].iov_base = &msg->hdr;
    iov[0].iov_len = sizeof(msg->hdr);
    iov[1].iov_base = msg->body;
    iov[1].iov_len = sizeof(msg->body);
    mh.msg_iov = iov;
    mh.msg_iovlen = 2;
    mh.msg_control = control.buf;
    mh.msg_controllen = sizeof(control.buf);
    for (i = 0; i < RDP_MSG_MAX_FDS; i++)
        msg->fds[i] = -1;
    do
        n = recvmsg(sock, &mh, MSG_CMSG_CLOEXEC);
    while (n < 0 && errno == EINTR);
    if (n < 0)
        return errno == EWOULDBLOCK ? -EAGAIN : -errno;
    if (n == 0)
        return 0;
    if ((mh.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || (size_t)n < sizeof(msg->hdr) ||
        msg->hdr.len != (size_t)n - sizeof(msg->hdr) || msg->hdr.nfds > RDP_MSG_MAX_FDS) {
        close_passed(&mh);
        return -EPROTO;
    }
    for (cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
            continue;
        n = (ssize_t)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (i = 0; i < n; i++) {
            int fd;

            memcpy(&fd, CMSG_DATA(cm) + (size_t)i * sizeof(int), sizeof(int));
            if (got < RDP_MSG_MAX_FDS)
                msg->fds[got++] = fd;
            else
                close(fd);
        }
    }
    if ((uint32_t)got != msg->hdr.nfds) {
        rdp_msg_close_fds(msg);
        return -EPROTO;
    }
    if (msg->hdr.len < sizeof(msg->body))
        memset(msg->body + msg->hdr.len, 0, sizeof(msg->body) - msg->hdr.len);
    return 1;
}

/** Close a message's descriptors and forget them. */
void rdp_msg_close_fds(struct rdp_msg *msg)
{
    int i;

    for (i = 0; i < RDP_MSG_MAX_FDS; i++) {
        if (msg->fds[i] >= 0)
            close(msg->fds[i]);
        msg->fds[i] = -1;
    }
}

/** Whether the body holds a structure of `size` bytes. */
int rdp_msg_fits(const struct rdp_msg *msg, size_t size)
{
    return msg->hdr.len >= size && size <= sizeof(msg->body);
}

/** Append a piece of a long body. */
int rdp_msg_gather(struct rdp_msg_buf *buf, const struct rdp_msg *msg)
{
    size_t need = buf->len + msg->hdr.len;

    if (buf->over || need > buf->max) {
        buf->over = msg->hdr.flags & RDP_MSG_MORE;
        return buf->over ? 0 : -E2BIG;
    }
    if (msg->hdr.len) {
        uint8_t *p = realloc(buf->data, need ? need : 1);

        if (!p)
            return -ENOMEM;
        buf->data = p;
        memcpy(buf->data + buf->len, msg->body, msg->hdr.len);
        buf->len = need;
    }
    return (msg->hdr.flags & RDP_MSG_MORE) ? 0 : 1;
}

/** Free and empty a gathered body. */
void rdp_msg_buf_reset(struct rdp_msg_buf *buf)
{
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->over = 0;
}
