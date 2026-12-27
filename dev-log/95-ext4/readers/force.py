"""force.py TREE NAME: widen the moments in which a fault with no lock of the
file meets another in the sources of TREE, a copy of the tree made for it, and
take away what each is guarded by, to show that beside.c finds it.

    none   the longer moments alone, which every page must pass
    turns  a look at the run of an extent tree that is kept beside the file
           takes one that another reader is writing
    refs   reclaim takes a page out of the file though a fault has been lent it
    size   a fault is lent a page behind the end that a cut has set
"""
import sys

WAIT = """
/** Let `n` cycles of the processor pass. */
static void force_wait(unsigned int n)
{
    unsigned int from, now, high;

    __asm__ volatile("rdtsc" : "=a"(from), "=d"(high));
    do {
        __asm__ volatile("rdtsc" : "=a"(now), "=d"(high));
    } while (now - from < n);
}
"""
MOMENTS = {
    "fs/ext4_extents.c": [("    n->extent.index = found->index;\n",
                           "    force_wait(6000);\n    n->extent.index = found->index;\n")],
    "mm/shmem.c": [("    cut_pages(sh, keep, !sh->disk);\n    return 0;\n",
                    "    if (sh->disk) {\n        force_wait(3000000);\n    }\n"
                    "    cut_pages(sh, keep, !sh->disk);\n    return 0;\n")],
    "mm/filemap.c": [("    found = shmem_lend_run(m->sh, pgoff, 1, 1, phys) != 0;\n",
                      "    found = shmem_lend_run(m->sh, pgoff, 1, 1, phys) != 0;\n"
                      "    if (found && pgoff % 4 == 0) {\n        force_wait(1500000);\n    }\n"),
                     ("    int took = shmem_take(&m->ds->sh, pgoff, phys, disk_may_take, m);\n",
                      "    int took;\n\n    force_wait(6000);\n"
                      "    took = shmem_take(&m->ds->sh, pgoff, phys, disk_may_take, m);\n")],
}
GUARDS = {
    "none": [],
    "turns": [("fs/ext4_extents.c", "    return !(turns & 1u) && n->extent.turns == turns;",
               "    (void)turns;\n    return 1;")],
    "refs": [("mm/filemap.c", "paging_frame_refs(phys) == 2))) {\n        return 0;",
              "paging_frame_refs(phys) == 2))) {\n        ;")],
    "size": [("mm/filemap.c", "shmem_lend_run(m->sh, pgoff, 1, 1, phys)",
              "shmem_lend_run(m->sh, pgoff, 1, 0, phys)"),
             ("mm/filemap.c", "shmem_lend_run(m->sh, first, count, 1, phys)",
              "shmem_lend_run(m->sh, first, count, 0, phys)")],
}

for name, moments in MOMENTS.items():
    path = "%s/rach2/sys/%s" % (sys.argv[1], name)
    with open(path) as f:
        text = f.read()
    for old, new in moments + [g[1:] for g in GUARDS[sys.argv[2]] if g[0] == name]:
        if text.count(old) != 1:
            sys.exit("%s: %d places for %r" % (name, text.count(old), old))
        text = text.replace(old, new)
    at = text.index("\n", text.rindex("\n#include")+1) + 1
    with open(path, "w") as f:
        f.write(text[:at] + WAIT + text[at:])
