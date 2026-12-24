# nsoff.py TREE: a kernel on which off=BITS of its line leaves out 1 the
# reference that a descriptor made by an ioctl of a namespace's has, or 2 the
# count by which a range that /dev/udmabuf pins keeps a seal against writing
# out. With any, and with 1024, which leaves nothing out, both wait there, and a
# freed namespace is filled with a pattern.
import sys
T = sys.argv[1] + '/rach2/sys/'
PAUSE = '{ unsigned int w; for (w = 0; w < %d; w++) __asm__ __volatile__("pause"); }'
def edit(p, pairs):
    s = open(T + p).read()
    for a, b in pairs:
        assert s.count(a) == 1, (a, s.count(a))
        s = s.replace(a, b)
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    s = s[:i] + '\nint kcmdline_has(const char *word);\n#define NS_OFF(bit) kcmdline_has("off=" #bit)\n#define NS_WAIT (NS_OFF(1) || NS_OFF(2) || NS_OFF(1024))\n' + s[i:]
    open(T + p, 'w').write(s)
edit('proc/ns.c', [
    ('    f->ns = c;\n    ns_get(c);\n', '    f->ns = c;\n    if (NS_WAIT) ' + PAUSE % 1000 + '\n    if (!NS_OFF(1)) ns_get(c);\n'),
    ('        ns_put(&c->owner->c);\n    }\n    kfree(c);\n', '        ns_put(&c->owner->c);\n    }\n    if (NS_WAIT) k_memset(c, 0x6b, sizeof(*c));\n    kfree(c);\n'),
])
edit('dmabuf/udmabuf.c', [
    ('        shmem_map_writable(sh) != 0) {', '        (!NS_OFF(2) && shmem_map_writable(sh) != 0)) {'),
    ('    for (i = 0; i < pages && rc == 0; i++) {\n', '    if (NS_WAIT) ' + PAUSE % 2000 + '\n    for (i = 0; i < pages && rc == 0; i++) {\n'),
    ('    shmem_unmap_writable(sh);\n', '    if (!NS_OFF(2)) shmem_unmap_writable(sh);\n'),
])
