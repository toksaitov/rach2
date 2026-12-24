# hook8.py TREE: boot words for the controls of the four types' nodes.
# k8win opens a window in every hold and look at a node a walk found, k8now frees a node
# at its last reference with no grace period. A freed node is filled with 0x6b, and one
# met so is logged. debugfs's file "g8" makes and removes nodes and tells the counts.
import sys,re
r=sys.argv[1]
def load(p):
    global s,path
    path=r+'/rach2/sys/'+p; s=open(path).read()
def e(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a[:100]); s=s.replace(a,b)
def save(): open(path,'w').write(s)
def inc(t):
    global s
    i=s.index('#include "../'); s=s[:i]+t+s[i:]
decl='int k8_word(int bit);\nvoid k8_look(const char *type, unsigned int refs);\nextern volatile int k8_live[4];\n'
load('fs/vfs.c')
e('static int mount_slots;\n','static int mount_slots;\n'+decl+'''volatile int k8_live[4];
int k8_word(int bit)
{
    static int w = -1;

    if (w < 0) {
        w = (kcmdline_has("k8win") ? 1 : 0) | (kcmdline_has("k8now") ? 2 : 0);
    }
    return w & bit;
}
static unsigned k8_seen;
void k8_look(const char *type, unsigned int refs)
{
    if (refs == 0x6b6b6b6bu && k8_seen++ < 5) {
        klog(KLOG_ERR, "share", "%s: a freed node", type);
    }
}
''')
inc('#include "../cmdline.h"\n'); save()
W='    if (k8_word(1)) {\n        k_udelay(%d);\n    }\n'
# mqueue
load('ipc/mqueue.c')
e('/** Whether the node `i` is a namespace','int k8_word(int bit);\nvoid k8_look(const char *type, unsigned int refs);\nextern volatile int k8_live[4];\n/** Whether the node `i` is a namespace')
e('''    if (!is_root(i)) {
        kfree(((struct mqueue *)i)->name);
    }
    kfree(i);
''','''    if (!is_root(i)) {
        kfree(((struct mqueue *)i)->name);
        ref_add((volatile unsigned int *)&k8_live[0], ~0u);
        k_memset(i, 0x6b, sizeof(struct mqueue));
    }
    kfree(i);
''')
e('''    call_rcu(&q->i.rcu, mq_inode_free);
}
''','''    if (k8_word(2)) {
        mq_inode_free(&q->i.rcu);
        return;
    }
    call_rcu(&q->i.rcu, mq_inode_free);
}
''')
e('''    root->entries++;
''','''    root->entries++;
    ref_add((volatile unsigned int *)&k8_live[0], 1u);
''')
e('''    (void)mnt;
    return is_root(node) || ref_get_live(&((struct mqueue *)node)->refs);
''','''    (void)mnt;
    if (((struct mq_inode *)node)->mode == 0x6b6b6b6bu) {
        k8_look("mqueue hold", 0x6b6b6b6bu);
        return 0;
    }
'''+W%30+'''    if (((struct mq_inode *)node)->mode == 0x6b6b6b6bu) {
        k8_look("mqueue hold", 0x6b6b6b6bu);
        return 0;
    }
    return is_root(node) || ref_get_live(&((struct mqueue *)node)->refs);
''')
e('''    struct mq_inode *i = node;
    struct spinlock *lock = inode_lock(i);
    uint32_t flags = spin_lock_irqsave(lock);
''','''    struct mq_inode *i = node;
    struct spinlock *lock;
    uint32_t flags;

'''+W%30+'''    if (i->mode == 0x6b6b6b6bu) {
        k8_look("mqueue attrs", 0x6b6b6b6bu);
        st->mode = 0;
        return;
    }
    lock = inode_lock(i);
    flags = spin_lock_irqsave(lock);
''')
inc('#include "../udelay.h"\n'); save()
# pstore
load('pstore/inode.c')
e('static struct pstore_file root;\n','static struct pstore_file root;\nint k8_word(int bit);\nvoid k8_look(const char *type, unsigned int refs);\nextern volatile int k8_live[4];\n')
e('''    kfree(f->buf);
    kfree(f);
}
''','''    kfree(f->buf);
    ref_add((volatile unsigned int *)&k8_live[2], ~0u);
    k_memset(f, 0x6b, sizeof(*f));
    kfree(f);
}
''')
e('''        call_rcu(&f->rcu, file_free);
''','''        if (k8_word(2)) {
            file_free(&f->rcu);
            return;
        }
        call_rcu(&f->rcu, file_free);
''')
e('''    return f == &root || ref_get_live(&f->refs);
''',W%30+'''    if (f->refs == 0x6b6b6b6bu) {
        k8_look("pstore hold", f->refs);
        return 0;
    }
    return f == &root || ref_get_live(&f->refs);
''')
e('''    const struct pstore_file *f = node_of(node);
    uint32_t flags = spin_lock_irqsave(&files_lock);

    st->mode =''','''    const struct pstore_file *f = node_of(node);
    uint32_t flags;

'''+W%30+'''    k8_look("pstore attrs", f->refs);
    flags = spin_lock_irqsave(&files_lock);
    st->mode =''')
