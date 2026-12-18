/*
 * probe-clip.c: rdp-probe's clipboard: text, pictures and files, which it
 * offers to the server from its commands and fetches from it.
 *
 * The channel's callbacks come on a thread of the library's; what they leave
 * for the commands is written before the flag that says so.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <freerdp/channels/cliprdr.h>
#include <freerdp/utils/cliprdr_utils.h>
#include <winpr/file.h>
#include <winpr/shell.h>
#include <winpr/string.h>
#include <winpr/user.h>

#include "probe.h"

#define KIND_TEXT    1
#define KIND_IMAGE   2
#define KIND_FILES   4
#define FORMAT_FILES 0xc0a0 /* this client's number of FileGroupDescriptorW */
#define MAX_FILES    12000
#define LISTS        4           /* the copies of files kept for the server's locks */
#define PIECE        (256 << 10) /* asked for at once */
/* Of a longer file only the last MiB is fetched, the rest left as a hole. */
#define WHOLE        (64ull << 20)
#define TAIL         (1ull << 20)

/** A file the client copied. */
struct file {
    char *path;
    char *name; /* in the list, with backslashes */
    uint64_t size;
    int dir;
};

/** A copy of files, which the server may hold by a number. */
struct list {
    uint32_t lock;
    struct file *file;
    int n;
};

static CliprdrClientContext *clip;
static int ready; /* the server's channel said it is ready */

/* What the client copied. */
static int kinds;
static char *text;
static uint8_t *dib;
static size_t dib_len;
static struct list lists[LISTS]; /* the newest first */
static int was_read;             /* the server fetched the last copy */

/* What the server has. */
static int offered = -1; /* its kinds, or -1 before it said */
static uint32_t files_format;
static uint32_t asked; /* the format that the next answer is of */
static char *text_in;
static int texts_in;   /* the answers of text that came */
static int texts_said; /* those that expect-clip said, or -1 before any */
static uint8_t *data_in;
static size_t data_len;
static int answer; /* 1 when one came, 2 when it was a refusal */
static int asking; /* the server owes an answer for a format */

