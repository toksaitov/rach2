/*
 * cliptypes.c: what a clipboard has, in the types a desktop's programs know.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cliptypes.h"
#include "proto.h"

/* The file managers tell a copy from a move by a type of their own, whose
 * first line is the verb. */
enum { TYPE_UTF8, TYPE_PLAIN, TYPE_PNG, TYPE_URIS, TYPE_GNOME };

const struct clip_type clip_types[CLIP_TYPES] = {
    {"text/plain;charset=utf-8", RDP_CLIP_TEXT}, {"text/plain", RDP_CLIP_TEXT},
    {"image/png", RDP_CLIP_IMAGE},               {"text/uri-list", RDP_CLIP_FILES},
    {"x-special/gnome-copied-files", RDP_CLIP_FILES},
};

int clip_type_find(const char *mime)
{
    int i;

    for (i = 0; i < CLIP_TYPES; i++)
        if (strcmp(mime, clip_types[i].mime) == 0)
            return i;
    return -1;
}

size_t clip_limit(uint32_t kind)
{
    return kind == RDP_CLIP_IMAGE ? RDP_CLIP_IMAGE_MAX
           : kind == RDP_CLIP_FILES ? RDP_CLIP_FILES_MAX
                                    : RDP_CLIP_TEXT_MAX;
}

int clip_files_dir(char *out, size_t size)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    int n = runtime ? snprintf(out, size, "%s/client", runtime) : -1;

    return n < 0 || (size_t)n >= size ? -1 : 0;
}

/** Append a path to `out` as the part of a URI, whose room is three times it. */
static char *escape(char *out, const char *path, size_t len)
{
    static const char plain[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
                                "-._~/!$&'()*+,;=:@";
    size_t i;

    for (i = 0; i < len; i++) {
        if (path[i] && strchr(plain, path[i]))
            *out++ = path[i];
        else
            out += sprintf(out, "%%%02X", (unsigned char)path[i]);
    }
    return out;
}

/** The URIs of the client's files, a line each. */
static char *make_uris(int type, const char *data, size_t len, size_t *out_len)
{
    static const char scheme[] = "file://";
    const char *end = data + len, *eol, *line;
    const char *eol_mark = type == TYPE_URIS ? "\r\n" : "\n";
    char dir[1024], *out, *p;
    size_t lines = 1;

    if (clip_files_dir(dir, sizeof(dir)) < 0)
        return NULL;
    for (line = data; line < end; line++)
        lines += *line == '\n';
    out = malloc(8 + 3 * len + lines * (sizeof(scheme) + 3 * strlen(dir) + 4));
    if (!out)
        return NULL;
    p = out;
    if (type == TYPE_GNOME)
        p += sprintf(p, "copy");
    for (line = data; line < end; line = eol + 1) {
        eol = memchr(line, '\n', (size_t)(end - line));
        if (!eol)
            eol = end;
        if (eol == line)
            continue;
        if (type == TYPE_GNOME)
            p += sprintf(p, "%s", eol_mark);
        p += sprintf(p, "%s", scheme);
        p = escape(p, dir, strlen(dir));
        *p++ = '/';
        p = escape(p, line, (size_t)(eol - line));
        if (type == TYPE_URIS)
            p += sprintf(p, "%s", eol_mark);
    }
    *out_len = (size_t)(p - out);
    return out;
}

char *clip_type_make(int i, const char *data, size_t len, size_t *out_len)
{
    char *out;

    *out_len = 0;
    if (!len)
        return NULL;
    if (clip_types[i].kind == RDP_CLIP_FILES)
        return make_uris(i, data, len, out_len);
    out = malloc(len);
    if (out) {
        memcpy(out, data, len);
        *out_len = len;
    }
    return out;
}
