#!/usr/bin/env python3
"""mutants.py TREE RACE on|off: draw out the window of one race in the kernel's
source at TREE, and with `off` take away what shuts it. Test only.

lists    a space joins the list of those that map a file or a buffer: the list's lock
records  a mapping, a write-back and a last release count a file's record: dshare_lock
maps     a mapping of the first root's files joins their list: maps_lock
zaps     a driver takes a page back between its answer and the entry: the count of zaps
cut      ftruncate stores the length and then unmaps the pages past it: the file's lock
fork     a child joins the list while a walk waits for its parent: a place after the parent's
"""
import re
import sys

tree, race, state = sys.argv[1:]
off = state == 'off'


def wait(cycles):
    return '{ uint64_t t0 = arch_cycles(); while (arch_cycles() - t0 < %uu) { } }\n' % cycles


def once(text, old, new):
    assert text.count(old) == 1, (text.count(old), old)
    return text.replace(old, new)


def unlock(text, lock):
    """Every take and give of `lock` with `flags` made nothing."""
    assert text.count('spin_lock_irqsave(&%s)' % lock) > 0
    return text.replace('spin_lock_irqsave(&%s)' % lock, '0u').replace(
        'spin_unlock_irqrestore(&%s, flags)' % lock, '(void)flags')


def lists(s):
    at = s.index('static int spaces_put(')
    at = s.index('    s->mm[at] = mm;', at)
    s = (s[:at] + wait(300000) + '    if (s->mm[at] && at < s->count) { static uint32_t lost; if (!(lost++ & 63u)) {'
         ' klog(KLOG_WARN, "spaces", "lost %u", lost); } }\n' + s[at:])
    return unlock(s, 's->lock') if off else s


def records(s):
    at = s.index('/** The index in `dshares` of the bucket')
    head, body = s[:at], s[at:]
    head += ('static uint32_t race_add(uint32_t *p, int d)\n{\n    uint32_t v = *(volatile uint32_t *)p;\n'
             + wait(3000) + '    *(volatile uint32_t *)p = v + (uint32_t)d;\n    return v + (uint32_t)d;\n}\n\n')
    for f in ('users', 'refs', 'writers', 'passes'):
        body = re.sub(r'--ds->%s\b' % f, 'race_add(&ds->%s, -1)' % f, body)
        body = re.sub(r'ds->%s\+\+' % f, '(void)race_add(&ds->%s, 1)' % f, body)
        body = re.sub(r'ds->%s--' % f, '(void)race_add(&ds->%s, -1)' % f, body)
    if off:
        body = unlock(body, 'dshare_lock')
        head = head.replace('static struct spinlock dshare_lock',
                            '__attribute__((unused)) static struct spinlock dshare_lock')
    return head + body


def maps(s):
    s = once(s, '    m->next = maps;\n', '    m->next = maps;\n' + wait(5000) +
             '    if (maps != m->next) { static uint32_t lost; if (!(lost++ & 1023u)) {'
             ' klog(KLOG_WARN, "maps", "lost %u", lost); } }\n')
    if off:
        s = unlock(s, 'maps_lock')
        s = s.replace('static struct spinlock maps_lock',
                      '__attribute__((unused)) static struct spinlock maps_lock')
    return s


def zaps(s):
    s = once(s, '    got = f->device(f, pgoff, &phys);\n',
             '    got = f->device(f, pgoff, &phys);\n' + wait(30000))
    if off:
        old = ('region_same(mm, page, f, prot, pgoff, seq)) {\n        vm_file_put(f);\n'
               '        return -1;\n    }\n    vm_file_put(f);\n    if (got != 0) {')
        s = once(s, old, old.replace('pgoff, seq', 'pgoff, mm->zaps').replace(
            '    if (got', '    seq = mm->zaps;\n    if (got'))
    return s


def cut(s):
    give = '    file_unlock(&file, own);\n'
    old = ('    if (rc == 0 && own) {\n        filemap_file_truncated(entry->ofd->vmnt, '
           'entry->ofd->ino, (uint64_t)length);\n    }\n' + give)
    new = old.replace('own) {\n', 'own) {\n' + wait(30000))
    return once(s, old, give + new.replace(give, '') if off else new)


def fork(s):
    return once(s, '} else if (s->mm[i] == parent) {', '} else if (s->mm[i] == parent && !s->cap) {') if off else s


where = {'lists': 'mm/paging.c', 'records': 'mm/filemap.c', 'maps': 'mm/filemap.c',
         'zaps': 'mm/paging.c', 'cut': 'syscall_fs.c', 'fork': 'mm/paging.c'}
name = '%s/rach2/sys/%s' % (tree, where[race])
with open(name) as f:
    source = f.read()
with open(name, 'w') as f:
    f.write(globals()[race](source))