e('''    f->ino = ++last_ino;
''','''    f->ino = ++last_ino;
    ref_add((volatile unsigned int *)&k8_live[2], 1u);
''')
inc('#include "../udelay.h"\n'); save()
# namespaces
load('proc/ns.c')
e('''    kfree(c);
}
''','''    if (k8_word(2)) {
        k_memset(c, 0x6b, sizeof(*c));
    }
    kfree(c);
}
''')
e('/** Free the namespace `head` is in','int k8_word(int bit);\n/** Free the namespace `head` is in')
e('''    ns_put(&c->owner->c);
    call_rcu(&c->rcu, ns_free_rcu);
''','''    ns_put(&c->owner->c);
    if (k8_word(2)) {
        ns_free_rcu(&c->rcu);
        return;
    }
    call_rcu(&c->rcu, ns_free_rcu);
'''); save()
load('fs/nsfs.c')
e('/** The `hold_unless_gone` of nsfs','int k8_word(int bit);\nvoid k8_look(const char *type, unsigned int refs);\n/** The `hold_unless_gone` of nsfs')
e('''    return !c || ref_get_live(&c->refs);
''',W%30+'''    if (c) {
        k8_look("nsfs hold", c->refs);
    }
    return !c || ref_get_live(&c->refs);
''')
e('''    (void)node;
    st->mode = NSFS_IFREG | 0444u;
    st->uid''','''    if (node) {
    '''+(W%30).replace('\n','\n    ').rstrip()+'''
        k8_look("nsfs attrs", ((struct ns_common *)node)->refs);
    }
    st->mode = NSFS_IFREG | 0444u;
    st->uid''')
inc('#include "../udelay.h"\n'); save()
# debugfs
load('fs/debugfs.c')
e('static uint64_t last_ino = 1;\n','static uint64_t last_ino = 1;\nint snprintf(char *s, __SIZE_TYPE__ n, const char *format, ...);\nint k8_word(int bit);\nvoid k8_look(const char *type, unsigned int refs);\nextern volatile int k8_live[4];\n')
e('''    kfree(n->target);
    kfree(n);
}

/** Drop''','''    kfree(n->target);
    ref_add((volatile unsigned int *)&k8_live[1], ~0u);
    k_memset(n, 0x6b, sizeof(*n));
    kfree(n);
}

/** Drop''')
e('''        call_rcu(&n->rcu, node_free);
''','''        if (k8_word(2)) {
            node_free(&n->rcu);
            return;
        }
        call_rcu(&n->rcu, node_free);
''')
e('''    *link = n;
}
''','''    *link = n;
    ref_add((volatile unsigned int *)&k8_live[1], 1u);
}
''')
e('''    (void)mnt;
    return ref_get_live(&node_of(node)->refs);
''','''    (void)mnt;
'''+W%30+'''    if (node_of(node)->refs == 0x6b6b6b6bu) {
        k8_look("debugfs hold", 0x6b6b6b6bu);
        return 0;
    }
    return ref_get_live(&node_of(node)->refs);
''')
e('''    const struct debugfs_node *n = node_of(node);
    uint32_t flags = spin_lock_irqsave(&tree_lock);

    st->mode =''','''    const struct debugfs_node *n = node_of(node);
    uint32_t flags;

'''+W%30+'''    k8_look("debugfs attrs", n->refs);
    flags = spin_lock_irqsave(&tree_lock);
    st->mode =''')
