/*
 * redirect.c: the connection's side of the client's files. It gives the
 * session a socket for rdp-files, answers what rdp-files asks of the drives
 * the client shares ([MS-RDPEFS]), and passes what it asks of copied files to
 * the clipboard.
 *
 * FreeRDP's drive channel runs a thread of its own, from which the answers
 * come, while the questions are put to it on the connection's thread. Nothing
 * here waits for the client: each question is a record that its answer finds.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <freerdp/channels/rdpdr.h>
#include <winpr/file.h>
#include <winpr/nt.h>
#include <winpr/string.h>
#include <winpr/synch.h>

#include "conn.h"

/* Between 1601, from which Windows counts in units of 100 ns, and 1970. */
#define EPOCH_100NS 116444736000000000LL
/* The questions that may wait for the client. */
#define MAX_ASKS    256
/* The longest that a directory's entries are held back, so that rdp-files
 * knows that the client still lists it. */
#define HOLD_NS     2000000000ULL

/** A question of rdp-files' that the client has yet to answer. */
struct drive_ask {
    struct drive_ask *next;
    uint32_t id;
    uint32_t size; /* the most that a read may bring */

    /* A listing. */
    uint32_t drive;
    char *path;
    uint8_t *list; /* a directory's entries so far, a message's worth */
    size_t used;
    uint64_t count;   /* the entries the client named, but . and .. */
    int any;          /* the directory had one, . or .. too */
    int probe;        /* it had none: the path is being opened, */
    int closing;      /* and was, and is being closed again */
    uint64_t sent_ns; /* when the last message of them went */
};

/**
 * Nanoseconds since 1970 of a Windows file time, or INT64_MIN for none and for
 * one that nanoseconds since 1970 cannot hold, before 1678 or after 2262. The
 * file time of 1970 itself is 0.
 */
int64_t files_time(uint64_t filetime)
{
    int64_t since;

    if (!filetime || filetime > (uint64_t)INT64_MAX)
        return INT64_MIN;
    since = (int64_t)filetime - EPOCH_100NS;
    if (since > INT64_MAX / 100 || since < INT64_MIN / 100)
        return INT64_MIN;
    return since * 100;
}

/** The Windows file time of nanoseconds since 1970. */
uint64_t files_filetime(int64_t ns)
{
    return (uint64_t)(ns / 100 + EPOCH_100NS);
}

/** Send rdp-files a message from any thread. Returns 0 or -errno. */
int files_send(struct conn *c, uint32_t type, uint32_t flags, const void *head, size_t hlen,
               const void *body, size_t len)
{
    int sock = __atomic_load_n(&c->files.sock, __ATOMIC_SEQ_CST);

    return sock < 0 ? -ENOTCONN : rdp_msg_send_head(sock, type, flags, head, hlen, body, len);
}

/** Send an answer whose data may be one of several messages'. */
static void send_reply(struct conn *c, uint32_t flags, const struct rdp_file_reply *r,
                       const void *data, size_t len)
{
    (void)files_send(c, RDP_FILE_REPLY, flags, r, sizeof(*r), data, len);
}

/** Answer question `id` of rdp-files. */
void files_reply(struct conn *c, uint32_t id, int error, uint64_t value, uint64_t other,
                 const void *data, size_t len)
{
    struct rdp_file_reply r = {.id = id, .error = error, .value = value, .other = other};

    send_reply(c, 0, &r, data, len);
}

/**
 * Write an entry of a list at `out`. Returns the bytes it took, or 0 when it
 * does not fit in `room`.
 */
size_t files_put_entry(uint8_t *out, size_t room, uint64_t size, int64_t mtime_ns, int dir,
                       int readonly, const char *path)
{
    struct rdp_file_entry e;
    size_t len = strlen(path), all = RDP_FILE_ENTRY_SIZE(len);

    if (all > room)
        return 0;
    memset(&e, 0, sizeof(e));
    e.size = size;
    e.mtime_ns = mtime_ns;
    e.dir = dir != 0;
    e.readonly = readonly != 0;
    e.len = (uint32_t)len;
    memset(out, 0, all);
    memcpy(out, &e, sizeof(e));
    memcpy(out + sizeof(e), path, len);
    return all;
}

