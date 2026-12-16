/*
 * clipfiles.c: files on the clipboard. A copy is a list of names and sizes
 * and, when the other side pastes, the bytes of each file by its place in
 * the list. rdp-files shows the client's lists in the session and reads the
 * desktop's files, so this process opens none.
 *
 * Either side may copy anew while files of its last copy are still on their
 * way, so the last few lists are kept, and the client's clipboard is locked
 * for them when it can be.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <freerdp/channels/cliprdr.h>
#include <freerdp/utils/cliprdr_utils.h>
#include <winpr/file.h>
#include <winpr/string.h>

#include "conn.h"

/* Of a file's length, in the number the client repeats in its answer. */
#define STREAM_LENGTH 0x80000000u
/* The most files in a list either way. */
#define LIST_MAX      10000
/* The most of a file that one answer to the client has. */
#define FETCH_MAX     (4u << 20)

/** Take what follows the newest list, down to `keep` of them. */
static void drop_lists(struct conn *c, int keep)
{
    struct clip *p = &c->clip;
    int i;

    for (i = keep; i < CLIP_LISTS; i++) {
        struct rdp_file_paste gone = {p->list[i], 1};

        if (!p->list[i])
            continue;
        (void)files_send(c, RDP_FILE_PASTE, 0, &gone, sizeof(gone), NULL, 0);
        if (p->ctx->canLockClipData) {
            CLIPRDR_UNLOCK_CLIPBOARD_DATA u;

            memset(&u, 0, sizeof(u));
            u.common.msgType = CB_UNLOCK_CLIPDATA;
            u.clipDataId = p->list[i];
            (void)p->ctx->ServerUnlockClipboardData(p->ctx, &u);
        }
        p->list[i] = 0;
    }
}

/** Add a name to those the session gets, when it is one at the list's top. */
static int add_name(struct clip *p, size_t *len, uint32_t id, const char *name)
{
    char line[RDP_FILE_PATH + 32];
    char *grown;
    int n;

    if (!name[0] || strchr(name, '/') || strchr(name, '\n') || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0)
        return 0;
    n = snprintf(line, sizeof(line), "clipboard/%u/%s\n", id, name);
    if (n < 0 || (size_t)n >= sizeof(line) || *len + (size_t)n >= RDP_CLIP_FILES_MAX)
        return 0;
    grown = realloc(p->names, *len + (size_t)n + 1);
    if (!grown)
        return -1;
    p->names = grown;
    memcpy(grown + *len, line, (size_t)n + 1);
    *len += (size_t)n;
    return 0;
}

