/*
 * cliptypes.h: the types by which a desktop's programs know what a clipboard
 * has, and the kinds of proto.h that each is.
 */

#ifndef RDP_SESSION_CLIPTYPES_H
#define RDP_SESSION_CLIPTYPES_H

#include <stddef.h>
#include <stdint.h>

#define CLIP_TYPES 5

/** The types, the better one of a kind first. */
extern const struct clip_type {
    const char *mime;
    uint32_t kind;
} clip_types[CLIP_TYPES];

/** The place of a type in clip_types, or -1. */
int clip_type_find(const char *mime);

/** The most bytes of a kind that pass. */
size_t clip_limit(uint32_t kind);

/**
 * Write what came of a kind as type `i`, which the caller frees. Files, whose
 * names come relative to the directory of rdp-files, become file URIs there.
 * Returns NULL, with *out_len 0, when there is nothing.
 */
char *clip_type_make(int i, const char *data, size_t len, size_t *out_len);

/** The directory, in the user's runtime one, where rdp-files shows the
 * client's files. Returns 0, or -1 when the path is too long. */
int clip_files_dir(char *out, size_t size);

#endif