/** The errno that says what a client's status does. */
static int status_errno(UINT32 status)
{
    switch (status) {
    case (UINT32)STATUS_SUCCESS:
    case (UINT32)STATUS_END_OF_FILE:
        return 0;
    case (UINT32)STATUS_NO_SUCH_FILE:
    case (UINT32)STATUS_OBJECT_NAME_NOT_FOUND:
    case (UINT32)STATUS_OBJECT_PATH_NOT_FOUND:
        return ENOENT;
    case (UINT32)STATUS_OBJECT_NAME_COLLISION:
        return EEXIST;
    case (UINT32)STATUS_OBJECT_NAME_INVALID:
        return EINVAL;
    case (UINT32)STATUS_ACCESS_DENIED:
    case (UINT32)STATUS_CANNOT_DELETE:
        return EACCES;
    case (UINT32)STATUS_MEDIA_WRITE_PROTECTED:
        return EROFS;
    case (UINT32)STATUS_SHARING_VIOLATION:
    case (UINT32)STATUS_DELETE_PENDING:
        return EBUSY;
    case (UINT32)STATUS_DIRECTORY_NOT_EMPTY:
        return ENOTEMPTY;
    case (UINT32)STATUS_NOT_A_DIRECTORY:
        return ENOTDIR;
    case (UINT32)STATUS_FILE_IS_A_DIRECTORY:
        return EISDIR;
    case (UINT32)STATUS_DISK_FULL:
        return ENOSPC;
    case (UINT32)STATUS_NOT_SUPPORTED:
        return EOPNOTSUPP;
    default:
        return EIO;
    }
}

/** Take a question off the list and free it. */
static void end_ask(struct conn *c, struct drive_ask *a)
{
    struct drive_ask **p;

    pthread_mutex_lock(&c->files.lock);
    for (p = &c->files.asks; *p && *p != a; p = &(*p)->next)
        ;
    if (*p)
        *p = a->next;
    pthread_mutex_unlock(&c->files.lock);
    free(a->path);
    free(a->list);
    free(a);
}

/** Answer a question that the client has answered. */
static void finish(struct conn *c, struct drive_ask *a, UINT32 status, uint64_t value,
                   uint64_t other)
{
    files_reply(c, a->id, status_errno(status), value, other, NULL, 0);
    end_ask(c, a);
}

/** The completion of what has no result but its status. */
static void on_done(RdpdrServerContext *ctx, void *data, UINT32 status)
{
    struct drive_ask *a = data;

    /* The close of a listing's open answers nobody. */
    if (a->closing)
        end_ask(ctx->data, a);
    else
        finish(ctx->data, data, status, 0, 0);
}

/** Send the end of a listing, which says how many entries the client named,
 * or its error, and forget it. */
static void end_listing(struct conn *c, struct drive_ask *a, int error)
{
    struct rdp_file_reply r = {.id = a->id, .error = error, .value = a->count};

    send_reply(c, 0, &r, a->list, error ? 0 : a->used);
    end_ask(c, a);
}

