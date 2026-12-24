# hook9.py TREE: debugfs's file g9, which registers and withdraws nodes of /dev, and boot
# words for the controls: k9win opens the windows, k9lock leaves reg_lock out of the find
# by name, k9wait the wait for the opens, k9make the mutex of the registrations.
import sys
r=sys.argv[1]
def load(p):
    global s,path
    path=r+'/rach2/sys/'+p; s=open(path).read()
def e(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a[:100]); s=s.replace(a,b)
def save(): open(path,'w').write(s)
load('fs/devfs.c')
i=s.index('#include "../'); s=s[:i]+'#include "../cmdline.h"\n#include "../udelay.h"\n#include "debugfs.h"\n'+s[i:]
e('#define DEVFS_SLOTS_SPARE','#define DEVFS_SLOTS_SPARE_WAS') if '#define DEVFS_SLOTS_SPARE' in s else None
e('static int reg_slot_count;                     /* slots made */\n','''static int reg_slot_count;                     /* slots made */
#undef DEVFS_SLOTS_SPARE
#define DEVFS_SLOTS_SPARE 1
static int k9_word(int bit)
{
    static int w = -1;

    if (w < 0) {
        w = (kcmdline_has("k9win") ? 1 : 0) | (kcmdline_has("k9lock") ? 2 : 0) |
            (kcmdline_has("k9wait") ? 4 : 0) | (kcmdline_has("k9make") ? 8 : 0);
    }
    return w & bit;
}
static void k9_win(int us)
{
    if (k9_word(1)) {
        k_udelay(us);
    }
}
''')
e('''    } else if (f->dev && f->lock == DEV_REG) {
''','''    } else if (f->dev && f->lock == DEV_REG && !k9_word(2)) {
''')
i=s.index('static int dev_find('); j=s.index('\n}\n',i); b=s[i:j]
def bb(a,c):
    global b
    assert b.count(a)==1,a; b=b.replace(a,c)
bb('f->flags = spin_lock_irqsave(&reg_lock);','f->flags = k9_word(2) ? 0 : spin_lock_irqsave(&reg_lock);')
bb('''            f->slot = slot;
''','''            f->slot = slot;
            k9_win(15);
''')
bb('    spin_unlock_irqrestore(&reg_lock, f->flags);','    if (!k9_word(2)) {\n        spin_unlock_irqrestore(&reg_lock, f->flags);\n    }')
s=s[:i]+b+s[j:]
e('''    slot->entry.name = slot->name;
    slot->entry.major = node->major;
''','''    slot->entry.name = slot->name;
    k9_win(5);
    slot->entry.major = node->major;
''')
e('''    slot = reg_slot_take(node->name);
    if (!slot) {''','''    k9_win(20);
    slot = reg_slot_take(node->name);
    if (!slot) {''')
i=s.index('int32_t devfs_node_register('); t=s[i:]
t=t.replace('mutex_lock(&reg_making);','if (!k9_word(8)) mutex_lock(&reg_making);').replace('mutex_unlock(&reg_making);','if (!k9_word(8)) mutex_unlock(&reg_making);').replace('if (slot && !reg_opens_ended(slot)) {','if (slot && !k9_word(4) && !reg_opens_ended(slot)) {')
s=s[:i]+t
e('''int devfs_opens_unlocked(const char *name)
{
    const struct devfs_entry *dev = table_find(name);
''','''int devfs_opens_unlocked(const char *name)
{
    const struct devfs_entry *dev = table_find(name);

    if (name[0] == 'g' && name[1] == '9') {
        return 1;
    }
''')
s+='''
int snprintf(char *s, __SIZE_TYPE__ n, const char *format, ...);
struct g9_node {
    struct devfs_node n;
    unsigned magic;
    char name[16];
};
static volatile int g9_two, g9_freed, g9_refused, g9_held, g9_waited;
static struct file_ops g9_ops;
static int32_t g9_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    char c = (char)(uintptr_t)e->priv;

    return count == 0 ? 0 : copy_to_user(buf, &c, 1) != 0 ? -EFAULT : 1;
}
static int32_t g9_open(struct devfs_node *node, fd_entry_t *e, int flags)
{
    struct g9_node *g = (struct g9_node *)node;
    uint32_t minor = node->minor;

    (void)flags;
    k9_win(80);
    if (*(volatile unsigned *)&g->magic != 0x6739u) {
        __sync_fetch_and_add(&g9_freed, 1);
    }
    e->priv = (void *)(uintptr_t)minor;
    return 0;
}
static int32_t g9_show(void *data, char *buf, uint32_t cap)
{
    (void)data;
    return (int32_t)snprintf(buf, cap, "two %d freed %d refused %d slots %d\\n", g9_two, g9_freed, g9_refused, reg_slot_count);
}
static int32_t g9_store(void *data, const char __user *buf, uint32_t len)
{
    struct g9_node *g;
    int i, id, rc, big;
    char c;

    (void)data;
    if (len < 1 || copy_from_user(&c, buf, 1) != 0) {
        return -EFAULT;
    }
    big = bkl_held();
    if (big) {
        bkl_exit();
    }
    g9_ops.read = g9_read;
    for (i = 0; i < 40; i++) {
        id = c == 'c' ? 2 : i & 1;
        g = kzalloc(sizeof(*g));
        snprintf(g->name, sizeof(g->name), "g9%c", 'a' + id);
        g->magic = 0x6739u;
        g->n.name = g->name;
        g->n.major = 250;
        g->n.minor = (uint16_t)(10 + 10 * id);
        g->n.mode = id == 1 ? 0604 : 0640;
        g->n.ops = &g9_ops;
        g->n.open = g9_open;
        rc = devfs_node_register(&g->n);
        if (rc == 0) {
            if (id == 2 && __sync_fetch_and_add(&g9_held, 1) != 0) {
                __sync_fetch_and_add(&g9_two, 1);
            }
            k_udelay(id == 2 ? 10 : 60);
            if (id == 2) {
                __sync_fetch_and_add(&g9_held, -1);
            }
            devfs_node_unregister(&g->n);
        } else if (rc != -EEXIST || id != 2) {
            __sync_fetch_and_add(&g9_refused, 1);
        }
        k_memset(g, 0x6b, sizeof(*g));
        kfree(g);
    }
    if (big) {
        bkl_enter();
    }
    return (int32_t)len;
}
const struct debugfs_text_ops g9_text_ops;
const struct debugfs_text_ops g9_text_ops = {g9_show, g9_store};
'''
save()
load('fs/debugfs.c')
e('static uint64_t last_ino = 1;\n','static uint64_t last_ino = 1;\nextern const struct debugfs_text_ops g9_text_ops;\n')
e('''    if (a != 0 || b != 0 || c != 0) {
''','''    (void)debugfs_create_text("g9", 0600u, &g9_text_ops, NULL);
    if (a != 0 || b != 0 || c != 0) {
''')
save()
