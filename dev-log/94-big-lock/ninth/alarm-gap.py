# alarm-gap.py old|new: run at the top of the tree, has an exec by another
# thread than the first wait some 1 ms, with interrupts on, between the exchange
# of the two ids and the move of the alarm, whose order in the tree the argument
# names. For a test kernel, in no commit.
import sys
f = 'rach2/sys/syscall_proc.c'
s = open(f).read()
wait = '''    {
        uint64_t t0 = arch_cycles();

        while (arch_cycles() - t0 < 4000000u) {
            arch_relax();
        }
    }
'''
ids = '    proc_exchange_pids(current_proc, old);\n'
alarm = '    proc_alarm_take(current_proc, old);\n'
assert s.count(ids) == 1 and s.count(alarm) == 1
first = ids if sys.argv[1] == 'old' else alarm
s = s.replace(first, first + wait)
open(f, 'w').write(s)