/** One entry of a directory, or the end of them, which a status says. */
static void on_entry(RdpdrServerContext *ctx, void *data, UINT32 status,
                     FILE_DIRECTORY_INFORMATION *f)
{
    struct conn *c = ctx->data;
    struct drive_ask *a = data;
    struct rdp_file_reply r = {.id = a->id};
    size_t room = RDP_MSG_MAX_BODY - sizeof(r), took;
    uint64_t size;
    int64_t mtime;
    int dir, readonly;

    if (status != (UINT32)STATUS_SUCCESS) {
        /* The last entry is followed by STATUS_NO_MORE_FILES. The other
         * comes before any entry from a directory that is not there, as
         * FreeRDP's client answers its open, and from one that has none, as
         * Windows answers of a drive's root: an open of the path tells which. */
        if (status == (UINT32)STATUS_NO_SUCH_FILE && !a->any) {
            a->probe = 1;
            if (ctx->DriveOpenFile(ctx, a, a->drive, a->path, FILE_READ_ATTRIBUTES, FILE_OPEN) ==
                CHANNEL_RC_OK)
                return;
            end_listing(c, a, EIO);
            return;
        }
        end_listing(c, a,
                    status == (UINT32)STATUS_NO_MORE_FILES || status == (UINT32)STATUS_NO_SUCH_FILE
                        ? 0
                        : status_errno(status));
        return;
    }
    a->any = 1;
    if (!f || strcmp(f->FileName, ".") == 0 || strcmp(f->FileName, "..") == 0)
        return;
    a->count++;
    size = (uint64_t)f->EndOfFile.QuadPart;
    mtime = files_time((uint64_t)f->LastWriteTime.QuadPart);
    dir = (f->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    readonly = (f->FileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    took =
        files_put_entry(a->list + a->used, room - a->used, size, mtime, dir, readonly, f->FileName);
    if (!took || conn_now_ns() - a->sent_ns > HOLD_NS) {
        send_reply(c, RDP_MSG_MORE, &r, a->list, a->used);
        a->sent_ns = conn_now_ns();
        a->used = 0;
        took = files_put_entry(a->list, room, size, mtime, dir, readonly, f->FileName);
    }
    a->used += took;
}

/** A file is open, or the path of a listing that found nothing is there. */
static void on_open(RdpdrServerContext *ctx, void *data, UINT32 status, UINT32 device, UINT32 file)
{
    struct drive_ask *a = data;

    if (!a->probe) {
        finish(ctx->data, data, status, file, 0);
        return;
    }
    /* A directory with no entries, which the client may close when it will. */
    if (status == (UINT32)STATUS_SUCCESS) {
        struct rdp_file_reply r = {.id = a->id};

        send_reply(ctx->data, 0, &r, NULL, 0);
        a->closing = 1;
        if (ctx->DriveCloseFile(ctx, a, device, file) != CHANNEL_RC_OK)
            end_ask(ctx->data, a);
        return;
    }
    end_listing(ctx->data, a, status_errno(status));
}

/** A part of a file arrived. */
static void on_read(RdpdrServerContext *ctx, void *data, UINT32 status, const char *buf, UINT32 len)
{
    struct drive_ask *a = data;
    int err = status_errno(status);

    if (!err && len > a->size)
        err = EIO;
    files_reply(ctx->data, a->id, err, 0, 0, buf, err ? 0 : len);
    end_ask(ctx->data, a);
}

/** A part of a file was written. */
static void on_write(RdpdrServerContext *ctx, void *data, UINT32 status, UINT32 len)
{
    finish(ctx->data, data, status, len, 0);
}

/** The drive's size and what is free. */
static void on_space(RdpdrServerContext *ctx, void *data, UINT32 status, UINT64 size, UINT64 avail)
{
    finish(ctx->data, data, status, size, avail);
}

/** A drive came: tell rdp-files its number and name. */
static UINT on_drive(RdpdrServerContext *ctx, const RdpdrDevice *device)
{
    struct conn *c = ctx->data;
    struct rdp_file_drive d = {.id = device->DeviceId, .present = 1};
    size_t len = device->DeviceDataLength;

    /* The full name comes in the data, in UTF-8 as FreeRDP's clients write it
     * and in UTF-16 as [MS-RDPEFS] 2.2.3.1 has it; without it there are the
     * eight characters of the old one. */
    if (len >= 2 && device->DeviceData[1] == 0)
        (void)ConvertWCharNToUtf8((const WCHAR *)(const void *)device->DeviceData,
                                  len / sizeof(WCHAR), d.name, sizeof(d.name));
    else if (len)
        memcpy(d.name, device->DeviceData, len < sizeof(d.name) ? len : sizeof(d.name) - 1);
    d.name[sizeof(d.name) - 1] = '\0';
    if (!d.name[0])
        memcpy(d.name, device->PreferredDosName, sizeof(device->PreferredDosName));
    conn_log(c, "the client shares the drive %s", d.name);
    (void)files_send(c, RDP_FILE_DRIVE, 0, &d, sizeof(d), NULL, 0);
    return CHANNEL_RC_OK;
}

/** A drive went. */
static UINT on_drive_gone(RdpdrServerContext *ctx, UINT32 id)
{
    struct rdp_file_drive d = {.id = id};

    (void)files_send(ctx->data, RDP_FILE_DRIVE, 0, &d, sizeof(d), NULL, 0);
    return CHANNEL_RC_OK;
}

/** Open the channel of the client's drives, when the user may have them. */
void drives_open(struct conn *c)
{
    RdpdrServerContext *ctx;

    if (c->files.drives_tried || !(c->perms & RDP_PERM_DRIVES) || c->files.sock < 0 ||
        !WTSVirtualChannelManagerIsChannelJoined(c->vcm, RDPDR_SVC_CHANNEL_NAME))
        return;
    c->files.drives_tried = 1;
    ctx = rdpdr_server_context_new(c->vcm);
    if (!ctx)
        return;
    ctx->data = c;
    ctx->rdpcontext = &c->ctx;
    ctx->supported = RDPDR_DTYP_FILESYSTEM;
    ctx->OnDriveCreate = on_drive;
    ctx->OnDriveDelete = on_drive_gone;
    ctx->OnDriveCreateDirectoryComplete = on_done;
    ctx->OnDriveDeleteDirectoryComplete = on_done;
    ctx->OnDriveQueryDirectoryComplete = on_entry;
    ctx->OnDriveOpenFileComplete = on_open;
    ctx->OnDriveReadFileComplete = on_read;
    ctx->OnDriveWriteFileComplete = on_write;
    ctx->OnDriveCloseFileComplete = on_done;
    ctx->OnDriveDeleteFileComplete = on_done;
    ctx->OnDriveRenameFileComplete = on_done;
    ctx->OnDriveSetFileInformationComplete = on_done;
    ctx->OnDriveQueryVolumeInformationComplete = on_space;
    if (ctx->Start(ctx) != CHANNEL_RC_OK) {
        conn_log(c, "the channel of the client's drives does not open");
        rdpdr_server_context_free(ctx);
        return;
    }
    c->files.drives = ctx;
}

/** Put a question about an open file to the client. */
static UINT ask_handle(RdpdrServerContext *d, struct drive_ask *a, const struct rdp_file_ask *q,
                       const char *data)
{
    switch (q->op) {
    case RDP_FILE_READ:
        return d->DriveReadFileEx(d, a, q->drive, q->handle, (UINT32)q->size, q->offset);
    case RDP_FILE_WRITE:
        return d->DriveWriteFileEx(d, a, q->drive, q->handle, data, (UINT32)q->size, q->offset);
    case RDP_FILE_CLOSE:
        return d->DriveCloseFile(d, a, q->drive, q->handle);
    default:
        return ERROR_NOT_SUPPORTED;
    }
}

/** Open a file as rdp-files wants it. */
static UINT ask_open(RdpdrServerContext *d, struct drive_ask *a, const struct rdp_file_ask *q,
                     const char *path)
{
    UINT32 access = 0;

    if (q->flags & RDP_OPEN_READ)
        access |= FILE_GENERIC_READ;
    if (q->flags & RDP_OPEN_WRITE)
        access |= FILE_GENERIC_WRITE;
    return d->DriveOpenFile(d, a, q->drive, path, access,
                            q->flags & RDP_OPEN_CREATE ? FILE_CREATE : FILE_OPEN);
}

/** Put a question about a path to the client. */
static UINT ask_path(RdpdrServerContext *d, struct drive_ask *a, const struct rdp_file_ask *q,
                     const char *path, const char *to)
{
    switch (q->op) {
    case RDP_FILE_LIST:
        return d->DriveQueryDirectory(d, a, q->drive, path);
    case RDP_FILE_OPEN:
        return ask_open(d, a, q, path);
    case RDP_FILE_MKDIR:
        return d->DriveCreateDirectory(d, a, q->drive, path);
    case RDP_FILE_RMDIR:
        return d->DriveDeleteDirectory(d, a, q->drive, path);
    case RDP_FILE_UNLINK:
        return d->DriveDeleteFile(d, a, q->drive, path);
    case RDP_FILE_RENAME:
        return d->DriveRenameFileEx(d, a, q->drive, path, to, (q->flags & 1) != 0);
    case RDP_FILE_SIZE:
        return d->DriveSetFileSize(d, a, q->drive, path, q->size);
    case RDP_FILE_TIMES:
        return d->DriveSetFileTimes(
            d, a, q->drive, path, q->atime_ns == INT64_MIN ? 0 : (INT64)files_filetime(q->atime_ns),
            q->mtime_ns == INT64_MIN ? 0 : (INT64)files_filetime(q->mtime_ns));
    case RDP_FILE_SPACE:
        return d->DriveQueryVolumeInformation(d, a, q->drive);
    default:
        return ERROR_NOT_SUPPORTED;
    }
}

/**
 * Remember a question, a listing with its `path`. Returns NULL when there are
 * too many, or no memory.
 */
static struct drive_ask *new_ask(struct conn *c, const struct rdp_file_ask *q, const char *path)
{
    struct drive_ask *a = calloc(1, sizeof(*a)), *p;
    int n = 0;

    if (!a)
        return NULL;
    a->id = q->id;
    a->sent_ns = conn_now_ns();
    a->size = q->op == RDP_FILE_READ ? (uint32_t)q->size : 0;
    a->drive = q->drive;
    if (q->op == RDP_FILE_LIST &&
        (!(a->list = malloc(RDP_MSG_MAX_BODY)) || !(a->path = strdup(path)))) {
        free(a->list);
        free(a);
        return NULL;
    }
    pthread_mutex_lock(&c->files.lock);
    for (p = c->files.asks; p; p = p->next)
        n++;
    if (n < MAX_ASKS) {
        a->next = c->files.asks;
        c->files.asks = a;
    }
    pthread_mutex_unlock(&c->files.lock);
    if (n < MAX_ASKS)
        return a;
    free(a->path);
    free(a->list);
    free(a);
    return NULL;
}

/** Pass a question of rdp-files' on to the client. */
static void handle_ask(struct conn *c, const struct rdp_msg *m)
{
    const struct rdp_file_ask *q = (const void *)m->body;
    const char *rest = (const char *)m->body + sizeof(*q), *to;
    RdpdrServerContext *d = c->files.drives;
    size_t len, n;
    struct drive_ask *a;
    UINT r;

    if (!rdp_msg_fits(m, sizeof(*q)))
        return;
    if (q->op == RDP_FILE_PASTED) {
        clipfiles_asked(c, q);
        return;
    }
    len = m->hdr.len - sizeof(*q);
    n = strnlen(rest, len);
    to = rest + n + 1;
    if (q->op == RDP_FILE_READ || q->op == RDP_FILE_WRITE || q->op == RDP_FILE_CLOSE
            ? q->size > RDP_FILE_CHUNK || (q->op == RDP_FILE_WRITE && q->size != len)
            : n == len || n >= RDP_FILE_PATH ||
                  (q->op == RDP_FILE_RENAME &&
                   (n + 1 >= len || strnlen(to, len - n - 1) == len - n - 1))) {
        files_reply(c, q->id, EINVAL, 0, 0, NULL, 0);
        return;
    }
    a = d ? new_ask(c, q, rest) : NULL;
    if (!a) {
        files_reply(c, q->id, d ? EAGAIN : ENODEV, 0, 0, NULL, 0);
        return;
    }
    if (q->op == RDP_FILE_READ || q->op == RDP_FILE_WRITE || q->op == RDP_FILE_CLOSE)
        r = ask_handle(d, a, q, rest);
    else
        r = ask_path(d, a, q, rest, to);
    if (r != CHANNEL_RC_OK) {
        files_reply(c, q->id, EIO, 0, 0, NULL, 0);
        end_ask(c, a);
    }
}

/** Make the socket for rdp-files and hand its other end to the session, when
 * the user may have the client's files. Returns 0 or -1. */
int files_start(struct conn *c)
{
    struct timeval tv = {.tv_sec = 5};
    int pair[2], room = 1 << 20, err;

    if (!(c->perms & (RDP_PERM_FILES | RDP_PERM_DRIVES)))
        return 0;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
        return -1;
    setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
    setsockopt(pair[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
    c->files.event = CreateFileDescriptorEventA(NULL, FALSE, FALSE, pair[0], WINPR_FD_READ);
    err = c->files.event ? rdp_msg_send(c->sess, RDP_MSG_FILES, NULL, 0, &pair[1], 1) : -ENOMEM;
    close(pair[1]);
    if (err) {
        close(pair[0]);
        return -1;
    }
    c->files.sock = pair[0];
    return 0;
}

/** What the connection's loop waits on for rdp-files, or NULL. */
HANDLE files_event(struct conn *c)
{
    return c->files.sock >= 0 ? c->files.event : NULL;
}

/** Act on what rdp-files sent. */
void files_poll(struct conn *c)
{
    int i, r = 1;

    for (i = 0; i < 64 && c->files.sock >= 0; i++) {
        if (WaitForSingleObject(c->files.event, 0) != WAIT_OBJECT_0)
            return;
        r = rdp_msg_recv(c->files.sock, c->msg);
        if (r == -EAGAIN)
            return;
        if (r <= 0)
            break;
        rdp_msg_close_fds(c->msg);
        if (c->msg->hdr.type == RDP_FILE_ASK)
            handle_ask(c, c->msg);
        else if (c->msg->hdr.type == RDP_FILE_REPLY)
            clipfiles_reply(c, c->msg);
    }
    if (r > 0 || c->files.sock < 0)
        return;
    /* The descriptor stays open until the channels' threads are done. */
    conn_log(c, "the client's files are no longer shown: rdp-files ended");
    shutdown(c->files.sock, SHUT_RDWR);
    __atomic_store_n(&c->files.sock, -1, __ATOMIC_SEQ_CST);
    clipfiles_lost(c);
}

/** Stop the channel of the drives and free what its questions held. */
void files_close(struct conn *c)
{
    struct files *f = &c->files;

    if (f->drives) {
        (void)f->drives->Stop(f->drives);
        rdpdr_server_context_free(f->drives);
        f->drives = NULL;
    }
    while (f->asks)
        end_ask(c, f->asks);
    if (f->event)
        CloseHandle(f->event);
    if (f->sock >= 0)
        close(f->sock);
    f->event = NULL;
    f->sock = -1;
}
