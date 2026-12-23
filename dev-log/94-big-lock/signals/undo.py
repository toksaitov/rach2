#!/usr/bin/env python3
"""undo.py RACH2 WHAT...: in the copy RACH2 of the kernel's sources, for a test
kernel alone, hold for $TURNS turns, 100,000 if unset, in the window of a race,
and with WHAT undo its repair too. WHAT is held (every hold, no undoing), cont, mark, reset,
timer or core."""
import os
import sys

HOLD = "{ volatile uint32_t w_; for (w_ = 0; w_ < %su; w_++) { } }\n" % os.environ.get("TURNS", "100000")
root, what = sys.argv[1], set(sys.argv[2:])


def edit(name, old, new):
    path = root + "/" + name
    text = open(path).read()
    if text.count(old) != 1:
        sys.exit("undo: %s: %d places for %r" % (name, text.count(old), old[:60]))
    open(path, "w").write(text.replace(old, new))


P = "sys/syscall_proc.c"
if what & {"held", "cont"}:
    edit(P, "    if (def == KSIG_DEFAULT_STOP) {\n        sig_group_stop(signo);",
         "    if (def == KSIG_DEFAULT_STOP) {\n        " + HOLD + "        sig_group_stop(signo);")
if "cont" in what:
    edit(P, "    if (!current_proc->stop_due || tg->stop ||", "    if (tg->stop ||")
MARK = "    self->sig_woken = sig_work_of(self) != 0;\n"
if what & {"held", "mark"}:
    edit(P, MARK, "    { uint32_t work_ = sig_work_of(self) != 0;\n    " + HOLD +
         "    self->sig_woken = work_; }\n")
if "mark" in what:
    edit(P, "    process_t *self = current_proc;\n    uint32_t flags = sig_irq_save();\n\n    { uint32_t",
         "    process_t *self = current_proc;\n    uint32_t flags = 0;\n\n    { uint32_t")
    edit(P, "        proc_work_set(self, WORK_SIGNAL);\n    }\n    sig_irq_restore(flags);\n}\n\n/** Clear the signals `bits`",
         "        proc_work_set(self, WORK_SIGNAL);\n    }\n    (void)flags;\n}\n\n/** Clear the signals `bits`")
    edit(P, "    sig_retarget(self, moved);\n    signal_recalc();\n    sig_irq_restore(flags);\n",
         "    sig_retarget(self, moved);\n    sig_irq_restore(flags);\n    signal_recalc();\n")
RESET = "    *act = *sa;\n"
if what & {"held", "reset"}:
    edit(P, RESET, RESET + "    " + HOLD)
if "reset" in what:
    edit(P, "        if (!due->traced) {\n            sig_action_take(due->signo, &due->act);\n        }\n", "")
    edit(P, "    sig_hold_give(&h);\n}\n\n/**\n * Act on the default action",
         "    sig_hold_give(&h);\n    if (due->signo != 0 && due->signo != SIGKILL && !due->traced) {\n"
         "        sig_action_take(due->signo, &due->act);\n    }\n}\n\n/**\n * Act on the default action")
    edit(P, "    struct k_sigaction *sa = &current_proc->sigacts[signo];\n    uint32_t flags = sig_irq_save();\n",
         "    struct k_sigaction *sa = &current_proc->sigacts[signo];\n    uint32_t flags = 0;\n")
    edit(P, "        sa->handler = KSIG_DFL;\n    }\n    sig_irq_restore(flags);\n",
         "        sa->handler = KSIG_DFL;\n    }\n    (void)flags;\n")
if "timer" in what:
    edit(P, "        h->timers = have && ptimer_hold();\n        sig_lock_take();\n",
         "        sig_lock_take();\n        h->timers = have && ptimer_hold();\n")
CORE = "    core = proc_group_exit(signo, core) && core;\n"
if what & {"held", "core"}:
    edit("kernel.c", CORE, "    if (core) " + HOLD + CORE)
if "core" in what:
    edit("kernel.c", CORE, "    if (core) { current_proc->tg->core_dumping = 1; }\n"
         "    (void)proc_group_exit(signo, core);\n")
