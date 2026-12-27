"""broken.py TREE NAME: take one rule out of the sources of TREE, a copy of the
tree made for it, to show that gone.py finds what the rule is for.

    due     the data of a removed file is dropped although a commit waits for it
    number  a file made after that commit's transaction closed drops, with its
            own data, what is due of the removed file whose number it has
    close   a commit leaves what went dirty before its transaction closed
    held    a freed block is given out before the commit of its free
    open    the data is dropped as the last name goes, though the file is open
    named   a file's data is not named to the transaction that has its blocks
    cut     the data of blocks that a file gives up is dropped although a commit
            waits for it
"""
import sys

FS = "rach2/sys/fs/"
RULES = {
    "due": [("ext2_tx.c", "n->ino, &tid, &closed_at)) {",
             "n->ino, &tid, &closed_at) && n->ino == 0) {")],
    "number": [("ext2_tx.c", "        since = n->made_at;\n", "        since = 0;\n")],
    "close": [("jbd2_tx.c", "tx->closed_at = bcache_marks();", "tx->closed_at = 1;")],
    "held": [("ext2_alloc.c", "    int noted;\n\n    flags = spin_lock_irqsave(&em->held_lock);\n"
              "    noted = held_note(em, g, tid, bit, count);\n",
              "    int noted;\n\n    if (tid) {\n        return;\n    }\n"
              "    flags = spin_lock_irqsave(&em->held_lock);\n"
              "    noted = held_note(em, g, tid, bit, count);\n")],
    "open": [("ext2_names.c", "        ext2_node_unlinked_set(n, 1);\n",
              "        ext2_node_unlinked_set(n, 1);\n        bcache_drop_owned(em->dev, n->ino, 0);\n"),
             ("ext2_names.c", "        ext2_node_unlinked_set(victim, 1);\n",
              "        ext2_node_unlinked_set(victim, 1);\n"
              "        bcache_drop_owned(em->dev, victim->ino, 0);\n")],
    "named": [("ext2_fresh.c", "    rc = ext2_tx_data(em, n, 0, n->size);\n", "    rc = 0;\n")],
    "cut": [("ext2_tx.c", "    (void)jbd2_data_due(em->journal, n->ino, &tid, &since);\n",
             "    (void)tid;\n")],
}

for name, old, new in RULES[sys.argv[2]]:
    path = sys.argv[1] + "/" + FS + name
    with open(path) as f:
        text = f.read()
    if text.count(old) != 1:
        sys.exit("%s: %d places for %r" % (name, text.count(old), old))
    with open(path, "w") as f:
        f.write(text.replace(old, new))
