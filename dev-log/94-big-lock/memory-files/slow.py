# slow.py TREE: the grace-period thread waits a second before each grace
# period, as one that gets too little of a busy machine does. Test only.
import sys
p=sys.argv[1]+'/rach2/sys/lib/rcu.c'
s=open(p).read()
a='        gp_sleep_tick(gp_begin_due);\n'
assert s.count(a)==1
open(p,'w').write(s.replace(a,'''        {
            uint64_t until = tick_count() + 250u;

            while (tick_count() < until) {
                gp_sleep_tick(gp_tick_due);
            }
        }
'''+a))