/** Send rdp-files the client's list as `id`. Returns the names at its top. */
static int send_list(struct conn *c, uint32_t id, const FILEDESCRIPTORW *d, UINT32 n)
{
    struct clip *p = &c->clip;
    struct rdp_file_paste head = {id, 0};
    uint8_t *out = malloc(RDP_MSG_MAX_BODY);
    size_t room = RDP_MSG_MAX_BODY - sizeof(head), used = 0, names = 0;
    int err = out ? 0 : -1;
    UINT32 i;

    for (i = 0; i < n && !err; i++) {
        char name[RDP_FILE_PATH], *s;
        uint64_t size = d[i].dwFlags & FD_FILESIZE
                            ? (uint64_t)d[i].nFileSizeHigh << 32 | d[i].nFileSizeLow
                            : UINT64_MAX;
        int64_t mtime = d[i].dwFlags & FD_WRITESTIME
                            ? files_time((uint64_t)d[i].ftLastWriteTime.dwHighDateTime << 32 |
                                         d[i].ftLastWriteTime.dwLowDateTime)
                            : INT64_MIN;
        int dir = (d[i].dwFlags & FD_ATTRIBUTES) &&
                  (d[i].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        size_t took;

        if (ConvertWCharNToUtf8(d[i].cFileName, ARRAYSIZE(d[i].cFileName), name, sizeof(name)) < 0)
            name[0] = '\0';
        name[sizeof(name) - 1] = '\0';
        for (s = name; *s; s++)
            if (*s == '/')
                *s = '\n'; /* no name on Windows has one: rdp-files leaves it out */
            else if (*s == '\\')
                *s = '/';
        err = add_name(p, &names, id, name);
        took = files_put_entry(out + used, room - used, size, mtime, dir, 1, name);
        if (!took && !err) {
            err = files_send(c, RDP_FILE_PASTE, RDP_MSG_MORE, &head, sizeof(head), out, used);
            used = 0;
            took = files_put_entry(out, room, size, mtime, dir, 1, name);
        }
        used += took;
    }
    if (!err)
        err = files_send(c, RDP_FILE_PASTE, 0, &head, sizeof(head), out, used);
    free(out);
    return err;
}

/**
 * The client's list arrived: show it in the session, which is told of the
 * copy once rdp-files has the list in place.
 */
void clipfiles_list(struct conn *c, const void *data, size_t len)
{
    struct clip *p = &c->clip;
    FILEDESCRIPTORW *d = NULL;
    UINT32 n = 0;
    uint32_t id = c->files.next_id++;

    free(p->names);
    p->names = NULL;
    drop_lists(c, p->ctx->canLockClipData ? CLIP_LISTS - 1 : 0);
    memmove(p->list + 1, p->list, (CLIP_LISTS - 1) * sizeof(p->list[0]));
    p->list[0] = 0;
    if (!len || cliprdr_parse_file_list(data, (UINT32)len, &d, &n) != NO_ERROR || !n ||
        n > LIST_MAX) {
        conn_log(c, "clipboard: the client's list of files cannot be taken");
    } else {
        if (p->ctx->canLockClipData) {
            CLIPRDR_LOCK_CLIPBOARD_DATA l;

            memset(&l, 0, sizeof(l));
            l.common.msgType = CB_LOCK_CLIPDATA;
            l.clipDataId = id;
            (void)p->ctx->ServerLockClipboardData(p->ctx, &l);
        }
        p->list[0] = id;
        if (send_list(c, id, d, n) == 0 && p->names) {
            free(d);
            return; /* clipfiles_reply() offers it */
        }
    }
    free(d);
    p->client_kinds &= ~(uint32_t)RDP_CLIP_FILES;
    clip_offer_session(c);
}

/** Ask rdp-files to list the files the desktop's URIs name, for the client. */
void clipfiles_copy(struct conn *c, const void *uris, size_t len)
{
    struct clip *p = &c->clip;
    struct rdp_file_paste head = {c->files.next_id++, 0};
    int i, last = CLIP_LISTS - 1;

    /* A list of the same copy takes the place of the one before. */
    for (i = 0; i < CLIP_LISTS; i++)
        if (p->copy[i].id && p->copy[i].serial == p->serial)
            last = i;
    if (p->copy[last].id) {
        struct rdp_file_paste gone = {p->copy[last].id, 1};

        (void)files_send(c, RDP_FILE_COPY, 0, &gone, sizeof(gone), NULL, 0);
    }
    memmove(p->copy + 1, p->copy, (size_t)last * sizeof(p->copy[0]));
    p->copy[0].id = head.id;
    p->copy[0].serial = p->serial;
    free(p->descriptors);
    p->descriptors = NULL;
    p->ndescriptors = 0;
    p->copying = files_send(c, RDP_FILE_COPY, 0, &head, sizeof(head), uris, len) == 0;
    if (!p->copying)
        clip_answer_client(c, NULL, 0);
}

/** Add the entries of a reply to the list for the client. Returns 0 or -1. */
static int add_entries(struct clip *p, const uint8_t *e, size_t len)
{
    while (len >= sizeof(struct rdp_file_entry)) {
        struct rdp_file_entry f;
        FILEDESCRIPTORW *d;
        char name[RDP_FILE_PATH], *s;
        uint64_t t;

        memcpy(&f, e, sizeof(f));
        if (f.len >= sizeof(name) || RDP_FILE_ENTRY_SIZE(f.len) > len ||
            p->ndescriptors >= LIST_MAX)
            return -1;
        memcpy(name, e + sizeof(f), f.len);
        name[f.len] = '\0';
        for (s = name; *s; s++)
            if (*s == '/')
                *s = '\\';
        if (p->ndescriptors % 64 == 0) {
            d = realloc(p->descriptors, (p->ndescriptors + 64) * sizeof(*d));
            if (!d)
                return -1;
            p->descriptors = d;
        }
        d = &p->descriptors[p->ndescriptors];
        memset(d, 0, sizeof(*d));
        if (ConvertUtf8ToWChar(name, d->cFileName, ARRAYSIZE(d->cFileName)) <= 0)
            return -1;
        d->dwFlags = FD_ATTRIBUTES | FD_WRITESTIME | FD_PROGRESSUI | (f.dir ? 0 : FD_FILESIZE);
        d->dwFileAttributes = f.dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        t = files_filetime(f.mtime_ns);
        d->ftLastWriteTime.dwLowDateTime = (DWORD)t;
        d->ftLastWriteTime.dwHighDateTime = (DWORD)(t >> 32);
        d->nFileSizeLow = (DWORD)f.size;
        d->nFileSizeHigh = (DWORD)(f.size >> 32);
        p->ndescriptors++;
        e += RDP_FILE_ENTRY_SIZE(f.len);
        len -= RDP_FILE_ENTRY_SIZE(f.len);
    }
    return 0;
}

/** rdp-files listed the desktop's files, or a part of them, for the client. */
static void copy_reply(struct conn *c, const struct rdp_file_reply *r, const uint8_t *data,
                       size_t len, int more)
{
    struct clip *p = &c->clip;
    uint32_t flags = CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS;
    BYTE *list = NULL;
    UINT32 size = 0;

    if (!r->error && add_entries(p, data, len) == 0) {
        if (more)
            return;
        if (p->ctx->hasHugeFileSupport)
            flags |= CB_HUGE_FILE_SUPPORT_ENABLED;
        if (p->ndescriptors && cliprdr_serialize_file_list_ex(flags, p->descriptors,
                                                              p->ndescriptors, &list,
                                                              &size) != NO_ERROR)
            list = NULL;
    }
    if (!list)
        conn_log(c, "clipboard: the desktop's files cannot be listed: %s",
                 r->error ? strerror(r->error) : "none of them can be sent");
    p->copying = 0;
    clip_answer_client(c, list, size);
    free(list);
    free(p->descriptors);
    p->descriptors = NULL;
    p->ndescriptors = 0;
}

/** Answer the client's question for a part of a file. */
static void answer_fetch(struct conn *c, struct clip_fetch *f, const void *data, size_t len)
{
    CLIPRDR_FILE_CONTENTS_RESPONSE r;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FILECONTENTS_RESPONSE;
    r.common.msgFlags = data ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    r.streamId = f->stream;
    r.cbRequested = data ? (UINT32)len : 0;
    r.requestedData = data;
    (void)c->clip.ctx->ServerFileContentsResponse(c->clip.ctx, &r);
    free(f->data);
    memset(f, 0, sizeof(*f));
}

/** Ask rdp-files for the next piece of what the client waits for. */
static void ask_piece(struct conn *c, struct clip_fetch *f)
{
    struct rdp_file_ask q;

    memset(&q, 0, sizeof(q));
    q.id = f->id;
    q.op = RDP_FILE_PASTED;
    q.drive = f->list;
    q.handle = f->entry;
    q.offset = f->offset + f->got;
    q.size = f->want - f->got < RDP_FILE_CHUNK ? f->want - f->got : RDP_FILE_CHUNK;
    if (files_send(c, RDP_FILE_FETCH, 0, &q, sizeof(q), NULL, 0) < 0)
        answer_fetch(c, f, NULL, 0);
}

/** rdp-files read a piece, or found a file's length. */
static void fetch_reply(struct conn *c, struct clip_fetch *f, const struct rdp_file_reply *r,
                        const uint8_t *data, size_t len)
{
    if (r->error || len > f->want - f->got) {
        answer_fetch(c, f, NULL, 0);
        return;
    }
    if (!f->data) {
        uint8_t size[8];
        int i;

        for (i = 0; i < 8; i++)
            size[i] = (uint8_t)(r->value >> (8 * i));
        answer_fetch(c, f, size, sizeof(size));
        return;
    }
    memcpy(f->data + f->got, data, len);
    f->got += (uint32_t)len;
    if (f->got < f->want && len == RDP_FILE_CHUNK)
        ask_piece(c, f);
    else
        answer_fetch(c, f, f->data, f->got);
}

/** Act on an answer of rdp-files. */
void clipfiles_reply(struct conn *c, const struct rdp_msg *m)
{
    struct clip *p = &c->clip;
    const struct rdp_file_reply *r = (const void *)m->body;
    const uint8_t *data = m->body + sizeof(*r);
    size_t len;
    int i;

    if (!rdp_msg_fits(m, sizeof(*r)) || !r->id)
        return;
    len = m->hdr.len - sizeof(*r);
    pthread_mutex_lock(&p->lock);
    if (r->id == p->list[0]) {
        if (r->error)
            p->client_kinds &= ~(uint32_t)RDP_CLIP_FILES;
        /* The client may have copied something else meanwhile. */
        if (!p->stale)
            clip_offer_session(c);
    } else if (r->id == p->copy[0].id && p->copying) {
        copy_reply(c, r, data, len, (m->hdr.flags & RDP_MSG_MORE) != 0);
    } else {
        for (i = 0; i < CLIP_FETCHES; i++)
            if (p->fetch[i].id == r->id) {
                fetch_reply(c, &p->fetch[i], r, data, len);
                break;
            }
    }
    pthread_mutex_unlock(&p->lock);
}

/** rdp-files is gone: nothing about files can be answered any more. */
void clipfiles_lost(struct conn *c)
{
    struct clip *p = &c->clip;
    int i;

    pthread_mutex_lock(&p->lock);
    p->kinds &= ~(uint32_t)RDP_CLIP_FILES;
    if (p->client_kinds & RDP_CLIP_FILES) {
        p->client_kinds &= ~(uint32_t)RDP_CLIP_FILES;
        clip_offer_session(c);
    }
    for (i = 0; i < CLIP_FETCHES; i++)
        if (p->fetch[i].id)
            answer_fetch(c, &p->fetch[i], NULL, 0);
    if (p->copying)
        clip_answer_client(c, NULL, 0);
    p->copying = 0;
    pthread_mutex_unlock(&p->lock);
}

/** rdp-files wants a piece of a file that the client copied, or its length. */
void clipfiles_asked(struct conn *c, const struct rdp_file_ask *q)
{
    struct clip *p = &c->clip;
    CLIPRDR_FILE_CONTENTS_REQUEST r;
    int i, known = 0;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FILECONTENTS_REQUEST;
    r.streamId = q->id | (q->size ? 0 : STREAM_LENGTH);
    r.listIndex = q->handle;
    r.dwFlags = q->size ? FILECONTENTS_RANGE : FILECONTENTS_SIZE;
    r.nPositionLow = (UINT32)q->offset;
    r.nPositionHigh = (UINT32)(q->offset >> 32);
    r.cbRequested = q->size ? (UINT32)q->size : 8;
    pthread_mutex_lock(&p->lock);
    for (i = 0; i < CLIP_LISTS; i++)
        known |= p->list[i] && p->list[i] == q->drive;
    if (p->opened && p->ctx->canLockClipData) {
        r.haveClipDataId = TRUE;
        r.clipDataId = q->drive;
    }
    if (!p->opened || !known || q->size > RDP_FILE_CHUNK || (q->id & STREAM_LENGTH) ||
        p->ctx->ServerFileContentsRequest(p->ctx, &r) != CHANNEL_RC_OK)
        files_reply(c, q->id, ESTALE, 0, 0, NULL, 0);
    pthread_mutex_unlock(&p->lock);
}

/** The client's answer to it. */
static UINT on_contents(CliprdrServerContext *ctx, const CLIPRDR_FILE_CONTENTS_RESPONSE *r)
{
    struct conn *c = ctx->custom;
    uint32_t id = r->streamId & ~STREAM_LENGTH;
    uint64_t size = 0;
    int i;

    if (r->common.msgFlags != CB_RESPONSE_OK || r->cbRequested > RDP_FILE_CHUNK ||
        ((r->streamId & STREAM_LENGTH) && r->cbRequested < 8)) {
        files_reply(c, id, EIO, 0, 0, NULL, 0);
    } else if (r->streamId & STREAM_LENGTH) {
        for (i = 0; i < 8; i++)
            size |= (uint64_t)r->requestedData[i] << (8 * i);
        files_reply(c, id, 0, size, 0, NULL, 0);
    } else {
        files_reply(c, id, 0, 0, 0, r->requestedData, r->cbRequested);
    }
    return CHANNEL_RC_OK;
}

/** The list of the desktop's that the client means, or 0. */
static uint32_t wanted_list(const struct clip *p, const CLIPRDR_FILE_CONTENTS_REQUEST *q)
{
    uint32_t serial = 0;
    int i;

    if (!q->haveClipDataId)
        return p->copy[0].id;
    for (i = 0; i < CLIP_LISTS; i++)
        if (p->locked[i].serial && p->locked[i].id == q->clipDataId)
            serial = p->locked[i].serial;
    for (i = 0; serial && i < CLIP_LISTS; i++)
        if (p->copy[i].serial == serial)
            return p->copy[i].id;
    return 0;
}

/** The client pastes a piece of a desktop's file. */
static UINT on_contents_request(CliprdrServerContext *ctx, const CLIPRDR_FILE_CONTENTS_REQUEST *q)
{
    struct conn *c = ctx->custom;
    struct clip *p = &c->clip;
    struct clip_fetch *f = NULL, none;
    int i;

    pthread_mutex_lock(&p->lock);
    for (i = 0; i < CLIP_FETCHES && !f; i++)
        if (!p->fetch[i].id)
            f = &p->fetch[i];
    memset(&none, 0, sizeof(none));
    none.stream = q->streamId;
    if (!f || !(p->ways & RDP_CLIP_OUT) || !wanted_list(p, q)) {
        answer_fetch(c, &none, NULL, 0);
    } else {
        *f = none;
        f->id = c->files.next_id++;
        f->list = wanted_list(p, q);
        f->entry = q->listIndex;
        if (!(q->dwFlags & FILECONTENTS_SIZE)) {
            f->offset = (uint64_t)q->nPositionHigh << 32 | q->nPositionLow;
            f->want = q->cbRequested < FETCH_MAX ? q->cbRequested : FETCH_MAX;
            f->data = malloc(f->want ? f->want : 1);
        }
        if (!(q->dwFlags & FILECONTENTS_SIZE) && (!f->data || !f->want))
            answer_fetch(c, f, f->data, 0);
        else
            ask_piece(c, f);
    }
    pthread_mutex_unlock(&p->lock);
    return CHANNEL_RC_OK;
}

/** The client holds the desktop's copy as it is now, by a number of its own. */
static UINT on_lock(CliprdrServerContext *ctx, const CLIPRDR_LOCK_CLIPBOARD_DATA *l)
{
    struct clip *p = &((struct conn *)ctx->custom)->clip;

    pthread_mutex_lock(&p->lock);
    memmove(p->locked + 1, p->locked, (CLIP_LISTS - 1) * sizeof(p->locked[0]));
    p->locked[0].id = l->clipDataId;
    p->locked[0].serial = p->serial;
    pthread_mutex_unlock(&p->lock);
    return CHANNEL_RC_OK;
}

/** The client lets a copy go; its list goes when newer ones push it out. */
static UINT on_unlock(CliprdrServerContext *ctx, const CLIPRDR_UNLOCK_CLIPBOARD_DATA *l)
{
    struct clip *p = &((struct conn *)ctx->custom)->clip;
    int i;

    pthread_mutex_lock(&p->lock);
    for (i = 0; i < CLIP_LISTS; i++)
        if (p->locked[i].id == l->clipDataId)
            p->locked[i].serial = 0;
    pthread_mutex_unlock(&p->lock);
    return CHANNEL_RC_OK;
}

/** Take the channel's calls about files. */
void clipfiles_init(CliprdrServerContext *ctx)
{
    ctx->ClientFileContentsRequest = on_contents_request;
    ctx->ClientFileContentsResponse = on_contents;
    ctx->ClientLockClipboardData = on_lock;
    ctx->ClientUnlockClipboardData = on_unlock;
}

/** Free what the lists hold. */
void clipfiles_free(struct conn *c)
{
    struct clip *p = &c->clip;
    int i;

    free(p->names);
    free(p->descriptors);
    p->names = NULL;
    p->descriptors = NULL;
    for (i = 0; i < CLIP_FETCHES; i++) {
        free(p->fetch[i].data);
        p->fetch[i].data = NULL;
    }
}
