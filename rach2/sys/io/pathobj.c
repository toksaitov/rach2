/*
 * pathobj.c: O_PATH descriptors of sockets, pipes and anonymous objects, as
 * pathobj.h describes them.
 */

#include "pathobj.h"

#include "../fs/fd.h"
#include "../fs/file.h"
#include "../ipc/pipe.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../proc/process.h"

/** Free the record `o`, and let go of its pipe. */
static void path_object_free(struct path_object *o)
{
    if (o->pipe) {
        pipe_unref(o->pipe);
    }
    kfree(o);
}

/** The last descriptor of the record's description has closed. */
static void path_object_close(fd_entry_t *e)
{
    struct path_object *o = e->priv;

    e->priv = NULL;
    if (o) {
        path_object_free(o);
    }
}

/* Such a descriptor names the object and does nothing to it: every operation
 * but the close is refused by its FD_FLAG_PATH. */
static const struct file_ops path_object_ops = {NULL, NULL, NULL, NULL, path_object_close,
                                                NULL, NULL, 0};

struct path_object *path_object_make(const struct path_object_attrs *attrs, uint32_t magic,
                                     const char *text, struct pipe *pipe)
{
    struct path_object *o = kzalloc(sizeof(*o));

    if (!o) {
        return NULL;
    }
    k_strncpy(o->text, text, sizeof(o->text) - 1);
    o->anon.name = o->text;
    o->anon.whole = 1;
    o->attrs = *attrs;
    o->magic = magic;
    o->pipe = pipe;
    if (pipe) {
        pipe_ref(pipe);
    }
    return o;
}

int32_t path_object_open(struct path_object *o, int cloexec)
{
    int fd = fd_alloc(current_proc->fds);
    fd_entry_t *e;

    if (fd < 0) {
        path_object_free(o);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_ANON;
    e->ops = &path_object_ops;
    e->priv = o;
    e->flags = FD_FLAG_PATH | (cloexec ? FD_FLAG_CLOEXEC : 0u);
    fd_install(current_proc->fds, fd);
    return fd;
}

struct path_object *path_object_of(const struct fd_entry *e)
{
    return e && e->ops == &path_object_ops ? e->priv : NULL;
}
