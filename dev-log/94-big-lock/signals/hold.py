#!/usr/bin/env python3
"""hold.py PTRACE_C: put a hold of 400,000 turns into ptrace_syscall_stop of
the copy PTRACE_C, for a test kernel alone. It stands where the thread has
found itself traced and the kind of its stop is chosen next, so that a tracer
that is killed meanwhile detaches it there. Without the one look at the flags
and the options (ptrace_look) most children of tracerend die by SIGTRAP."""
import sys

HOLD = "    { volatile uint32_t w; for (w = 0; w < 400000u; w++) { } }\n"
AT = "    k_memset(&info, 0, sizeof(info));\n    if (stepping) {\n"

text = open(sys.argv[1]).read()
if text.count(AT) != 1:
    sys.exit("hold: the place was not found once")
open(sys.argv[1], "w").write(text.replace(AT, HOLD + AT))
