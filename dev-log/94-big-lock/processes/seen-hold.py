# seen-hold.py: turn the copy's sources into a test kernel for seen.c, with
# the same three holds whether or not the repair is in: 3 ms where the index
# grows and where two records exchange their ids, each between the two ends of
# the move, and 1 ms between a wait's finding of a child and the translation
# of its number. Never committed.


def sub(path, pairs):
    s = open(path).read()
    for a, b in pairs:
        assert s.count(a) == 1, (path, s.count(a), a[:80])
        s = s.replace(a, b)
    open(path, 'w').write(s)


sub('rach2/sys/proc/process.c', [
    ('#include "process.h"\n', '#include "process.h"\n#include "../udelay.h"\n'),
    ('    pid_capacity = capacity;\n    proc_for_each(p)\n',
     '    pid_capacity = capacity;\n    k_udelay(3000);\n    proc_for_each(p)\n'),
    ('    pid_remove(a);\n    pid_remove(b);\n    a->pid = b->pid;\n',
     '    pid_remove(a);\n    pid_remove(b);\n    k_udelay(3000);\n    a->pid = b->pid;\n'),
])
sub('rach2/sys/syscall_proc.c', [
    ('#include "proc/smp.h"\n', '#include "proc/smp.h"\n#include "udelay.h"\n'),
    ('    seen = pid_seen((uint32_t)rc);\n', '    k_udelay(1000);\n    seen = pid_seen((uint32_t)rc);\n'),
])
