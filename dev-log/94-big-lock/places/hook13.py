# hook13.py TREE: k13stamp, a new working directory or root is stored whatever changed since its walk; k13gap, 200 us before the store.
import sys
p=sys.argv[1]+'/rach2/sys/fs/vfs.c'; s=open(p).read()
i=s.index('\nint vfs_dirs_store(struct fs_struct *fs'); j=s.index('    dir_hold(&cwd);\n',i)
s=s[:j]+'''    if (kcmdline_has("k13gap")) {
        uint64_t t0 = timer_now_us();
        while (timer_now_us() - t0 < 200) {
            k_barrier();
        }
    }
    if (kcmdline_has("k13stamp")) {
        st = NULL;
    }
'''+s[j:]
open(p,'w').write(s)