e('/** Register the kernel\'s own files, once','''static volatile unsigned int k8_owned = 1000;
static void k8_get(void *o)
{
    (void)o;
    ref_get(&k8_owned);
}
static void k8_put(void *o)
{
    (void)o;
    (void)ref_put(&k8_owned);
}
static const struct debugfs_owner k8_owner = {k8_get, k8_put};
static int32_t k8_text(void *data, char *buf, uint32_t cap)
{
    (void)data;
    if (cap > 4) {
        buf[0] = 't';
        buf[1] = 'e';
        buf[2] = 'x';
        buf[3] = 't';
    }
    return 4;
}
static const struct debugfs_text_ops k8_text_ops = {k8_text, NULL};
static int32_t k8_show(void *data, char *buf, uint32_t cap)
{
    (void)data;
    return (int32_t)snprintf(buf, cap, "mqueue %d debugfs %d pstore %d owned %d\\n", k8_live[0], k8_live[1], k8_live[2], (int)k8_owned - 1000);
}
/* 0 or 1: forty makings and removals of the directory g8dN; p: a record. */
static int32_t k8_store(void *data, const char __user *buf, uint32_t len)
{
    static volatile unsigned int id;
    char c, d[16], f[32], l[16];
    int i, big, bad = 0;

    (void)data;
    if (len < 1 || copy_from_user(&c, buf, 1) != 0) {
        return -EFAULT;
    }
    if (c == 'p') {
        struct pstore_record rec;

        k_memset(&rec, 0, sizeof(rec));
        rec.type = PSTORE_TYPE_DMESG;
        rec.id = ref_add(&id, 1u) % 4u;
        rec.buf = kmalloc(8);
        k_memcpy(rec.buf, "record\\n", 8);
        rec.size = 7;
        return pstore_record_add(&rec) ? -ENOMEM : (int32_t)len;
    }
    snprintf(d, sizeof(d), "g8d%c", c);
    snprintf(f, sizeof(f), "g8d%c/a/b", c);
    snprintf(l, sizeof(l), "g8d%c/l", c);
    big = bkl_held();
    if (big) {
        bkl_exit();
    }
    for (i = 0; i < 40; i++) {
        bad |= debugfs_create_dir(d, &k8_owner, d) != 0;
        bad |= debugfs_create_text(f, 0644u, &k8_text_ops, NULL) != 0;
        bad |= debugfs_create_symlink(l, "a/b") != 0;
        k_udelay(40);
        debugfs_remove(d);
        k_udelay(10);
    }
    if (big) {
        bkl_enter();
    }
    return bad ? -EIO : (int32_t)len;
}
static const struct debugfs_text_ops k8_ops = {k8_show, k8_store};
/** Register the kernel\'s own files, once''')
e('''    if (a != 0 || b != 0 || c != 0) {
''','''    (void)debugfs_create_text("g8", 0600u, &k8_ops, NULL);
    if (a != 0 || b != 0 || c != 0) {
''')
inc('#include "../udelay.h"\n#include "../pstore/pstore.h"\n#include "../proc/smp.h"\n'); save()