/** Read a flag that the channel's thread sets. */
static int flag(const int *p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

/** Set one. */
static void set_flag(int *p, int v)
{
    __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
}

/** Offer what the client copied. */
static UINT send_list(void)
{
    CLIPRDR_FORMAT format[3] = {{0}};
    CLIPRDR_FORMAT_LIST list;
    UINT32 n = 0;

    if (kinds & KIND_FILES) {
        format[n].formatId = FORMAT_FILES;
        format[n++].formatName = (char *)"FileGroupDescriptorW";
    }
    if (kinds & KIND_IMAGE)
        format[n++].formatId = CF_DIB;
    if (kinds & KIND_TEXT)
        format[n++].formatId = CF_UNICODETEXT;
    memset(&list, 0, sizeof(list));
    list.common.msgType = CB_FORMAT_LIST;
    list.numFormats = n;
    list.formats = format;
    return clip->ClientFormatList(clip, &list);
}

/** The server's channel is ready: say what this client can, and has. */
static UINT monitor_ready(CliprdrClientContext *ctx, const CLIPRDR_MONITOR_READY *r)
{
    CLIPRDR_GENERAL_CAPABILITY_SET general;
    CLIPRDR_CAPABILITIES caps;
    UINT rc;

    (void)r;
    memset(&general, 0, sizeof(general));
    general.capabilitySetType = CB_CAPSTYPE_GENERAL;
    general.capabilitySetLength = 12;
    general.version = CB_CAPS_VERSION_2;
    general.generalFlags = CB_USE_LONG_FORMAT_NAMES | CB_STREAM_FILECLIP_ENABLED |
                           CB_FILECLIP_NO_FILE_PATHS | CB_CAN_LOCK_CLIPDATA |
                           CB_HUGE_FILE_SUPPORT_ENABLED;
    memset(&caps, 0, sizeof(caps));
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = (CLIPRDR_CAPABILITY_SET *)&general;
    rc = ctx->ClientCapabilities(ctx, &caps);
    if (rc != CHANNEL_RC_OK)
        return rc;
    set_flag(&ready, 1);
    return send_list();
}

/** The server's clipboard capabilities; nothing depends on them. */
static UINT server_caps(CliprdrClientContext *ctx, const CLIPRDR_CAPABILITIES *caps)
{
    (void)ctx;
    (void)caps;
    return CHANNEL_RC_OK;
}

/** Ask the server for one format. */
static UINT ask(uint32_t format)
{
    CLIPRDR_FORMAT_DATA_REQUEST q;

    memset(&q, 0, sizeof(q));
    q.common.msgType = CB_FORMAT_DATA_REQUEST;
    q.requestedFormatId = format;
    asked = format;
    set_flag(&answer, 0);
    set_flag(&asking, 1);
    return clip->ClientFormatDataRequest(clip, &q);
}

/** The server copied: fetch its text at once, and note the rest. */
static UINT server_list(CliprdrClientContext *ctx, const CLIPRDR_FORMAT_LIST *list)
{
    CLIPRDR_FORMAT_LIST_RESPONSE r;
    int have = 0;
    UINT32 i;
    UINT rc;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_OK;
    rc = ctx->ClientFormatListResponse(ctx, &r);
    if (rc != CHANNEL_RC_OK)
        return rc;
    for (i = 0; i < list->numFormats; i++) {
        const CLIPRDR_FORMAT *f = &list->formats[i];

        if (f->formatId == CF_UNICODETEXT)
            have |= KIND_TEXT;
        else if (f->formatId == CF_DIB)
            have |= KIND_IMAGE;
        else if (f->formatName && strcmp(f->formatName, "FileGroupDescriptorW") == 0) {
            have |= KIND_FILES;
            files_format = f->formatId;
        }
    }
    if (have & KIND_TEXT)
        rc = ask(CF_UNICODETEXT);
    set_flag(&offered, have);
    return rc;
}

/** The server took this client's list. */
static UINT list_response(CliprdrClientContext *ctx, const CLIPRDR_FORMAT_LIST_RESPONSE *r)
{
    (void)ctx;
    (void)r;
    return CHANNEL_RC_OK;
}

/** Keep the server's answer for the commands. Returns 1, or 2 when it
 * refused. */
static int take_data(const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    size_t wlen = r->common.dataLen / sizeof(WCHAR), len = 0;
    const WCHAR *w = (const WCHAR *)r->requestedFormatData;

    if (r->common.msgFlags != CB_RESPONSE_OK || !r->requestedFormatData)
        return 2;
    if (asked == CF_UNICODETEXT) {
        char *in;

        while (wlen && w[wlen - 1] == 0)
            wlen--;
        in = wlen ? ConvertWCharNToUtf8Alloc(w, wlen, &len) : strdup("");
        free(__atomic_exchange_n(&text_in, in, __ATOMIC_SEQ_CST));
        __atomic_add_fetch(&texts_in, 1, __ATOMIC_SEQ_CST);
    } else {
        free(data_in);
        data_len = r->common.dataLen;
        data_in = malloc(data_len + 1);
        if (data_in)
            memcpy(data_in, r->requestedFormatData, data_len);
    }
    return 1;
}

/** What the server was asked for came, or a refusal. */
static UINT server_data(CliprdrClientContext *ctx, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    (void)ctx;
    set_flag(&answer, take_data(r));
    set_flag(&asking, 0);
    return CHANNEL_RC_OK;
}

/** Build the list of the files that the client copied. */
static BYTE *make_file_list(UINT32 *len)
{
    const struct list *l = &lists[0];
    FILEDESCRIPTORW *d = calloc((size_t)l->n + 1, sizeof(*d));
    BYTE *out = NULL;
    int i;

    for (i = 0; d && i < l->n; i++) {
        const struct file *f = &l->file[i];

        d[i].dwFlags = FD_ATTRIBUTES | (f->dir ? 0 : FD_FILESIZE);
        d[i].dwFileAttributes = f->dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        d[i].nFileSizeLow = (DWORD)f->size;
        d[i].nFileSizeHigh = (DWORD)(f->size >> 32);
        (void)ConvertUtf8ToWChar(f->name, d[i].cFileName, ARRAYSIZE(d[i].cFileName));
    }
    if (d &&
        cliprdr_serialize_file_list_ex(CB_STREAM_FILECLIP_ENABLED | CB_HUGE_FILE_SUPPORT_ENABLED, d,
                                       (UINT32)l->n, &out, len) != NO_ERROR)
        out = NULL;
    free(d);
    return out;
}

/** The server pastes what the client copied. */
static UINT server_request(CliprdrClientContext *ctx, const CLIPRDR_FORMAT_DATA_REQUEST *q)
{
    CLIPRDR_FORMAT_DATA_RESPONSE r;
    WCHAR *w = NULL;
    BYTE *list = NULL;
    size_t wlen = 0;
    UINT rc;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    if (q->requestedFormatId == CF_UNICODETEXT && (kinds & KIND_TEXT)) {
        w = ConvertUtf8ToWCharAlloc(text, &wlen);
        r.common.dataLen = (UINT32)((wlen + 1) * sizeof(WCHAR));
        r.requestedFormatData = (const BYTE *)w;
    } else if (q->requestedFormatId == CF_DIB && (kinds & KIND_IMAGE)) {
        r.common.dataLen = (UINT32)dib_len;
        r.requestedFormatData = dib;
    } else if (q->requestedFormatId == FORMAT_FILES && (kinds & KIND_FILES)) {
        list = make_file_list(&r.common.dataLen);
        r.requestedFormatData = list;
    }
    r.common.msgFlags = r.requestedFormatData ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    rc = ctx->ClientFormatDataResponse(ctx, &r);
    if (r.requestedFormatData && rc == CHANNEL_RC_OK)
        set_flag(&was_read, 1);
    free(w);
    free(list);
    return rc;
}

/** The server holds the client's copy by a number. */
static UINT server_lock(CliprdrClientContext *ctx, const CLIPRDR_LOCK_CLIPBOARD_DATA *l)
{
    (void)ctx;
    lists[0].lock = l->clipDataId;
    return CHANNEL_RC_OK;
}

/** And lets it go. */
static UINT server_unlock(CliprdrClientContext *ctx, const CLIPRDR_UNLOCK_CLIPBOARD_DATA *l)
{
    (void)ctx;
    (void)l;
    return CHANNEL_RC_OK;
}

/** The server reads a piece of a file that the client copied. */
static UINT contents_request(CliprdrClientContext *ctx, const CLIPRDR_FILE_CONTENTS_REQUEST *q)
{
    CLIPRDR_FILE_CONTENTS_RESPONSE r;
    const struct list *l = &lists[0];
    const struct file *f = NULL;
    uint8_t *buf = malloc(q->cbRequested + 8u);
    ssize_t n = -1;
    UINT rc;
    int i, fd;

    for (i = 0; q->haveClipDataId && i < LISTS; i++)
        if (lists[i].lock == q->clipDataId)
            l = &lists[i];
    if (q->listIndex < (UINT32)l->n)
        f = &l->file[q->listIndex];
    if (buf && f && (q->dwFlags & FILECONTENTS_SIZE)) {
        for (n = 0; n < 8; n++)
            buf[n] = (uint8_t)(f->size >> (8 * n));
    } else if (buf && f) {
        fd = open(f->path, O_RDONLY | O_CLOEXEC);
        n = pread(fd, buf, q->cbRequested,
                  (off_t)((uint64_t)q->nPositionHigh << 32 | q->nPositionLow));
        close(fd);
    }
    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FILECONTENTS_RESPONSE;
    r.common.msgFlags = n < 0 ? CB_RESPONSE_FAIL : CB_RESPONSE_OK;
    r.streamId = q->streamId;
    r.cbRequested = n < 0 ? 0 : (UINT32)n;
    r.requestedData = buf;
    rc = ctx->ClientFileContentsResponse(ctx, &r);
    free(buf);
    return rc;
}

/** A piece of a server's file came. */
static UINT contents_response(CliprdrClientContext *ctx, const CLIPRDR_FILE_CONTENTS_RESPONSE *r)
{
    (void)ctx;
    if (r->common.msgFlags != CB_RESPONSE_OK) {
        set_flag(&answer, 2);
        return CHANNEL_RC_OK;
    }
    free(data_in);
    data_len = r->cbRequested;
    data_in = malloc(data_len + 1);
    if (data_in && data_len)
        memcpy(data_in, r->requestedData, data_len);
    set_flag(&answer, 1);
    return CHANNEL_RC_OK;
}

void clip_channel(CliprdrClientContext *ctx)
{
    clip = ctx;
    set_flag(&ready, 0);
    if (!ctx)
        return;
    ctx->MonitorReady = monitor_ready;
    ctx->ServerCapabilities = server_caps;
    ctx->ServerFormatList = server_list;
    ctx->ServerFormatListResponse = list_response;
    ctx->ServerFormatDataResponse = server_data;
    ctx->ServerFormatDataRequest = server_request;
    ctx->ServerLockClipboardData = server_lock;
    ctx->ServerUnlockClipboardData = server_unlock;
    ctx->ServerFileContentsRequest = contents_request;
    ctx->ServerFileContentsResponse = contents_response;
}

/** Whether the channel is ready. */
static int is_ready(const void *arg)
{
    (void)arg;
    return clip && flag(&ready);
}

/** Say what the client copied now. */
static void copied(int kind)
{
    kinds = kind;
    set_flag(&was_read, 0);
    send_list();
}

/** Wait for the channel before a copy. */
static void need_channel(char **w)
{
    if (pump(is_ready, NULL, limit(w, 0, 0)) != 1)
        fail("%s: the clipboard channel is not ready", w[0]);
}

/** Set the copied text and clear the receipt for the previous copy. */
void clip_text(const char *value)
{
    char *copy = strdup(value);

    if (!copy)
        fail("clip: no memory");
    free(text);
    text = copy;
    kinds = KIND_TEXT;
    set_flag(&was_read, 0);
}

/** clip TEXT: copy the text on the client. */
void cmd_clip(char **w, int n)
{
    (void)n;
    need_channel(w);
    clip_text(w[1]);
    send_list();
}

/** clip-image W H RRGGBB|noise: copy a picture on the client, of that colour
 * in its upper half and black in its lower one, or of noise, which no coder
 * makes smaller. */
void cmd_clip_image(char **w, int n)
{
    unsigned width = (unsigned)atoi(w[1]), height = (unsigned)atoi(w[2]), x, y;
    uint32_t c = (uint32_t)strtoul(w[3], NULL, 16), seed = 1;
    int noise = strcmp(w[3], "noise") == 0;
    BITMAPINFOHEADER h = {.biSize = sizeof(h), .biPlanes = 1, .biBitCount = 32};

    (void)n;
    need_channel(w);
    free(dib);
    dib_len = sizeof(h) + (size_t)width * height * 4;
    dib = calloc(1, dib_len);
    if (!dib)
        fail("clip-image: no memory");
    h.biWidth = (LONG)width;
    h.biHeight = (LONG)height;
    memcpy(dib, &h, sizeof(h));
    for (y = noise ? 0 : height - height / 2; y < height; y++) { /* from the bottom up */
        for (x = 0; x < width; x++) {
            if (noise) {
                seed = seed * 1103515245u + 12345u;
                c = seed >> 8;
            }
            memcpy(dib + sizeof(h) + ((size_t)y * width + x) * 4, &c, 4);
        }
    }
    copied(KIND_IMAGE);
}

/** Add a file, and what is under a directory, to the client's copy. */
static void add_file(struct list *l, const char *path, const char *name)
{
    struct dirent *e;
    struct stat st;
    struct file *f;
    DIR *d;

    if (stat(path, &st) < 0 || l->n == MAX_FILES)
        fail("clip-files: %s: cannot be copied", path);
    f = &l->file[l->n++];
    f->path = strdup(path);
    f->name = strdup(name);
    f->dir = S_ISDIR(st.st_mode);
    f->size = f->dir ? 0 : (uint64_t)st.st_size;
    d = f->dir ? opendir(path) : NULL;
    while (d && (e = readdir(d))) {
        char p[4096], s[1024];

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        snprintf(s, sizeof(s), "%s\\%s", name, e->d_name);
        add_file(l, p, s);
    }
    if (d)
        closedir(d);
}

/** clip-files PATH[=NAME]...: copy files and directories on the client, under
 * a name of one's own when it is given, however bad. */
void cmd_clip_files(char **w, int n)
{
    int i;

    need_channel(w);
    for (i = 0; i < lists[LISTS - 1].n; i++) {
        free(lists[LISTS - 1].file[i].path);
        free(lists[LISTS - 1].file[i].name);
    }
    free(lists[LISTS - 1].file);
    memmove(lists + 1, lists, sizeof(lists) - sizeof(lists[0]));
    memset(&lists[0], 0, sizeof(lists[0]));
    lists[0].file = calloc(MAX_FILES, sizeof(struct file));
    for (i = 1; i < n && lists[0].file; i++) {
        char *name = strchr(w[i], '=');

        if (name)
            *name++ = '\0';
        else
            name = strrchr(w[i], '/') ? strrchr(w[i], '/') + 1 : w[i];
        add_file(&lists[0], w[i], name);
    }
    copied(KIND_FILES);
}

/** Whether the server took what the client offered. */
static int clip_was_read(const void *arg)
{
    (void)arg;
    return flag(&was_read);
}

/** clip-read [MS]: wait for the server to fetch what the client copied. */
void cmd_clip_read(char **w, int n)
{
    if (pump(clip_was_read, NULL, limit(w, n, 1)) != 1)
        fail("the server did not read the clipboard");
}

/** Whether the server's clipboard holds the text `arg`. The text it holds
 * when the wait begins, and each that comes during it, is said on stderr,
 * so that a wait that is cut off shows what came last. */
static int clip_is(const void *arg)
{
    const char *in = __atomic_load_n(&text_in, __ATOMIC_SEQ_CST);
    int n = flag(&texts_in);

    if (in && n != texts_said) {
        texts_said = n;
        fprintf(stderr, "rdp-probe: the server's clipboard: \"%.120s\"\n", in);
    }
    return in && strcmp(in, arg) == 0;
}

/** expect-clip TEXT [MS]: wait for the server's clipboard; a last word of
 * digits is the time. */
void cmd_expect_clip(char **w, int n)
{
    char *want = w[1], *last = strrchr(want, ' ');
    char *time[2] = {w[0], NULL};

    (void)n;
    if (last && last[1] && strspn(last + 1, "0123456789") == strlen(last + 1)) {
        time[1] = last + 1;
        *last = '\0';
    }
    texts_said = -1;
    if (pump(clip_is, want, limit(time, time[1] ? 2 : 1, 1)) != 1)
        fail("expect-clip: the server's clipboard is \"%s\"", text_in ? text_in : "(none)");
}

/** Whether the server offers the kinds `arg` and no others. */
static int offers(const void *arg)
{
    int have = flag(&offered);

    return (have < 0 ? 0 : have) == *(const int *)arg;
}

/** Whether it offers the kind `arg`, at least. */
static int offers_one(const void *arg)
{
    return flag(&offered) > 0 && (flag(&offered) & *(const int *)arg);
}

/** expect-offer none|KIND[,KIND]... [MS]: wait until the server offers just
 * these of text, image and files. */
void cmd_expect_offer(char **w, int n)
{
    int want = (strstr(w[1], "text") ? KIND_TEXT : 0) | (strstr(w[1], "image") ? KIND_IMAGE : 0) |
               (strstr(w[1], "files") ? KIND_FILES : 0);

    if (pump(offers, &want, limit(w, n, 2)) != 1)
        fail("expect-offer: the server offers the kinds %#x", (unsigned)offered);
}

/** Whether an answer came. */
static int answered(const void *arg)
{
    (void)arg;
    return flag(&answer);
}

/** Whether the server owes no answer. */
static int idle(const void *arg)
{
    (void)arg;
    return !flag(&asking);
}

/** Wait for the kind, ask the server for a format of it once it answered for
 * the text, and wait for the answer, which is 1 for what was asked for and 2
 * for a refusal. Returns the answer. */
static int ask_for(char **w, int n, int at, int kind, const uint32_t *format)
{
    if (pump(offers_one, &kind, limit(w, n, at)) != 1)
        fail("%s: the server offers the kinds %#x", w[0], (unsigned)offered);
    if (pump(idle, NULL, limit(w, n, at)) != 1)
        fail("%s: the server owes an answer", w[0]);
    ask(*format);
    if (pump(answered, NULL, limit(w, n, at)) != 1)
        fail("%s: the server did not answer", w[0]);
    return answer;
}

/** Fetch a kind, as ask_for() does, and fail when it was refused. */
static void fetch(char **w, int n, int at, int kind, const uint32_t *format)
{
    if (ask_for(w, n, at, kind, format) != 1)
        fail("%s: the server gave none", w[0]);
}

/** expect-refusal image|files [MS]: ask for the picture or the list of files
 * that the server offers, and require it to refuse, as it does past its
 * limits. */
void cmd_expect_refusal(char **w, int n)
{
    static const uint32_t image = CF_DIB;
    int files = strcmp(w[1], "files") == 0;

    if (!files && strcmp(w[1], "image") != 0)
        fail("expect-refusal: %s is neither image nor files", w[1]);
    if (ask_for(w, n, 2, files ? KIND_FILES : KIND_IMAGE, files ? &files_format : &image) != 2)
        fail("expect-refusal: the server gave its %s", w[1]);
}

/** expect-image W H X Y RRGGBB [MS]: fetch the server's picture and check its
 * size and the colour at a place, from the top. */
void cmd_expect_image(char **w, int n)
{
    static const uint32_t format = CF_DIB;
    unsigned width = (unsigned)atoi(w[1]), height = (unsigned)atoi(w[2]);
    unsigned x = (unsigned)atoi(w[3]), y = (unsigned)atoi(w[4]);
    size_t stride = ((size_t)width * 3 + 3) & ~(size_t)3;
    BITMAPINFOHEADER h;
    const uint8_t *p;
    uint32_t c;

    fetch(w, n, 6, KIND_IMAGE, &format);
    if (data_len < sizeof(h))
        fail("expect-image: %zu bytes", data_len);
    memcpy(&h, data_in, sizeof(h));
    if ((unsigned)h.biWidth != width || (unsigned)h.biHeight != height || h.biBitCount != 24 ||
        data_len < sizeof(h) + stride * height || x >= width || y >= height)
        fail("expect-image: it is %dx%d of %u bits", (int)h.biWidth, (int)h.biHeight, h.biBitCount);
    p = data_in + sizeof(h) + stride * (height - 1 - y) + (size_t)x * 3;
    c = (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
    if (c != (uint32_t)strtoul(w[5], NULL, 16))
        fail("expect-image: the colour at %u %u is %06x", x, y, c);
}

/** Fetch one file of the server's into `path`. */
static void paste_file(char **w, int n, UINT32 index, uint64_t size, const char *path)
{
    uint64_t at = size > WHOLE ? size - TAIL : 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

    if (fd < 0)
        fail("paste-files: %s: cannot be made", path);
    while (at < size) {
        CLIPRDR_FILE_CONTENTS_REQUEST q;

        memset(&q, 0, sizeof(q));
        q.common.msgType = CB_FILECONTENTS_REQUEST;
        q.streamId = index + 1;
        q.listIndex = index;
        q.dwFlags = FILECONTENTS_RANGE;
        q.nPositionLow = (UINT32)at;
        q.nPositionHigh = (UINT32)(at >> 32);
        q.cbRequested = size - at < PIECE ? (UINT32)(size - at) : PIECE;
        set_flag(&answer, 0);
        clip->ClientFileContentsRequest(clip, &q);
        if (pump(answered, NULL, limit(w, n, 2)) != 1 || answer != 1 || !data_len ||
            pwrite(fd, data_in, data_len, (off_t)at) != (ssize_t)data_len)
            fail("paste-files: %s: no more than %llu bytes came", path, (unsigned long long)at);
        at += data_len;
    }
    close(fd);
}

/** paste-files DIR [MS]: fetch the files the server offers into a directory. */
void cmd_paste_files(char **w, int n)
{
    FILEDESCRIPTORW *d = NULL;
    UINT32 count = 0, i;

    fetch(w, n, 2, KIND_FILES, &files_format);
    if (cliprdr_parse_file_list(data_in, (UINT32)data_len, &d, &count) != NO_ERROR)
        fail("paste-files: the list cannot be read");
    for (i = 0; i < count; i++) {
        char name[1024], path[4096], *s;

        if (ConvertWCharNToUtf8(d[i].cFileName, ARRAYSIZE(d[i].cFileName), name, sizeof(name)) < 0)
            fail("paste-files: a name cannot be read");
        for (s = name; *s; s++)
            if (*s == '\\')
                *s = '/';
        snprintf(path, sizeof(path), "%s/%s", w[1], name);
        if (d[i].dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            mkdir(path, 0700);
        else
            paste_file(w, n, i, (uint64_t)d[i].nFileSizeHigh << 32 | d[i].nFileSizeLow, path);
    }
    fprintf(stderr, "rdp-probe: pasted %u files\n", count);
    free(d);
}
