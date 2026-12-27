/*
 * The process system calls: exit, exec, fork and wait, signals, identities,
 * sessions, limits, scheduling and the address space. Each architecture's
 * systab.c puts the handlers in its table; what they share with the other
 * system call files is in syscall_internal.h.
 */
#include "arch/arch.h"
#include "arch/uabi.h"
#include "fpu.h"
#include "lib/lockdep.h"
#include "../kernel.h"
#include "mm/commit.h"
#include "mm/filecache.h"
#include "mm/kheap.h"
#include "mm/regions.h"
#include "klog.h"
#include "syscall.h"
#include "power.h"
#include "serial.h"
#include "panic.h"
#include "kio.h"
#include "kbd.h"
#include "input.h"
#include "mouse.h"
#include "proc/process.h"
#include "proc/refusal.h"
#include "proc/sched.h"
#include "proc/autogroup.h"
#include "proc/futex.h"
#include "proc/pi_mutex.h"
#include "proc/seccomp.h"
#include "proc/ns.h"
#include "proc/filecap.h"
#include "proc/wait_queue.h"
#include "proc/tgroup.h"
#include "proc/ptrace.h"
#include "proc/elf.h"
#include "proc/uimage.h"
#include "proc/sigframe.h"
#include "proc/pidfd.h"
#include "proc/proc_hooks.h"
#include "proc/cgroup/cgroup.h"
#include "proc/rseq.h"
#include "proc/percpu.h"
#include "lib/krandom.h"
#include "lib/kerrno.h"
#include "lib/kirq.h"
#include "lib/ksignal.h"
#include "lib/rcu.h"
#include "fs/fuse/device.h"
#include "fs/overlay/overlay.h"
#include "fs/fd.h"
#include "fs/file.h"
#include "fs/pathbuf.h"
#include "ipc/pipe.h"
#include "io/poll.h"
#include "io/anon.h"
#include "io/inotify.h"
#include "tty/tty.h"
#include "tty/pty.h"
#include "rtc.h"
#include "block/loop.h"
#include "fs/ext2.h"
#include "fs/krffs.h"
#include "fs/devfs.h"
#include "io/timerfd.h"
#include "fs/synthfs.h"
#include "fs/vfs.h"
#include "fs/name.h"
#include "block/usbdisk.h"
#include "fs/permission.h"
#include "fs/procfs.h"
#include "mm/paging.h"
#include "mm/pressure.h"
#include "mm/thp.h"
#include "mm/pagecache.h"
#include "mm/heap.h"
#include "mm/notify.h"
#include "mm/usercopy.h"
#include "mm/vm.h"
#include "lib/kuser.h"
#include "lib/kstring.h"
#include "lib/refcount.h"
#include "display/fb.h"
#include "speaker.h"
#include "audio/audio.h"
#include "network/socket/socket.h"
#include "network/socket/packet.h"
#include "network/socket/raw.h"
#include "network/ethernet/ethernet.h"
#include "network/netif.h"
#include "network/driver/netdev.h"
#include "network/udp/udp.h"
#include "network/tcp/tcp.h"
#include "network/ip/ip.h"
#include "network/ip/icmp.h"
#include "network/net.h"
#include "cmdline.h" /* kcmdline_has, for the rach2.stackoverrun test switch */
#include "mm/filemap.h"
#include "mm/shmem.h"
#include "mm/mm.h"
#include "fs/tmpfs.h"
#include "fs/devfs.h"
#include "timer.h"
#include "vdso.h"
#include "syscall_internal.h"

/* The boot stack, from loader.s, which process 0, the first program and the
 * programs the debug shell starts run on. */
extern char stack[];

/**
 * The page below the base is the heap's guard (`kalloc_guarded`), taken and
 * never mapped, so a thread that runs past the base faults there at once
 * instead of writing over the heap page below; `isr_double_fault` reports it.
 *
 * QEMU can retain code translations in reused frames. Clear every page
 * so translations outside the used part of the stack cannot keep stack
 * stores on its slow write path. Clearing also leaves the child nothing
 * of the stack's previous owner. A heap with no run for a stack is asked again
 * after each batch of clean buffers given back (`mem_heap_room`).
 */
uintptr_t kstack_alloc(void)
{
    void *base;

    do {
        base = kalloc_guarded(KERNEL_STACK_SIZE / PAGE_SIZE);
    } while (base == NULL && mem_heap_room() != 0);
    if (base != NULL) {
        k_memset(base, 0, KERNEL_STACK_SIZE);
    }
    return (uintptr_t)base;
}

/**
 * A stack goes back with the record that names it, a grace period after its
 * last reference went (`proc_ref_put`), or at once when no record was to be
 * had for it; the caller never runs on it.
 *
 * The boot stack is part of the kernel image and not the heap's, and is left
 * as it is. A record whose stack it is can still come here: a thread of a
 * program on the boot stack that calls execve takes its leader's place, and
 * the leader's record goes (`exec_take_leader`).
 */
void kstack_free(uintptr_t top)
{
    if (top != 0 && top != (uintptr_t)stack + KERNEL_STACK_SIZE) {
        kfree_guarded((void *)(top - KERNEL_STACK_SIZE), KERNEL_STACK_SIZE / PAGE_SIZE);
    }
}

/**
 * The page below the stack is the guard `kstack_alloc` leaves below a stack
 * it gives, or the one loader.s leaves below the boot stack, which process
 * 0, the first program and the programs the debug shell starts run on. The
 * double fault's handler and the page fault's call this with the address
 * the processor left in CR2. It answers -1 without reading the process
 * while the panic reads it (`k_panic_reading`), since a fault there may be
 * about the process's record.
 */
int kstack_overrun_pid(uintptr_t addr)
{
    uintptr_t guard;

    if (k_panic_reading() || !current_proc ||
        current_proc->kernel_stack < KERNEL_STACK_SIZE + PAGE_SIZE) {
        return -1;
    }
    guard = current_proc->kernel_stack - KERNEL_STACK_SIZE - PAGE_SIZE;
    return addr - guard < PAGE_SIZE ? (int)current_proc->pid : -1;
}

/* The depth at which the overrun test's descent would turn back; a stack of
 * KERNEL_STACK_SIZE holds fewer than sixteen of its frames. */
#define KSTACK_DESCENT_MAX 4096u

/** One frame of the overrun test's descent: a quarter page of locals, the
 * lowest byte written, so every page the descent reaches is touched. */
static uint32_t kstack_descend(uint32_t depth)
{
    volatile uint8_t frame[1024];

    frame[0] = (uint8_t)depth;
    if (depth >= KSTACK_DESCENT_MAX) {
        return frame[0];
    }
    return kstack_descend(depth + 1) + frame[0];
}

/** The overrun test's descent, on the stack of the running thread; it does
 * not return, and the kernel panics if the descent comes back. */
static void kstack_overrun_run(void)
{
    klog(KLOG_INFO, "kstack", "overrun: pid %d descends its stack at 0x%lx", (int)current_proc->pid,
         (unsigned long)(current_proc->kernel_stack - KERNEL_STACK_SIZE));
    kstack_descend(0);
    k_panic("kstack: overrun: the descent came back");
}

/**
 * `rach2.stackoverrun=fork` on the boot line runs a thread on a stack
 * `kstack_alloc` gives, as a fork's child has one, and
 * `rach2.stackoverrun=boot` descends the boot stack as process 0. The fault
 * is a double fault, since the page fault's own frame cannot be pushed, and
 * its handler reports the thread and stops the machine. The thread's record
 * is taken after its stack, so that it lies above the stack, where a descent
 * that finds no guard cannot write over it. Called once, before the first
 * program; without the option it returns at once.
 */
void kstack_overrun_test(void)
{
    process_t *from = current_proc;
    process_t *thread;
    uintptr_t base;

    if (!from) {
        return;
    }
    if (kcmdline_has("rach2.stackoverrun=boot")) {
        kstack_overrun_run();
    }
    if (!kcmdline_has("rach2.stackoverrun=fork")) {
        return;
    }
    base = kstack_alloc();
    thread = alloc_process();
    if (!thread || !base) {
        k_panic("kstack: overrun: no record or stack for the thread");
        return;
    }
    thread->kernel_stack = base + KERNEL_STACK_SIZE;
    thread->space_root = 0;
    thread->state = PROC_RUNNING;
    setup_process_stack(thread, kstack_overrun_run);
    current_proc = thread;
    switch_context(from, thread);
}

/* The debug shell's loop, in kernel.c, reached when an init exits while the
 * debug shell is the supervisor (rescue mode or the no-init test image). */
extern void shell_loop(void);

extern void shell_reset_input(void);

extern void panic_init_died(void);

static void sig_post_own(process_t *t, int signo, const struct k_siginfo *info);
static int sig_work_of(const process_t *t);
/* The regions of the signal state's lock, defined with the signal code. */
static uint32_t sig_irq_save(void);
static void sig_irq_restore(uint32_t flags);

/**
 * Each descriptor drops its socket reference and its open file description
 * (the seek offset), and its slot is cleared. `proc_files_put` calls it when
 * the last reference to the table goes, which both ends of a process reach
 * (`proc_exit_cleanup`), so sockets, port bindings, TCBs and descriptions
 * are freed however a process ends. An entry dup2 replaced that the calls
 * of a sharer kept is released too, its calls having ended. A second call
 * finds every slot free and does nothing.
 */
void release_fd_table(fd_table_t *table)
{
    fd_entry_t *e;
    int fdi;

    if (!table) {
        return;
    }
    for (fdi = 0; fdi < fd_table_cap(table); fdi++) {
        uint32_t flags = fd_table_lock(table);
        int open;

        e = fd_table_entry(table, fdi);
        open = e->type != FD_TYPE_NONE && !(e->flags & FD_FLAG_RELEASING);

        if (open) {
            e->flags |= FD_FLAG_CLOSING | FD_FLAG_RELEASING;
        }
        fd_table_unlock(table, flags);
        if (!open) {
            continue;
        }
        fd_end(table, fdi, e);
    }
    while ((fdi = fd_gone_take(table, &e)) >= 0) {
        fd_end(table, fdi, e);
    }
}

/** Make `own`, a table of no sharer, the calling thread's in place of its
 * own, which it lets go of; when that was the last hold, its descriptors are
 * released, which may sleep. */
static void files_replace(fd_table_t *own)
{
    fd_table_t *last = fd_table_replace(own, current_proc);

    if (last) {
        release_fd_table(last);
        fd_table_delete(last);
    }
}

void proc_files_put(process_t *p)
{
    fd_table_t *table = p->fds;

    if (fd_table_put(p)) {
        release_fd_table(table);
        fd_table_drop(p);
    }
}

/** End the directories and umask `fs`, whose last count has gone: let go of
 * the two directories' holds, which may sleep, and free them. */
static void fs_end(struct fs_struct *fs)
{
    vfs_dirs_put(fs);
    kfree(fs->cwd_long);
    kfree(fs);
}

struct fs_struct *proc_fs_hold(const process_t *p)
{
    uint32_t flags = task_lock(p);
    struct fs_struct *fs = p->fs;

    if (fs) {
        spin_lock(&fs->lock);
        ref_get(&fs->refs);
        fs->guests++;
        spin_unlock(&fs->lock);
    }
    task_unlock(p, flags);
    return fs;
}

void proc_fs_unhold(struct fs_struct *fs)
{
    uint32_t flags;
    int last;

    if (!fs) {
        return;
    }
    flags = spin_lock_irqsave(&fs->lock);
    fs->guests--;
    last = ref_put(&fs->refs);
    spin_unlock_irqrestore(&fs->lock, flags);
    if (last) {
        fs_end(fs);
    }
}

unsigned int fs_users(struct fs_struct *fs)
{
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    unsigned int users = fs->refs - fs->guests;

    spin_unlock_irqrestore(&fs->lock, flags);
    return users;
}

/** Make `fs`, whose count is the caller's to give, or NULL the directories
 * and umask of `p`, and drop its count of those it had, in one hold of their
 * lock, as Linux's exit_fs and unshare do (fs/fs_struct.c, kernel/fork.c), so
 * that an execve beside it never counts a sharer that no thread is
 * (`exec_fs_hold`). What it had, for the caller to end (`fs_end`), when that
 * was the last count, or NULL. */
static struct fs_struct *fs_exchange(process_t *p, struct fs_struct *fs)
{
    uint32_t flags = task_lock(p);
    struct fs_struct *was = p->fs;
    int last = 0;

    if (was) {
        spin_lock(&was->lock);
    }
    p->fs = fs;
    if (was) {
        last = ref_put(&was->refs);
        spin_unlock(&was->lock);
    }
    task_unlock(p, flags);
    return last ? was : NULL;
}

/** A copy of the directories and the umask `from`, for one holder, or NULL
 * with no memory for it. */
static struct fs_struct *fs_copy(struct fs_struct *from)
{
    struct fs_struct *own = kzalloc(sizeof(*own));

    if (!own) {
        return NULL;
    }
    spin_lock_init(&own->lock, "fs->lock");
    own->refs = 1;
    if (vfs_dirs_copy(own, from) != 0) {
        kfree(own);
        return NULL;
    }
    return own;
}

/** Give `p`, the caller or a child being built, the directories and the
 * umask `own`, a copy with no other holder. What `p` had is given back
 * after. */
static void fs_replace(process_t *p, struct fs_struct *own)
{
    struct fs_struct *was = fs_exchange(p, own);

    if (was) {
        fs_end(was);
    }
}

void proc_fs_put(process_t *p)
{
    struct fs_struct *was = fs_exchange(p, NULL);

    if (was) {
        fs_end(was);
    }
}

/**
 * What the program left running is killed and reaped here while init's last
 * thread is still one the scheduler runs: a leftover asleep in the disk
 * driver with a mount's lock held finishes its call and releases the lock
 * before the signal ends it, and a leftover spinning in user mode takes the
 * signal at its next interrupt, since signals are delivered on the return
 * from an interrupt as well. The shell's resume disables the scheduler, so
 * anything left runnable or holding a lock then would run no further, and
 * the next program would wait on it forever. A zombie is reaped as `wait`
 * reaps one, taken off the zombies under the list lock before its release,
 * which may sleep (`proc_release`), and the walk starts again after each,
 * since the list may have changed while it slept. Kernel threads and the
 * idle record are not user processes and stay, a kernel thread being one that
 * `proc_is_kthread` names, even while it is marked in a call. A user
 * process that has given up its address space in the call that ends it
 * (`proc_exit_cleanup`) may be asleep there, in a file's release, and is
 * waited for until it is a zombie, and reaped; it is sent no signal, since
 * it does not return to user mode. A record a reaper has taken off the
 * zombies is that reaper's to give back.
 *
 * Init's own other threads have left its count and are only waited for. Its
 * first thread runs on the boot stack, on which the shell starts again, so
 * the wait goes on until that thread has switched away for the last time
 * (`on_cpu`).
 *
 * Each turn waits for an interrupt after the switch: a leftover running on
 * another processor takes its signal in that processor's interrupt, and
 * `schedule` returns at once when this processor has nothing else to run.
 */
void proc_end_others(void)
{
    for (;;) {
        process_t *p;
        int alive = 0;
        uint32_t flags = tasklist_write_lock();

        proc_for_each(p)
        {
            if (p == current_proc || p == proc_idle) {
                continue;
            }
            if (p->tg == current_proc->tg) {
                alive += p->state != PROC_ZOMBIE || p->on_cpu;
                continue;
            }
            if (p->state == PROC_ZOMBIE) {
                if (p->pid == p->tgid && !proc_ended(p)) {
                    alive++; /* a leader waits for the rest of its threads */
                    continue;
                }
                break;
            }
            if (p->space_root == 0) {
                alive += !proc_is_kthread(p) && p->state != PROC_UNUSED;
                continue;
            }
            signal_post(p, SIGKILL);
            alive++;
        }
        if (p) {
            p->state = PROC_UNUSED;
        }
        tasklist_write_unlock(flags);
        if (p) {
            proc_release(p);
            continue;
        }
        if (!alive) {
            return;
        }
        schedule();
        idle_wait_irq_on();
    }
}

/** Only a machine with a framebuffer taken has an owner of it to look for, and
 * only a session's leader has a terminal to give up,
 * under `tty_mutex`. The console goes first of the terminals, since its
 * interrupt-side drain (sys/tty/tty.c) would keep taking COM1's bytes for the
 * ending session, a ^C among them, that the kernel's debug shell should
 * read. */
void proc_session_end(void)
{
    if (fb_taken()) {
        fb_release_if_owner(current_proc->tgid);
    }
    if (current_proc->sid != current_proc->tgid) {
        return;
    }
    mutex_lock(&tty_mutex);
    if (tty_console_owned_by_leader((int)current_proc->sid, (int)current_proc->tgid)) {
        tty_vhangup_session(&console_tty);
    }
    pty_release_leader((int)current_proc->sid, (int)current_proc->tgid);
    tty_hung_leader_ends(current_proc->tg);
    mutex_unlock(&tty_mutex);
}

/**
 * Begin the end of the process `tg` with the wait status `code`, with
 * interrupts off: mark it ending, clear a stop in effect and a continue its
 * parent has not collected, and send SIGKILL to every thread, the current
 * one too only when `self_too` is set, since exit_group and a default
 * action end the current thread themselves, as Linux 6.12.115's
 * `complete_signal` and `do_group_exit` replace the group's flags with
 * SIGNAL_GROUP_EXIT and clear its stop (kernel/signal.c:1044-1056,
 * 1372-1392; kernel/exit.c:1070-1098). No stop or continue of the process
 * is reported after it, and `sig_prepare` drops every later signal but a
 * SIGKILL during a core dump.
 */
static void sig_group_end(struct tgroup *tg, int32_t code, int self_too)
{
    struct k_siginfo info;
    process_t *t;

    tg->exiting = 1;
    tg->exit_code = code;
    tg->stop = 0;
    if (tg->leader->jc_status == 0xffff) {
        tg->leader->jc_status = 0;
    }
    k_memset(&info, 0, sizeof(info));
    info.code = SI_KERNEL;
    tgroup_for_each(t, tg)
    {
        if (self_too || t != current_proc) {
            sig_post_own(t, SIGKILL, &info);
        }
    }
}

int proc_group_exit(int32_t code, int core)
{
    struct tgroup *tg = current_proc->tg;
    uint32_t flags = sig_irq_save();
    int begun = !tg->exiting && !tg->exec_task;

    if (begun) {
        tg->core_dumping = core ? 1u : 0u;
        sig_group_end(tg, code, 0);
    }
    sig_irq_restore(flags);
    return begun;
}

/**
 * A thread that is not its process's last only releases what it holds and
 * leaves. The last one releases the process's session, reparents the
 * children to init, publishes the zombie and wakes its parent, then
 * reschedules. Every thread gives up its address space and its descriptors
 * at its end (`proc_exit_cleanup`); its record goes when it is reaped, or at
 * its end when no wait reports it, and its kernel stack with the record. A
 * real init's exit is fatal (panic_init_died); an init exiting under the
 * debug shell returns to it.
 *
 * The plain status line goes out only where the debug shell is the supervisor.
 * There it is how a person, and the harness in its no-token mode, read a
 * transient init's outcome. On an image running `/sbin/init` and a login shell
 * every process exit would print it, a forked child's included, and the shell
 * already answers the question through `$?`. The line that hands the shell
 * back is printed whenever an init returns to the shell: the probe runner
 * scores probes from that one. The line and the harness use the process's
 * status when its end has begun, as Linux 6.12.115's do_exit reports for
 * init (kernel/exit.c:913-915); a signal gives the harness 128 plus its
 * number, never an exit status of zero.
 *
 * In the harness build an init's exit reports its status to QEMU's
 * isa-debug-exit device at once, before the scheduler can switch to a child
 * that is ready, so the runner reads the init's own exit code. A real
 * /sbin/init that exits leaves no reaper, and the kernel panics before the
 * scheduler can give the processor to a ready process and run on with no
 * PID 1.
 *
 * The last thread of an init under the debug shell has ended every other user
 * process on its way (`proc_exit_cleanup`), and returns without scheduling: a
 * child left runnable would take the processor, and the exited init, a zombie,
 * would never be picked again to make the return. Its leader's record, which
 * nobody else reaps, is freed after the idle record has taken the place of
 * this thread's with interrupts off, since an interrupt handler between
 * the two would count its entry in the freed record, and the shell's command
 * line and stdin-wait state are cleared in the same window, so a keyboard
 * interrupt cannot append to a stale command buffer or find a stale stdin
 * waiter; `shell_loop` clears them again on entry. The shell then runs from
 * the top of the boot stack, and interrupts stay off until it does: this
 * thread's own stack goes with its record, and a tick before the change of
 * stacks could switch process 0 away on it.
 *
 * A process that is not init leaves through the scheduler as a zombie its
 * parent reaps; when nothing is ready at that moment, since its parent may be
 * gone, it idles for the next interrupt with interrupts off between checks
 * and schedules on its own, because the timer's preemption is deferred
 * inside a call.
 */
int32_t exit_current(int32_t code)
{
    int status;
    bool is_init;
    uint32_t exiting_pid;
    process_t *dead;

    if (!current_proc) {
        arch_stop();
        return 0;
    }
    if (current_proc->ptrace & PT_TRACED) {
        ptrace_event(PTRACE_EVENT_EXIT, (uint32_t)code);
    }
    signal_exit_begin();
    exiting_pid = current_proc->tgid;
    is_init = (exiting_pid == init_pid && init_pid != 0);
    if (!proc_exit_cleanup(code)) {
        proc_task_dead();
    }
    if (current_proc->tg->exiting) {
        code = current_proc->tg->exit_code;
    }
    status = (code & 0x7F) != 0 ? 128 + (code & 0x7F) : (code >> 8) & 0xFF;
    if (debug_shell_is_home) {
        if ((code & 0x7F) != 0) {
            klog(KLOG_INFO, "process", "killed by signal %d", code & 0x7F);
        } else {
            klog(KLOG_INFO, "process", "exited with status %d", status);
        }
    }

#ifdef RACH2_HARNESS
    if (is_init) {
        harness_exit((uint8_t)status);
    }
#endif

    if (is_init && !debug_shell_is_home) {
        panic_init_died(); /* never returns */
    }

    if (!is_init) {
        proc_task_dead();
    }

    init_end_line(exiting_pid, code);
    console_puts("Init process exited. Returning to kernel debug shell.");

    arch_irq_disable();
    /* The idle task is current before the record is freed, since what the
     * free calls may read the current record. */
    dead = current_proc;
    init_pid = 0;
    sched_adopt(proc_idle);
    if (proc_ended(dead->tg->leader)) {
        proc_release(dead->tg->leader);
    }
    proc_ref_put(dead); /* the processor's, which no switch drops here */

    shell_reset_input();

    sched_disable();

    arch_run_on_stack((uintptr_t)stack + KERNEL_STACK_SIZE, shell_loop);
}

/**
 * exit: end the calling thread with the status its argument has; the
 * process ends with its last thread. A thread's return from its start function
 * makes this call through glibc's and musl's thread code; exit(3) and _exit(2)
 * make exit_group.
 */
long sys_exit(isr_params_t *params)
{
    return exit_current((int32_t)((SC_ARG(params, 0) & 0xFFu) << 8));
}

/**
 * exit_group: end every thread of the process, the process with the status
 * its argument has. The thread ends with the process's status, another's
 * when another thread began the process's end first, or 0 when another
 * thread's execve ends it, as Linux 6.12.115's `do_group_exit` takes it
 * (kernel/exit.c:1070-1098), which its exit event reports.
 */
long sys_exit_group(isr_params_t *params)
{
    int32_t code = (int32_t)((SC_ARG(params, 0) & 0xFFu) << 8);

    if (current_proc) {
        (void)proc_group_exit(code, 0);
        code = current_proc->tg->exiting ? current_proc->tg->exit_code : 0;
    }
    return exit_current(code);
}

/**
 * Drop every descriptor marked close-on-exec.
 *
 * Called by execve once it has committed to the new image so FD_FLAG_CLOEXEC
 * descriptors (set via O_CLOEXEC or fcntl F_SETFD) do not leak into it. Mirrors
 * sys_close's per-type teardown. Scans from fd 0: stdio is not close-on-exec by
 * default, but a program may set FD_CLOEXEC on it, and Linux honors that here.
 */
static void close_cloexec_fds(void)
{
    int fd;

    for (fd = 0; fd < fd_table_cap(current_proc->fds); fd++) {
        fd_entry_t *entry = fd_get(current_proc->fds, fd);

        if (!entry || !(entry->flags & FD_FLAG_CLOEXEC) ||
            fd_close_claim(current_proc->fds, fd, &entry) != 1) {
            continue;
        }
        fd_release_backing(entry);
        fd_free_after(current_proc->fds, fd, entry);
    }
}

/*
 * A file execve reads: the program, a script's interpreter, or the dynamic
 * linker a PT_INTERP names. It is read through a handle on the node its
 * resolution held, opened once and released after the load, so the load reads
 * the file whose rights and set-id bits the exec checked, whatever is put at
 * its path meanwhile. It lives in the caller's own exec workspace below,
 * because a read of a mounted volume sleeps and a second exec runs while it
 * does.
 */
struct exec_file {
    struct vfs_ref ref; /* the mount is NULL while the file is not open */
    void *handle;
    struct vm_file *map; /* a private mapping of the file for its segments, or NULL */
    int32_t err;         /* the errno of a failed read, which execve reports */
    int readable;        /* whether the caller may read the file itself */
};

/* What a program's set-id bits and file capabilities would do: the bits that
 * apply, the file owner's ids they would give, and the capabilities. */
struct exec_setid {
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    struct filecap cap;
};

/**
 * An `elf_read_fn` over an `exec_file`. A whole page of a mounted file at a
 * page's offset, which is what the loader reads of a segment, comes from the
 * file page cache when it has it, and is kept there when it has not, so a
 * program started again reads no page of its text from the disk. The count
 * read, or -1 with the error of the read in `f->err`.
 */
static int exec_file_read(void *ctx, void *dst, uint32_t count, uint32_t off)
{
    struct exec_file *f = ctx;
    int page = count == PAGE_SIZE && off % PAGE_SIZE == 0;
    const fd_entry_t *behind = page ? overlay_behind(f->ref.mnt, f->handle) : NULL;
    struct vfs_ref at = f->ref; /* the file as the page cache knows it */
    uint32_t epoch = 0;
    int32_t got;

    if (behind) {
        at.mnt = behind->ofd->vmnt;
        at.node = behind->ofd->vnode;
    }
    if (page) {
        epoch = filecache_epoch(at.mnt, at.node);
        if (filecache_read_node(at.mnt, at.node, off / PAGE_SIZE, dst)) {
            return (int)count;
        }
    }
    got = vfs_read(f->ref.mnt, f->handle, dst, count, off);
    if (got < 0) {
        f->err = got;
        return -1;
    }
    if (page && got == PAGE_SIZE) {
        filecache_store_node(at.mnt, at.node, off / PAGE_SIZE, dst, epoch);
    }
    return (int)got;
}

/**
 * The error execve answers for a load of the file `f` the ELF loader failed
 * with `rc`: the error of a read, which the loader can only call -EIO, else
 * `rc`, with a malformed image, -ENOEXEC, answered as `malformed`.
 */
static int32_t exec_load_err(const struct exec_file *f, int rc, int32_t malformed)
{
    if (f->err != 0) {
        return f->err;
    }
    return rc == -ENOEXEC ? malformed : rc;
}

/** Release the handle and the node `f` holds, if any, and the mapping of the
 * file the loader did not take. */
static void exec_file_close(struct exec_file *f)
{
    if (f->map) {
        vm_file_put(f->map);
        f->map = NULL;
        mm_reap();
    }
    if (f->ref.mnt) {
        vfs_release(f->ref.mnt, f->handle);
        vfs_ref_release(&f->ref);
        f->ref.mnt = NULL;
        f->handle = NULL;
    }
}

/* The most of a script's first line that execve reads to parse it, `#!`
 * included: Linux's BINPRM_BUF_SIZE. */
#define EXEC_SHEBANG_MAX 256

/* The most scripts an exec passes through to reach a program, each the
 * interpreter of the one before; one more is -ELOOP, as Linux's
 * `exec_binprm` allows. */
#define EXEC_SCRIPT_LEVELS 5

/* execveat(2)'s flags, as <fcntl.h> numbers them. */
#define EXEC_AT_FDCWD            (-100)
#define EXEC_AT_SYMLINK_NOFOLLOW 0x100u
#define EXEC_AT_EMPTY_PATH       0x1000u

/* How execve or execveat named the program: the directory a relative path
 * is taken from, a descriptor or EXEC_AT_FDCWD; the path; the vectors; and
 * execveat's flags, 0 for execve. */
struct exec_call {
    int dirfd;
    const char __user *path;
    char *const __user *argv;
    char *const __user *envp;
    uint32_t flags;
};

/*
 * Where execve has the program's path, the new image's arguments and the
 * new image itself until it commits.
 *
 * Each call has a workspace of its own in the heap, which the caller's record
 * points at until the call ends, so a record freed during one gives it back
 * too. A program on a mounted volume is read through the buffer cache, which
 * sleeps, so a second execve runs while the first is inside a read, and a
 * workspace shared by the two would let the second overwrite the first's
 * arguments, its open file and the reference its resolution holds.
 * `in_syscall` stops the timer from scheduling; it does not stop a call that
 * gives the processor up.
 *
 * The strings are in `args`, the pages of the new stack (`proc/uimage.h`),
 * and the image is built in `mm`, an address space of its own, made before
 * the program is opened so that it keeps the program's file from the open
 * on, so every limit and every failure of the load is found while there is
 * still a caller to return an error to.
 */
struct exec_state {
    struct exec_file prog; /* the file being read */
    struct exec_setid id;
    struct uimage args;
    struct mm *mm; /* the new image's address space until it commits */
    /* The scripts the exec went through, the first first, closed at its end as
     * Linux's `exec_binprm` closes them; NULL after the last. */
    struct open_file *scripts[EXEC_SCRIPT_LEVELS + 1];
    uint32_t argc;
    uint32_t envc;
    /* The credentials the new image runs with, a copy of the caller's in
     * which `exec_ids` sets the effective ids and the permitted, effective
     * and ambient sets; the caller's until it commits. */
    struct cred *cred;
    int regains; /* its permitted set has one its caller's lacks */
    /* A set-id bit applies or the set would grow, which clears the persona's
     * PER_CLEAR_ON_SETID flags whether or not the exec is unsafe. */
    int per_clear;
    int secure;      /* AT_SECURE */
    int unreadable;  /* an image loaded is one the caller may not read */
    int compat;      /* the program is an i386 one (`exec_classify`) */
    int path_gone;   /* its path is a close-on-exec descriptor's (`exec_name`) */
    uintptr_t entry; /* where the new image starts */
    /* The new image's layout (`exec_layout`): the address just past its
     * stack, its mmap base, a position-independent program's base, and how
     * far above the program's end its heap starts; and the persona it runs
     * with. */
    uintptr_t stack_top;
    uintptr_t mmap_base;
    uintptr_t dyn_base;
    uintptr_t heap_shift;
    uint32_t persona;
    elf_layout_t layout;
    elf_layout_t ilayout; /* the interpreter's */
    elf_image_t img;
    elf_image_t iimg;          /* the interpreter's */
    fd_table_t *files;         /* the caller's own table (`exec_files`) */
    struct fs_struct *fs_held; /* holds off CLONE_FS (`exec_ids`) */
    int guarded;               /* holds cred_guard_mutex (`exec_guard`) */
    int path_end;              /* how `path` named a directory by its end */
    char path[VFS_PATH_MAX];
    /* `path` in a path page that keeps the directory a relative path starts
     * at (`path_buf_set_dir`), for the walk of the program or of an
     * interpreter; NULL once walked. */
    char *walk;
    /* The name of the file open in `prog`, in a path page, as Linux's
     * bprm->interp has it: the program's as `exec_name` leaves it, and then
     * that of each interpreter as its script's line has it. */
    char *name;
    /* The base name of the first `#!` script, which names the new image's
     * comm in place of its interpreters', as Linux names it by
     * bprm->filename; empty for a program run directly or named by its
     * descriptor alone (`exec_name_file`). */
    char script[16];
    char shebang_line[EXEC_SHEBANG_MAX + 1];
};

/**
 * Keep every tracer and every filter for all threads out of the caller's
 * process until the exec of `s` commits or fails (`exec_unguard`), as Linux's
 * `prepare_bprm_creds` does, so that the rights `exec_ids` chooses are right
 * when the image gets them. A second thread's exec waits here too, and the
 * SIGKILL of the first (`exec_one_thread`) ends its wait. 0, or -EINTR for a
 * signal, after which the call starts again with or without a handler.
 */
static int32_t exec_guard(struct exec_state *s)
{
    if (mutex_lock_interruptible(&current_proc->tg->cred_guard_mutex) != 0) {
        current_proc->restart_kind = RESTART_NOINTR;
        return -EINTR;
    }
    s->guarded = 1;
    return 0;
}

/** End what `exec_guard` began for `s`, if it did. */
static void exec_unguard(struct exec_state *s)
{
    if (s->guarded) {
        s->guarded = 0;
        mutex_unlock(&current_proc->tg->cred_guard_mutex);
    }
}

/** Give back the current process's exec workspace, if it has one: the hold on
 * tracers and filters, the file held open, the frames of a stack no page
 * directory took, the scripts it went through, the address space of an image
 * that did not commit, the references to the files the images map, which their
 * regions hold on their own, the storage of a descriptor table it did not
 * install, which holds no references, the hold on CLONE_FS, the credentials of
 * an image that did not commit, and the workspace itself. */
static void exec_release(void)
{
    struct exec_state *s = current_proc->exec_ws;
    int i;

    if (s == NULL) {
        return;
    }
    exec_unguard(s);
    if (s->fs_held != NULL) {
        uint32_t flags = spin_lock_irqsave(&s->fs_held->lock);

        s->fs_held->in_exec--;
        spin_unlock_irqrestore(&s->fs_held->lock, flags);
    }
    exec_file_close(&s->prog);
    uimage_release(&s->args);
    for (i = 0; i <= EXEC_SCRIPT_LEVELS; i++) {
        fd_ofd_unref(s->scripts[i]);
    }
    mm_put(s->mm);
    vm_file_put(s->img.file);
    vm_file_put(s->iimg.file);
    mm_reap();
    if (s->files != NULL) {
        fd_table_delete(s->files);
    }
    path_buf_put(s->walk);
    path_buf_put(s->name);
    cred_put(s->cred);
    kfree(s);
    current_proc->exec_ws = NULL;
}

/** Keep the base name of the script at `s->path` in `s->script`, which
 * names the new image's comm in place of its interpreter's, unless an
 * earlier script of the exec named it. */
static void exec_keep_script(struct exec_state *s)
{
    const char *base = s->path;
    const char *p;

    if (s->script[0]) {
        return;
    }
    for (p = s->path; *p; p++) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    k_strncpy(s->script, base, sizeof(s->script) - 1);
}

/** Whether `c` is a blank of a `#!` line, a space or a tab. */
static int shebang_blank(char c)
{
    return c == ' ' || c == '\t';
}

/** The first byte from `p` to `last`, inclusive, that is not a blank, or
 * NULL; Linux's `next_non_spacetab`. */
static char *shebang_word(char *p, const char *last)
{
    for (; p <= last; p++) {
        if (!shebang_blank(*p)) {
            return p;
        }
    }
    return NULL;
}

/** The first blank or NUL from `p` to `last`, inclusive, or NULL; Linux's
 * `next_terminator`. */
static char *shebang_gap(char *p, const char *last)
{
    for (; p <= last; p++) {
        if (shebang_blank(*p) || *p == '\0') {
            return p;
        }
    }
    return NULL;
}

/**
 * Find the end of the `#!` line in `b`, EXEC_SHEBANG_MAX bytes read from a
 * script and padded with NULs, as Linux's `load_script` does: the first
 * newline before any NUL, or else the buffer's last byte when a blank or
 * NUL follows the interpreter's name there, so that the argument may be
 * cut short and the name never is. The end is moved back over blanks.
 * NULL when no end is found.
 */
static char *shebang_end(char *b)
{
    char *last = b + EXEC_SHEBANG_MAX - 1;
    char *end = NULL;
    int i;

    for (i = 0; i < EXEC_SHEBANG_MAX && b[i]; i++) {
        if (b[i] == '\n') {
            end = b + i;
            break;
        }
    }
    if (end == NULL) {
        end = shebang_word(b + 2, last);
        if (end == NULL || shebang_gap(end, last) == NULL) {
            return NULL;
        }
        end = last;
    }
    while (shebang_blank(end[-1])) {
        end--;
    }
    return end;
}

/**
 * Rewrite an exec of a script into an exec of its interpreter.
 *
 * A file whose first two bytes are `#!` names the program that runs it. As
 * on Linux, the first EXEC_SHEBANG_MAX bytes hold that line (`shebang_end`):
 * the interpreter is its first word, and its one argument is the rest less
 * the blanks around it, blanks within it kept, up to a NUL; the program
 * then runs as `interpreter [argument] script original-arguments...`, so
 * that a program such as a DHCP client can exec a script directly. A line
 * with no end inside the buffer before or within the interpreter's name is
 * -ENOEXEC, since a truncated name may name a different program that
 * exists; an argument is cut at the buffer's end, as the interpreter can
 * read the line again itself.
 *
 * The arguments on the new stack are rewritten as Linux's `load_script`
 * rewrites them: argv[0] is taken away, and the script's name, the argument
 * and the interpreter are put below the rest, under the limits the caller's
 * strings met. The script's name, `s->name`, is the path the caller passed,
 * or "/dev/fd/N" and what follows for a descriptor of execveat's, and that
 * of a script that is an interpreter the text of the line before; it then
 * becomes the interpreter's, as `path` does, and the first script's base name
 * is kept in `script` for the new image's comm. The script is read through
 * `read` over `ctx`, which `exec_script` makes `exec_file_read` over the
 * program it opened.
 *
 * The interpreter's path is made canonical, as a path from a caller is, a
 * relative one joined to the working directory, of execveat too, as Linux
 * opens it (`path_from_text`): `s->walk` is the page for its walk, and
 * `s->path_end` says how it named a directory by its end, which the open of
 * the interpreter answers for.
 *
 * @param argc the argument count, updated when the vector grows.
 * @return 1 when rewritten, 0 when the file is not a script, or a negative
 *         errno for one whose line has no end or names nothing, whose name
 *         the exec closes (`path_gone`, -ENOENT), whose arguments no longer
 *         fit, or whose interpreter's path has no page or is too long once
 *         joined.
 */
static int32_t exec_shebang(struct exec_state *s, uint32_t *argc,
                            int (*read)(void *, void *, uint32_t, uint32_t), void *ctx)
{
    char *b = s->shebang_line;
    char *end, *interp, *sep;
    char *arg = NULL;
    int32_t rc;

    k_memset(b, 0, sizeof(s->shebang_line));
    if (read(ctx, b, EXEC_SHEBANG_MAX, 0) < 2 || b[0] != '#' || b[1] != '!') {
        return 0;
    }
    end = shebang_end(b);
    interp = end ? shebang_word(b + 2, end) : NULL;
    if (interp == NULL || interp == end) {
        return -ENOEXEC; /* no interpreter is named */
    }
    sep = shebang_gap(interp, end);
    if (sep && *sep != '\0') {
        arg = shebang_word(sep, end);
    }
    *end = '\0';
    if (arg != NULL) {
        *sep = '\0';
    }
    if (s->path_gone) {
        return -ENOENT;
    }

    rc = uimage_drop_first(&s->args);
    if (rc == 0) {
        rc = uimage_push(&s->args, s->name);
    }
    if (rc == 0 && arg != NULL) {
        rc = uimage_push(&s->args, arg);
        (*argc)++;
    }
    if (rc == 0) {
        rc = uimage_push(&s->args, interp);
    }
    if (rc != 0) {
        return rc;
    }
    (*argc)++;

    exec_keep_script(s);
    k_memcpy(s->name, interp, k_strlen(interp) + 1u);
    rc = path_from_text(EXEC_AT_FDCWD, interp, &s->walk, &s->path_end);
    if (rc != 0) {
        return rc;
    }
    k_memcpy(s->path, s->walk, k_strlen(s->walk) + 1u);
    return 1;
}

/** Whether the kernel's user id `uid` is root in the caller's user
 * namespace. */
static int uid_is_root(uint32_t uid)
{
    return uid_seen(uid) == 0;
}

/**
 * Move the capabilities of the copy `c` with a change of its user ids from
 * those of `old`, the real, effective and saved ones, as Linux's
 * `cap_emulate_setxuid` does unless SECBIT_NO_SETUID_FIXUP is set, so that
 * a program written for the uid alone gains and loses privilege with it.
 * When ids of which one was root all leave it, the permitted and effective
 * sets empty, unless SECBIT_KEEP_CAPS keeps them, and the ambient set
 * empties whatever the bits, since a program that drops root before an
 * exec expects the image to have nothing. An effective id that leaves root
 * empties the effective set, and one that comes to root from another makes
 * it the permitted set.
 */
static void caps_fix_setuid(struct cred *c, const struct cred *old)
{
    int had = uid_is_root(old->ruid) || uid_is_root(old->euid) || uid_is_root(old->suid);
    int has = uid_is_root(c->ruid) || uid_is_root(c->euid) || uid_is_root(c->suid);
    uint32_t i;

    if (!c->caps_own) {
        /* The sets the old effective id gave (`cap_word`), since the ids
         * have moved already. */
        for (i = 0; i < 2; i++) {
            c->cap_prm[i] = c->cap_eff[i] = uid_is_root(old->euid) ? CAP_FULL_WORD(i) : 0u;
        }
        c->caps_own = 1;
    }
    if (c->securebits & SECBIT_NO_SETUID_FIXUP) {
        return;
    }
    for (i = 0; i < 2; i++) {
        if (had && !has) {
            if (!(c->securebits & SECBIT_KEEP_CAPS)) {
                c->cap_prm[i] = 0;
                c->cap_eff[i] = 0;
            }
            c->cap_amb[i] = 0;
        }
        if (uid_is_root(old->euid) && !uid_is_root(c->euid)) {
            c->cap_eff[i] = 0;
        }
        if (!uid_is_root(old->euid) && uid_is_root(c->euid)) {
            c->cap_eff[i] = c->cap_prm[i];
        }
    }
}

/**
 * Move the effective set of the copy `c` with a change of its file-system
 * user id from `old` to `uid`, as Linux's `cap_task_fix_setuid` does for
 * setfsuid unless SECBIT_NO_SETUID_FIXUP is set: from root the capabilities
 * of CAP_FS_SET leave it, and to root those of them the permitted set has
 * come back.
 */
static void caps_fix_setfsuid(struct cred *c, uint32_t old, uint32_t uid)
{
    static const uint32_t fs[2] = {CAP_FS_WORD0, CAP_FS_WORD1};
    uint32_t i;

    cap_own(c);
    if (c->securebits & SECBIT_NO_SETUID_FIXUP) {
        return;
    }
    for (i = 0; i < 2; i++) {
        if (uid_is_root(old) && !uid_is_root(uid)) {
            c->cap_eff[i] &= ~fs[i];
        }
        if (!uid_is_root(old) && uid_is_root(uid)) {
            c->cap_eff[i] |= fs[i] & c->cap_prm[i];
        }
    }
}

/**
 * The end of every call that sets user ids, past its early return for one
 * that changes nothing: the calling thread takes the copy `c`, whose real,
 * effective and saved user ids the call has set. Its file-system user id is
 * the effective one again, as Linux makes it in each of them whether or not
 * the call moved the effective id, and its capabilities move with the ids
 * (`caps_fix_setuid`). 0, or -ENOMEM with nothing changed when the real
 * user's count of records has no room.
 */
static long uids_commit(struct cred *c)
{
    if (proc_charge_user(current_proc, c->ruid) != 0) {
        cred_put(c);
        return -ENOMEM;
    }
    c->fs_own &= ~PROC_FSUID_OWN;
    caps_fix_setuid(c, current_proc->cred);
    cred_commit(c);
    return 0;
}

/** `uids_commit` for the calls that set group ids: the file-system group id
 * follows the effective one, and the capabilities stay as they are. */
static long gids_commit(struct cred *c)
{
    c->fs_own &= ~PROC_FSGID_OWN;
    cred_commit(c);
    return 0;
}

/** Whether the caller holds `cap`, CAP_SETUID or CAP_SETGID, in its user
 * namespace, which lets it set any id that namespace maps, as Linux's
 * `ns_capable_setid` asks. */
static int id_capable(uint32_t cap)
{
    return ns_capable(current_proc, proc_userns(current_proc), cap);
}

/**
 * Take the ids a setter names, `n` of them at `v`, in the caller's user
 * namespace (`uid_named`, or `gid_named` for groups), as the kernel's,
 * SC_ID_KEEP left as it is. 0, or -EINVAL for one the namespace does not
 * map.
 */
static int32_t ids_named(uint32_t *v, int n, int gid)
{
    int i;

    for (i = 0; i < n; i++) {
        int64_t k;

        if (v[i] == SC_ID_KEEP) {
            continue;
        }
        k = gid ? gid_named(v[i]) : uid_named(v[i]);
        if (k < 0) {
            return -EINVAL;
        }
        v[i] = (uint32_t)k;
    }
    return 0;
}

/**
 * What an exec's credentials change beside the ids, as Linux's exec does.
 * Called once the process has its new ids. The new image's address space
 * `mm` is dumpable unless the image runs with an effective id other than the
 * real one, its effective or file-system ids moved (`ids_moved`), its
 * permitted set has a capability its caller's lacked (`grew`), or an image it
 * loaded is one the caller may not read (`unreadable`), whose bytes a core
 * file or a tracer's attach would give the caller, as Linux's `would_dump`
 * has it. An exec whose set-id bits were ignored is thus dumpable, though it
 * is secure (`secure`, AT_SECURE). A secure exec, or one that moved those ids
 * or grew the permitted set, clears the parent-death signal, as Linux's
 * `commit_creds` clears it; a secure exec lowers a soft RLIMIT_STACK above
 * 8 MiB to 8 MiB, under the list lock as `rlimit_change`, so that it writes
 * over no limit that another process sets meanwhile. The flag is set before the
 * address space is installed, so no other process sees the image dumpable
 * while it runs with new ids.
 */
static void exec_privileges(struct mm *mm, int secure, int unreadable, int ids_moved, int grew)
{
    const process_t *p = current_proc;
    uint32_t flags;
    int moved = ids_moved || grew;
    int apart = p->cred->euid != p->cred->ruid || p->cred->egid != p->cred->rgid;

    mm->dumpable = apart || moved || unreadable ? 0u : 1u;
    if (secure || moved) {
        current_proc->pdeath_signal = 0;
    }
    if (secure) {
        flags = tasklist_read_lock();
        if (current_proc->rlim[RLIM_STACK].cur > RLIM_STACK_DEFAULT) {
            current_proc->rlim[RLIM_STACK].cur = RLIM_STACK_DEFAULT;
        }
        tasklist_read_unlock(flags);
    }
}

/** The stack's growth at an exec below the pages its arguments took. */
#define EXEC_STACK_EXPAND 131072UL

uintptr_t exec_stack_span(uintptr_t top, uintptr_t mmap_base, uintptr_t bottom, unsigned long limit,
                          uintptr_t *base)
{
    uintptr_t rlim = limit & ~(unsigned long)(PAGE_SIZE - 1);
    uintptr_t size = rlim;
    uintptr_t floor;

    if (size > top - mmap_base) {
        size = top - mmap_base;
    }
    floor = top - size;
    if (floor > bottom) {
        floor = bottom;
    }
    size = top - bottom + EXEC_STACK_EXPAND;
    if (size > rlim) {
        size = rlim;
    }
    *base = top - size;
    if (*base < floor) {
        *base = floor;
    }
    if (*base > bottom) {
        *base = bottom;
    }
    return top - PAGE_SIZE - floor;
}

/**
 * Read pointer `i` of the user vector `vec` into `*ptr`: a pointer of the
 * caller's ABI, 4 bytes for an i386 call, as Linux's `get_user_arg_ptr`
 * reads a compat execve's. 0, or -EFAULT.
 */
static int32_t exec_vec_get(char *const __user *vec, uint32_t i, uintptr_t *ptr)
{
    if (sizeof(void *) > 4u && in_compat_syscall()) {
        uint32_t p32;
        const void __user *at =
            (const void __force __user *)((__force uintptr_t)vec + (uintptr_t)i * 4u);

        if (copy_from_user(&p32, at, 4u) != 0) {
            return -EFAULT;
        }
        *ptr = p32;
        return 0;
    }
    return copy_from_user(ptr, (const void __user *)&vec[i], sizeof(*ptr)) != 0 ? -EFAULT : 0;
}

/**
 * Count the pointers of the user vector `vec` before its NULL into `*n`, as
 * Linux's `count` counts them; a NULL `vec` has none. More than `max` is
 * -E2BIG, found without reading on to the end, and a pointer that cannot be
 * read is -EFAULT.
 */
static int32_t exec_count(char *const __user *vec, uint32_t max, uint32_t *n)
{
    uint32_t i;

    *n = 0;
    if (vec == NULL) {
        return 0;
    }
    for (i = 0;; i++) {
        uintptr_t ptr;

        if (exec_vec_get(vec, i, &ptr) != 0) {
            return -EFAULT;
        }
        if (ptr == 0) {
            *n = i;
            return 0;
        }
        if (i == max) {
            return -E2BIG;
        }
        if ((i & 1023u) == 1023u) {
            sched_service_point();
        }
    }
}

/**
 * Copy the `n` strings of the user vector `vec` onto the new stack `u`, the
 * last first, as Linux's `copy_strings` copies them: each pointer is read
 * again, and a string that cannot be read is -EFAULT, one past the length
 * limit or the budget -E2BIG.
 */
static int32_t exec_copy_strings(struct uimage *u, char *const __user *vec, uint32_t n)
{
    while (n > 0) {
        uintptr_t ptr;
        int32_t rc;

        n--;
        if (exec_vec_get(vec, n, &ptr) != 0) {
            return -EFAULT;
        }
        rc = uimage_push_user(u, (const char __user *)ptr);
        if (rc != 0) {
            return rc;
        }
    }
    return 0;
}

/**
 * Copy the program's name and the vectors of the call `c` onto the new
 * stack in `s`, and count them into `s->argc` and `s->envc`, as Linux's
 * `do_execveat_common` does.
 *
 * Both vectors are counted first, and their pointers are measured against
 * the budget `uimage_start` sets from the soft RLIMIT_STACK. The strings
 * follow, the name `exec_name` left at the top, then the environment and
 * then the arguments, each vector last string first. An empty argv gets one
 * empty string, so a program that starts reading at argv[1] does not read
 * the environment. 0, -E2BIG, -EFAULT or -ENOMEM.
 */
static int32_t exec_copy_args(struct exec_state *s, const struct exec_call *c)
{
    char *const __user *user_argv = c->argv;
    char *const __user *user_envp = c->envp;
    uint32_t *argc = &s->argc;
    uint32_t *envc = &s->envc;
    unsigned long limit = current_proc->rlim[RLIM_STACK].cur;
    uint32_t max = uimage_budget(limit) / 4u;
    int32_t rc;

    rc = exec_count(user_argv, max, argc);
    if (rc == 0) {
        rc = exec_count(user_envp, max, envc);
    }
    if (rc == 0) {
        rc = uimage_start(&s->args, USER_ADDR_MAX, limit, *argc, *envc);
    }
    if (rc == 0) {
        rc = uimage_push(&s->args, s->name);
    }
    if (rc == 0) {
        rc = exec_copy_strings(&s->args, user_envp, *envc);
    }
    if (rc == 0) {
        rc = exec_copy_strings(&s->args, user_argv, *argc);
    }
    if (rc == 0 && *argc == 0) {
        rc = uimage_push(&s->args, "");
        *argc = 1;
    }
    return rc;
}

/**
 * Go on from the node `ref` a walk ended on to the file it leads to, when it
 * is a /proc/PID/fd/N link (`proc_fd_file`), with `*held` the description,
 * which the caller puts; any other node
 * stays as it is. On an error the walk's node is released and nothing is
 * held.
 */
static int32_t exec_follow_fd(struct vfs_ref *ref, struct open_file **held)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    struct vpath link;

    if (vp == NULL || vp->kind != VNODE_PROC_FD_LINK) {
        return 0;
    }
    link = *vp;
    vfs_ref_release(ref);
    return proc_fd_file(&link, ref, held);
}

/**
 * Have the new address space `keep` keep the file `ref` a walk ended on, its
 * program or its ELF interpreter (`mm_exe_open`). The program names the address
 * space, as /proc/PID/exe shows it, by `real`, the path the walk took to it,
 * or by `path`, the path the exec was given, when `real` is empty; when the
 * walk went on to the program from the descriptor's link whose description
 * is `link`, by the path that descriptor was opened by, if it has one. 0 or
 * -ENOMEM.
 */
static int32_t exec_keep(const struct vfs_ref *ref, struct mm *keep, const struct open_file *link,
                         const char *real, const char *path)
{
    const char *name = real[0] != '\0' ? real : path;
    int32_t rc = mm_exe_open(keep, ref);

    if (rc == 0 && keep->interp_file == NULL) {
        char *by = link != NULL ? path_buf_get() : NULL;

        mm_set_exe(keep, by && fd_opened_path(link, by, VFS_PATH_MAX) == 0 ? by : name);
        path_buf_put(by);
    }
    return rc;
}

/**
 * Make `*map` a private mapping of the file at `ref`, whose attributes are
 * `vst`, for the loader to map the
 * file's segments by (`elf_load_image_at`), as Linux's `elf_map` maps them
 * from the open file. The mapping keeps a description of the file open for
 * reading, in a copy of a descriptor no table has, so the image keeps its
 * file through a close, a rename or an unlink, as a mapping by mmap does.
 * The mapping of an ext2 file, one behind a file of an overlay among them,
 * borrows the file's pages in memory, copied only at
 * a store, as a private mmap of it does (`filemap_private`) and as Linux's
 * `filemap_fault` maps the page cache's pages, so that each program started
 * does not read its text again through the file system; another file's
 * pages are read into frames of the image's own (`filemap_new`). A file that
 * is not regular gets none, and the loader copies its segments. 0, or
 * -ENOMEM or the open's error.
 */
int32_t exec_map_file(const struct vfs_ref *ref, const struct vfs_stat *vst, struct vm_file **map)
{
    struct open_file *ofd;
    fd_entry_t e;
    int disk;
    int32_t rc;

    if ((vst->mode & 0170000u) != 0100000u) {
        return 0;
    }
    ofd = fd_ofd_new();
    if (!ofd) {
        return -ENOMEM;
    }
    rc = vfs_open_node(ref->mnt, ref->node, 0, &ofd->fhandle);
    if (rc != 0) {
        fd_ofd_unref(ofd);
        return rc;
    }
    vfs_ref_hold(ref);
    ofd->vmnt = ref->mnt;
    vfs_wb_err_sample(ref->mnt, &ofd->wb_seen, &ofd->sb_seen);
    ofd->vnode = ref->node;
    ofd->ino = vst->ino;
    ofd->ino_seen = vfs_ino_err_sample(ref->mnt, ofd->ino);
    vfs_desc_open(ref->mnt);
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.flags = FD_FLAG_READ;
    e.ofd = ofd;
    disk = ext2_drives(filemap_mapped(&e)->ofd->vmnt->type) ||
           overlay_map_upper(ref->mnt, ofd->fhandle);
    *map = filemap_private(&e, NULL, disk);
    fd_ofd_unref(ofd);
    return *map ? 0 : -ENOMEM;
}

/** The description of the file that `exec_open` opened last for the new address
 * space `mm`: its interpreter's, or its program's until it has one. */
static struct open_file *exec_file_kept(const struct mm *mm)
{
    return mm->interp_file ? mm->interp_file : mm->exe_file;
}

/** Tell inotify of `mask`, of the file `exec_open` opened last for `mm`. */
static void exec_told(const struct mm *mm, uint32_t mask)
{
    struct open_file *file = exec_file_kept(mm);

    if (inotify_desc_wanted(file, mask)) {
        inotify_desc(file, mask);
    }
}

/** Transfer the resolved entry, or share the descriptor execution selected. The
 * file is open from here on for inotify, which hears of its close when the last
 * address space that keeps it goes, as on Linux. */
static void exec_keep_entry(struct mm *keep, const struct open_file *link, struct vfs_name **entry)
{
    struct open_file *file = exec_file_kept(keep);

    file->name = *entry ? *entry : vfs_name_ref(link ? link->name : NULL);
    *entry = NULL;
    file->watch_flags = OFD_WATCH_OPEN;
    exec_told(keep, IN_OPEN);
}

/* How `exec_open` finds the file: by a walk of its path that follows every
 * symbolic link, or one whose last component may not be a link, as
 * execveat's AT_SYMLINK_NOFOLLOW has it; a `how` of 0 or more is instead a
 * descriptor, whose file is opened. */
#define EXEC_WALK          (-1)
#define EXEC_WALK_NOFOLLOW (-2)

/**
 * The file the caller's descriptor `fd` is open on, for execveat's
 * AT_EMPTY_PATH, into `ref` as `proc_fd_file` leaves it, with `*held` the
 * description: the file /proc/self/fd/N reaches, without the walk to it,
 * so a process whose root has no /proc runs it too, as on Linux. 0,
 * -EBADF for a descriptor that is not open, or `proc_fd_file`'s error.
 */
static int32_t exec_fd_file(int fd, struct vfs_ref *ref, struct open_file **held)
{
    struct vpath vp;

    if (fd_get(current_proc->fds, fd) == NULL) {
        return -EBADF;
    }
    k_memset(&vp, 0, sizeof(vp));
    vp.kind = VNODE_PROC_FD_LINK;
    vp.pid = SYNTH_PID_SELF;
    vp.procfd = fd;
    return proc_fd_file(&vp, ref, held);
}

/** Whether the node `ref` a walk that did not follow its last component
 * ended on is a symbolic link: a link of a file system, or a /proc/PID/fd/N
 * link, which execveat with AT_SYMLINK_NOFOLLOW
 * refuses as Linux does. */
static int exec_is_link(const struct vfs_ref *ref)
{
    const struct vpath *vp = vfs_synth_vpath(ref->mnt, ref->node);
    struct vfs_stat vst;

    if (vp != NULL) {
        return vp->kind == VNODE_PROC_FD_LINK;
    }
    return vfs_getattr(ref->mnt, ref->node, &vst) == 0 && (vst.mode & 0170000u) == 0120000u;
}

/**
 * Judge the caller's right to run the file at `ref` again when its attributes
 * `st` have set-id bits, on attributes read anew into `st`, both under the lock
 * of the node that a change of them holds, as Linux's bprm_fill_uid does
 * (fs/exec.c): the bits may have come since the first judgement, with a mode
 * that keeps the caller out. A caller kept out now runs the program without
 * them. Called once no writer can open the file (`mm_exe_reserve`), since a
 * write takes the bits off: judged before, they would go to an image of the
 * bytes that a writer put in the file in between.
 */
static void exec_judge_setid(const struct vfs_ref *ref, struct vfs_stat *st)
{
    if (!(st->mode & (KRFFS_MODE_SUID | KRFFS_MODE_SGID))) {
        return;
    }
    vfs_node_lock(ref);
    if (vfs_getattr(ref->mnt, ref->node, st) != 0 || cred_access_attrs(ref, st, CRED_X, 0) != 0) {
        st->mode &= ~(uint32_t)(KRFFS_MODE_SUID | KRFFS_MODE_SGID);
    }
    vfs_node_unlock(ref);
}

/**
 * Check that the node `ref` an exec's walk ended on is a program the caller
 * may run, as `exec_open` says, and open it into `f`: its mode and owner go
 * in `*vst`, and its reference is kept in `f->ref`, held until
 * `exec_file_close`. 0 or a negative errno.
 */
static int32_t exec_check(struct exec_file *f, const struct vfs_ref *ref, struct vfs_stat *vst)
{
    int32_t rc;

    if (vfs_synth_vpath(ref->mnt, ref->node)) {
        return -EACCES;
    }
    rc = vfs_getattr(ref->mnt, ref->node, vst);
    if (rc == 0 && (vst->mode & 0170000u) == 0120000u) {
        return -ELOOP;
    }
    if (rc == 0 && ((vst->mode & 0170000u) == 0040000u || (ref->mnt->flags & VFS_MS_NOEXEC) ||
                    vfs_mount_base(ref->mnt)->sb_noexec)) {
        return -EACCES;
    }
    if (rc == 0) {
        rc = cred_access_attrs(ref, vst, CRED_X, 0);
    }
    if (rc == 0) {
        f->readable = cred_access_attrs(ref, vst, CRED_R, 0) == 0;
        rc = vfs_open_node(ref->mnt, ref->node, 0, &f->handle);
    }
    if (rc == 0) {
        f->ref = *ref;
    }
    return rc;
}

/**
 * Open the file at the absolute, canonical `path` into `f` for execve to read,
 * and when `id` is not NULL, say in it what the file's set-id bits would do.
 * `path` starts at the caller's root, which chroot may have moved. `keep`, the
 * new address space, keeps the program and its ELF interpreter (`mm_exe_open`),
 * excluding writers (`mm_exe_reserve`): inotify hears of the open of a file
 * that is open for writing, and of its close once the call is refused. `f` says
 * whether the caller may read the file, which the kernel loads for it with the
 * execute right alone, and has the mapping of the file the loader maps its
 * segments by (`exec_map`). The program names the new address space by the path
 * the walk took to its file, its symbolic links resolved
 * (`resolve_named_real`), or by `path` when that does not fit: a second walk of
 * `path` could meet a link replaced in between and name another file.
 *
 * A path that named a directory by its end, `end` (`copy_path_cwd`), must
 * reach one, and the walk that finds the file answers for it
 * (`resolve_named`): a file so named is -ENOTDIR. The node it checked is the
 * node opened, so a symbolic link replaced while the walk waits for a disk
 * cannot hand the open a program the check never saw. `how` is EXEC_WALK;
 * EXEC_WALK_NOFOLLOW, for which a last component that is a symbolic link is
 * -ELOOP; or a descriptor of the caller's, whose file is opened in place of
 * a walk (`exec_fd_file`), `path` naming it.
 *
 * A walk that ends on a /proc/PID/fd/N link goes on to the file the descriptor
 * is open on (`proc_fd_file`), as Linux's does, which is how the C library's
 * fexecve runs a descriptor without execveat; every check below is made of that
 * file, as of one its own path named. The program's name in its address space,
 * which /proc/PID/exe and maps give, is then the path the descriptor was opened
 * by, when it has one. Any other end on the synthetic /dev and /proc mounts,
 * which hold no programs, is refused, so execve sees the mount boundary open
 * sees and cannot reach a file a hostile image placed below the synthetic
 * prefix; a mount with MS_NOEXEC holds none either. A symbolic link, which only
 * an O_PATH descriptor leads to, is -ELOOP first, as Linux's `may_open` answers
 * for one. A directory is no program and is -EACCES, as Linux's open for an
 * exec answers. The caller needs the execute right, root too. The set-id facts
 * are taken while the node is at hand and apply only once the exec commits.
 * Setgid counts only with the group-execute bit beside it, which is Linux's
 * rule: without it a 02700 file owned 1000:0 passes the execute check on its
 * owner bits, since the check judges one identity class and the owner's first,
 * and would hand its executor egid 0. Setgid without group-execute is the mark
 * of mandatory locking in Unix, which nothing here implements. On a mount with
 * MS_NOSUID the bits are read and ignored, and file capabilities are not read.
 * 0 or a negative errno.
 */
static int32_t exec_open(struct exec_file *f, const char *path, int end, int how,
                         struct exec_setid *id, struct mm *keep)
{
    struct open_file *link = NULL;
    struct vfs_name *entry = NULL;
    struct vfs_ref ref;
    struct vfs_stat vst;
    char *real = path_buf_get();
    int nosuid;
    int32_t rc;

    f->ref.mnt = NULL;
    f->handle = NULL;
    f->map = NULL;
    f->err = 0;
    f->readable = 0;
    if (real == NULL) {
        return -ENOMEM;
    }
    real[0] = '\0';
    if (how >= 0) {
        rc = exec_fd_file(how, &ref, &link);
    } else {
        rc = resolve_named_entry(path + (path[0] == '/'),
                                 how == EXEC_WALK_NOFOLLOW ? VFS_WALK_NOFOLLOW : 0, end, &ref, real,
                                 &entry);
        if (rc == 0 && how == EXEC_WALK_NOFOLLOW && exec_is_link(&ref)) {
            vfs_ref_release(&ref);
            rc = -ELOOP;
        } else if (rc == 0) {
            rc = exec_follow_fd(&ref, &link);
        }
    }
    if (rc != 0) {
        vfs_name_put(entry);
        path_buf_put(real);
        return rc;
    }
    nosuid = (ref.mnt->flags & VFS_MS_NOSUID) != 0;
    rc = exec_check(f, &ref, &vst);
    if (rc == 0) {
        rc = exec_map_file(&ref, &vst, &f->map);
    }
    if (rc == 0 && keep != NULL) {
        rc = exec_keep(&ref, keep, link, real, path);
        if (rc == 0) {
            exec_keep_entry(keep, link, &entry);
            rc = mm_exe_reserve(keep, &ref);
        }
    }
    vfs_name_put(entry);
    path_buf_put(real);
    if (rc == 0 && id != NULL) {
        exec_judge_setid(&ref, &vst);
        k_memset(&id->cap, 0, sizeof(id->cap));
        if (!nosuid) {
            filecap_read(&ref, proc_userns(current_proc), &id->cap);
        }
    }
    if (f->ref.mnt == NULL) {
        vfs_ref_release(&ref);
    }
    fd_ofd_unref(link);
    if (rc == 0 && id != NULL) {
        id->mode = vst.mode & KRFFS_MODE_SUID;
        if ((vst.mode & KRFFS_MODE_SGID) && (vst.mode & 010u)) {
            id->mode |= KRFFS_MODE_SGID;
        }
        if (nosuid) {
            id->mode = 0;
        }
        id->uid = vst.uid;
        id->gid = vst.gid;
    }
    return rc;
}

/**
 * Turn an exec of a script into an exec of its interpreter, when the file
 * `s` has open is not an ELF image: `exec_shebang` rewrites the arguments,
 * and the interpreter is opened in the script's place, as the program the
 * new address space keeps and is named by, which is Linux's exe for a
 * script: its open (`exec_keep`) replaces the script's name, the one its
 * descriptor gave among them. The set-id bits and capabilities in `s->id`
 * are those of the last file opened, the program that runs, as Linux's
 * `bprm_creds_from_file` takes them from bprm->file: the interpreter's count
 * as those of a program run directly, and a set-id script gives nothing,
 * since the interpreter can be made to read a different file than the one
 * whose bits were checked. An interpreter may itself be a script, through
 * EXEC_SCRIPT_LEVELS scripts in all, as Linux's `exec_binprm` allows; one
 * more, as a chain that loops reaches, is -ELOOP once its interpreter is
 * open. A script execveat reached through a close-on-exec descriptor is
 * -ENOENT, since its interpreter could not open it, as Linux's
 * BINPRM_FLAGS_PATH_INACCESSIBLE has it. 0, -ENOEXEC, -ENOENT, -ELOOP, or an
 * error of the open or the read.
 */
static int32_t exec_script(struct exec_state *s)
{
    Elf_Ehdr ehdr;
    int level;
    int32_t rc;

    for (level = 1;; level++) {
        int got = exec_file_read(&s->prog, &ehdr, sizeof(ehdr), 0);

        if (got > 0) {
            exec_told(s->mm, IN_ACCESS);
        }
        if (got == (int)sizeof(ehdr) && elf_valid_exec(&ehdr, sizeof(ehdr))) {
            return 0;
        }
        if (s->prog.err) {
            return s->prog.err;
        }
        rc = exec_shebang(s, &s->argc, exec_file_read, &s->prog);
        if (rc == 0 && s->prog.err) {
            rc = s->prog.err; /* the line's read failed: no script, no ENOEXEC */
        }
        if (rc <= 0) {
            return rc < 0 ? rc : -ENOEXEC;
        }
        exec_file_close(&s->prog);
        s->scripts[level - 1] = s->mm->exe_file;
        s->mm->exe_file = NULL;
        rc = exec_open(&s->prog, s->walk, s->path_end, EXEC_WALK, &s->id, s->mm);
        path_buf_put(s->walk);
        s->walk = NULL;
        if (rc != 0) {
            return rc;
        }
        if (level > EXEC_SCRIPT_LEVELS) {
            return -ELOOP;
        }
    }
}

/**
 * Hold CLONE_FS off the calling thread's working directory, root and umask
 * (`in_exec`), unless they are shared with a process outside its thread group,
 * which could change them under the new image once it had the ids its set-id
 * bits give, as Linux's `check_unsafe_exec` does in one hold of the lock: more
 * records share them than threads of the caller's process do. Whether CLONE_FS
 * is held off.
 */
static int exec_fs_hold(void)
{
    struct fs_struct *fs = current_proc->fs;
    const process_t *t;
    unsigned int sharers = 0, users;
    uint32_t flags = tasklist_read_lock();

    spin_lock(&fs->lock);
    tgroup_for_each(t, current_proc->tg)
    {
        sharers += t->fs == fs;
    }
    users = fs->refs - fs->guests;
    if (users <= sharers) {
        fs->in_exec++;
    }
    spin_unlock(&fs->lock);
    tasklist_read_unlock(flags);
    return users <= sharers;
}

/**
 * The permitted set the new image is given, into `s`, as Linux's
 * `bprm_caps_from_vfs_caps` and `handle_privileged_root` give it: from the
 * file's capabilities (`s->id.cap`), those of its permitted set that the
 * bounding set has and those of its inheritable set that `p`'s has; for
 * `root`, the whole bounding set with `p`'s inheritable set in their place;
 * and otherwise none. Whether it has a capability `p`'s permitted set lacks.
 */
static int exec_permitted(struct exec_state *s, const process_t *p, int root)
{
    const struct filecap *fc = &s->id.cap;
    const struct cred *c = p->cred;
    int gains = 0;
    uint32_t i;

    for (i = 0; i < 2; i++) {
        uint32_t bound = CAP_FULL_WORD(i) & ~c->bset_lost[i];

        if (root) {
            s->cred->cap_prm[i] = bound | c->cap_inh[i];
        } else {
            s->cred->cap_prm[i] =
                fc->held ? (bound & fc->prm[i]) | (c->cap_inh[i] & fc->inh[i]) : 0u;
        }
        if (s->cred->cap_prm[i] & ~cap_word(p, i)) {
            gains = 1;
        }
    }
    return gains;
}

/** Whether the file's capabilities are ones its program cannot run without,
 * since its effective flag is set, and the bounding set of `c` withholds
 * one. */
static int exec_cap_withheld(const struct filecap *fc, const struct cred *c)
{
    return fc->held && fc->effective &&
           ((fc->prm[0] & c->bset_lost[0] & ~(c->cap_inh[0] & fc->inh[0])) |
            (fc->prm[1] & c->bset_lost[1] & ~(c->cap_inh[1] & fc->inh[1]))) != 0;
}

/**
 * The effective ids of the new image, into `s`: the file owner's where a
 * set-id bit applies and `p`'s otherwise. Returns the bits that apply, none
 * under no_new_privs or for an owner `p`'s user namespace has no id for.
 */
static uint32_t exec_owner_ids(struct exec_state *s, const process_t *p)
{
    uint32_t mode = p->no_new_privs ? 0u : s->id.mode;

    if (!ns_ids_mapped(proc_userns(p), s->id.uid, s->id.gid)) {
        mode = 0;
    }
    s->cred->euid = (mode & KRFFS_MODE_SUID) ? s->id.uid : p->cred->euid;
    s->cred->egid = (mode & KRFFS_MODE_SGID) ? s->id.gid : p->cred->egid;
    return mode;
}

/**
 * Settle an exec that applies set-id bits or grows the permitted set, as
 * `exec_ids` says: an unsafe one, whose permitted set in `s` is kept within
 * `p`'s and whose ids may go back to the real ones, gains nothing and is 0;
 * a safe one holds off CLONE_FS and is 1. One is unsafe with a tracer that
 * could write the new image's memory and registers at the exec's stop
 * (`ptrace_tracer_unsafe`) or with sharers of its directories
 * (`exec_fs_hold`). No tracer comes after the look, since an attach waits for
 * the guard the exec holds (`exec_guard`).
 */
static int exec_gain(struct exec_state *s, process_t *p)
{
    uint32_t i;
    int safe;

    safe = !p->no_new_privs && !ptrace_tracer_unsafe(p) && exec_fs_hold();
    if (safe) {
        s->fs_held = p->fs;
        return 1;
    }
    if (p->no_new_privs || !id_capable(CAP_SETUID)) {
        s->cred->euid = p->cred->ruid;
        s->cred->egid = p->cred->rgid;
    }
    for (i = 0; i < 2; i++) {
        s->cred->cap_prm[i] &= cap_word(p, i);
    }
    return 0;
}

/**
 * The ids and capabilities the new image runs with, into `s`, as Linux's
 * `bprm_fill_uid` and `cap_bprm_creds_from_file` give them.
 *
 * The effective ids are the file owner's where a set-id bit applies and the
 * caller's otherwise. A process that set no_new_privs gains nothing from
 * the bits: they are read and ignored, as a nosuid mount's are; and neither
 * does one in a user namespace whose maps do not cover the file's owner and
 * group, so a namespace's root cannot run a program as root.
 *
 * Root, an effective or real uid of 0 in the caller's user namespace, is
 * given the bounding set with the inheritable one as its permitted set,
 * and with an effective uid of 0 as its effective set too, unless
 * SECBIT_NOROOT is set; another image is given what its file capabilities
 * say (`exec_permitted`), effective when the file says so, which is how
 * gnome-keyring-daemon may lock its memory. A file with both capabilities
 * and a set-user-ID bit to root gives another user the former alone. An
 * image that runs with an effective id other than the real one, or from a
 * file with capabilities, loses the ambient set; otherwise the ambient set is
 * added to the permitted set, and is the effective set of an image whose
 * effective uid is not root, which is how a service such as
 * systemd-timesyncd keeps CAP_SYS_TIME as an ordinary user. AT_SECURE
 * (`secure`) is set for other ids than the real ones, and for an image of a
 * real user other than root that is given a capability beside the ambient
 * ones.
 *
 * An exec that applies set-id bits or grows the permitted set is unsafe
 * when the caller set no_new_privs, has a tracer without CAP_SYS_PTRACE
 * (`ptrace_tracer_unsafe`), or shares its directories and umask with another
 * process (`exec_fs_hold`), since each could change the image once it had the
 * new ids: its permitted set is then kept within the caller's, and for a caller
 * without CAP_SETUID in its user namespace, or under no_new_privs, the
 * effective ids are the real ones. The caller has taken `exec_guard`, so that
 * no tracer can attach and no other thread can set the caller's no_new_privs
 * while the exec runs, and an exec that applies the bits or grows the set
 * holds off CLONE_FS in the threads that share its directories (`fork_fs`)
 * until its workspace goes, so the choice made here holds until the image is
 * the process's. Only this thread changes its credentials.
 */
static void exec_ids(struct exec_state *s)
{
    process_t *p = current_proc;
    uint32_t mode = exec_owner_ids(s, p);
    const struct filecap *fc = &s->id.cap;
    int noroot = (p->cred->securebits & SECBIT_NOROOT) != 0;
    int eff_root, real_root, setid, gains, effective, beyond = 0;
    uint32_t i;

    real_root = uid_is_root(p->cred->ruid);
    eff_root = !noroot && uid_is_root(s->cred->euid) && (real_root || !fc->held);
    setid = s->cred->euid != p->cred->ruid || s->cred->egid != p->cred->rgid;
    gains = exec_permitted(s, p, eff_root || (!noroot && real_root));
    effective = eff_root || fc->effective;
    s->per_clear = (mode & (KRFFS_MODE_SUID | KRFFS_MODE_SGID)) != 0 || gains;
    if ((setid || gains) && !exec_gain(s, p)) {
        gains = 0;
    }
    for (i = 0; i < 2; i++) {
        s->cred->cap_amb[i] = setid || fc->held ? 0u : p->cred->cap_amb[i];
        s->cred->cap_prm[i] |= s->cred->cap_amb[i];
        s->cred->cap_eff[i] = effective ? s->cred->cap_prm[i] : s->cred->cap_amb[i];
        beyond |= (s->cred->cap_prm[i] & ~s->cred->cap_amb[i]) != 0;
    }
    s->regains = gains;
    s->secure = setid || (!real_root && (effective || beyond));
}

/* personality(2)'s flag that turns randomization off, which GDB and
 * `setarch -R` set, and the flags Linux's PER_CLEAR_ON_SETID clears for an
 * image that runs with authority its caller lacks: READ_IMPLIES_EXEC,
 * ADDR_NO_RANDOMIZE, ADDR_COMPAT_LAYOUT and MMAP_PAGE_ZERO. */
#define ADDR_NO_RANDOMIZE  0x0040000u
#define PER_CLEAR_ON_SETID 0x0740000u

/** A random whole number of pages below `pages`, a power of two of at most
 * 2^32, as an offset in bytes; 0 when `pages` is 0. */
static uintptr_t aslr_pages(uintptr_t pages)
{
    if (pages == 0) {
        return 0;
    }
    return ((uintptr_t)krandom_u32() & (pages - 1u)) * PAGE_SIZE;
}

/**
 * Choose the new image's layout and its persona into `s`, as Linux's
 * `load_elf_binary` chooses them, and move its stack, whose strings are
 * copied, to the top chosen. Called once `exec_ids` has set the ids.
 *
 * The persona is the caller's, less ADDR_NO_RANDOMIZE and the other flags
 * of PER_CLEAR_ON_SETID when a set-id bit applies or the image would be
 * given capabilities its caller lacks (`per_clear`), so that no caller
 * fixes the addresses of a set-user-ID program. When
 * kernel.randomize_va_space is 0 or the persona has ADDR_NO_RANDOMIZE, the
 * image is at the fixed addresses of cpu.h: its
 * stack ends at USER_ADDR_MAX, its mmap base is USER_MMAP_BASE, a
 * position-independent program goes at ELF_ET_DYN_BASE and the heap starts
 * at the program's end. Otherwise each offset is drawn on its own, under
 * the architecture's ASLR_ bounds: the stack's top is lowered by a random
 * number of pages and the entry stack pointer by a random multiple of 16
 * bytes, the mmap base is lowered and the program's base raised by random
 * numbers of pages, and at 2 the heap's start is raised by one.
 *
 * AT_PLATFORM is the architecture's name, uname's machine, as Linux's
 * ELF_PLATFORM. An i386 program on the x86-64 kernel (`s->compat`) has the
 * layout Linux gives a compat task, the IA32_ addresses and bounds of cpu.h,
 * and its stack's words are 4 bytes, with AT_PLATFORM "i686", Linux's
 * COMPAT_ELF_PLATFORM.
 */
static void exec_layout(struct exec_state *s)
{
    uintptr_t stack_pages = ASLR_STACK_PAGES;
    uintptr_t mmap_pages = ASLR_MMAP_PAGES;
    uint32_t pad = 0;

    s->persona = current_proc->persona;
    if (s->per_clear) {
        s->persona &= ~PER_CLEAR_ON_SETID;
    }
    s->stack_top = USER_ADDR_MAX;
    s->mmap_base = USER_MMAP_BASE;
    s->dyn_base = ELF_ET_DYN_BASE;
    s->args.platform = ARCH_NAME;
#if ELF_IA32
    if (s->compat) {
        s->stack_top = IA32_TASK_SIZE;
        s->mmap_base = IA32_MMAP_BASE;
        s->dyn_base = IA32_ET_DYN_BASE;
        stack_pages = IA32_ASLR_STACK_PAGES;
        mmap_pages = IA32_ASLR_MMAP_PAGES;
        s->args.word = 4u;
        s->args.platform = "i686";
    }
#endif
    s->heap_shift = 0;
    if (randomize_va_space != 0 && !(s->persona & ADDR_NO_RANDOMIZE)) {
        s->stack_top -= aslr_pages(stack_pages);
        if (ASLR_SP_BYTES != 0) {
            pad = krandom_u32() & (uint32_t)(ASLR_SP_BYTES - 1u) & ~15u;
        }
        s->mmap_base -= aslr_pages(mmap_pages);
        s->dyn_base += aslr_pages(mmap_pages);
        if (randomize_va_space >= 2) {
            s->heap_shift = aslr_pages(ASLR_BRK_PAGES);
        }
    }
    uimage_move(&s->args, s->stack_top, pad);
}

/**
 * Load the open file of `s` at `bias` above its own addresses into the new
 * address space, as `img` then says, which takes the file's mapping over.
 * Nobody else knows the space's page tables but reclaim, which leaves a page
 * alone while no region covers it, and the regions come later (`exec_space`).
 * What `elf_load_image_at` returns.
 */
static int exec_load(struct exec_state *s, uintptr_t bias, elf_image_t *img)
{
    int rc = elf_load_image_at(exec_file_read, &s->prog, s->mm->dir, bias, s->prog.map, img);

    s->prog.map = NULL;
    return rc;
}

/** Whether the file `s` has open ends within an ELF header of the program's
 * class. */
static int exec_file_short(struct exec_state *s)
{
    Elf_Ehdr eh;
    int size = (int)sizeof(eh);

#if ELF_IA32
    if (s->layout.cls == ELFCLASS32) {
        size = (int)sizeof(Elf32_Ehdr);
    }
#endif
    return exec_file_read(&s->prog, &eh, (uint32_t)size, 0) < size;
}

/**
 * Load the interpreter the program's PT_INTERP names into the new address
 * space, as Linux's `load_elf_interp` loads it: a position-independent one,
 * which every dynamic linker is, at the top of the range mmap places mappings
 * in, just below the image's mmap base, and one with fixed addresses at those.
 * Its own PT_INTERP is ignored. The new image starts at its entry, and `*base`,
 * AT_BASE, is the distance it was moved by. The interpreter's file takes the
 * program's place in `s->prog`.
 *
 * The path is held to the rule execve's own is (`path_from_text`), in the one
 * walk of the open: a relative one starts at the working directory, and one
 * that names a directory by its end must reach one, so a file so named is
 * -ENOTDIR and a directory the open's -EACCES, as Linux's open of the
 * interpreter answers. The address space keeps the path as walked. 0, -ENOENT,
 * -ENOTDIR, -EACCES, -ELIBBAD for a file that is not an interpreter this kernel
 * loads or one of another class than the program's, an i386 interpreter of an
 * x86-64 program or the reverse, -ENOMEM for one that would cover the program
 * or for memory its load could not have, -EIO for a file shorter than an ELF
 * header, as Linux's `elf_read` has it, or for a read that failed, or a mount's
 * error for one.
 */
static int32_t exec_interp(struct exec_state *s, uintptr_t *base)
{
    uintptr_t bias = 0;
    int end;
    int32_t rc;

    rc = path_from_text(EXEC_AT_FDCWD, s->layout.interp, &s->walk, &end);
    if (rc != 0) {
        return rc;
    }
    exec_file_close(&s->prog);
    rc = exec_open(&s->prog, s->walk, end, EXEC_WALK, NULL, s->mm);
    mm_set_interp(s->mm, s->walk);
    path_buf_put(s->walk);
    s->walk = NULL;
    if (rc != 0) {
        return rc;
    }
    if (!s->prog.readable) {
        s->unreadable = 1;
    }
    rc = elf_read_layout(exec_file_read, &s->prog, 0, &s->ilayout);
    if (rc != 0) {
        return exec_load_err(&s->prog, rc, exec_file_short(s) ? -EIO : -ELIBBAD);
    }
    exec_told(s->mm, IN_ACCESS); /* the header, then the program headers */
    exec_told(s->mm, IN_ACCESS);
    if (s->ilayout.cls != s->layout.cls) {
        return -ELIBBAD;
    }
    if (s->ilayout.type == ET_DYN) {
        bias = s->mmap_base - (s->ilayout.hi - s->ilayout.lo) - s->ilayout.lo;
    }
    if (s->ilayout.lo + bias < s->img.image_end && s->ilayout.hi + bias > s->img.segs[0].start) {
        return -ENOMEM;
    }
    rc = exec_load(s, bias, &s->iimg);
    if (rc != 0) {
        return exec_load_err(&s->prog, rc, -ELIBBAD);
    }
    s->entry = s->iimg.entry;
    *base = bias;
    return 0;
}

/* The auxiliary vector an image is given fits the address space's copy of
 * it, which exec_build and the boot's first program store whole. */
typedef char
    mm_auxv_holds_uimage[sizeof(((struct mm *)0)->auxv) == sizeof(((struct uimage *)0)->auxv) ? 1
                                                                                              : -1];

/**
 * Whether the overcommit policy takes the charges of the new image in `s`,
 * which its regions have made: the committed memory must fit once the
 * caller's image goes, whose charges go with it unless another process
 * shares the address space, as Linux's exec drops the old mm before it maps
 * the new image's segments (exec_mmap). 0, or -ENOMEM.
 */
static int exec_commit_check(const struct exec_state *s)
{
    const struct mm *old = current_proc->mm;
    long leaving = old && old->users == 1 ? (long)(vm_committed(&old->vm) / PAGE_SIZE) : 0;

    return commit_check(&s->mm->vm, 0, -leaving);
}

/**
 * Give the new image's address space its regions, those of the image and its
 * dynamic linker, the vDSO's and the stack's, write the stack as `aux` and the
 * 16 random bytes `random16` have it, and map it. The caller holds the space's
 * regions' lock to write; nobody else reaches the space but reclaim, which
 * finds a page of it by the reverse map and tries that lock first. 0, or
 * -ENOMEM.
 */
static int32_t exec_space(struct exec_state *s, struct uimage_aux *aux, const uint8_t random16[16])
{
    uintptr_t bottom = uimage_bottom(&s->args);
    uintptr_t vdso_at = s->mmap_base + PAGE_SIZE;
    unsigned long limit = current_proc->rlim[RLIM_STACK].cur;
    uintptr_t window, base;
    int abi = s->compat ? VDSO_IA32 : VDSO_NATIVE;
    intptr_t ehdr = 0;

    if (s->secure && limit > RLIM_STACK_DEFAULT) {
        limit = RLIM_STACK_DEFAULT;
    }
    window = exec_stack_span(s->stack_top, s->mmap_base, bottom, limit, &base);
    if (elf_setup_vmas(&s->mm->vm, &s->img, s->img.image_end + s->heap_shift,
                       s->stack_top - PAGE_SIZE, window, s->mmap_base) != 0 ||
        (s->layout.interp[0] != '\0' && elf_add_vmas(&s->mm->vm, &s->iimg) != 0) ||
        (ehdr = vdso_map(&s->mm->vm, vdso_at, abi)) < 0 ||
        (base < s->stack_top - PAGE_SIZE && !vm_grow_stack(&s->mm->vm, base, RLIM_INFINITY)) ||
        vm_total(&s->mm->vm) > current_proc->rlim[RLIM_AS].cur) {
        return -ENOMEM;
    }
    aux->sysinfo_ehdr = (uintptr_t)ehdr;
    aux->hwcap = arch_hwcap();
#if ELF_IA32
    if (s->compat) {
        aux->sysinfo = ehdr != 0 ? vdso32_vsyscall_at((uintptr_t)ehdr) : 0;
    }
#endif
    s->mm->compat = (uint32_t)s->compat;
    s->mm->vdso = (uintptr_t)ehdr;
    if (uimage_write(&s->args, s->argc, s->envc, &s->img, random16, aux) != 0 ||
        uimage_map(&s->args, s->mm->dir) != 0) {
        return -ENOMEM;
    }
    return 0;
}

/**
 * Build the new image in `s`'s address space of its own while the caller's
 * still runs, as Linux's `load_elf_binary` builds one, in the layout
 * `exec_layout` chose for the program whose layout `exec_classify` read: the
 * program, at its base when it is position-independent and linked below
 * ELF_ET_DYN_BASE, or IA32_ET_DYN_BASE for an i386 one; the interpreter its
 * PT_INTERP names; the vDSO of the program's ABI, one free page above the
 * range mmap places mappings in, so that no mapping there ends against it
 * (`vdso_map`); the regions; and the stack, with the pointers and the
 * auxiliary vector below its strings, an i386 program's with AT_SYSINFO
 * beside the rest. The address space is marked an i386 one for
 * such a program, and keeps the vDSO's address. Each of the program
 * and the interpreter maps its segments from its file where it can, and the
 * reference to the file's mapping goes from the open file to the image, which
 * keeps it until `exec_release`. The stack may grow to the soft RLIMIT_STACK,
 * lowered to 8 MiB for an image that runs with ids its caller lacks, and the
 * regions may cover no more than RLIMIT_AS. The caller's image is untouched, so
 * every failure is an error execve returns. The file read last stays open in
 * `s->prog`. 0, -ENOEXEC, -ENOMEM, -EIO, or an error of `exec_interp` or of a
 * mount's read.
 */
static int32_t exec_build(struct exec_state *s)
{
    struct uimage_aux aux;
    uintptr_t bias = 0;
    uintptr_t dyn_floor = ELF_ET_DYN_BASE;
    uint8_t random16[16];
    int32_t rc;

    k_memset(&aux, 0, sizeof(aux));
#if ELF_IA32
    if (s->compat) {
        dyn_floor = IA32_ET_DYN_BASE;
    }
#endif
    if (s->layout.type == ET_DYN && s->layout.lo < dyn_floor) {
        bias = s->dyn_base - s->layout.lo;
    }
    rc = exec_load(s, bias, &s->img);
    if (rc != 0) {
        return exec_load_err(&s->prog, rc, -ENOEXEC);
    }
    s->unreadable = !s->prog.readable;
    s->entry = s->img.entry;
    aux.base = 0;
    if (s->layout.interp[0] != '\0') {
        rc = exec_interp(s, &aux.base);
        if (rc != 0) {
            return rc;
        }
    }
    aux.uid = current_proc->cred->ruid;
    aux.euid = s->cred->euid;
    aux.gid = current_proc->cred->rgid;
    aux.egid = s->cred->egid;
    aux.secure = s->secure;
    krandom_bytes(random16, 16);
    mmap_write_lock(s->mm);
    rc = exec_space(s, &aux, random16);
    mmap_unlock(s->mm);
    if (rc != 0) {
        return rc;
    }
    s->mm->arg_start = s->args.arg_start;
    s->mm->arg_end = s->args.env_start;
    s->mm->env_start = s->args.env_start;
    s->mm->env_end = s->args.env_end;
    s->mm->start_code = s->img.start_code;
    s->mm->end_code = s->img.end_code;
    s->mm->start_data = s->img.start_data;
    s->mm->end_data = s->img.end_data;
    s->mm->start_brk = s->mm->vm.heap_start;
    s->mm->start_stack = s->args.sp;
    k_memcpy(s->mm->auxv, s->args.auxv, sizeof(s->mm->auxv));
    return 0;
}

/** Whether every thread of the group `arg` but the current one, which is in
 * execve, has ended, or SIGKILL is pending for the caller. A thread has ended
 * when its record has gone or is a zombie, the leader's until the exec takes
 * its place and a traced thread's until its tracer's wait, or is
 * PROC_UNUSED, taken by that wait, since the record of a fork under way has
 * its maker beside it; one that has only left the count `live` may still be
 * releasing what it held. */
static int exec_alone(void *arg)
{
    const struct tgroup *tg = arg;
    const process_t *t;
    uint32_t flags = sig_irq_save();
    int alone = 1;

    tgroup_for_each(t, tg)
    {
        alone = alone && (t == current_proc || t->state == PROC_ZOMBIE || t->state == PROC_UNUSED);
    }
    sig_irq_restore(flags);
    return alone || ((current_proc->sig_pending | tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/**
 * Give the current thread the place of its process's leader, whose record, that
 * of a thread that has ended, goes: the thread takes the leader's id, which is
 * the process id, and leads, with the stop or continue report the leader's
 * record keeps (`proc_exchange_pids`) and with its alarm, as Linux's
 * `de_thread` exchanges the two ids. A SIGALRM that the old leader's timer
 * sends meanwhile goes to whichever of the two leads then (`alarm_run`). A
 * call that found the old leader's record holds it, or reads it in a section
 * of RCU, so its end needs no lock but the list's. A tracer of the old leader
 * alone is woken, since no wait of its reports that thread any more
 * (`ptrace_dropped`).
 */
static void exec_take_leader(void)
{
    process_t *old = current_proc->tg->leader;

    proc_alarm_take(current_proc, old);
    proc_exchange_pids(current_proc, old);
    ptrace_dropped(old);
    proc_release(old);
}

/**
 * Make the current thread its process's only one before execve replaces the
 * image, as Linux's `de_thread` does: every other thread is sent SIGKILL and
 * the caller waits until they have ended or it has SIGKILL pending. A
 * SIGKILL ends the wait with -EAGAIN after clearing `exec_task`, as Linux
 * 6.12.115's fs/exec.c:1052-1059,1080-1085,1151-1157 does, and so does any
 * signal fatal to the process, which sends every thread SIGKILL
 * (`sig_complete`), when a sibling is held in a wait no signal ends. While
 * `exec_task` is set, a thread the SIGKILL ends ends alone and does not
 * make the process end.
 *
 * A process that is ending, or one another of whose threads is in this wait
 * already, has sent the caller SIGKILL too. The caller then sends nothing
 * and leaves `exec_task` to its owner: the exec returns -EAGAIN, and the
 * thread ends on its way back to user mode, as Linux's `de_thread` has its
 * exec give up. The test and the mark are one hold of the signal state's
 * lock, under which `exit_group` and a fatal signal begin the process's end,
 * so that of two that begin together one gives way.
 * Only the caller that set `exec_task` clears it, under the same lock, and
 * takes its own SIGKILL into account there. Returns 0 or -EAGAIN; may sleep.
 */
static int32_t exec_one_thread(void)
{
    struct tgroup *tg = current_proc->tg;
    struct k_siginfo info;
    process_t *t;
    uint32_t flags;
    int killed;

    k_memset(&info, 0, sizeof(info));
    info.code = SI_KERNEL;
    flags = sig_irq_save();
    if (tg->exiting || tg->exec_task != NULL) {
        sig_irq_restore(flags);
        return -EAGAIN;
    }
    tg->exec_task = current_proc;
    tgroup_for_each(t, tg)
    {
        if (t != current_proc && t->state != PROC_ZOMBIE) {
            sig_post_own(t, SIGKILL, &info);
        }
    }
    sig_irq_restore(flags);
    (void)wq_wait_event_killable(&tg->gone, exec_alone, tg, "de_thread");
    flags = sig_irq_save();
    tg->exec_task = NULL;
    killed = ((current_proc->sig_pending | tg->pending) & KSIG_BIT(SIGKILL)) != 0;
    sig_irq_restore(flags);
    return killed ? -EAGAIN : 0;
}

/**
 * Set aside for a caller that shares its descriptor table the storage of
 * the table of its own the new image gets, which `exec_files` fills at the
 * commit, so that the allocation fails while the exec can still return.
 * The entries copied into it now name descriptions it holds no references
 * to, and the commit writes over them. A table never shrinks, but another
 * sharer may grow it while the exec sleeps, so `exec_files_fit` widens the
 * storage again after the last sleep, and the commit's copy grows it once
 * more if a sharer grew the table since.
 * 0, or -ENOMEM.
 */
static int32_t exec_files_stage(struct exec_state *s)
{
    if (current_proc->fds->refs == 1) {
        return 0;
    }
    s->files = fd_table_dup(current_proc->fds);
    return s->files != NULL ? 0 : -ENOMEM;
}

/** Widen the storage `exec_files_stage` set aside to the shared table as it
 * is now, after `exec_one_thread`, the exec's last sleep. 0, or -ENOMEM. */
static int32_t exec_files_fit(struct exec_state *s)
{
    if (s->files == NULL || current_proc->fds->refs == 1) {
        return 0;
    }
    return fd_table_fit(s->files, current_proc->fds->cap);
}

/**
 * Give the caller, as the exec commits, a descriptor table of its own in the
 * storage `exec_files_stage` set aside, when the table it shares still has
 * another sharer: a copy of the table as it is now, made as `fd_table_copy`
 * makes one, so the close-on-exec descriptors are closed for the new image
 * alone and the other sharers keep the table. A caller whose other sharers
 * have all gone keeps the table, and the storage goes back with the
 * workspace; so does a caller whose sharer grew the table since the storage
 * was fitted, when the heap has no room for the growth, which keeps the
 * shared table, since the exec can no longer fail.
 */
static void exec_files(struct exec_state *s)
{
    fd_table_t *shared = current_proc->fds;
    fd_table_t *own = s->files;

    if (own == NULL || shared->refs == 1 || fd_table_take(own, shared) != 0) {
        return;
    }
    s->files = NULL;
    files_replace(own);
}

/**
 * Make the image `s` built the process's, once `exec_one_thread` has ended
 * the process's other threads; past here execve cannot fail.
 *
 * The thread first releases the robust futexes it holds and clears the word
 * CLONE_CHILD_CLEARTID names, while the old image is still there to hold them,
 * and under its own id, which the words it locked hold; a thread that is not
 * the leader then takes the leader's place and id. Gives a caller that shares
 * its descriptor table one of its own (`exec_files`) and drops the
 * close-on-exec descriptors; takes the new ids, the saved ids becoming the new
 * effective ones, which is the POSIX rule for every exec and what lets an image
 * shed acquired authority and take it back, and the file-system ids the
 * effective ones again, with the capabilities `exec_ids` chose and
 * SECBIT_KEEP_CAPS cleared, as on Linux; resets what pointed into the old
 * image: caught signals'
 * handlers (SIG_IGN, the blocked mask and the pending signals are kept, as
 * POSIX says), the alternate signal stack, the debug registers a tracer set,
 * the TLS base and the floating-point state, and deletes the POSIX timers, as
 * POSIX says, with their pending signals (`ptimer_exec`), as Linux's
 * posixtimer_exec does (fs/exec.c:1220-1229). The new credentials and the new
 * address space come in one hold of the process's exec_update_lock, for which
 * the thread may sleep, so that nobody who judged the old ones reaches the
 * new. Then it switches to the new
 * address space and puts the old one, which the parent of a vfork child keeps,
 * lets that parent go, and points the return frame at the entry with the stack
 * pointer at argc. A fresh image has no TLS until its libc calls
 * set_thread_area, so the segment registers get the plain user-data selector,
 * as a new process gets it, in place of the old image's TLS one. The general
 * registers are cleared, since the System V entry has argc on the stack, a
 * register that holds an atexit hook or zero, and a frame pointer of 0 marking
 * the outermost frame (`arch_exec_frame`). Last, it tells the parts that
 * follow processes in groups (proc_hooks.h).
 *
 * The caller holds no lock, as Linux's `begin_new_exec` holds none: the thread
 * is its process's only one, and what others read or change meanwhile has a
 * lock of its own.
 */
static void exec_commit(isr_params_t *params, struct exec_state *s)
{
    struct mm *old = current_proc->mm;
    int ids_moved = current_proc->cred->euid != s->cred->euid ||
                    current_proc->cred->egid != s->cred->egid || current_fsuid() != s->cred->euid ||
                    current_fsgid() != s->cred->egid;
    uint32_t flags;
    int sig;

    proc_thread_gone(current_proc);
    flags = spin_lock_irqsave(&current_proc->pi_lock);
    current_proc->futex_exit_state = 0;
    spin_unlock_irqrestore(&current_proc->pi_lock, flags);
    if (current_proc != current_proc->tg->leader) {
        exec_take_leader();
    }
    ptimer_exec(current_proc);
    current_proc->tg->execed = 1;
    current_proc->tg->no_child_signal = 0;
    proc_exec_generation(current_proc);
    exec_files(s);
    close_cloexec_fds();
    down_write(&current_proc->tg->exec_update_lock);
    s->cred->suid = s->cred->euid;
    s->cred->sgid = s->cred->egid;
    s->cred->fs_own = 0;
    s->cred->caps_own = 1;
    s->cred->securebits &= ~SECBIT_KEEP_CAPS;
    cred_set(current_proc, s->cred);
    s->cred = NULL;
    current_proc->persona = s->persona;
    exec_privileges(s->mm, s->secure, s->unreadable, ids_moved, s->regains);
    proc_set_comm(current_proc, s->script[0] ? s->script : s->path);
    /* Linux's flush_signal_handlers: a caught signal reverts to its
     * default, an ignored one stays ignored, and each loses its flags,
     * restorer and mask, which rt_sigaction reports afterwards. A post
     * reads them under `sig_lock`, so it sees no ignored one at its default
     * for a moment. */
    flags = sig_irq_save();
    for (sig = 1; sig <= KSIG_MAX; sig++) {
        uintptr_t handler = current_proc->sigacts[sig].handler == KSIG_IGN ? KSIG_IGN : KSIG_DFL;

        k_memset(&current_proc->sigacts[sig], 0, sizeof(struct k_sigaction));
        current_proc->sigacts[sig].handler = handler;
    }
    sig_irq_restore(flags);
    current_proc->clear_child_tid = 0;
    rseq_exec(current_proc);
    current_proc->altstack_on = 0;
    current_proc->altstack_sp = 0;
    current_proc->altstack_size = 0;
    current_proc->vma_reported = 0;
    /* Linux's flush_ptrace_hw_breakpoint: a tracer's breakpoints, DR6 and
     * DR7 go with the image they watched. */
    k_memset(current_proc->debugreg, 0, sizeof(current_proc->debugreg));
    proc_work_set(current_proc, WORK_DEBUGREG);

    (void)proc_set_mm(current_proc, s->mm);
    up_write(&current_proc->tg->exec_update_lock);
    s->mm = NULL;
    switch_page_directory(current_proc->page_dir);
    mm_put(old);
    proc_vfork_release(current_proc);

    arch_exec_frame(params, s->entry, s->args.sp);
    current_proc->tls_base = 0;
    arch_tls_set(0);
    fpu_init_area(current_proc->fpu);
    fpu_restore(current_proc->fpu);
    proc_hook_exec(current_proc);
}

/**
 * Whether /proc in the calling process's root is the synthetic /proc: at
 * the root of the mount table, and in a root chroot gave the process that
 * has it by a bind, but not in one whose /proc is an ordinary directory; or
 * -ENOMEM.
 */
static int proc_is_synthetic(void)
{
    struct vfs_ref ref;
    const struct vpath *vp;
    int yes, rc;

    if (!current_proc->fs->root_mnt) {
        return 1;
    }
    rc = vfs_resolve(NULL, "proc", 0, &ref, NULL, 0);
    if (rc != 0) {
        return rc == -ENOMEM ? rc : 0;
    }
    vp = vfs_synth_vpath(ref.mnt, ref.node);
    yes = vp && vp->kind == VNODE_PROC_DIR;
    vfs_ref_release(&ref);
    return yes;
}

/**
 * Replace the canonical path `s->path` by the path of the program the
 * /proc/<pid>/exe link it names reaches, if it names one, once `exec_open`
 * has gone on from the link to that program's file, and name the new address
 * space by it: Chromium runs its children by executing /proc/self/exe, and
 * the program they run is named by that path, not the link's, in its comm,
 * and in its own link where its file has no present path to give. For a
 * process whose root has no synthetic /proc (`proc_is_synthetic`), a path
 * under /proc is an ordinary one, so the path stays as the walk resolved it,
 * and so it does when the process has ended since the walk, whose program is
 * open already. 0, or the link's error.
 */
static int32_t exec_link_name(struct exec_state *s)
{
    char *path = s->path;
    struct vpath vp;
    int pid;
    int n = synth_classify(path, &vp) == VNODE_PROC_EXE ? proc_is_synthetic() : 0;

    if (n <= 0) {
        return n;
    }
    pid = procfs_resolve_id(&vp);
    n = pid < 0 ? -ENOENT : procfs_exe_name(pid, path, VFS_PATH_MAX - 1);
    if (n < 0) {
        return n == -ENOENT ? 0 : n;
    }
    path[n] = '\0';
    mm_set_exe(s->mm, path);
    return 0;
}

/**
 * Name the new image of `s`, a program execveat was given by its descriptor
 * alone, by its file, as Linux's `begin_new_exec` does (`comm_from_dentry`):
 * by the last name of the program that runs, a script's interpreter, as it is
 * now or was when it was removed, "memfd:NAME" for a memfd, or by that of the
 * path the file was opened by where its type keeps no such record. The name
 * goes into `s->path`, which nothing else reads any more, for `exec_commit`.
 * May sleep.
 */
static void exec_name_file(struct exec_state *s)
{
    const struct open_file *file = s->mm->exe_file;
    const char *memfd = file->vmnt->type == &vfs_tmpfs_type ? tmpfs_label(file->vnode) : NULL;
    uint64_t dir;

    s->script[0] = '\0';
    if (memfd != NULL) {
        k_memcpy(s->path, "memfd:", 7);
        k_strncpy(s->path + 6, memfd, sizeof(s->path) - 7u);
    } else if ((file->name == NULL || vfs_name_entry(file->name, file->vmnt, &dir, s->path) != 0) &&
               s->mm->exe != NULL) {
        k_strncpy(s->path, s->mm->exe, sizeof(s->path) - 1u);
    }
}

int32_t proc_files_unshare(void)
{
    fd_table_t *own;

    if (current_proc->fds->refs == 1) {
        return 0;
    }
    own = fd_table_copy(current_proc->fds);
    if (!own) {
        return -ENOMEM;
    }
    files_replace(own);
    return 0;
}

int32_t proc_unshare(int dirs, int files)
{
    struct fs_struct *own = NULL;

    if (dirs && current_proc->fs->refs != 1) {
        own = fs_copy(current_proc->fs);
        if (!own) {
            return -ENOMEM;
        }
    }
    if (files && proc_files_unshare() != 0) {
        if (own) {
            fs_end(own);
        }
        return -ENOMEM;
    }
    if (own) {
        fs_replace(current_proc, own);
    }
    return 0;
}

/**
 * Read the layout of the program `s` has open into `s->layout`, and from its
 * class whether it is an i386 program, which the x86-64 kernel runs beside
 * its own (`s->compat`), as Linux's binfmt handlers each recognize their
 * class, before the layout is chosen. 0, -ENOEXEC for a file that is not a
 * program this kernel loads, or a read's error (`exec_load_err`). Inotify is
 * told of two reads as Linux makes them, of the program headers and of the
 * interpreter's path; that of the header was `exec_script`'s.
 */
static int32_t exec_classify(struct exec_state *s)
{
    int32_t rc = elf_read_layout(exec_file_read, &s->prog, 1, &s->layout);

    if (rc != 0) {
        return exec_load_err(&s->prog, rc, -ENOEXEC);
    }
    exec_told(s->mm, IN_ACCESS);
    if (s->layout.interp[0] != '\0') {
        exec_told(s->mm, IN_ACCESS);
    }
    s->compat = s->layout.cls != ELF_CLASS;
    return 0;
}

/**
 * Find the program the call `c` names into `s->path`, and how `exec_open`
 * reaches it into `*how`, as Linux's `do_execveat_common` names it: a path
 * copied and made canonical, from the working directory or from the
 * directory `c->dirfd` is open on, walked to its end, or under
 * AT_SYMLINK_NOFOLLOW with a last component that may not be a link; or,
 * for an empty path with AT_EMPTY_PATH, the file `c->dirfd` is open on,
 * named "/dev/fd/N". `s->name`, which AT_EXECFN and a script's interpreter
 * are given, is the caller's path when it is absolute or taken from the
 * working directory, and otherwise "/dev/fd/N/path", or "/dev/fd/N" for the
 * descriptor itself, as Linux's `bprm->filename`. The caller's path is
 * copied once, so that the name is of the file the walk finds. A program
 * reached through a close-on-exec descriptor has no path the new image
 * could open, which `s->path_gone` records. An empty path with
 * AT_EMPTY_PATH and the working directory names a directory, -EACCES. 0,
 * -EFAULT, -EINVAL for an unknown flag, -EBADF for a descriptor that is not
 * open, -ENOMEM, or the path's error.
 */
static int32_t exec_name(struct exec_state *s, const struct exec_call *c, int *how)
{
    fd_entry_t *e;
    char first = 0;
    uint32_t n = 0;
    int32_t rc;

    *how = EXEC_WALK;
    if (c->path == NULL || copy_from_user(&first, (const void __user *)c->path, 1) != 0) {
        return -EFAULT;
    }
    if ((c->flags & ~(EXEC_AT_SYMLINK_NOFOLLOW | EXEC_AT_EMPTY_PATH)) != 0) {
        return -EINVAL;
    }
    s->name = path_buf_get();
    if (s->name == NULL) {
        return -ENOMEM;
    }
    if (c->dirfd != EXEC_AT_FDCWD && first != '/') {
        k_memcpy(s->name, "/dev/fd/", 9);
        k_itoa(c->dirfd, s->name + 8, VFS_PATH_MAX - 8u, 10, false);
        n = (uint32_t)k_strlen(s->name);
    }
    if (first == '\0' && (c->flags & EXEC_AT_EMPTY_PATH)) {
        if (c->dirfd == EXEC_AT_FDCWD) {
            return -EACCES;
        }
        if (c->dirfd < 0 || fd_get(current_proc->fds, c->dirfd) == NULL) {
            return -EBADF;
        }
        *how = c->dirfd;
        s->path_end = 0;
        k_memcpy(s->path, s->name, n + 1u);
    } else {
        if (n != 0) {
            s->name[n++] = '/';
        }
        rc = strncpy_from_user(s->name + n, c->path, VFS_PATH_MAX - n);
        if (rc < 0) {
            return rc;
        }
        rc = path_from_text(c->dirfd, s->name + n, &s->walk, &s->path_end);
        if (rc != 0) {
            return rc;
        }
        k_memcpy(s->path, s->walk, k_strlen(s->walk) + 1u);
        if (c->flags & EXEC_AT_SYMLINK_NOFOLLOW) {
            *how = EXEC_WALK_NOFOLLOW;
        }
    }
    if (n != 0) {
        e = fd_get(current_proc->fds, c->dirfd);
        s->path_gone = e != NULL && (e->flags & FD_FLAG_CLOEXEC) != 0;
    }
    return 0;
}

/**
 * Build the image of the program `s` has open in its address space: copy the
 * strings of the call `c`, keep tracers and filters out (`exec_guard`), go on
 * from a `#!` script to its interpreter, choose the ids and the layout, and
 * load it (`exec_build`). The address space and the stack are the call's alone
 * (`exec_space`). 0 or a negative errno.
 */
static int32_t exec_prepare(struct exec_state *s, const struct exec_call *c)
{
    int32_t rc = exec_copy_args(s, c);

    if (rc == 0) {
        rc = exec_guard(s);
    }
    if (rc == 0) {
        rc = exec_script(s);
    }
    if (rc == 0) {
        rc = exec_classify(s);
    }
    if (rc == 0 && exec_cap_withheld(&s->id.cap, current_proc->cred)) {
        rc = -EPERM;
    }
    if (rc == 0) {
        exec_ids(s);
        exec_layout(s);
        rc = uimage_place(&s->args, s->argc, s->envc);
    }
    return rc == 0 ? exec_build(s) : rc;
}

/**
 * Replace the current process image with the program the call `c` names,
 * in the workspace `s`; the body of `sys_execve` and `sys_execveat`.
 *
 * Makes the new image's address space, resolves the path (`exec_name`) and
 * checks the execute right, keeping the program's file with the address
 * space, copies the path, argv and envp onto the new stack's pages, resolves
 * a `#!` script to its interpreter, builds the new image, with the dynamic
 * linker it names, in that address space, sets aside the storage of a
 * descriptor table of the caller's own, ends the process's other threads,
 * and only then commits, so every refusal and every failure of the load
 * returns to the caller with its image and its descriptor table intact. The
 * vectors are of the caller's ABI, 4-byte pointers for an i386 call
 * (`exec_vec_get`). Returns 0 once the image is committed, with the return
 * frame at the new image's entry, or a negative errno.
 */
static int32_t exec_run(isr_params_t *params, struct exec_state *s, const struct exec_call *c)
{
    int how;
    int32_t rc;

    rc = exec_name(s, c, &how);
    if (rc == 0) {
        s->mm = mm_new();
        rc = s->mm == NULL ? -ENOMEM : 0;
    }
    if (rc == 0 && current_proc->mm) {
        s->mm->thp_disable = current_proc->mm->thp_disable;
    }
    if (rc == 0) {
        rc = exec_open(&s->prog, s->walk ? s->walk : s->path, s->path_end, how, &s->id, s->mm);
    }
    path_buf_put(s->walk);
    s->walk = NULL;
    if (rc == 0) {
        rc = exec_link_name(s);
    }
    if (rc == 0) {
        rc = exec_prepare(s, c);
    }
    if (rc == 0 && how >= 0) {
        exec_name_file(s);
    }
    exec_file_close(&s->prog);
    if (rc == 0 && exec_commit_check(s) != 0) {
        rc = -ENOMEM;
    }
    if (rc == 0) {
        rc = exec_files_stage(s);
    }
    if (rc == 0) {
        rc = exec_one_thread();
    }
    if (rc == 0) {
        rc = exec_files_fit(s);
    }
    if (rc == 0) {
        uint32_t tid = current_proc->pid;

        exec_commit(params, s);
        exec_unguard(s);
        ptrace_exec(tid);
    }
    return rc;
}

/**
 * Run the program the call `c` names in place of the caller's image: give
 * the call a workspace of its own, which `exec_run` does the work in, and
 * give it back when that returns, whether the exec failed or the new image
 * is about to be entered.
 */
static long exec_call_run(isr_params_t *params, const struct exec_call *c)
{
    struct exec_state *s;
    int32_t rc;

    mem_balance();
    if (!current_proc) {
        return -ESRCH;
    }
    s = kzalloc(sizeof(*s));
    if (!s) {
        return -ENOMEM;
    }
    current_proc->exec_ws = s;
    s->cred = cred_prepare();
    rc = s->cred ? exec_run(params, s, c) : -ENOMEM;
    exec_release();
    return rc;
}

/** Replace the current process image with a new program (execve(2)): the
 * path, argv[] and envp[], the path taken from the working directory. */
long sys_execve(isr_params_t *params)
{
    struct exec_call c;

    c.dirfd = EXEC_AT_FDCWD;
    c.path = (const char __user *)SC_ARG(params, 0);
    c.argv = (char *const __user *)SC_ARG(params, 1);
    c.envp = (char *const __user *)SC_ARG(params, 2);
    c.flags = 0;
    return exec_call_run(params, &c);
}

/**
 * execveat(2): execve with a directory descriptor, from which a relative
 * path is taken, and flags: AT_SYMLINK_NOFOLLOW, under which a path whose
 * last component is a symbolic link is ELOOP, and AT_EMPTY_PATH, under
 * which an empty path runs the file the descriptor is open on, as glibc's
 * fexecve does through it (`exec_name`). Its arguments are the descriptor,
 * the path, argv[], envp[] and the flags.
 */
long sys_execveat(isr_params_t *params)
{
    struct exec_call c;

    c.dirfd = (int)SC_ARG(params, 0);
    c.path = (const char __user *)SC_ARG(params, 1);
    c.argv = (char *const __user *)SC_ARG(params, 2);
    c.envp = (char *const __user *)SC_ARG(params, 3);
    c.flags = (uint32_t)SC_ARG(params, 4);
    return exec_call_run(params, &c);
}

/* clone(2) flags; the low byte is the signal the parent gets at the child's
 * exit. */
#define CSIGNAL              0x000000FFu
#define CLONE_VM             0x00000100u
#define CLONE_FS             0x00000200u
#define CLONE_FILES          0x00000400u
#define CLONE_SIGHAND        0x00000800u
#define CLONE_PIDFD          0x00001000u
#define CLONE_VFORK          0x00004000u
#define CLONE_PARENT         0x00008000u
#define CLONE_THREAD         0x00010000u
#define CLONE_SYSVSEM        0x00040000u
#define CLONE_SETTLS         0x00080000u
#define CLONE_PARENT_SETTID  0x00100000u
#define CLONE_CHILD_CLEARTID 0x00200000u
#define CLONE_DETACHED       0x00400000u
#define CLONE_UNTRACED       0x00800000u
#define CLONE_CHILD_SETTID   0x01000000u

/* clone3's flags past the 32 bits of clone's. */
#define CLONE_CLEAR_SIGHAND 0x100000000ull
#define CLONE_INTO_CGROUP   0x200000000ull

/* What a fork or a clone gives `do_fork`: the clone flags, the stack
 * pointer the child starts with or 0 for the parent's, the parent's address
 * CLONE_PARENT_SETTID names, the child's addresses CLONE_CHILD_SETTID and
 * CLONE_CHILD_CLEARTID name, each 0 for none, the TLS base CLONE_SETTLS
 * gives the child, the parent's address CLONE_PIDFD stores the child's pidfd
 * at, and whether the child's handlers go back to their defaults, clone3's
 * CLONE_CLEAR_SIGHAND. An i386 call's CLONE_SETTLS gives the child a TLS
 * descriptor in place of a base (`ia32_clone_tls`): `tls_desc_set`, with
 * the entry and the descriptor. */
struct fork_req {
    uint32_t flags;
    uintptr_t newsp;
    uintptr_t ptid;
    uintptr_t settid;
    uintptr_t cleartid;
    uintptr_t tls;
    uintptr_t pidfd;
    uint32_t clear_sighand;
    uint32_t tls_desc_set;
    uint32_t tls_entry;
    uint64_t tls_desc;
    int cgroup_fd; /* -1 to inherit the caller's group. */
};

/* The parents that wait in vfork until their child calls execve or ends. */
static wait_queue_t vfork_wq;

/** Whether the vfork wait for the child `*arg` is over: the child has let
 * its parent go or is gone, or the parent has SIGKILL pending. */
static int vfork_done(void *arg)
{
    const process_t *child;
    int done;

    rcu_read_lock();
    child = get_process(*(const uint32_t *)arg);
    done = child == NULL || !child->vfork_waiting;
    rcu_read_unlock();
    return done ||
           ((current_proc->sig_pending | current_proc->tg->pending) & KSIG_BIT(SIGKILL)) != 0;
}

/**
 * The child runs on the parent's memory, its stack included, until it calls
 * execve or ends, so the parent must not run before. Only a signal fatal to
 * the process ends the wait, as Linux's killable wait ends: SIGKILL, or one
 * whose default action ends the process without a core dump, which sends
 * every thread SIGKILL (`sig_complete`). The parent then dies on its way out.
 */
void proc_vfork_wait(uint32_t pid)
{
    (void)wq_wait_event_killable(&vfork_wq, vfork_done, &pid, "wait_for_vfork_done");
}

void proc_vfork_release(process_t *p)
{
    if (p->vfork_waiting) {
        p->vfork_waiting = 0;
        wq_wake_all(&vfork_wq);
    }
}

/**
 * Whether the overcommit policy takes the charges of a fork's copy of
 * `vm`: those of its regions with VM_PROT_ACCOUNT but VM_PROT_DONTFORK, each
 * judged beside those before it, as Linux's dup_mmap charges the regions it
 * copies one after another (`vm_fork_committed`). 0, or -ENOMEM.
 */
static int fork_commit_check(const vm_space_t *vm)
{
    uintptr_t pending = 0;
    const vma_t *r;

    for (r = vm_first(vm); r; r = vm_next(r)) {
        if ((r->prot & (VM_PROT_ACCOUNT | VM_PROT_DONTFORK)) != VM_PROT_ACCOUNT) {
            continue;
        }
        if (commit_check(vm, (r->end - r->start) / PAGE_SIZE, (long)(pending / PAGE_SIZE)) != 0) {
            return -ENOMEM;
        }
        pending += r->end - r->start;
    }
    return 0;
}

/**
 * Give `child`, which `do_fork` makes, its address space: `mm` itself, with
 * one more reference, under CLONE_VM, and otherwise a copy-on-write copy of
 * its pages and regions; an empty one for a kernel thread's child. 0, or
 * -ENOMEM when no memory was left for a copy. The copy holds `mm`'s regions'
 * lock to write, as Linux's dup_mmap holds the parent's (kernel/fork.c:644), so
 * that no other thread changes the regions or faults a page in between the
 * two, and its own, which reclaim, once it finds a shared page by the reverse
 * map, needs to look at the copy's regions. The copy joins the lists of the
 * device objects it maps (`paging_spaces_fork`) and the child's record before
 * `mm`'s lock goes, so that a walk of the process list that waited for that
 * lock finds the copy there.
 */
static int fork_mm(process_t *child, struct mm *mm, uint32_t flags)
{
    struct mm *copy;
    int failed;

    if ((flags & CLONE_VM) && mm) {
        mm_get(mm);
        (void)proc_set_mm(child, mm);
        return 0;
    }
    copy = mm_new();
    if (!copy) {
        return -ENOMEM;
    }
    if (!mm) {
        (void)proc_set_mm(child, copy);
        return 0;
    }
    mmap_write_lock(mm);
    mmap_write_lock_child(copy);
    mm_note_anon(mm, 0, ~(uintptr_t)0);
    failed = fork_commit_check(&mm->vm) != 0 || paging_fork_copy(mm, copy->dir) != 0 ||
             vm_copy(&copy->vm, &mm->vm) != 0 || paging_spaces_fork(copy, mm) != 0;
    if (!failed) {
        mm_copy_info(copy, mm);
        failed = arch_mm_copy(copy, mm) != 0;
    }
    mmap_unlock(copy);
    if (!failed) {
        (void)proc_set_mm(child, copy);
    }
    mmap_unlock(mm);
    if (failed) {
        mm_put(copy);
        return -ENOMEM;
    }
    return 0;
}

/**
 * Give `child` the directories and umask of `parent`: the same record under
 * CLONE_FS, whose count the child's record has already, and otherwise a copy
 * (`fs_copy`). 0; -EAGAIN for CLONE_FS while a thread without root that shares
 * the record is in an exec that applies set-id bits (`exec_ids`), as Linux's
 * `copy_fs` fails during such an exec; or -ENOMEM. The exec counts the sharers
 * and holds CLONE_FS off in one hold of the lock (`exec_fs_hold`), so either it
 * has seen this child's count or the child sees its hold here.
 */
static int fork_fs(process_t *child, process_t *parent, uint32_t flags)
{
    struct fs_struct *own;
    uint32_t held;
    int busy;

    if (!(flags & CLONE_FS)) {
        own = fs_copy(parent->fs);
        if (!own) {
            return -ENOMEM;
        }
        fs_replace(child, own);
        return 0;
    }
    held = spin_lock_irqsave(&parent->fs->lock);
    busy = parent->fs->in_exec != 0;
    spin_unlock_irqrestore(&parent->fs->lock, held);
    return busy ? -EAGAIN : 0;
}

/* The pages of the kernel heap that a small process takes: its stack with the
 * guard, its page tables and its records. */
#define NPROC_PAGES 16u

/** The most threads of a user whatever RLIMIT_NPROC says: small processes that
 * take half of the addresses the layout gives the heap. Out of reach on
 * x86-64. On i686 it is some 7000, and half of the memory where that is less,
 * but never under 2048, which take half of the least region. */
static unsigned long nproc_most(void)
{
    size_t pages = KVA_HEAP_SIZE / PAGE_SIZE;

#ifndef ARCH_DIRECT_MAP_ALL
    size_t frames = frame_total_count();

    if (frames < KHEAP_FLOOR / PAGE_SIZE) {
        frames = KHEAP_FLOOR / PAGE_SIZE;
    }
    pages = frames < pages ? frames : pages;
#endif
    return (unsigned long)(pages / 2u / NPROC_PAGES);
}

/**
 * RLIMIT_NPROC for a fork or a clone by `parent`, whose new record is
 * `child`: the threads of its real user, the child included, against its
 * limit; root is not limited, nor a thread with CAP_SYS_RESOURCE or
 * CAP_SYS_ADMIN, as on Linux. Every record counts, as Linux counts every
 * task: each thread of a process, and one that has ended until it is reaped.
 * Counted by the real uid at the time, so a thread that took a new identity
 * with setuid counts for that user. The child is charged before it is judged,
 * as Linux's copy_process looks at the limit after copy_creds, so that threads
 * that fork at once cannot pass the limit together; two of them may both be
 * refused where one had room. `nproc_most` bounds them too, as threads-max does
 * on Linux: a user's forks would else fill the heap of i686, and each process
 * of another user ended for it (OOM_HEAP) would make room for the next ones.
 * A SCHED_DEADLINE parent without SCHED_RESET_ON_FORK may not fork at all, as
 * Linux's sched_fork refuses it. 0, or -EAGAIN.
 */
static int32_t fork_nproc(const process_t *child, const process_t *parent)
{
    unsigned long most = parent->rlim[RLIM_NPROC].cur;

    if (parent->sched_policy == SCHED_DEADLINE && !parent->sched_reset) {
        return -EAGAIN; /* Linux's sched_fork refuses a deadline thread's child */
    }
    if (parent->cred->ruid == 0 || proc_capable(parent, CAP_SYS_RESOURCE) ||
        proc_capable(parent, CAP_SYS_ADMIN)) {
        return 0;
    }
    if (most > nproc_most()) {
        most = nproc_most();
    }
    return proc_user_records(child) > most ? -EAGAIN : 0;
}

/**
 * What a child takes of `parent` besides its memory, files and signals: the
 * session and the process group, which it keeps until it or the parent calls
 * setsid or setpgid, and whether it left its controlling terminal
 * (`proc_share_group`), the nice value, the scheduling policy with its
 * parameters, the I/O priority, the OOM score adjustment and its floor, the
 * persona, the limits, copied under the list lock, so that a `prlimit64` of the
 * process reaches a thread being made too (`rlimit_change`), the memory policy,
 * with a reference that `mm_drop` gives back, and the program name, which
 * `execve` sets and a child that never execs would otherwise never have: a
 * daemon that forks itself into the background is such a child, and without it
 * shows in `ps` and in /proc/<pid>/stat with no name. The dumpable flag comes
 * with the address space (`fork_mm`). A thread shares its process's adjustment,
 * since the group it joins keeps it. The credentials came with the record
 * (`alloc_process_fork`), and the seccomp filters come last (`fork_attach`).
 */
static void fork_ids(process_t *child, const process_t *parent)
{
    uint32_t flags;

    proc_share_group(child, parent);
    child->nice = parent->nice;
    child->ioprio = parent->ioprio;
    child->sched_policy = parent->sched_policy;
    child->rt_priority = parent->rt_priority;
    child->sched_slice = parent->sched_slice;
    child->dl_runtime = parent->dl_runtime;
    child->dl_deadline = parent->dl_deadline;
    child->dl_period = parent->dl_period;
    child->dl_flags = parent->dl_flags;
    child->timer_slack_ns = parent->timer_slack_ns;
    child->default_timer_slack_ns = parent->timer_slack_ns;
    if (parent->sched_reset) {
        /* SCHED_RESET_ON_FORK, as Linux's sched_fork: a real-time or
         * deadline policy becomes SCHED_OTHER at nice 0, a negative nice
         * becomes 0, the slice the default, and the flag is not passed on. */
        if (parent->rt_priority || parent->sched_policy == SCHED_DEADLINE) {
            child->sched_policy = SCHED_OTHER;
            child->nice = 0;
        } else if (child->nice < 0) {
            child->nice = 0;
        }
        child->rt_priority = 0;
        child->sched_slice = 0;
    }
    if (child->tg != parent->tg) {
        child->tg->oom_score_adj = parent->tg->oom_score_adj;
        child->tg->oom_score_adj_min = parent->tg->oom_score_adj_min;
    }
    child->persona = parent->persona;
    flags = tasklist_read_lock();
    k_memcpy(child->rlim, parent->rlim, sizeof(child->rlim));
    tasklist_read_unlock(flags);
    k_memcpy(child->comm, parent->comm, sizeof(child->comm));
    child->mempolicy = vm_policy_get(parent->mempolicy);
}

/** Link the calling thread's fork record `pending` into `parent`'s group
 * before any construction can sleep, unless `flags` has CLONE_THREAD,
 * as Linux 6.12.115's copy_process does (kernel/fork.c:2234-2244). Recompute
 * the caller's signal work and return nonzero when it must be taken before
 * the fork. An interrupt may post a group signal, and another thread may mark
 * the caller, so the work is recomputed under `sig_lock`, which guards the
 * group's list of forks too. */
static int fork_delay_begin(process_t *parent, struct fork_pending *pending, uint32_t flags)
{
    uint32_t f = sig_irq_save();
    int work;

    pending->pending = 0;
    pending->next = NULL;
    if (!(flags & CLONE_THREAD)) {
        pending->next = parent->tg->forks;
        parent->tg->forks = pending;
    }
    signal_recalc();
    work = parent->sig_woken != 0;
    sig_irq_restore(f);
    return work;
}

/** Unlink the fork's stack record `pending` from `parent`'s group, if it
 * was linked, before the call returns or sleeps after starting its child. The
 * list changes under the signal state's lock. */
static void fork_delay_end(process_t *parent, struct fork_pending *pending)
{
    struct fork_pending **at;
    uint32_t f = sig_irq_save();

    for (at = &parent->tg->forks; *at && *at != pending; at = &(*at)->next) {
    }
    if (*at) {
        *at = pending->next;
    }
    sig_irq_restore(f);
}

/**
 * The signals of a child of `parent` that `fork_attach` has not joined to its
 * process yet: under CLONE_THREAD the parent's process, whose dispositions and
 * signals it shares; otherwise its process takes a copy of the dispositions,
 * under the signal state's lock, as Linux's `copy_sighand` takes one under
 * siglock (kernel/fork.c). Either way it has the parent's blocked mask and no
 * inherited pending signal, as POSIX says of fork, and the alternate stack
 * unless it shares the memory and runs beside the parent, as Linux's child
 * does.
 */
static void fork_signals(process_t *child, const process_t *parent, uint32_t flags)
{
    uint32_t irq;

    if (flags & CLONE_THREAD) {
        child->tgid = parent->tgid;
        child->sigacts = child->tg->action;
    } else {
        irq = sig_irq_save();
        k_memcpy(child->tg->action, parent->tg->action, sizeof(child->tg->action));
        sig_irq_restore(irq);
        child->tg->no_child_signal =
            (flags & CLONE_PARENT) ? parent->tg->no_child_signal : (flags & CSIGNAL) == 0;
        child->tg->parent_exec_generation = (flags & CLONE_PARENT)
                                                ? parent->tg->parent_exec_generation
                                                : parent->tg->exec_generation;
    }
    child->sig_blocked = parent->sig_blocked;
    child->sig_pending = 0;
    if ((flags & (CLONE_VM | CLONE_VFORK)) != CLONE_VM) {
        child->altstack_sp = parent->altstack_sp;
        child->altstack_size = parent->altstack_size;
        child->altstack_on = parent->altstack_on;
    }
}

/** CLONE_CLEAR_SIGHAND: every handler of `child`'s process goes back to
 * the default action, and an ignored signal stays ignored, each with no
 * flags and an empty mask, as Linux's `flush_signal_handlers` leaves them. */
static void fork_clear_handlers(process_t *child)
{
    struct k_sigaction *act = child->tg->action;
    int sig;
    int ignored;

    for (sig = 1; sig <= KSIG_MAX; sig++) {
        ignored = act[sig].handler == KSIG_IGN;
        k_memset(&act[sig], 0, sizeof(act[sig]));
        if (ignored) {
            act[sig].handler = KSIG_IGN;
        }
    }
}

/**
 * CLONE_PIDFD: a pidfd of `child` in a descriptor of the caller's, reserved
 * here, with its number stored as an int at `at` in the caller's memory, as
 * Linux stores it before the child runs; a pidfd of the one thread when
 * `thread` is not zero, as Linux 6.9 makes one for CLONE_THREAD. The child,
 * made with a copy of the table before, has no such descriptor. Returns the
 * descriptor, with the pidfd in `*pf` for `pidfd_install`; -ENOMEM, -EMFILE, or
 * -EFAULT for a store that failed, with nothing kept.
 */
static int32_t fork_pidfd(process_t *child, uintptr_t at, int thread, struct pidfd **pf)
{
    int32_t fd;

    *pf = pidfd_new(child, thread);
    if (!*pf) {
        return -ENOMEM;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd >= 0 && copy_to_user((void __user *)at, &fd, sizeof(fd)) != 0) {
        fd_free(current_proc->fds, fd);
        fd = -EFAULT;
    }
    if (fd < 0) {
        pidfd_free(*pf);
        *pf = NULL;
    }
    return fd;
}

/** Give `child` the descriptor table of `parent`: the table itself under
 * CLONE_FILES, a copy otherwise. 0, or -ENOMEM. */
static int32_t fork_files(process_t *child, process_t *parent, uint32_t flags)
{
    fd_table_t *own;

    if (flags & CLONE_FILES) {
        return fd_table_share(parent->fds, child) != 0 ? -ENOMEM : 0;
    }
    own = fd_table_copy(parent->fds);
    if (!own) {
        return -ENOMEM;
    }
    fd_table_join(own, child);
    return 0;
}

/** Give `child` the directories and the descriptor table of `parent`, each
 * shared or copied as `flags` says (`fork_fs`, `fork_files`); 0, or the
 * error of the first that failed. */
static int32_t fork_shares(process_t *child, process_t *parent, uint32_t flags)
{
    int32_t rc = fork_fs(child, parent, flags);

    return rc != 0 ? rc : fork_files(child, parent, flags);
}

/**
 * Store the child's id where CLONE_CHILD_SETTID and CLONE_PARENT_SETTID say:
 * in the child's address space through its regions, in a writable one only,
 * a private page taking a copy of its own and a shared one written in place,
 * and in the parent's. A failed store leaves the word as it was, as Linux's
 * does, but for one that was refused memory in the child's: that is -ENOMEM,
 * before the parent's word is stored, so that the fork gives the child back,
 * waits for reclaim and runs again (`syscall_refused_again`), where Linux's
 * child waits in the fault of its own store. 0 otherwise. Either store may
 * sleep, bringing a page in.
 */
static int32_t fork_store_ids(process_t *child, const struct fork_req *req)
{
    uint32_t pid = pid_seen_by(child, child->pid);
    const vma_t *r;
    int writable;

    if (req->settid) {
        mmap_read_lock(child->mm);
        r = vm_find(&child->mm->vm, req->settid);
        writable = r && (r->prot & VM_PROT_WRITE);
        mmap_unlock(child->mm);
        if (writable) {
            current_proc->call_refused = 0; /* of a request that something else served */
            if (paging_access(child->mm, req->settid, &pid, sizeof(pid), 1) != 0 &&
                current_proc->call_refused) {
                return -ENOMEM;
            }
        }
    }
    child->clear_child_tid = req->cleartid;
    if (req->ptid) {
        pid = pid_seen(child->pid);
        (void)copy_to_user((void __user *)req->ptid, &pid, sizeof(pid));
    }
    return 0;
}

/**
 * Lay out `child`'s kernel stack for its first switch, from the parent's
 * trap frame `params`: the architecture copies the frame with 0 for fork's
 * result and the new stack pointer a clone gives, and above it what its
 * `switch_context` pops on the way back to user mode (`arch_fork_frame`).
 * The TLS descriptor an i386 clone's CLONE_SETTLS gave goes in the child's
 * thread-area slots, which its first switch loads.
 */
static void fork_frame(process_t *child, const isr_params_t *params, const struct fork_req *req)
{
    arch_fork_frame(child, params, req->newsp);
#if ELF_IA32
    if (req->tls_desc_set) {
        ia32_clone_tls_set(child, req->tls_entry, req->tls_desc);
    }
#endif
}

/** Whether `parent`'s process is ending or in the exec of another thread, or
 * a SIGKILL is pending for the caller, so that a child attached now would
 * outlive its process's end. Under the signal state's lock. */
static int fork_ending(const process_t *parent)
{
    return ((parent->sig_pending | parent->tg->pending) & KSIG_BIT(SIGKILL)) != 0 ||
           parent->tg->exiting || parent->tg->exec_task != NULL;
}

/**
 * Attach the built `child` to its process, its PID namespace and its tracer,
 * and publish it as PROC_NEW, in one hold of the list lock and the signal
 * state's, as the last section of Linux 6.12.115's `copy_process` does under
 * `tasklist_lock` and the parent's siglock (kernel/fork.c:2540-2650). From
 * here the child is seen like any other thread, though it runs only once
 * `do_fork` makes it ready: an end, an exec, a stop, the end of its namespace
 * or a move of its groups that comes later finds it, a signal sent to it stays
 * pending, and one that came first refuses it here. It takes the caller's
 * seccomp filters, to which another thread may have added, and a new process
 * the signals sent to several processes during the build, `pending`, whose
 * recording ends; their zeroed siginfo is SI_USER with pid and uid 0, as
 * collect_signal supplies for a bare bit (kernel/signal.c:598-608). The child
 * is marked for the signals and the stop that wait for it here, a tracer's
 * SIGSTOP among them, as Linux 6.18.67's calculate_sigpending marks a new
 * thread before its first return to user mode (kernel/signal.c:186-195).
 * `*event` is the event to report to the tracer, or 0. Returns 0; -EINTR for
 * a caller whose process is ending (`fork_ending`); or the error of
 * `ns_fork_commit`, with nothing attached.
 */
static int32_t fork_attach(process_t *child, process_t *parent, uint32_t clone_flags,
                           struct fork_pending *pending, int *event)
{
    uint32_t list = tasklist_write_lock();
    uint32_t irq = sig_irq_save();
    int32_t rc = fork_ending(parent) ? -EINTR : ns_fork_commit(child);

    if (rc == 0) {
        child->no_new_privs = parent->no_new_privs;
        seccomp_inherit(child, parent);
        proc_work_set(
            child, WORK_EXIT | (child->seccomp_mode != SECCOMP_MODE_DISABLED ? WORK_SECCOMP : 0u));
        *event = ptrace_fork_attach(child, clone_flags);
        if (clone_flags & CLONE_THREAD) {
            child->tg->live++;
        } else {
            child->tg->pending = pending->pending;
        }
        child->sig_woken = sig_work_of(child) != 0;
        fork_delay_end(parent, pending);
        child->state = PROC_NEW;
    }
    sig_irq_restore(irq);
    tasklist_write_unlock(list);
    return rc;
}

/** Give back every part of a child whose fork failed. The child has not run;
 * the last steps release any allocated PID numbers and free its record without
 * an intervening sleep. */
static void fork_discard(process_t *child)
{
    proc_files_put(child);
    proc_fs_put(child);
    mm_drop(child);
    ns_fork_abort(child);
    free_process(child);
}

/** Build the memory, stack, identities, namespaces and shared or copied
 * files of a child of `parent`, as `req` asks, without starting it. The
 * caller may sleep. Return the child, or NULL with
 * negative errno in `*error` and every partial allocation released. */
static process_t *fork_build(process_t *parent, const struct fork_req *req, int32_t *error)
{
    process_t *child;
    uintptr_t child_kstack_base;
    int32_t rc;

    child = alloc_process_fork(parent, (req->flags & CLONE_THREAD) != 0,
                               (req->flags & CLONE_FS) != 0, error);
    if (!child) {
        return NULL;
    }
    rc = fork_nproc(child, parent);
    if (rc != 0) {
        free_process(child);
        *error = rc;
        return NULL;
    }

    if (fork_mm(child, parent->mm, req->flags) != 0) {
        free_process(child);
        *error = -ENOMEM;
        return NULL;
    }

    child_kstack_base = kstack_alloc();
    if (!child_kstack_base) {
        mm_drop(child);
        free_process(child);
        *error = -ENOMEM;
        return NULL;
    }
    child->kernel_stack = child_kstack_base + KERNEL_STACK_SIZE;
    /* A thread's or a CLONE_PARENT child's parent is the caller's parent. */
    if (req->flags & (CLONE_THREAD | CLONE_PARENT)) {
        proc_share_parent(child, parent);
    } else {
        proc_set_parent(child, parent->tgid);
    }
    fork_ids(child, parent);
    rseq_fork(child, parent, (req->flags & CLONE_VM) != 0);
    child->tls_base = (req->flags & CLONE_SETTLS) && !req->tls_desc_set ? req->tls : arch_tls_get();
    fpu_save(child->fpu);

    rc = fork_shares(child, parent, req->flags);
    if (rc != 0) {
        goto fail;
    }
    rc = ns_fork(child, parent, req->flags);
    if (rc != 0) {
        goto fail;
    }
    rc = fork_store_ids(child, req);
    if (rc != 0) {
        goto fail;
    }
    return child;

fail:
    fork_discard(child);
    *error = rc;
    return NULL;
}

/**
 * Create a child process: fork(2), vfork(2), and the part of clone(2) this
 * kernel has.
 *
 * The child's record takes its parts from the parent's (`fork_ids`,
 * `fork_shares`, `fork_signals`), and its address space is a copy-on-write
 * copy, or under CLONE_VM the parent's own. The child is set up to return from
 * fork with value 0 (`fork_frame`); the parent gets the child's PID, after the
 * child has called execve or ended when `req` has CLONE_VFORK. Returns -errno
 * on failure. `req` has the stack pointer the child starts with and the
 * addresses of the ids clone stores: the parent's CLONE_PARENT_SETTID word,
 * stored before the child runs, and the child's CLONE_CHILD_SETTID word and the
 * CLONE_CHILD_CLEARTID address its thread end clears; and the address
 * CLONE_PIDFD stores a pidfd of the child at, made before the child runs
 * (`fork_pidfd`). The child has the parent's TLS base, since its frame keeps
 * the parent's %gs selector and its address space has the same addresses,
 * unless CLONE_SETTLS names another, and the floating-point registers as they
 * are now, since the parent's record has only what they were at its last switch
 * away. The parent gets the child's PID in the parent's PID namespace; the
 * vfork wait names the child by the kernel's.
 *
 * The child is PROC_UNUSED while it is built, neither runnable nor seen by
 * the other calls, since the building may sleep and a switch to it before
 * its frame is laid out would run nothing. `fork_attach` then makes it one of
 * its process, PROC_NEW, which the other calls see, or refuses it with -EINTR
 * when the caller's process is ending; nothing fails after that, and the
 * child becomes ready at the end. The record starts without a descriptor
 * table, since the child takes a copy of the parent's table or the table
 * itself. A new process also takes the signals sent to several processes
 * during its build (`fork_delay_begin`, `fork_attach`).
 * The parts that follow processes in groups (proc_hooks.h) may refuse the
 * built child before the attach, as Linux's copy_process calls
 * cgroup_can_fork, and are told of it after, before it joins the scheduler, so
 * that a move of its process between groups finds it (`group_fork`).
 * A failure gives back everything built for the child so far.
 *
 * As in Linux's copy_process, each part is copied under the lock that guards
 * it, and the attach is under the list lock and the signal state's. A group
 * given by descriptor stays in its tree by `cgroup_mutex`
 * (`cgroup_clone_into`).
 */
static int32_t do_fork(isr_params_t *params, const struct fork_req *req)
{
    process_t *parent = current_proc;
    process_t *child;
    struct pidfd *pf = NULL;
    struct fork_pending pending;
    int32_t pidfd = -1;
    uint32_t pid, kid;
    int32_t rc;
    int event = 0;

    if (!parent) {
        return -ESRCH;
    }
    proc_ended_wait();
    if (fork_delay_begin(parent, &pending, req->flags)) {
        parent->restart_kind = RESTART_NOINTR;
        rc = -EINTR;
        goto out_delay;
    }
    regions_balance();
    child = fork_build(parent, req, &rc);
    if (!child) {
        goto out_delay;
    }
    if (req->flags & CLONE_PIDFD) {
        pidfd = fork_pidfd(child, req->pidfd, (req->flags & CLONE_THREAD) != 0, &pf);
        if (pidfd < 0) {
            rc = pidfd;
            goto fail_built;
        }
    }
    if (req->cgroup_fd >= 0) {
        rc = cgroup_clone_into(child, req->cgroup_fd);
        if (rc != 0) {
            goto fail_pidfd;
        }
    }
    rc = proc_hook_can_fork(parent, child, req->flags);
    if (rc != 0) {
        goto fail_pidfd;
    }
    fork_signals(child, parent, req->flags);
    if (req->clear_sighand) {
        fork_clear_handlers(child);
    }
    fork_frame(child, params, req);
    kid = child->pid;
    pid = pid_seen(kid);
    child->vfork_waiting = (req->flags & CLONE_VFORK) != 0;
    child->cpu = parent->cpu;
    child->affinity = parent->affinity;
    rc = fork_attach(child, parent, req->flags, &pending, &event);
    if (rc != 0) {
        goto fail_hooks;
    }
    if (pf) {
        pidfd_install(pf, pidfd, 0);
    }
    proc_hook_fork(parent, child, req->flags);
    sched_fork(child, parent);
    sched_make_ready(child);
    if (event) {
        ptrace_event(event, pid);
    }
    if (req->flags & CLONE_VFORK) {
        proc_vfork_wait(kid);
        ptrace_event(PTRACE_EVENT_VFORK_DONE, pid);
    }
    return (int32_t)pid;

fail_hooks:
    proc_hook_cancel_fork(parent, child, req->flags);
fail_pidfd:
    if (pf) {
        fd_free(parent->fds, pidfd);
        pidfd_free(pf);
    }
fail_built:
    fork_discard(child);
out_delay:
    fork_delay_end(parent, &pending);
    return rc;
}

/** fork: make a child with a copy-on-write copy of the caller's memory,
 * whose end sends the caller SIGCHLD (`do_fork`). */
long sys_fork(isr_params_t *params)
{
    struct fork_req req = {SIGCHLD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1};

    return do_fork(params, &req);
}

/**
 * vfork: a child that runs on the parent's memory while the parent
 * waits, until the child calls execve or ends. musl's vfork and glibc's call
 * it; the child must do nothing else before one of the two, since every
 * store it makes is the parent's.
 */
long sys_vfork(isr_params_t *params)
{
    struct fork_req req = {CLONE_VM | CLONE_VFORK | SIGCHLD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1};

    return do_fork(params, &req);
}

/**
 * Put the thread pointer that CLONE_SETTLS in `flags` gives, from the TLS
 * argument `tls`, in `req`: a base (`arch_clone_tls`), or in an i386 call on
 * x86-64 the descriptor of the `struct user_desc` at `tls`
 * (`ia32_clone_tls`), as Linux's `set_new_tls` has it. Without the flag
 * `req` gets none. 0 or the error of either.
 */
static long clone_tls(uint32_t flags, unsigned long tls, struct fork_req *req)
{
    uintptr_t base = 0;
    long err = 0;

    req->tls = 0;
    req->tls_desc_set = 0;
    req->tls_entry = 0;
    req->tls_desc = 0;
    if (!(flags & CLONE_SETTLS)) {
        return 0;
    }
#if ELF_IA32
    if (in_compat_syscall()) {
        err = ia32_clone_tls(tls, &req->tls_entry, &req->tls_desc);
        req->tls_desc_set = err == 0;
        return err;
    }
#endif
    err = arch_clone_tls(tls, &base);
    req->tls = base;
    return err;
}

/* Options only clone3 supplies. */
struct clone_options {
    int clear_sighand;
    int cgroup_fd;
};

/** Make the clone `sys_clone` describes, from the arguments of `clone` or of
 * `clone3`; `params` is the caller's frame, which the child's is copied from,
 * `pidfd` the address CLONE_PIDFD stores at, and `options` the clone3-only
 * fields, NULL for legacy clone. In an i386 call on x86-64 the TLS argument of
 * CLONE_SETTLS is a `struct user_desc`, whose descriptor the child gets in
 * place of a thread pointer, as Linux's `set_new_tls` has it. The child's
 * id, -EINVAL for a set of flags `sys_clone` does not take, or the error of
 * `arch_clone_tls`, `ia32_clone_tls` or `do_fork`. */
static int32_t clone_with(isr_params_t *params, uint32_t flags, uintptr_t newsp, uintptr_t ptid,
                          unsigned long tls, uintptr_t ctid, uintptr_t pidfd,
                          const struct clone_options *options)
{
    struct fork_req req;
    long err;

    if ((flags & ~(CSIGNAL | CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_PIDFD |
                   CLONE_VFORK | CLONE_PARENT | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS |
                   CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID |
                   CLONE_DETACHED | CLONE_UNTRACED | CLONE_NEW_ANY)) != 0 ||
        (!(flags & CLONE_THREAD) && (flags & CSIGNAL) != 0 && (flags & CSIGNAL) != SIGCHLD) ||
        ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) ||
        ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) ||
        ((flags & CLONE_SIGHAND) && !(flags & CLONE_THREAD)) ||
        ((flags & CLONE_PIDFD) && (flags & CLONE_DETACHED)) ||
        ((flags & CLONE_PIDFD) && (flags & CLONE_PARENT_SETTID) && pidfd == ptid) ||
        (options && options->clear_sighand && (flags & CLONE_SIGHAND))) {
        return -EINVAL;
    }
    err = clone_tls(flags, tls, &req);
    if (err != 0) {
        return (int32_t)err;
    }
    req.flags = flags;
    req.newsp = newsp;
    req.ptid = (flags & CLONE_PARENT_SETTID) ? ptid : 0;
    req.settid = (flags & CLONE_CHILD_SETTID) ? ctid : 0;
    req.cleartid = (flags & CLONE_CHILD_CLEARTID) ? ctid : 0;
    req.pidfd = pidfd;
    req.clear_sighand = options && options->clear_sighand;
    req.cgroup_fd = options ? options->cgroup_fd : -1;
    return do_fork(params, &req);
}

/**
 * clone, in the forms glibc's and musl's fork, posix_spawn and
 * pthread_create use: a new process with its own copy of the address space,
 * files and signal handlers, as fork makes one; with the caller's address
 * space itself under CLONE_VM, and with the caller waiting as vfork waits
 * under CLONE_VFORK; or a new thread of the caller's process under
 * CLONE_THREAD, which needs CLONE_SIGHAND, which in turn needs CLONE_VM.
 * CLONE_FILES shares the caller's descriptor table in place of a copy, and
 * CLONE_FS its working directory, root directory and umask.
 *
 * The arguments are the flags, the new stack or 0 and the parent tid
 * address, then the TLS argument and the child tid address in the order of
 * the architecture (SC_CLONE_TLS and SC_CLONE_CTID): i386 has the TLS
 * argument first, x86-64 the child tid. The exit signal must be SIGCHLD for
 * a process; a thread sends none, whatever the low byte says. CLONE_SETTLS
 * gives the child the thread pointer its TLS argument gives
 * (`arch_clone_tls`). CLONE_PARENT makes the child a child of the
 * caller's parent. CLONE_PARENT_SETTID stores the child's id in the
 * parent's memory before the child runs, and a failed store is ignored, as
 * Linux ignores it. CLONE_SYSVSEM and CLONE_DETACHED are ignored: a
 * process's semaphore adjustments are its own, which threads share, and
 * Linux ignores the second. CLONE_PIDFD stores a pidfd of the child, as
 * an int, at the parent tid address, so it takes neither CLONE_PARENT_SETTID
 * nor CLONE_DETACHED; with CLONE_THREAD the pidfd is one of the new thread
 * (PIDFD_THREAD), as on Linux 6.9 and later. The CLONE_NEW flags give the child
 * new namespaces (`ns_fork`); a cgroup namespace and any other flag are
 * EINVAL.
 */
long sys_clone(isr_params_t *params)
{
    return clone_with(params, (uint32_t)SC_ARG(params, 0), SC_ARG(params, 1), SC_ARG(params, 2),
                      SC_ARG(params, SC_CLONE_TLS), SC_ARG(params, SC_CLONE_CTID),
                      SC_ARG(params, 2), NULL);
}

/** clone(2) from arguments its caller has read in its own order, the i386
 * call's (`compat_sys_ia32_clone`): the flags, the new stack, the parent
 * tid address, the TLS argument and the child tid address. */
long ksys_clone(isr_params_t *params, uint32_t flags, uintptr_t newsp, uintptr_t ptid,
                unsigned long tls, uintptr_t ctid)
{
    return clone_with(params, flags, newsp, ptid, tls, ctid, ptid, NULL);
}

/* clone3's structure, Linux's struct clone_args as the eight 64-bit fields
 * of its first version, on every architecture. */
#define CA_FLAGS          0
#define CA_PIDFD          1
#define CA_CHILD_TID      2
#define CA_PARENT_TID     3
#define CA_EXIT_SIGNAL    4
#define CA_STACK          5
#define CA_STACK_SIZE     6
#define CA_TLS            7
#define CLONE_ARGS_FIELDS 8

/* How much of a larger structure Linux defines, through set_tid, set_tid_size
 * and cgroup; past it the bytes must be zero, and at most a page is read. */
#define CLONE_ARGS_KNOWN 88

/**
 * clone3: clone with its arguments in a structure, which glibc tries
 * before clone for pthread_create, fork and posix_spawn. The flags are
 * clone's, with the exit signal in a field of its own, and the stack is the
 * lowest address of the region with its size, so the child starts at their
 * sum. A structure shorter than the 64 bytes of Linux's first version is
 * EINVAL; a longer one is read when the fields this kernel does not take,
 * set_tid and set_tid_size, are zero, and its bytes past the known fields
 * are zero, else E2BIG, as Linux reads it. CLONE_PIDFD stores the
 * child's pidfd at the address of its own field, and CLONE_CLEAR_SIGHAND,
 * which glibc's posix_spawn passes with CLONE_VM and CLONE_VFORK, gives the
 * child's process the default handlers in place of the caller's
 * (`fork_clear_handlers`); with CLONE_SIGHAND it is EINVAL. Any other flag
 * past bit 31 except CLONE_INTO_CGROUP, a signal in the flags, which has a
 * field of its own, CLONE_DETACHED and a field other than the flags
 * wider than an address are EINVAL. CLONE_INTO_CGROUP requires all 88
 * bytes and a cgroup2 directory descriptor. The caller's registers are
 * left as they were, since a caller may keep the address in one across the
 * call.
 */
long sys_clone3(isr_params_t *params)
{
    uint64_t a[CLONE_ARGS_FIELDS];
    uint32_t extra[(CLONE_ARGS_KNOWN - 64) / 4] = {0};
    struct clone_options options;
    uintptr_t uargs = SC_ARG(params, 0);
    uint32_t size = USER_LEN32(SC_ARG(params, 1)), at, byte, i;

    if (size < 64u) {
        return -EINVAL;
    }
    if (size > 4096u) {
        return -E2BIG;
    }
    if (copy_from_user(a, (const void __user *)uargs, sizeof(a)) != 0) {
        return -EFAULT;
    }
    for (at = 64u; at < size; at += 4u) {
        uint32_t n = size - at < 4u ? size - at : 4u;

        byte = 0;
        if (copy_from_user(&byte, (const void __user *)(uargs + at), n) != 0) {
            return -EFAULT;
        }
        if (at < CLONE_ARGS_KNOWN) {
            extra[(at - 64u) / 4u] = byte;
        } else if (byte != 0) {
            return -E2BIG;
        }
    }
    for (i = 0; i < 4; i++) {
        if (extra[i] != 0) {
            return -EINVAL;
        }
    }
    for (i = CA_FLAGS + 1; i < CLONE_ARGS_FIELDS; i++) {
        if (a[i] != (uintptr_t)a[i]) {
            return -EINVAL;
        }
    }
    if ((a[CA_FLAGS] & ~(0xFFFFFFFFull | CLONE_CLEAR_SIGHAND | CLONE_INTO_CGROUP)) != 0 ||
        (a[CA_FLAGS] & (CSIGNAL | CLONE_DETACHED)) != 0 || a[CA_EXIT_SIGNAL] > 64u ||
        (a[CA_STACK] == 0) != (a[CA_STACK_SIZE] == 0)) {
        return -EINVAL;
    }
    options.clear_sighand = (a[CA_FLAGS] & CLONE_CLEAR_SIGHAND) != 0;
    options.cgroup_fd = -1;
    if (a[CA_FLAGS] & CLONE_INTO_CGROUP) {
        if (size < CLONE_ARGS_KNOWN || (a[CA_FLAGS] & CLONE_THREAD)) {
            return -EINVAL;
        }
        if (extra[5] || extra[4] > 0x7fffffffu) {
            return -EBADF;
        }
        options.cgroup_fd = (int)extra[4];
    } else if (extra[4] || extra[5]) {
        return -EINVAL;
    }
    return clone_with(params, (uint32_t)(a[CA_FLAGS] | a[CA_EXIT_SIGNAL]),
                      a[CA_STACK] ? (uintptr_t)(a[CA_STACK] + a[CA_STACK_SIZE]) : 0,
                      (uintptr_t)a[CA_PARENT_TID], (unsigned long)a[CA_TLS],
                      (uintptr_t)a[CA_CHILD_TID], (uintptr_t)a[CA_PIDFD], &options);
}

/* The options of waitpid, wait4 and waitid. */
#define WNOHANG 1

#define WUNTRACED 2 /* also report a child that has stopped; waitid's WSTOPPED */

#define WEXITED 4 /* report a child that has exited, which wait4 always does */

#define WCONTINUED 8 /* also report a child that has continued */

#define WNOWAIT 0x01000000 /* waitid: report the event and leave it */

#define W_NOTHREAD 0x20000000 /* Linux's __WNOTHREAD */

#define W_ALL 0x40000000 /* Linux's __WALL */

#define W_CLONE 0x80000000u /* Linux's __WCLONE */

/* The children a wait selects, as waitid's idtype names them: every child,
 * the child with an id, the children in a process group, or the child a
 * pidfd names. */
#define P_ALL 0

#define P_PID 1

#define P_PGID 2

#define P_PIDFD 3

/* The si_code of the SIGCHLD siginfo waitid fills. */
#define CLD_EXITED 1

#define CLD_KILLED 2

#define CLD_DUMPED 3

#define CLD_STOPPED 5

#define CLD_CONTINUED 6

/* Linux's struct rusage, eighteen longs: the user and system CPU time as
 * two timevals of seconds and microseconds, maxrss in kilobytes, ixrss,
 * idrss and isrss, the minor and major page faults, and then nswap through
 * nivcsw. The fields this kernel does not count are zero. 72 bytes on
 * i686. */
struct kernel_rusage {
    long utime_sec;
    long utime_usec;
    long stime_sec;
    long stime_usec;
    long maxrss;
    long sizes[3];
    long minflt;
    long majflt;
    long uncounted[6];
    long nvcsw;
    long nivcsw;
};

/** The bytes of the caller's struct rusage: 72, eighteen 32-bit longs, for
 * an i386 caller on x86-64, as Linux's compat_rusage, else the native
 * structure's. */
static uint32_t rusage_bytes(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (in_compat_syscall()) {
        return 18u * 4u;
    }
#endif
    return (uint32_t)sizeof(struct kernel_rusage);
}

/** Copy `ru` to the caller's struct rusage at `u`, each long truncated to
 * 32 bits for an i386 caller on x86-64, as Linux's put_compat_rusage does;
 * 0, or -EFAULT. */
static int rusage_put(uintptr_t u, const struct kernel_rusage *ru)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (in_compat_syscall()) {
        const long *w = (const long *)ru;
        int32_t ru32[18];
        unsigned i;

        for (i = 0; i < 18u; i++) {
            ru32[i] = (int32_t)w[i];
        }
        return copy_to_user((void __user *)u, ru32, sizeof(ru32));
    }
#endif
    return copy_to_user((void __user *)u, ru, sizeof(*ru));
}

/** Fill `ru` with `user` and `sys` ticks of CPU time and zero the rest. */
static void rusage_from_ticks(struct kernel_rusage *ru, uint64_t user, uint64_t sys)
{
    uint32_t rest;

    k_memset(ru, 0, sizeof(*ru));
    ru->utime_sec = (long)tick_div(user, TICK_HZ, &rest);
    ru->utime_usec = (long)(rest * TICK_US);
    ru->stime_sec = (long)tick_div(sys, TICK_HZ, &rest);
    ru->stime_usec = (long)(rest * TICK_US);
}

/**
 * What a wait reports of a child's usage and a reap adds to its parent's
 * totals, into `u`, as Linux's `RUSAGE_BOTH` has it: the CPU time, page faults,
 * switches and most memory of the process `p` is a thread of: every thread's,
 * with those of its reaped children, which its thread group keeps. A traced
 * thread that is not the leader reports its whole process's.
 */
static void usage_of_child(struct child_usage *u, const process_t *p)
{
    uint64_t user;
    uint64_t sys;
    unsigned long minor;
    unsigned long major;
    unsigned long voluntary;
    unsigned long involuntary;

    proc_children_usage(p->tg, u);
    proc_cpu_time(p, &user, &sys);
    u->utime += user;
    u->stime += sys;
    proc_faults(p, &minor, &major);
    u->min_flt += minor;
    u->maj_flt += major;
    proc_switches(p, &voluntary, &involuntary);
    u->nvcsw += voluntary;
    u->nivcsw += involuntary;
    if (p->tg->maxrss_kb > u->maxrss_kb) {
        u->maxrss_kb = p->tg->maxrss_kb;
    }
}

/** Fill `ru` with what `u` counts, the ticks as timevals, and zero the
 * rest. */
static void rusage_from_usage(struct kernel_rusage *ru, const struct child_usage *u)
{
    rusage_from_ticks(ru, u->utime, u->stime);
    ru->maxrss = (long)u->maxrss_kb;
    ru->minflt = (long)u->min_flt;
    ru->majflt = (long)u->maj_flt;
    ru->nvcsw = (long)u->nvcsw;
    ru->nivcsw = (long)u->nivcsw;
}

/* What a wait found: the child, its real uid, the wait status wait4 stores,
 * the si_code and si_status waitid stores, and the child's usage, which is
 * filled only when the caller sets `want_ru`, since it gives no buffer for
 * it otherwise; and the event the wait holds for the caller while the caller
 * copies these out, the record and what taking it does (`wait_hold`), NULL
 * and WAIT_KEEP for none. */
struct wait_report {
    uint32_t pid;
    uint32_t uid;
    int32_t status;
    int32_t code;
    int32_t info_status;
    int want_ru;
    struct kernel_rusage ru;
    process_t *p;
    int take;
};

/* What taking a held event does (`wait_done`): nothing, since none is held;
 * reap the zombie process; free the traced thread that ended; take the end
 * of the process a tracer traces; take the stop or continue report; take the
 * ptrace stop report. */
#define WAIT_KEEP 0

#define WAIT_REAP 1

#define WAIT_FREE 2

#define WAIT_SEEN 3

#define WAIT_JOB 4

#define WAIT_TRAP 5

/* The sleep of a wait that a signal ends, defined with the signal code. */
static void sig_sleep(void);

/**
 * Whether `p` is a child of the caller's process that `idtype` and `id`
 * select: the leader of a process whose parent is any thread of the
 * caller's, since the children of a process are all its threads'. A record
 * another reaper has taken, or that fork is still building, is no child
 * (`PROC_UNUSED`).
 *
 * Linux's __WCLONE selects the children that report their end with a signal
 * other than SIGCHLD, including zero, unless __WALL is beside it.
 */
static int wait_selects(int idtype, uint32_t id, int options, const process_t *p)
{
    if (p->state == PROC_UNUSED || p->parent_pid != current_proc->tgid || p->pid != p->tgid) {
        return 0;
    }
    if (!(options & W_ALL) && p->tg->no_child_signal != (((uint32_t)options & W_CLONE) != 0)) {
        return 0;
    }
    switch (idtype) {
    case P_PID:
        return p->pid == id;
    case P_PGID:
        return p->pgid == id;
    default:
        return 1;
    }
}

/** Fill `r` with the report of child `p` and the `code` and `info_status`
 * a waitid gives it; the usage is filled after the look (`wait_scan`). */
static void wait_fill(struct wait_report *r, const process_t *p, int32_t status, int32_t code,
                      int32_t info_status)
{
    r->pid = p->pid;
    r->uid = proc_ruid(p);
    r->status = status;
    r->code = code;
    r->info_status = info_status;
}

/**
 * Reap zombie `p`, the leader of a process whose threads have all ended,
 * which the wait has taken off the zombies (`wait_hold`), so that no other
 * thread's wait reaps it: add what the process used, with its reaped
 * children's, to the caller's children's totals, which its thread group
 * keeps, and give back its record (`proc_release`), with which its kernel
 * stack goes.
 */
static void wait_reap(process_t *p)
{
    struct child_usage u;

    usage_of_child(&u, p);
    proc_children_add(current_proc->tg, &u);
    proc_release(p);
}

/**
 * Whether `p` is a thread the caller's process traces that `idtype` and `id`
 * select. A record another reaper has taken is none (`PROC_UNUSED`), and
 * neither is a process whose end another thread's wait reports now
 * (`ptrace_exit_seen`), as Linux's wait_consider_task passes an EXIT_TRACE over
 * for its tracer: that wait lets the process go and wakes nobody here, so a
 * wait that counted it would sleep on with no child left. A tracer's wait
 * includes every tracee as if __WALL were set, independently of its exit
 * notification signal and whether it is a group leader.
 */
static int wait_selects_tracee(int idtype, uint32_t id, int options, const process_t *p)
{
    (void)options;

    if (p->state == PROC_UNUSED || !(p->ptrace & PT_TRACED) || p->tracer != current_proc->tgid ||
        p->ptrace_exit_seen) {
        return 0;
    }
    switch (idtype) {
    case P_PID:
        return p->pid == id;
    case P_PGID:
        return p->pgid == id;
    default:
        return 1;
    }
}

/** Fill `r` with the end of `p`, from the encoded status `status`. */
static void wait_fill_exit(struct wait_report *r, const process_t *p, int32_t status)
{
    if ((status & 0x7f) == 0) {
        wait_fill(r, p, status, CLD_EXITED, (status >> 8) & 0xff);
    } else {
        wait_fill(r, p, status, (status & 0x80) ? CLD_DUMPED : CLD_KILLED, status & 0x7f);
    }
}

/**
 * Hold the event of `p` that `r` reports for the caller while it copies the
 * report out, so that no other thread's wait takes the event meanwhile: take
 * the record off the zombies for a reap or a free, or mark the tracer's view
 * of the process's end, the stop or continue report, or the ptrace stop
 * report taken, as `take` says. `wait_done` then finishes the event or gives
 * it back. WNOWAIT holds nothing, since it leaves every event where it is.
 *
 * The caller holds the list and signal locks, under which every wait looks, so
 * no other wait takes the event meanwhile. A stop or a continue is taken by an
 * exchange that finds the report the look read, since a process's end clears
 * `jc_status` (`sig_group_end`), and a report given back restores it
 * (`wait_done`): a report that changed meanwhile is left, and its writer wakes
 * the wait to look again. A held stop, continue or end seen keeps a reference
 * to `p` (`proc_ref_get`), which `wait_done` drops, so that a give-back finds
 * the record it held. Returns 1 when the event is the caller's, 0 when it
 * changed.
 */
static int wait_hold(struct wait_report *r, process_t *p, int take, int options)
{
    r->p = NULL;
    r->take = WAIT_KEEP;
    if (options & WNOWAIT) {
        return 1;
    }
    switch (take) {
    case WAIT_REAP:
    case WAIT_FREE:
        p->state = PROC_UNUSED;
        break;
    case WAIT_SEEN:
        p->ptrace_exit_seen = 1;
        break;
    case WAIT_JOB:
        if (arch_atomic_cmpxchg(&p->jc_status, (unsigned int)r->status, 0u) !=
            (unsigned int)r->status) {
            return 0;
        }
        break;
    default:
        p->ptrace_reported = 1;
        break;
    }
    if (take != WAIT_REAP && take != WAIT_FREE) {
        proc_ref_get(p);
    }
    r->p = p;
    r->take = take;
    return 1;
}

/**
 * Take the event the wait holds in `r`, whose report the caller has copied
 * out: reap the zombie process or free the traced thread that ended, which
 * no other wait could take meanwhile, or let go the process whose end its
 * tracer has now seen, which its parent may then reap
 * (`ptrace_exit_release`), unless the tracer let it go meanwhile. The other
 * events were taken when they were held.
 */
static void wait_take(const struct wait_report *r)
{
    process_t *p = r->p;

    if (r->take == WAIT_REAP) {
        wait_reap(p);
    } else if (r->take == WAIT_FREE) {
        proc_release(p);
    } else if (r->take == WAIT_SEEN) {
        ptrace_exit_release(p);
    }
}

/**
 * Finish the event the wait holds in `r` (`wait_hold`): take it when the
 * caller copied the report out, `ok` (`wait_take`), and otherwise give it
 * back; then drop the reference the hold took.
 *
 * A copy fails when another thread unmapped or protected the caller's buffer
 * while the wait slept. The event is then given back as if it had not been
 * reported, under the locks a look holds, and the caller's other waiting
 * threads, which passed it over, are woken. A report of a record that may
 * have ended meanwhile, a stop, a continue, a ptrace stop or the end a
 * tracer sees, is given back only when the record is still there and has
 * no newer report; the reference keeps the record from being given to
 * another thread meanwhile, so that the test of its id is sound.
 */
static void wait_done(struct wait_report *r, int ok)
{
    process_t *p = r->p;
    uint32_t list, flags;
    int there;

    if (p != NULL && ok) {
        wait_take(r);
    } else if (p != NULL) {
        list = tasklist_read_lock();
        flags = signal_state_lock();
        there = get_process(r->pid) == p;
        if (r->take == WAIT_REAP || r->take == WAIT_FREE) {
            p->state = PROC_ZOMBIE;
        } else if (r->take == WAIT_SEEN && there) {
            p->ptrace_exit_seen = 0;
        } else if (r->take == WAIT_JOB && there) {
            (void)arch_atomic_cmpxchg(&p->jc_status, 0u, (unsigned int)r->status);
        } else if (r->take == WAIT_TRAP && there && p->ptrace_status == (uint32_t)r->status) {
            p->ptrace_reported = 0;
        }
        signal_state_unlock(flags);
        tasklist_read_unlock(list);
        wq_wake_all(&current_proc->tg->chld);
    }
    if (p != NULL && r->take != WAIT_REAP && r->take != WAIT_FREE) {
        proc_ref_put(p);
    }
}

/**
 * What a tracer's wait finds of its tracee `p`: a ptrace stop the wait has
 * not reported, reported once; a thread that ended while traced, which the
 * report frees, as no other wait reports it; or the end of a process whose
 * parent the tracer is not, which the parent's wait passes over until this
 * report lets the process go to the parent (`wait_take`). A stop's si_status
 * is its wait status shifted right by 8 bits, the signal with the event
 * above it, as Linux's `wait_task_stopped` gives it, so waitid tells an
 * event stop from a plain SIGTRAP.
 *
 * The caller holds the list and signal locks. Publishing, taking and
 * clearing a stop all use the signal lock. Returns 1 with `out` filled and
 * the event held (`wait_hold`), or 0 for no event.
 */
static int wait_tracee(process_t *p, int options, struct wait_report *out)
{
    uint32_t stop = p->ptrace_status;

    if (stop != 0 && !p->ptrace_reported && p->state != PROC_ZOMBIE) {
        wait_fill(out, p, (int32_t)stop, CLD_TRAPPED, (int32_t)(stop >> 8));
        return wait_hold(out, p, WAIT_TRAP, options);
    }
    if (p->state != PROC_ZOMBIE || !(options & WEXITED)) {
        return 0;
    }
    if (p->pid != p->tgid) {
        wait_fill_exit(out, p, p->tg->exiting ? p->tg->exit_code : p->exit_code);
        return wait_hold(out, p, WAIT_FREE, options);
    }
    if (proc_ended(p) && p->parent_pid != current_proc->tgid && !p->ptrace_exit_seen) {
        wait_fill_exit(out, p, p->exit_code);
        return wait_hold(out, p, WAIT_SEEN, options);
    }
    return 0;
}

/**
 * What a wait finds of its child `p`: its end (WEXITED), once every thread
 * has ended, which the report reaps; a stop (WUNTRACED), reported once while
 * the child is stopped and has not ended or begun to end, since the stop a
 * SIGKILL ended stays recorded; or a continue (WCONTINUED), reported once.
 * A process another process traces is reaped only after its tracer's wait
 * has reported its end and let it go (`wait_tracee`), as Linux has it, so
 * that the tracer learns of the end first.
 *
 * The caller holds the list lock and `signal_state_lock`; the stop or continue
 * report is read once, and taken by an exchange (`wait_hold`).
 * Returns 1 with `out` filled and the event held (`wait_hold`), or 0 for no
 * event.
 */
static int wait_child(process_t *p, int options, struct wait_report *out)
{
    int traced = (p->ptrace & PT_TRACED) && p->tracer != current_proc->tgid;
    int stopped = p->tg->stop != 0 && p->tg->live != 0 && !p->tg->exiting;
    uint32_t job = *(volatile uint32_t *)&p->jc_status;

    if (proc_ended(p) && (options & WEXITED) && !traced) {
        wait_fill_exit(out, p, p->exit_code);
        return wait_hold(out, p, WAIT_REAP, options);
    }
    if ((options & WUNTRACED) && stopped && (job & 0xff) == 0x7f) {
        wait_fill(out, p, (int32_t)job, CLD_STOPPED, (int32_t)((job >> 8) & 0xff));
    } else if ((options & WCONTINUED) && job == 0xffff) {
        wait_fill(out, p, 0xffff, CLD_CONTINUED, SIGCONT);
    } else {
        return 0;
    }
    return wait_hold(out, p, WAIT_JOB, options);
}

/**
 * Look once at every child `idtype` and `id` select until one has an event
 * `options` asks for: the leaders whose parent is the caller's process, in
 * the order they took it, and then the other threads it traces, in the
 * order it took them, as Linux's do_wait looks at `children` and then at
 * `ptraced` (kernel/exit.c:1488-1530). The indexes by parent and by tracer
 * (`proc_children`, `proc_tracees`) give them, so the look costs what the
 * caller has and not what the system has.
 *
 * The walk is under the list lock as a reader, as Linux's do_wait holds
 * `tasklist_lock`, and each child's events are read and held under
 * `signal_state_lock` too, as Linux's wait_task_stopped takes the child's
 * `siglock`; the list lock is one spinlock, so the looks of two waits do
 * not overlap. The usage of the child whose event is held is summed after
 * dropping the signal lock, since the sum takes `timer_lock`. Sets `*have`
 * when a child is selected, and returns 1 once it holds an event, or 0.
 */
static int wait_scan(int idtype, uint32_t id, int options, struct wait_report *out, int *have)
{
    uint32_t tgid = current_proc->tgid, list = tasklist_read_lock(), flags;
    struct child_usage u;
    int look = 0;
    process_t *p;

    for (p = proc_children(tgid); p; p = p->ppid_link.next) {
        if (p->parent_pid != tgid) {
            continue;
        }
        if (wait_selects_tracee(idtype, id, options, p)) {
            *have = 1;
            flags = signal_state_lock();
            look = wait_tracee(p, options, out);
            signal_state_unlock(flags);
            if (look) {
                break;
            }
        }
        if (wait_selects(idtype, id, options, p)) {
            *have = 1;
            flags = signal_state_lock();
            look = wait_child(p, options, out);
            signal_state_unlock(flags);
            if (look) {
                break;
            }
        }
    }
    for (p = look ? p : proc_tracees(tgid); !look && p; p = p->tracer_link.next) {
        if ((p->pid != p->tgid || p->parent_pid != tgid) &&
            wait_selects_tracee(idtype, id, options, p)) {
            *have = 1;
            flags = signal_state_lock();
            look = wait_tracee(p, options, out);
            signal_state_unlock(flags);
            if (look) {
                break;
            }
        }
    }
    if (look && out->want_ru) {
        usage_of_child(&u, p);
        rusage_from_usage(&out->ru, &u);
    }
    tasklist_read_unlock(list);
    return look;
}

/**
 * The shared core of waitpid, wait4 and waitid: find a child `idtype` and
 * `id` select that has one of the events `options` lists, fill `out` with it
 * and return its pid, holding the event for the caller until it has copied
 * the report out and calls `wait_done`. The threads the caller's process
 * traces are waited for too, as `wait_tracee` reports them.
 *
 * The events are an exit (WEXITED), which reaps the zombie; a stop
 * (WUNTRACED), reported once, while the child is stopped; and a continue
 * (WCONTINUED), reported once. With WNOWAIT a zombie is left to be reaped and
 * a stop or a continue to be reported again. A zombie that is not waited for
 * as one may still report a continue it has not reported, as Linux lets it.
 * The exit's si_code is CLD_EXITED with the exit status, or CLD_KILLED or
 * CLD_DUMPED with the signal; a stop's is CLD_STOPPED with the stop signal,
 * and a continue's CLD_CONTINUED with SIGCONT.
 *
 * The wait looks under the list lock and the signal state's (`wait_scan`), as
 * Linux's do_wait runs under `tasklist_lock` and the child's `siglock`, and so
 * does the reap that ends it (`wait_done`), as Linux's release_task.
 *
 * Without WNOHANG the caller then sleeps on its process's child queue, which
 * an exit, a stop or a continue wakes, until a child has an event or a
 * signal interrupts, as Linux's do_wait sleeps on `wait_chldexit`. The
 * caller is marked PROC_BLOCKED and then joins the queue, with a record on its
 * stack, before it looks at the children and tests `signal_pending`, so a wake
 * or a signal posted after the look finds it blocked and makes it ready. The
 * mark comes first, since a wake takes the record off the queue: one for the
 * child of another thread that waits, between the join and the mark, would
 * leave this thread blocked on no queue.
 *
 * Returns the pid; 0 with WNOHANG when a selected child has nothing to
 * report; -ECHILD when no child is selected; or -EINTR when a signal the
 * caller acts on arrives while it waits.
 */
static int32_t wait_find(int idtype, uint32_t id, int options, struct wait_report *out)
{
    wait_queue_t *chld = &current_proc->tg->chld;
    struct wq_waiter self;
    int waits = !(options & WNOHANG), have_child;
    uint32_t flags;
    int32_t rc;

    self.proc = current_proc;
    self.next = NULL;
    self.func = NULL;
    self.wq = NULL;
    self.flags = 0;
    out->p = NULL;
    out->take = WAIT_KEEP;
    for (;;) {
        if (waits) {
            flags = kirq_save();
            current_proc->wchan = "do_wait";
            sched_set_current_state(PROC_BLOCKED);
            wq_poll_add(chld, &self); /* once more after a wake, which took it off */
            kirq_restore(flags);
        }
        have_child = 0;
        rc = wait_scan(idtype, id, options, out, &have_child) ? (int32_t)out->pid : 0;
        if (rc == 0 && !have_child) {
            rc = -ECHILD;
        } else if (rc == 0 && waits && signal_pending()) {
            rc = -EINTR;
        }
        if (rc != 0 || !waits) {
            break;
        }
        sig_sleep();
    }
    if (waits) {
        current_proc->state = PROC_RUNNING;
        flags = kirq_save();
        wq_poll_remove(chld, &self);
        kirq_restore(flags);
    }
    return rc;
}

/**
 * Shared core of waitpid and wait4.
 *
 * `pid` selects as Linux's does: a pid, -1 for every child, 0 for the
 * caller's process group, and less than -1 for the group -pid; the most
 * negative int names no group. The options are WNOHANG, WUNTRACED and
 * WCONTINUED, with Linux's three thread bits, and an exit is always waited
 * for; the other bits are ignored. `status` (may be NULL) receives the
 * Linux-encoded wait status that sys_exit/terminate already stored in
 * exit_code; `rusage_ptr` (0 for waitpid, may be 0 for wait4) receives the
 * child's CPU time with its reaped children's, for a stop or a continue as
 * for an exit. Both are faulted in for writing before the wait, so a bad
 * address answers -EFAULT at once. A copy that fails after the wait, since
 * another thread unmapped or protected a buffer while the wait slept,
 * answers -EFAULT too, and leaves the child's event for a later wait
 * (`wait_done`): no zombie is lost. The pid returned is the child's in the
 * caller's PID namespace, found before `wait_done` frees a reaped child.
 */
static int32_t do_wait(int pid, int __user *status, int options, uintptr_t rusage_ptr)
{
    struct wait_report r;
    int idtype = P_PGID;
    uint32_t id, seen;
    int32_t rc;
    int ok;

    if (!current_proc) {
        return -ESRCH;
    }
    if (status && !user_buffer_ok((__force uintptr_t)status, sizeof(int), 1)) {
        return -EFAULT;
    }
    if (rusage_ptr && !user_buffer_ok(rusage_ptr, rusage_bytes(), 1)) {
        return -EFAULT;
    }
    if (pid > 0) {
        idtype = P_PID;
        id = pid_named((uint32_t)pid);
    } else if (pid == -1) {
        idtype = P_ALL;
        id = 0;
    } else if (pid == 0) {
        id = current_proc->pgid;
    } else {
        id = pid_named(0u - (uint32_t)pid);
    }
    options &= (int)(WNOHANG | WUNTRACED | WCONTINUED | W_NOTHREAD | W_ALL | W_CLONE);
    r.want_ru = rusage_ptr != 0;
    rc = wait_find(idtype, id, options | WEXITED, &r);
    if (rc <= 0) {
        return rc;
    }
    seen = pid_seen((uint32_t)rc);
    ok = (!status || copy_to_user((void __user *)status, &r.status, sizeof(r.status)) == 0) &&
         (!rusage_ptr || rusage_put(rusage_ptr, &r.ru) == 0);
    wait_done(&r, ok);
    return ok ? (int32_t)seen : -EFAULT;
}

/**
 * waitpid: wait for a child to change state (`do_wait`). Its arguments are
 * pid (-1 for any child), the status pointer and the options. Returns the
 * PID of the child reaped, or reported stopped or continued, 0 under WNOHANG
 * when none is ready, or -errno.
 */
long sys_waitpid(isr_params_t *params)
{
    return do_wait((int)SC_ARG(params, 0), (int __user *)SC_ARG(params, 1), (int)SC_ARG(params, 2),
                   0);
}

/**
 * wait4: waitpid with an optional rusage pointer, which receives the
 * child's CPU time. Its arguments are pid, status, options and rusage.
 * musl's wait and waitpid make this call.
 */
long sys_wait4(isr_params_t *params)
{
    return do_wait((int)SC_ARG(params, 0), (int __user *)SC_ARG(params, 1), (int)SC_ARG(params, 2),
                   SC_ARG(params, 3));
}

/** The bytes of a siginfo_t through si_status, which waitid writes: 24 for
 * an i386 caller on x86-64, as Linux's compat waitid writes, and
 * SIGINFO_CHLD_BYTES for a native one. */
static uint32_t siginfo_chld_bytes(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (in_compat_syscall()) {
        return SIGINFO32_CHLD_BYTES;
    }
#endif
    return SIGINFO_CHLD_BYTES;
}

/** The thread id `*id` of the process the pidfd `fd` names, for waitid's
 * P_PIDFD, and in `*nonblock` whether the pidfd is non-blocking; 0, -EINVAL for
 * a negative `fd`, -EBADF for a descriptor that is no pidfd, or -ECHILD for a
 * process already reaped. */
static int32_t waitid_pidfd(int32_t fd, uint32_t *id, int *nonblock)
{
    process_t *named = NULL;
    int32_t rc;

    if (fd < 0) {
        return -EINVAL;
    }
    rc = pidfd_lookup((int)fd, &named, nonblock);
    *id = rc == 0 && named ? named->pid : 0;
    if (rc == 0) {
        proc_ref_put(named);
    }
    if (rc == 0 && *id == 0) {
        rc = -ECHILD;
    }
    return rc;
}

/**
 * Wait for a child to change state (waitid).
 *
 * Its arguments are idtype, id, siginfo_t *, options and struct rusage *,
 * Linux's fifth argument. P_ALL selects every child, P_PID the child with a
 * positive id, P_PGID the group with a nonnegative id, 0 being the caller's,
 * and P_PIDFD the child the pidfd `id` names, which a non-blocking pidfd waits
 * for as WNOHANG does, with -EAGAIN for no event, as on Linux. At least one of
 * WEXITED, WSTOPPED and WCONTINUED must be given, beside which WNOHANG, WNOWAIT
 * and Linux's three thread bits are accepted; `wait_find` has what each means.
 *
 * Returns 0 when a child was reported, with the siginfo's si_signo SIGCHLD,
 * si_code, si_pid, si_uid (the child's real uid) and si_status filled and
 * the child's usage in the rusage; and 0 with WNOHANG when no selected child
 * has an event, with those siginfo fields zero and the rusage untouched.
 * Only the bytes through those fields are written, as the caller's
 * siginfo_t lays them out (`siginfo_to_caller`). -EINVAL for an unknown
 * option or idtype, no event asked for, or an id that does not suit its
 * idtype; -EBADF for a
 * descriptor that is not a pidfd; -ECHILD, which a pidfd of a process
 * already reaped gives, -EINTR, -EAGAIN; -EFAULT, found before
 * the wait or after it with the child's event left in place, as `do_wait`
 * finds it.
 */
long sys_waitid(isr_params_t *params)
{
    int idtype = (int)SC_ARG(params, 0);
    int32_t upid = (int32_t)SC_ARG(params, 1);
    uintptr_t uinfo = SC_ARG(params, 2);
    int options = (int)SC_ARG(params, 3);
    uintptr_t rusage_ptr = SC_ARG(params, 4);
    uint8_t info[SIGINFO_SIZE];
    struct k_siginfo ki;
    struct wait_report r;
    uint32_t id = 0;
    int nonblock = 0;
    int32_t rc;
    int ok;

    if ((uint32_t)options &
        ~(WNOHANG | WNOWAIT | WEXITED | WUNTRACED | WCONTINUED | W_NOTHREAD | W_ALL | W_CLONE)) {
        return -EINVAL;
    }
    if (!(options & (WEXITED | WUNTRACED | WCONTINUED))) {
        return -EINVAL;
    }
    switch (idtype) {
    case P_ALL:
        break;
    case P_PID:
        if (upid <= 0) {
            return -EINVAL;
        }
        id = pid_named((uint32_t)upid);
        break;
    case P_PGID:
        if (upid < 0) {
            return -EINVAL;
        }
        id = upid != 0 ? pid_named((uint32_t)upid) : current_proc->pgid;
        break;
    case P_PIDFD:
        rc = waitid_pidfd(upid, &id, &nonblock);
        if (rc != 0) {
            return rc;
        }
        idtype = P_PID;
        if (nonblock) {
            options |= WNOHANG;
        }
        break;
    default:
        return -EINVAL;
    }
    if (uinfo && !user_buffer_ok(uinfo, siginfo_chld_bytes(), 1)) {
        return -EFAULT;
    }
    if (rusage_ptr && !user_buffer_ok(rusage_ptr, rusage_bytes(), 1)) {
        return -EFAULT;
    }
    r.want_ru = rusage_ptr != 0;
    rc = wait_find(idtype, id, options, &r);
    if (rc < 0) {
        return rc;
    }
    if (rc == 0 && nonblock) {
        return -EAGAIN;
    }
    k_memset(info, 0, sizeof(info));
    if (rc > 0) {
        k_memset(&ki, 0, sizeof(ki));
        ki.code = r.code;
        ki.pid = pid_seen(r.pid);
        ki.uid = uid_seen(r.uid);
        ki.status = r.info_status;
        siginfo_to_caller(info, SIGCHLD, &ki);
    }
    ok = (rc == 0 || !rusage_ptr || rusage_put(rusage_ptr, &r.ru) == 0) &&
         (!uinfo || copy_to_user((void __user *)uinfo, info, siginfo_chld_bytes()) == 0);
    if (rc > 0) {
        wait_done(&r, ok);
    }
    return ok ? 0 : -EFAULT;
}

/* The targets getrusage(2) takes: the caller's process, its reaped
 * children, and the calling thread. */
#define RUSAGE_SELF 0

#define RUSAGE_CHILDREN (-1)

#define RUSAGE_THREAD 1

/**
 * Resource usage (getrusage).
 *
 * The first argument is who, the second the struct rusage, of longs.
 * `ru_utime` and `ru_stime` are the user and system time of the caller's
 * process, every thread's, for RUSAGE_SELF, the calling thread's for
 * RUSAGE_THREAD, and the totals of the children the process has reaped,
 * each with the children those reaped, for RUSAGE_CHILDREN: the ticks
 * `times` reports, as timevals. `ru_maxrss` is the most the present
 * address space or any earlier one has had resident (`mm_resident_peak`),
 * in kilobytes, or for RUSAGE_CHILDREN the most a reaped child reported;
 * no call walks the page tables for it. `ru_minflt` and `ru_majflt` are
 * the page faults of the same threads or children (`proc_faults`).
 * `ru_nvcsw` and `ru_nivcsw` count voluntary and involuntary context
 * switches of the same threads or children. The other counters are zero.
 * -EINVAL for any other `who`, Linux's RUSAGE_BOTH among them, -EFAULT for
 * a structure that cannot be written.
 *
 * RUSAGE_THREAD reads only the calling
 * thread's own counters: its processor time under `timer_lock`, which every
 * writer of it holds, debugfs's cputime_test on another processor among
 * them, so that the i686 sees each 64-bit count whole (`thread_cpu_time`);
 * its faults and switches, which only it writes, and its space's peak, read
 * without a lock as `mm_resident_peak` says, as Linux 6.12.115's getrusage
 * reads them under no lock (kernel/sys.c:1825-1829). The other targets
 * read the thread group's threads and totals under `timer_lock` too, as
 * Linux reads them under `stats_lock` (`proc_children_usage`).
 */
long sys_getrusage(isr_params_t *params)
{
    int who = (int)SC_ARG(params, 0);
    struct kernel_rusage ru;
    struct child_usage u;

    if (who != RUSAGE_SELF && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) {
        return -EINVAL;
    }
    if (who == RUSAGE_CHILDREN) {
        proc_children_usage(current_proc->tg, &u);
    } else {
        unsigned long now =
            current_proc->mm ? mm_resident_peak(current_proc->mm) * (PAGE_SIZE / 1024u) : 0;

        if (who == RUSAGE_SELF) {
            proc_cpu_time(current_proc, &u.utime, &u.stime);
            proc_faults(current_proc, &u.min_flt, &u.maj_flt);
            proc_switches(current_proc, &u.nvcsw, &u.nivcsw);
        } else {
            thread_cpu_time(current_proc, &u.utime, &u.stime);
            u.min_flt = current_proc->min_flt;
            u.maj_flt = current_proc->maj_flt;
            u.nvcsw = current_proc->nvcsw;
            u.nivcsw = current_proc->nivcsw;
        }
        u.maxrss_kb = now > current_proc->tg->maxrss_kb ? now : current_proc->tg->maxrss_kb;
    }
    rusage_from_usage(&ru, &u);
    if (rusage_put(SC_ARG(params, 1), &ru) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** The PID of another process, or of a group or a session, in the word `kid`
 * of the caller's record as the caller's PID namespace sees it (`pid_seen`). A
 * parent that ends and is reaped between the read of the word and its
 * translation leaves a PID that no namespace maps, which would make getppid
 * give 0. Its end has moved the caller to another parent before that, so a word
 * that gives 0 and has changed is read again. */
static uint32_t pid_seen_now(const volatile uint32_t *kid)
{
    uint32_t id, pid;

    do {
        id = *kid;
        pid = pid_seen(id);
    } while (pid == 0 && *kid != id);
    return pid;
}

/**
 * getuid: the caller's real uid. The four id getters, on i386 the 32-bit
 * calls 199 to 202, read the ids of the caller's record as its user
 * namespace maps them (`uid_seen`, `gid_seen`), and return them unsigned, so
 * that an id past 2^31 is not an error on x86-64. They take no lock. The
 * setters and the group list are later in this file.
 */
long sys_getuid(isr_params_t *params)
{
    (void)params;
    return (long)uid_seen(current_proc->cred->ruid);
}

/** geteuid: the caller's effective uid, as `sys_getuid` gives an id. */
long sys_geteuid(isr_params_t *params)
{
    (void)params;
    return (long)uid_seen(current_proc->cred->euid);
}

/** getgid: the caller's real gid, as `sys_getuid` gives an id. */
long sys_getgid(isr_params_t *params)
{
    (void)params;
    return (long)gid_seen(current_proc->cred->rgid);
}

/** getegid: the caller's effective gid, as `sys_getuid` gives an id. */
long sys_getegid(isr_params_t *params)
{
    (void)params;
    return (long)gid_seen(current_proc->cred->egid);
}

/** The default action for a signal whose disposition is SIG_DFL. */
static enum ksig_default ksig_default_action(int signo)
{
    switch (signo) {
    case SIGCHLD:
    case SIGURG:
    case SIGWINCH:
    case SIGCONT:
        return KSIG_DEFAULT_IGNORE;
    case SIGSTOP:
    case SIGTSTP:
    case SIGTTIN:
    case SIGTTOU:
        return KSIG_DEFAULT_STOP;
    case SIGQUIT:
    case SIGILL:
    case SIGTRAP:
    case SIGABRT:
    case SIGBUS:
    case SIGFPE:
    case SIGSEGV:
    case SIGXCPU:
    case SIGXFSZ:
    case SIGSYS:
        return KSIG_DEFAULT_CORE;
    default:
        return KSIG_DEFAULT_TERM;
    }
}

/** Whether `handler` ignores `signo`, explicitly or by its default, as
 * Linux 6.12.115's sig_handler_ignored (kernel/signal.c:75-80). */
static int sig_handler_ignored(uintptr_t handler, int signo)
{
    return handler == KSIG_IGN ||
           (handler == KSIG_DFL && ksig_default_action(signo) == KSIG_DEFAULT_IGNORE);
}

/** The 64-bit sa_mask the user installed (two 32-bit words, signals 1..64). */
static uint64_t sigact_mask(const struct k_sigaction *sa)
{
    return (uint64_t)sa->mask[0] | ((uint64_t)sa->mask[1] << 32);
}

/* The lock of the signal state, as Linux 6.12.115's sighand->siglock
 * (kernel/signal.c), one for every process: the signal sets, the masks, the
 * signal-work flags and the dispositions of every thread, and each process's
 * stop and end. Every reader and writer of them takes it for each region of
 * `sig_irq_save`, once at the outermost of the regions it nests on its
 * processor. It comes after the list lock, under which
 * an end is told and a wait looks, and after timerfd's `timer_lock`, under
 * which a timer posts its signal and a region that takes or discards a
 * timer's signal begins (`sig_hold_take`); and before the wait queues', the
 * threads' own and the run queues' locks, which a post takes to wake. */
static struct spinlock sig_lock = SPINLOCK_INIT_NAMED("sig_lock");

/** Take `sig_lock` at this processor's outermost region (`sig_depth` in
 * percpu.h), with interrupts off. */
static void sig_lock_take(void)
{
    if (this_cpu()->sig_depth++ == 0) {
        spin_lock(&sig_lock);
    }
}

/** Let `sig_lock` go at the outermost region, with interrupts off. */
static void sig_lock_give(void)
{
    if (--this_cpu()->sig_depth == 0) {
        spin_unlock(&sig_lock);
    }
}

/** Turn interrupts off for a reading or a change of the signal state, and
 * take `sig_lock`. The signal masks are 64-bit, so a read-modify-write is two
 * stores on i386, and a post may come from an interrupt (Ctrl-C) as well as
 * from a call, so the region has interrupts off. Regions nest, as a post
 * sends a parent SIGCHLD from inside its own. Returns the prior IF so the
 * caller can restore it. */
static uint32_t sig_irq_save(void)
{
    uint32_t flags = kirq_save();

    sig_lock_take();
    return flags;
}

/** Put back the interrupt flag `sig_irq_save` returned, and let `sig_lock`
 * go at the outermost region. */
static void sig_irq_restore(uint32_t flags)
{
    sig_lock_give();
    kirq_restore(flags);
}

/* A region of `sig_lock` that may take or discard signals, from
 * `sig_hold_take` to `sig_hold_give`. */
struct sig_hold {
    uint32_t irq; /* the interrupt flag before it */
    int timers;   /* `timer_lock` was taken for it (`ptimer_hold`) */
};

/**
 * Begin a region of `sig_lock` in which signals of the process `tg` may be
 * taken (`sig_dequeue`) or discarded (`sig_discard`); `tg` is NULL when none
 * is. When the process has POSIX timers, `timer_lock` is taken first, since a
 * signal taken or discarded reaches them (`ptimer_rearm`, `ptimer_discard`)
 * and a timer posts its own with the two locks in that order. The process is
 * asked for timers once more under `sig_lock`, for one another thread made
 * and fired since the first look. The caller has no region open, but for a
 * timer's post, which holds `timer_lock` over it.
 */
static void sig_hold_take(struct sig_hold *h, const struct tgroup *tg)
{
    int have = tg != NULL && ptimer_any(tg);

    h->irq = kirq_save();
    for (;;) {
        h->timers = have && ptimer_hold();
        sig_lock_take();
        if (have || tg == NULL || !ptimer_any(tg)) {
            return;
        }
        sig_lock_give();
        have = 1;
    }
}

/** End the region `sig_hold_take` began in `h`. */
static void sig_hold_give(struct sig_hold *h)
{
    sig_lock_give();
    if (h->timers) {
        ptimer_release(h->irq);
    } else {
        kirq_restore(h->irq);
    }
}

uint32_t signal_state_lock(void)
{
    return sig_irq_save();
}

void signal_state_unlock(uint32_t flags)
{
    sig_irq_restore(flags);
}

void signal_set_real_blocked(uint64_t mask)
{
    uint32_t flags = sig_irq_save();

    current_proc->sig_real_blocked = mask;
    sig_irq_restore(flags);
}

/** Sleep until a wake, in a wait whose caller marked the thread PROC_BLOCKED
 * before it looked for what it waits for and for a signal, so that a wake
 * since then leaves it running, as in `wq_wait`. The state still BLOCKED
 * after `schedule` means that nothing woke the thread and nothing else was
 * ready: it then idles, with interrupts off from the look at the state to
 * the halt. The caller holds no spinlock. */
static void sig_sleep(void)
{
    uint32_t flags;

    schedule();
    flags = kirq_save();
    if (current_proc->state == PROC_BLOCKED) {
        idle_wait_irq_off();
    }
    kirq_restore(flags);
}

/* The stop signals, which SIGCONT cancels and which cancel SIGCONT. */
#define SIG_STOPS (KSIG_BIT(SIGSTOP) | KSIG_BIT(SIGTSTP) | KSIG_BIT(SIGTTIN) | KSIG_BIT(SIGTTOU))

/** Mark signal work for `t` alone for the unblocked signals in `bits`, as
 * Linux 6.12.115's signal_wake_up_state marks TIF_SIGPENDING
 * (kernel/signal.c:759-773).
 * A wake for a blocked signal marks no work.
 * Make `t` runnable and woken if it sleeps, clearing its timed wake, with
 * the state tested and the deadline cleared under the thread's own lock
 * (`sched_wake_signal`), as signal_wake_up_state wakes through
 * `try_to_wake_up`'s test: a wait queue's waker and this one do not both
 * make it ready. An interruptible wait then calls `signal_pending` to learn
 * whether to end with -EINTR, and any wait that goes on arms its own
 * deadline again. A thread with work that runs on another processor is
 * interrupted there, as signal_wake_up_state kicks it, so that it takes the
 * signal before its next call. A full barrier comes between the post and
 * the read of the state, which a sleeper sets before it tests
 * (`sched_set_current_state`). */
static void sig_wake(process_t *t, uint64_t bits)
{
    if (t && (bits & ~t->sig_blocked) != 0) {
        t->sig_woken = 1;
    }
    if (t && t->sig_woken) {
        proc_work_set(t, WORK_SIGNAL);
    }
    sched_mb();
    if (t && (t->state == PROC_BLOCKED || (t->sig_woken && t != current_proc))) {
        sched_wake_signal(t);
    }
}

/** Whether the thread `t` has signal work, as Linux 6.12.115's
 * recalc_sigpending judges it (kernel/signal.c:157-178): a signal it does
 * not block, pending for it or for its process, a stop of its process it
 * has not taken, its tracer's PTRACE_INTERRUPT, or a freeze of its cgroup,
 * as Linux's JOBCTL_TRAP_FREEZE. These are what `signal_pending` looks at,
 * and whoever makes one true marks the thread (`sig_woken`) in the same
 * region of `sig_lock`. */
static int sig_work_of(const process_t *t)
{
    return ((t->sig_pending | t->tg->pending) & ~t->sig_blocked) != 0 ||
           (t->tg->stop && !t->stop_seen) || (t->ptrace & PT_INTERRUPT) || t->cgroup_freeze;
}

void signal_recalc(void)
{
    process_t *self = current_proc;
    uint32_t flags = sig_irq_save();

    self->sig_woken = sig_work_of(self) != 0;
    if (self->sig_woken) {
        proc_work_set(self, WORK_SIGNAL);
    }
    sig_irq_restore(flags);
}

/** Clear the signals `bits` from the process of `target` and from each of
 * its threads, in a region begun for that process (`sig_hold_take`), and the
 * notifications of its POSIX timers that wait for them (`ptimer_discard`), as
 * Linux 6.12.115's flush_sigqueue_mask takes every sigqueue of those numbers
 * off the queues (kernel/signal.c:782-798). */
static void sig_discard(process_t *target, uint64_t bits)
{
    process_t *t;

    target->tg->pending &= ~bits;
    tgroup_for_each(t, target->tg)
    {
        t->sig_pending &= ~bits;
    }
    ptimer_discard(target->tg, bits);
}

/** Tell the parent of the process `tg` of a stop or a continue, `code`, with
 * a SIGCHLD whose si_status is `status` and whose ids are those the parent's
 * namespaces see, and wake the parent's waits. Under `sig_lock`, in one hold
 * with the change of the stop, so that the parent hears of a stop and of the
 * continue after it in their order. */
static void sig_tell_parent(const struct tgroup *tg, int32_t code, int32_t status)
{
    const process_t *leader = tg->leader;
    struct k_siginfo child;
    process_t *parent;

    rcu_read_lock();
    parent = get_process(leader->parent_pid);
    if (parent) {
        k_memset(&child, 0, sizeof(child));
        child.code = code;
        child.pid = pid_seen_by(parent, leader->pid);
        child.uid = ns_uid_from_kernel(proc_userns(parent), proc_ruid(leader));
        child.status = status;
        signal_post_info(parent, SIGCHLD, &child);
        wq_wake_all(&parent->tg->chld);
    }
    rcu_read_unlock();
}

/**
 * What a signal to the process of `target` does before any thread takes it,
 * with interrupts off. SIGCONT cancels the pending stops, and those whose
 * signal a thread has taken and not yet acted on (`stop_due`), and ends a
 * stop in effect: every stopped thread runs again, and the parent learns of
 * it from wait4(WCONTINUED) and a SIGCHLD. Every SIGCONT, with a stop in
 * effect or not, requests a new PTRACE_EVENT_STOP of each seized thread and
 * lets one out of PTRACE_LISTEN (`ptrace_group_change`), as Linux
 * 6.12.115's prepare_signal calls ptrace_trap_notify for each
 * (kernel/signal.c:902-967). SIGKILL makes a stopped thread runnable, so it
 * can take its lethal default. A stop signal cancels a pending SIGCONT.
 * Every other signal stays pending while the process is stopped.
 */
static void sig_job_control(process_t *target, int signo)
{
    struct tgroup *tg = target->tg;
    process_t *t;

    if (signo == SIGCONT) {
        sig_discard(target, SIG_STOPS);
        tgroup_for_each(t, tg)
        {
            t->stop_due = 0;
        }
        if (tg->stop) {
            tg->stop = 0;
            tgroup_for_each(t, tg)
            {
                t->stop_seen = 0;
                if (t->ptrace_status == 0 && !(t->ptrace & PT_FROZEN)) {
                    sched_wake_stopped(t);
                }
            }
            tg->leader->jc_status = 0xffff; /* WIFCONTINUED */
            sig_tell_parent(tg, CLD_CONTINUED, SIGCONT);
        }
        ptrace_group_change(tg);
    } else if (signo == SIGKILL) {
        tgroup_for_each(t, tg)
        {
            if (!(t->ptrace & PT_FROZEN)) {
                sched_wake_stopped(t);
            }
        }
    } else if (KSIG_BIT(signo) & SIG_STOPS) {
        sig_discard(target, KSIG_BIT(SIGCONT));
    }
}

/**
 * Whether the thread `t` can take one of the signals `bits` now: it has not
 * ended or begun to end (`exit_begun`), it is not stopped, and it does not
 * block them all. A stopped thread is passed over, as Linux's `wants_signal`
 * passes it over, since `sig_wake` cannot wake it and a sibling that could
 * take the signal would sleep on; so is a thread in its exit path, which
 * takes no signal again (kernel/signal.c:982-983).
 */
static int sig_wants(const process_t *t, uint64_t bits)
{
    return t->state != PROC_ZOMBIE && t->state != PROC_UNUSED && t->state != PROC_STOPPED &&
           !t->exit_begun && (bits & ~t->sig_blocked) != 0;
}

/**
 * The thread of `target`'s process to wake for `signo`, as Linux's
 * `complete_signal` chooses it: `target` when it can take the signal
 * (`sig_wants`), or else the first thread that can; `target` itself when no
 * thread can, and nothing when `target` has ended or been reaped, which a
 * post may meet.
 */
static process_t *sig_taker(process_t *target, int signo)
{
    process_t *t;

    if (sig_wants(target, KSIG_BIT(signo))) {
        return target;
    }
    tgroup_for_each(t, target->tg)
    {
        if (sig_wants(t, KSIG_BIT(signo))) {
            return t;
        }
    }
    return target->state != PROC_ZOMBIE && target->state != PROC_UNUSED ? target : NULL;
}

/**
 * Wake, for the signals `moved` pending for the process of `self` that
 * `self` will not take, other threads that can take them, one for each, as
 * Linux's `retarget_shared_pending` does, with interrupts off.
 */
static void sig_retarget(const process_t *self, uint64_t moved)
{
    process_t *t;

    tgroup_for_each(t, self->tg)
    {
        if (moved == 0) {
            break;
        }
        if (t != self && sig_wants(t, moved)) {
            sig_wake(t, moved);
            moved &= t->sig_blocked;
        }
    }
}

/**
 * A signal sent to the process wakes one thread (`sig_taker`), which may be
 * this one. When the new mask blocks a signal still pending for the process
 * that the old mask did not, this thread will not take it, so another thread
 * that can is woken to take it, as Linux's `retarget_shared_pending` wakes
 * one; otherwise the signal could wait while a thread that would take it
 * sleeps. A handler's mask and its return, the masks a wait installs and puts
 * back, and sigprocmask all set the mask here. A mask that stays as it was
 * takes no lock, as Linux 6.18.67's __set_current_blocked returns then
 * (kernel/signal.c:3294-3308).
 */
void signal_set_blocked(uint64_t mask)
{
    process_t *self = current_proc;
    uint32_t flags;
    uint64_t moved;

    mask &= ~(uint64_t)KSIG_UNCATCHABLE;
    if (mask == self->sig_blocked) {
        return;
    }
    flags = sig_irq_save();
    moved = self->tg->pending & mask & ~self->sig_blocked;
    self->sig_blocked = mask;
    sig_retarget(self, moved);
    signal_recalc();
    sig_irq_restore(flags);
}

void signal_sets_of(const process_t *t, struct signal_sets *sets)
{
    uint32_t flags = sig_irq_save();
    uintptr_t handler;
    int sig;

    sets->pending = t->sig_pending;
    sets->shared = t->tg->pending;
    sets->blocked = t->sig_blocked;
    sets->ignored = sets->caught = 0;
    for (sig = 1; sig <= KSIG_MAX; sig++) {
        handler = t->sigacts[sig].handler;
        if (handler == KSIG_IGN) {
            sets->ignored |= KSIG_BIT(sig);
        } else if (handler != KSIG_DFL) {
            sets->caught |= KSIG_BIT(sig);
        }
    }
    sig_irq_restore(flags);
}

void signal_exit_begin(void)
{
    process_t *self = current_proc;
    uint32_t flags;

    cgroup_change_begin();
    flags = sig_irq_save();
    self->exit_begun = 1;
    if (!self->tg->exiting) {
        sig_retarget(self, self->tg->pending & ~self->sig_blocked);
    }
    sig_irq_restore(flags);
    cgroup_change_end();
}

/**
 * Whether the thread `t` would take the signal `signo` now, in the sense of
 * Linux 6.12.115's `wants_signal` (kernel/signal.c:977-993), which decides
 * whether a signal ends the process at its post: `t` does not block it and
 * has not ended or begun to end, and either the signal is SIGKILL, or `t` is
 * not stopped and is running on a processor or has no signal work of its
 * own: its unblocked pending set and its wake flag, not every signal in the
 * process's set. The caller tests this before posting the new signal.
 * A thread asleep with signal work already takes that first, and its
 * handler may change what `signo` does.
 */
static int sig_wants_now(const process_t *t, int signo)
{
    uint64_t bit = KSIG_BIT(signo);

    if (t->state == PROC_ZOMBIE || t->state == PROC_UNUSED || t->exit_begun ||
        (t->sig_blocked & bit)) {
        return 0;
    }
    if (signo == SIGKILL) {
        return 1;
    }
    return t->state != PROC_STOPPED &&
           (t->state == PROC_RUNNING || (!t->sig_woken && (t->sig_pending & ~t->sig_blocked) == 0));
}

/**
 * The thread that takes the signal `signo`, sent to the thread `target`,
 * for the test of whether it ends the process (`sig_fatal_now`), as Linux
 * 6.12.115's `complete_signal` chooses it (kernel/signal.c:1003-1029):
 * `target` when it would take the signal now (`sig_wants_now`); for a
 * signal sent to the process (`whole`), else the first thread that would;
 * NULL when none would, and the signal then ends nothing at its post.
 */
static process_t *sig_fatal_taker(process_t *target, int signo, int whole)
{
    process_t *t;

    if (sig_wants_now(target, signo)) {
        return target;
    }
    if (!whole) {
        return NULL;
    }
    tgroup_for_each(t, target->tg)
    {
        if (sig_wants_now(t, signo)) {
            return t;
        }
    }
    return NULL;
}

/**
 * Whether the signal `signo`, sent to the thread `target` and to be taken by
 * the thread `taker` of its process (`sig_fatal_taker`), ends the process at
 * once, as Linux 6.12.115's `complete_signal` judges it (kernel/signal.c:
 * 1034-1043): there is such a thread, the disposition is SIG_DFL and the
 * default action ends the process without a core dump, `taker` does not hold
 * the signal in `sig_real_blocked`, as rt_sigtimedwait and KVM_RUN under
 * KVM_SET_SIGNAL_MASK's mask do, the process is not ending already, or is
 * writing its core and the signal is SIGKILL, which stops the core
 * (kernel/signal.c:908-910, 1035), and `target` is not traced, unless the
 * signal is SIGKILL. Such a waiter takes the signal as its result, a traced
 * thread's tracer sees the signal first, and a signal that dumps core is left
 * to the thread that takes it, which writes the core before the others end. An
 * init (`unkillable`) ends only by SIGKILL here: Linux leaves this test out
 * (kernel/signal.c:1034-1037), so that a signal one of init's threads blocks,
 * which `sig_ignored` lets through, ends init when another thread does not
 * block it, and the system's init panics.
 */
static int sig_fatal_now(const process_t *target, const process_t *taker, int signo)
{
    return taker != NULL && target->tg->action[signo].handler == KSIG_DFL &&
           ksig_default_action(signo) == KSIG_DEFAULT_TERM &&
           !(taker->sig_real_blocked & KSIG_BIT(signo)) &&
           (!target->tg->exiting || (target->tg->core_dumping && signo == SIGKILL)) &&
           (signo == SIGKILL || (!(target->ptrace & PT_TRACED) && !target->tg->unkillable));
}

/**
 * Set the signal `signo` pending for the thread `t` alone, keeping `info`
 * when it was not pending already, and wake `t`, from a stop too when the
 * signal is SIGKILL, with nothing of `sig_prepare` or `sig_complete`: the
 * SIGKILL of a group exit and of execve's end of the other threads, which
 * end each thread without starting another group exit, as Linux's
 * `zap_other_threads` sets SIGKILL directly and wakes the thread.
 */
static void sig_post_own(process_t *t, int signo, const struct k_siginfo *info)
{
    uint32_t f;

    if (t->state == PROC_ZOMBIE || t->state == PROC_UNUSED) {
        return;
    }
    f = sig_irq_save();
    if (!(t->sig_pending & KSIG_BIT(signo))) {
        t->sig_info[signo] = *info;
    }
    t->sig_pending |= KSIG_BIT(signo);
    if (signo == SIGKILL && !(t->ptrace & PT_FROZEN)) {
        sched_wake_stopped(t);
    }
    sig_wake(t, KSIG_BIT(signo));
    sig_irq_restore(f);
}

/**
 * Finish posting `signo` to `target` once it is pending, with interrupts
 * off: wake a thread, or, when the signal ends the process (`sig_fatal_now`
 * of `taker`, chosen before the post by `sig_fatal_taker`, `whole` for a
 * signal sent to the process),
 * begin the process's end, as Linux 6.12.115's `complete_signal` does
 * (kernel/signal.c:1044-1056). The process will end with the wait status of
 * a death by `signo`, and every thread is sent SIGKILL and woken, so that a
 * killable wait ends as well: execve's for the other threads, which another
 * of them may hold in a wait no signal ends, and vfork's for the child.
 * Each thread then takes the SIGKILL, and the process's status stays
 * `signo`'s (`proc_exit_cleanup`).
 */
static void sig_complete(process_t *target, process_t *taker, int signo, int whole)
{
    if (!sig_fatal_now(target, taker, signo)) {
        if (taker) {
            sig_wake(taker, KSIG_BIT(signo));
        } else if (whole) {
            sig_wake(sig_taker(target, signo), 0);
        }
        return;
    }
    sig_group_end(target->tg, signo, 1);
}

/**
 * Whether the signal `signo` with the siginfo `info`, sent to the thread
 * `t`, is forced past an init's protection when it is SIGKILL or SIGSTOP,
 * as Linux 6.12.115's `send_signal_locked` judges it (kernel/signal.c:
 * 1214-1252): the kernel sent it, or a process sent it from a PID namespace
 * above `t`'s, which `t`'s namespace cannot see. A process's send carries
 * a code of 0 or below, which the sender's call runs under, so the sender
 * is the current process; a timer's carries SI_TIMER, which no sender has.
 */
static int sig_forced(const process_t *t, const struct k_siginfo *info)
{
    if (info->code == SI_KERNEL) {
        return 1;
    }
    return info->code <= 0 && info->code != SI_TIMER && current_proc != NULL &&
           current_proc != proc_idle && pid_seen_by(t, current_proc->tgid) == 0;
}

/**
 * Whether the signal `signo` with the siginfo `info` is ignored by
 * its thread `t`, as Linux 6.12.115's `sig_ignored` and `sig_task_ignored`
 * judge it (kernel/signal.c:82-123): a signal `t` blocks or waits for stays
 * pending, since its disposition may change before it is taken, and so does
 * one a tracer would see, any but SIGKILL; otherwise the system's real init
 * drops SIGKILL and SIGSTOP, an init (`unkillable`) drops a signal left
 * at its default, unless it is SIGKILL or SIGSTOP and forced (`sig_forced`).
 * Any process drops an ignored disposition, explicit or default.
 * An init under the debug shell, which a probe or a rescue shell runs as,
 * is an ordinary process, as its end returns to the shell.
 */
static int sig_ignored(const process_t *t, int signo, const struct k_siginfo *info)
{
    int kernel_only = signo == SIGKILL || signo == SIGSTOP;

    if ((t->sig_blocked | t->sig_real_blocked) & KSIG_BIT(signo)) {
        return 0;
    }
    if ((t->ptrace & PT_TRACED) && signo != SIGKILL) {
        return 0;
    }
    if (kernel_only && t->tgid == init_pid && !debug_shell_is_home) {
        return 1;
    }
    if (t->tg->unkillable && t->tg->action[signo].handler == KSIG_DFL &&
        !(kernel_only && sig_forced(t, info))) {
        return 1;
    }
    return sig_handler_ignored(t->tg->action[signo].handler, signo);
}

/**
 * What a signal `signo` with the siginfo `info`, sent to the thread `target`,
 * does before it is set pending, with interrupts off, as Linux 6.12.115's
 * `prepare_signal` (kernel/signal.c:902-967): its job-control effect
 * (`sig_job_control`), and whether it is set pending at all. A process
 * whose end has begun drops it, with no effect, unless it is SIGKILL and
 * the process is writing its core, which the SIGKILL stops. An ignored
 * signal is dropped (`sig_ignored`), with the blocked, waiting and tracing
 * exceptions; an init also drops signals it is protected from. A dropped
 * SIGKILL wakes no stopped thread. Returns 1 when the signal is to be set
 * pending, 0 when it is dropped.
 */
static int sig_prepare(process_t *target, int signo, const struct k_siginfo *info)
{
    if (target->tg->exiting) {
        return target->tg->core_dumping && signo == SIGKILL;
    }
    if (signo != SIGKILL) {
        sig_job_control(target, signo);
    }
    if (sig_ignored(target, signo, info)) {
        return 0;
    }
    if (signo == SIGKILL) {
        sig_job_control(target, signo);
    }
    return 1;
}

/**
 * Wake the signalfd readers and pollers of the process `tg` for a signal just
 * set pending for it or for one of its threads, as Linux 6.12.115's
 * `signalfd_notify` (include/linux/signalfd.h:19-23), which
 * `__send_signal_locked` calls for every signal it queues (kernel/signal.c:
 * 1166-1167). A reader keeps its mask, so no thread need be chosen to take
 * the signal for the reader to see it. The wake comes after the pending bit
 * is set, since the reader tests the bit after it files itself on the queue.
 */
static void sig_notify_fd(struct tgroup *tg)
{
    wq_wake(&tg->sigfd, WQ_DATA);
}

/** Keep a signal sent to several processes for each fork under way in
 * `tg`, with interrupts off, as Linux 6.12.115's __send_signal_locked
 * keeps it on the multiprocess list (kernel/signal.c:1170-1181).
 * A stop and a continue cancel each other in these sets too. */
static void sig_fork_pending(struct tgroup *tg, int signo)
{
    struct fork_pending *p;

    for (p = tg->forks; p; p = p->next) {
        if (signo == SIGCONT) {
            p->pending &= ~SIG_STOPS;
        } else if (KSIG_BIT(signo) & SIG_STOPS) {
            p->pending &= ~KSIG_BIT(SIGCONT);
        }
        p->pending |= KSIG_BIT(signo);
    }
}

/**
 * Begin the region of `sig_lock` in which `signo` is posted to `target`, as
 * Linux 6.12's kill paths hold the target's siglock under RCU or
 * tasklist_lock: a thread joins and leaves its group under the lock, so that
 * the threads the post walks stay in it, and the hold is a read section of
 * RCU, so that none it wakes is freed under it. A stop signal or SIGCONT
 * discards signals of the target's process (`sig_job_control`). The caller
 * keeps `target` by a reference (`get_process_ref`), by the list lock, as the
 * end of a process tells its parent, or by a read section of RCU, and may be
 * an interrupt.
 */
static void sig_post_begin(struct sig_hold *h, const process_t *target, int signo)
{
    int discards = (KSIG_BIT(signo) & (SIG_STOPS | KSIG_BIT(SIGCONT))) != 0;

    sig_hold_take(h, discards ? target->tg : NULL);
}

/**
 * Post signal `signo` to the process `target` is a thread of, with the siginfo
 * `info`: unless `sig_prepare` drops it, set the process's pending bit, keeping
 * `info` when the signal was not already pending, and wake the thread chosen
 * before the post, or end the whole process when the signal is fatal to it
 * (`sig_complete`). Any thread that does not block the signal may take it. A
 * process whose threads have all ended takes nothing, and neither does a kernel
 * thread (`proc_is_kthread`). When `target` has left the list and its process
 * lives on, as the old leader does whose place another thread's execve took,
 * the leader of now stands for it. SIGKILL and SIGSTOP cannot be caught, so a
 * pending SIGKILL is honored even before delivery by leaving it pending for the
 * default path. A multiprocess send (`multi`) also reaches children being built
 * (`sig_fork_pending`); a single-process send does not. The caller keeps
 * `target` (`sig_post_begin`).
 */
static void sig_post_process(process_t *target, int signo, const struct k_siginfo *info, int multi)
{
    struct tgroup *tg;
    process_t *taker;
    struct sig_hold h;

    if (!target || signo < 1 || signo > KSIG_MAX) {
        return;
    }
    tg = target->tg;
    sig_post_begin(&h, target, signo);
    if (!proc_pid_gone(target) && target->state == PROC_UNUSED) {
        target = tg->leader;
    }
    if (target->state != PROC_UNUSED && !proc_is_kthread(target) && tg->live != 0 &&
        sig_prepare(target, signo, info) && !(tg->pending & KSIG_BIT(signo))) {
        taker = sig_fatal_taker(target, signo, 1);
        tg->info[signo - 1] = *info;
        tg->pending |= KSIG_BIT(signo);
        if (multi) {
            sig_fork_pending(tg, signo);
        }
        sig_notify_fd(tg);
        sig_complete(target, taker, signo, 1);
    }
    sig_hold_give(&h);
}

void signal_post_info(process_t *target, int signo, const struct k_siginfo *info)
{
    sig_post_process(target, signo, info, 0);
}

void signal_post_multi(process_t *target, int signo, const struct k_siginfo *info)
{
    sig_post_process(target, signo, info, 1);
}

/** Select the leader, zombie or not, for a multiprocess send, or NULL for
 * a record that is not a published leader; process.h gives the contract. */
process_t *signal_process_target(process_t *p)
{
    return p->state != PROC_UNUSED && p->pid == p->tgid ? p : NULL;
}

/**
 * Post signal `signo` to the thread `t` alone, which alone may take it, with
 * the siginfo `info`, unless `sig_prepare` drops it, and end the whole
 * process when the signal is fatal to it and `t` can take it now, as
 * Linux's `complete_signal` does for a signal sent to one thread
 * (`sig_complete`). A kernel thread takes nothing (`proc_is_kthread`).
 * The caller keeps `t` (`sig_post_begin`).
 */
void signal_post_thread(process_t *t, int signo, const struct k_siginfo *info)
{
    struct sig_hold h;
    process_t *taker;

    if (!t || signo < 1 || signo > KSIG_MAX) {
        return;
    }
    sig_post_begin(&h, t, signo);
    if (t->state != PROC_ZOMBIE && t->state != PROC_UNUSED && !proc_is_kthread(t) &&
        sig_prepare(t, signo, info) && !(t->sig_pending & KSIG_BIT(signo))) {
        taker = sig_fatal_taker(t, signo, 0);
        sig_post_own(t, signo, info);
        sig_notify_fd(t->tg);
        sig_complete(t, taker, signo, 0);
    }
    sig_hold_give(&h);
}

void signal_post(process_t *target, int signo)
{
    struct k_siginfo info;

    k_memset(&info, 0, sizeof(info));
    info.code = SI_KERNEL;
    signal_post_info(target, signo, &info);
}

/** `signal_force`, and with `reset` `signal_force_default`. All of it is one
 * region, as in Linux 6.18.67's force_sig_info_to_task
 * (kernel/signal.c:1342-1375). A signal that was pending already, and blocked
 * till now, is posted by nothing here, so the thread is marked for it. */
static void sig_force(int signo, const struct k_siginfo *info, int reset)
{
    process_t *self = current_proc;
    struct k_sigaction *sa = &self->sigacts[signo];
    uint32_t flags = sig_irq_save();

    if (reset || sa->handler == KSIG_IGN || (self->sig_blocked & KSIG_BIT(signo))) {
        sa->handler = KSIG_DFL;
        self->sig_blocked &= ~KSIG_BIT(signo);
    }
    if (sa->handler == KSIG_DFL && !(self->ptrace & PT_TRACED)) {
        self->tg->unkillable = 0;
    }
    signal_post_thread(self, signo, info);
    if (!self->sig_woken) {
        sig_wake(self, KSIG_BIT(signo));
    }
    sig_irq_restore(flags);
}

void signal_force(int signo, const struct k_siginfo *info)
{
    sig_force(signo, info, 0);
}

void signal_force_default(int signo, const struct k_siginfo *info)
{
    sig_force(signo, info, 1);
}

/** The signals pending for the current thread and its process, read on the
 * thread's stack under the signal state's lock, since a 64-bit read is two
 * loads on i686. */
static uint64_t sig_pending_now(void)
{
    uint32_t flags = sig_irq_save();
    uint64_t set;

    set = current_proc->sig_pending | current_proc->tg->pending;
    sig_irq_restore(flags);
    return set;
}

/** The signals the current thread may take at its return to user mode: its
 * own, and its process's once a post has chosen it or it has marked itself
 * (`sig_woken`), as Linux 6.12.115 runs get_signal only under the thread's
 * TIF_SIGPENDING (kernel/entry/common.c:90-132). A thread that passes
 * through for other work takes none of its process's signals, which the
 * thread `sig_taker` woke takes. With interrupts off, as `sig_pending_now`. */
static uint64_t sig_takeable_now(void)
{
    uint32_t flags = sig_irq_save();
    uint64_t set;

    set = current_proc->sig_pending | (current_proc->sig_woken ? current_proc->tg->pending : 0);
    sig_irq_restore(flags);
    return set;
}

/** The siginfo of a signal a process sends to `target`: `code` SI_USER for
 * kill and SI_TKILL for tkill and tgkill, with the sender's pid and real uid
 * as the target's namespaces see them. */
static void sender_info(struct k_siginfo *info, int32_t code, const process_t *target)
{
    k_memset(info, 0, sizeof(*info));
    info->code = code;
    if (!current_proc) {
        return;
    }
    info->pid = pid_seen_by(target, current_proc->tgid);
    rcu_read_lock();
    info->uid = ns_uid_from_kernel(proc_userns(target), current_proc->cred->ruid);
    rcu_read_unlock();
}

static int sig_dequeue(uint64_t wanted, struct k_siginfo *info);

/**
 * The answer is 0 at once while the thread is not marked (`sig_woken`), as
 * Linux's signal_pending reads TIF_SIGPENDING alone (include/linux/sched/
 * signal.h:379-382): whoever makes signal work for a thread marks it, passes a
 * full barrier and then reads its state (`sig_wake`), which a wait sets before
 * it asks.
 *
 * A marked thread looks for what ends a wait: a stop its tracer asked for with
 * PTRACE_INTERRUPT, taken on the way back to user mode (`ptrace_return_stops`);
 * a group stop it has not taken, as Linux 6.12.115's pending job control
 * (kernel/signal.c:157-164); a freeze of its cgroup, as Linux's freezer marks
 * TIF_SIGPENDING, after whose thaw the call restarts; and a signal it does not
 * ignore. A traced thread counts an ignored signal too, since its tracer sees
 * each signal at a signal-delivery stop, where a wait it cut short is
 * restarted, and so does a thread that waits for the signal itself
 * (`sig_real_blocked`), whose post kept it for the wait to take
 * (`sig_ignored`).
 *
 * The ignored signals are taken from the thread and from its process as a
 * delivery takes them (`sig_dequeue`), as get_signal dequeues each and then
 * drops it (kernel/signal.c:2821, 2838-2839, 2853-2854): a POSIX timer's
 * signal has its timer forwarded and its setting's count started again, and
 * the timers' notifications that waited for the signal's number are posted,
 * each dropped in turn when the process ignores it (`ptimer_rearm`). Then the
 * mark is recomputed (`signal_recalc`); kept, the signals would mark the
 * thread again, and a later signal to the process would pass over it
 * (`sig_wants_now`).
 */
int signal_pending(void)
{
    struct k_siginfo info;
    struct sig_hold h;
    uint64_t deliverable;
    uint64_t ignored;
    int signo;
    int pending = 0;

    if (!current_proc || !*(volatile uint32_t *)&current_proc->sig_woken) {
        return 0;
    }
    sig_hold_take(&h, current_proc->tg);
    if ((current_proc->ptrace & PT_INTERRUPT) ||
        (current_proc->tg->stop && !current_proc->stop_seen) || current_proc->cgroup_freeze) {
        sig_hold_give(&h);
        return 1;
    }
    for (;;) {
        deliverable = sig_takeable_now() & ~current_proc->sig_blocked;
        ignored = 0;
        for (signo = 1; signo <= KSIG_MAX; signo++) {
            if (!(deliverable & KSIG_BIT(signo))) {
                continue;
            }
            if (!(current_proc->ptrace & PT_TRACED) &&
                !(current_proc->sig_real_blocked & KSIG_BIT(signo)) &&
                sig_handler_ignored(current_proc->sigacts[signo].handler, signo)) {
                ignored |= KSIG_BIT(signo);
                continue;
            }
            pending = 1;
            break;
        }
        if (pending || ignored == 0) {
            break;
        }
        (void)sig_dequeue(ignored, &info);
    }
    if (!pending) {
        signal_recalc();
    }
    sig_hold_give(&h);
    return pending;
}

/**
 * The signal-permission rule (kill(2)), judged per target and per signal.
 *
 * A sender with CAP_KILL in the target's user namespace passes, as on Linux.
 * `SIGCONT` passes within one session, whoever owns
 * the target. Otherwise either of the sender's ids, real or effective, must
 * match either of the target's, real or saved.
 *
 * The saved-uid arm is what POSIX requires and what makes a set-id program
 * signallable by the identity that launched it. The session exception is what
 * makes job control work at all: `/bin/su` is 04755 and calls `setuid`, so the
 * shell it execs runs with real uid 0, and ash implements `fg` as
 * `killpg(pgid, SIGCONT)` and ignores the result. Without the exception a
 * uid-1000 shell cannot resume a job it started through `su`: the `killpg`
 * fails silently and the shell waits forever on a process that will never run.
 *
 * The exception cannot extend a sender's reach beyond its own session, because
 * `setsid` only ever creates a session and never joins one, so a process cannot
 * move into a session to reach something. It does expose one narrow thing: a
 * member of a session may make a root process in that same session run its
 * `SIGCONT` handler at a time of the member's choosing.
 *
 * The signo 0 existence probe keeps the strict rule. The exception exists for
 * resuming a stopped job, not for discovering what is running, and POSIX
 * requires permission for the probe too. `tty_signal_group` stays unchecked:
 * those signals come from the terminal, not from a process.
 */
static int cred_may_signal(const process_t *target, int signo)
{
    const struct cred *me = current_proc->cred, *c;
    int may;

    rcu_read_lock();
    c = proc_cred(target);
    may = me->ruid == c->ruid || me->ruid == c->suid || me->euid == c->ruid ||
          me->euid == c->suid || ns_capable(current_proc, c->userns, CAP_KILL);
    rcu_read_unlock();
    return may || (signo == SIGCONT && current_proc->sid == target->sid);
}

/** Post `signo` to every member of the process group `pgid` the caller may
 * signal, which kill(2) selects with a pid of 0 or below -1, and
 * pidfd_send_signal(2) with PIDFD_SIGNAL_PROCESS_GROUP, as Linux
 * 6.12.115's __kill_pgrp_info does (kernel/signal.c:1478-1488): each
 * member through its leader (`signal_process_target`), whose credentials
 * the permission check reads, with the siginfo `given`, or kill's when it
 * is NULL. A `serial` other than 0 takes only the group of that lifetime
 * of the id (`pgrp_serial` in process.h), as Linux walks one struct pid's
 * list, which stays empty once its group is gone, even when the id has
 * been given to another group since. 0 if any member may be signalled,
 * -ESRCH if the group is empty, -EINVAL if it is not and the signal is out
 * of range, and -EPERM if members exist but none may be signalled. signo 0 only
 * probes. A member that has ended and is not yet reaped counts and discards the
 * signal, as on Linux. A kernel thread is in no group of a process. The caller
 * holds the list lock from before it finds the group's id, as Linux's callers
 * of __kill_pgrp_info hold `tasklist_lock`. */
static int32_t kill_group(uint32_t pgid, int signo, const struct k_siginfo *given, uint64_t serial)
{
    int found = 0;
    int allowed = 0;
    process_t *p;

    pgrp_for_each(p, pgid)
    {
        process_t *target = signal_process_target(p);

        if (!target || proc_is_kthread(target) || (serial != 0 && target->pgrp_serial != serial)) {
            continue;
        }
        found = 1;
        if (signo < 0 || signo > KSIG_MAX || !cred_may_signal(target, signo)) {
            continue;
        }
        allowed = 1;
        if (signo != 0) {
            struct k_siginfo info;

            if (given) {
                info = *given;
            } else {
                sender_info(&info, SI_USER, target);
            }
            signal_post_multi(target, signo, &info);
        }
    }
    if (!found) {
        return -ESRCH;
    }
    if (signo < 0 || signo > KSIG_MAX) {
        return -EINVAL;
    }
    return allowed ? 0 : -EPERM;
}

/** Post `signo` to every process the caller sees and may signal, but its
 * own and the init of its PID namespace, which kill(2) selects with a pid of
 * -1; an init ends the others so at a shutdown. Each process is posted to once,
 * through its leader (`signal_process_target`), whose credentials the
 * permission check reads. As Linux 6.12.115's kill_something_info counts each
 * such process, a zombie and a kernel thread included, and fails only when it
 * counts none (kernel/signal.c: 1632-1645), the result is 0 when any process is
 * found, permitted or not, and -ESRCH when none is. A kernel thread and a
 * process whose threads have all ended take nothing. The caller holds the list
 * lock, as kill_something_info holds `tasklist_lock`. */
static int32_t kill_all(int signo)
{
    int found = 0;
    process_t *p;

    proc_for_each(p)
    {
        process_t *target = signal_process_target(p);

        if (!target || target == proc_idle || target->tg == current_proc->tg ||
            pid_seen(target->tgid) <= 1) {
            continue;
        }
        found = 1;
        if (signo != 0 && cred_may_signal(target, signo)) {
            struct k_siginfo info;

            sender_info(&info, SI_USER, target);
            signal_post_multi(target, signo, &info);
        }
    }
    return found ? 0 : -ESRCH;
}

/** The process or thread that `pid`, in the caller's PID namespace, names for
 * a signal, with a reference that the caller drops with `proc_ref_put`, as
 * Linux 6.12's kill finds its target under RCU (kernel/signal.c,
 * kill_proc_info); NULL for none, a `pid` not above 0 among them. */
static process_t *sig_target(int pid)
{
    return pid > 0 ? proc_named_ref((uint32_t)pid) : NULL;
}

/** kill(2) of several processes: pid == 0 the caller's process group, pid
 * < -1 the group (-pid), pid == -1 every process the caller sees but its own
 * and its PID namespace's init (`kill_all`). The group's id is found and its
 * members posted to in one hold of the list lock, as in Linux's
 * kill_something_info. 0, -ESRCH or -EPERM. */
static int32_t kill_many(int pid, int signo)
{
    uint32_t flags, pgid;
    int32_t rc;

    if (pid == -2147483647 - 1) {
        return -ESRCH; /* INT_MIN: -pid would overflow */
    }
    flags = tasklist_read_lock();
    if (pid == -1) {
        rc = kill_all(signo);
    } else {
        pgid = pid == 0 ? current_proc->pgid : pid_named_locked((uint32_t)-pid);
        rc = pgid != 0 ? kill_group(pgid, signo, NULL, 0) : -ESRCH;
    }
    tasklist_read_unlock(flags);
    return rc;
}

/** kill(2): pid > 0 a single process, which the id of any of its threads
 * names (`sig_target`); pid 0 or below several (`kill_many`). signo 0 just
 * probes existence and permission. A process whose threads have all ended
 * exists until its parent reaps it, and takes a signal and discards it, as on
 * Linux, where `kill -0` of a zombie succeeds. 0,
 * -EINVAL, -ESRCH or -EPERM. */
static int32_t do_kill(int pid, int signo)
{
    process_t *target;
    struct k_siginfo info;
    int32_t rc = 0;

    if (signo < 0 || signo > KSIG_MAX) {
        return -EINVAL;
    }
    if (pid <= 0) {
        return kill_many(pid, signo);
    }
    target = sig_target(pid);
    if (proc_pid_gone(target)) {
        rc = -ESRCH;
    } else if (!cred_may_signal(target, signo)) {
        rc = -EPERM;
    } else if (signo != 0 && target->tg->live != 0) {
        sender_info(&info, SI_USER, target);
        signal_post_info(target, signo, &info);
    }
    proc_ref_put(target);
    return rc;
}

/**
 * tkill and tgkill: send `signo` to the thread `tid` alone, which must be a
 * thread of the process `tgid` unless `tgid` is 0. Both ids are positive: a
 * thread id is never a kill(2) group selector, so a zero or negative one is
 * -EINVAL, not a group. A thread that has ended is checked and discards the
 * signal, one that let its id go since it was found among them, as
 * do_send_specific has it, unless its process has gone too
 * (`proc_pid_gone`). The checks run in the order of Linux 6.12's do_tkill:
 * -EINVAL for the ids, -ESRCH for no such thread of that process, as
 * do_send_specific finds and matches it, and only then -EINVAL for a signal
 * out of range and -EPERM from the permission, as check_kill_permission tests
 * them.
 */
static int32_t do_tkill(int tgid, int tid, int signo)
{
    process_t *t;
    struct k_siginfo info;
    int32_t rc = 0;

    if (tid <= 0 || tgid < 0) {
        return -EINVAL;
    }
    t = sig_target(tid);
    if (proc_pid_gone(t) || (tgid != 0 && t->tgid != pid_named((uint32_t)tgid))) {
        rc = -ESRCH;
    } else if (signo < 0 || signo > KSIG_MAX) {
        rc = -EINVAL;
    } else if (!cred_may_signal(t, signo)) {
        rc = -EPERM;
    } else if (signo != 0) {
        sender_info(&info, SI_TKILL, t);
        signal_post_thread(t, signo, &info);
    }
    proc_ref_put(t);
    return rc;
}

/** kill takes pid and signal (`do_kill`). */
long sys_kill(isr_params_t *params)
{
    return do_kill((int)SC_ARG(params, 0), (int)SC_ARG(params, 1));
}

/** tkill takes tid and signal (`do_tkill`). */
long sys_tkill(isr_params_t *params)
{
    return do_tkill(0, (int)SC_ARG(params, 0), (int)SC_ARG(params, 1));
}

/** tgkill takes tgid, tid and signal; a tgid that is not positive is
 * -EINVAL. */
long sys_tgkill(isr_params_t *params)
{
    if ((int)SC_ARG(params, 0) <= 0) {
        return -EINVAL;
    }
    return do_tkill((int)SC_ARG(params, 0), (int)SC_ARG(params, 1), (int)SC_ARG(params, 2));
}

void siginfo_to_caller(uint8_t *out, int signo, const struct k_siginfo *info)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (in_compat_syscall()) {
        ia32_fill_siginfo(out, signo, info);
        return;
    }
#endif
    sigframe_fill_siginfo(out, signo, info);
}

int32_t siginfo_from_caller(uintptr_t from, int signo, int32_t *given, struct k_siginfo *info)
{
    uint8_t buf[SIGINFO_SIZE];
    uint32_t head = SIGINFO_KEPT;
    int32_t code;
    int compat = 0;

#if defined(IA32_SYSCALL_TABLE_SIZE)
    compat = in_compat_syscall();
    if (compat) {
        head = SIGINFO_SIZE;
    }
#endif
    k_memset(buf, 0, sizeof(buf));
    if (copy_from_user(buf, (const void __user *)from, head) != 0) {
        return -EFAULT;
    }
    if (given) {
        k_memcpy(given, buf, sizeof(*given));
        signo = (int)*given;
    }
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (compat) {
        ia32_take_siginfo(buf, signo, info);
        return 0;
    }
#endif
    (void)compat;
    k_memcpy(&code, buf + 8, sizeof(code));
    if (!siginfo_known(signo, code) &&
        copy_from_user(buf + head, (const void __user *)(from + head), SIGINFO_SIZE - head) != 0) {
        return -EFAULT;
    }
    return sigframe_take_siginfo(buf, signo, info);
}

/**
 * Whether a copied siginfo's code is one that only the kernel or tkill
 * gives, si_code at or above SI_USER or SI_TKILL. Linux lets a program
 * queue such a code only to the calling thread itself, so that no other
 * thread, even of its own process, can take a forged one for the kernel's.
 */
static int queued_reserved(const struct k_siginfo *info)
{
    return info->code >= 0 || info->code == SI_TKILL;
}

/** Whether `pid`, in the caller's PID namespace, names the calling thread,
 * as Linux's `task_pid_vnr(current) == pid`. */
static int named_self(int pid)
{
    return pid > 0 && pid_seen_of(current_proc) == (uint32_t)pid;
}

/**
 * rt_sigqueueinfo, which sigqueue calls, takes pid, signal and the siginfo,
 * posted to the process with that siginfo, under kill's permission. The kernel
 * keeps one pending instance of each signal, so a real-time signal sent again
 * while pending is merged, where Linux queues it. Signal 0, and a signal to a
 * process whose threads have all ended, are checked and not posted. The
 * checks run in the order of Linux 6.12's rt_sigqueueinfo: the siginfo is
 * copied first, read as one of the call's signal, valid or not (-EFAULT,
 * -E2BIG); a code that only the kernel or tkill gives (`queued_reserved`)
 * is then -EPERM unless pid is the calling thread's own, whether or not pid
 * exists, as do_rt_sigqueueinfo compares them; then -ESRCH for no such process,
 * and only then -EINVAL for a signal out of range and -EPERM from the
 * permission, as group_send_sig_info's check_kill_permission tests them.
 */
long sys_rt_sigqueueinfo(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    int signo = (int)SC_ARG(params, 1);
    process_t *target;
    struct k_siginfo info;
    int32_t rc;

    rc = siginfo_from_caller(SC_ARG(params, 2), signo, NULL, &info);
    if (rc != 0) {
        return rc;
    }
    if (queued_reserved(&info) && !named_self(pid)) {
        return -EPERM;
    }
    target = sig_target(pid);
    if (proc_pid_gone(target)) {
        rc = -ESRCH;
    } else if (signo < 0 || signo > KSIG_MAX) {
        rc = -EINVAL;
    } else if (!cred_may_signal(target, signo)) {
        rc = -EPERM;
    } else if (signo != 0 && target->tg->live != 0) {
        signal_post_info(target, signo, &info);
    }
    proc_ref_put(target);
    return rc;
}

/* pidfd_send_signal's flags since Linux 6.9, at most one of which is given:
 * the signal goes to the pidfd's thread, the default for a pidfd of one
 * thread, to its process, the default for a pidfd of a process, or to the
 * process group whose id is the pidfd's. */
#define PIDFD_SIGNAL_THREAD        1u
#define PIDFD_SIGNAL_THREAD_GROUP  2u
#define PIDFD_SIGNAL_PROCESS_GROUP 4u
#define PIDFD_SIGNAL_SCOPES \
    (PIDFD_SIGNAL_THREAD | PIDFD_SIGNAL_THREAD_GROUP | PIDFD_SIGNAL_PROCESS_GROUP)

/** The scope of pidfd_send_signal's `flags` for the pidfd `ref` holds: the
 * flag given, or for none the thread of a pidfd of one thread and the
 * process of a pidfd of a process, as Linux 6.12 infers it from the
 * pidfd's PIDFD_THREAD. */
static uint32_t pidfd_scope(uint32_t flags, const struct pidfd_ref *ref)
{
    if (flags != 0) {
        return flags;
    }
    return ref->thread ? PIDFD_SIGNAL_THREAD : PIDFD_SIGNAL_THREAD_GROUP;
}

/**
 * pidfd_send_signal takes a pidfd, a signal, a siginfo or 0, and flags: the
 * signal posted under kill's permission, with the siginfo given, whose si_signo
 * must be the signal, or else kill's, SI_TKILL's for a thread. The flags choose
 * where it goes: PIDFD_SIGNAL_THREAD the pidfd's thread alone, the leader for a
 * pidfd of a process, as tgkill posts; PIDFD_SIGNAL_THREAD_GROUP the thread's
 * process; PIDFD_SIGNAL_PROCESS_GROUP each member of the process group whose id
 * is the pidfd's, as kill(2) of the negated id posts (`kill_group`), even once
 * the process has been reaped, but never a group given that id after the
 * process's group has gone, which is -ESRCH, as is the group of a thread that
 * does not lead its process, which leads none; and none the thread for a pidfd
 * of one thread (PIDFD_THREAD) and the process for a pidfd of a process, as
 * Linux 6.12 infers the scope from the pidfd's type. Signal 0, and a signal to
 * a process whose threads have all ended or to a thread that has ended, are
 * checked and not posted. The checks run in the order of Linux 6.12's
 * pidfd_send_signal: -EINVAL for an unknown flag or more than one; -EBADF for a
 * descriptor that is not a pidfd; -EINVAL for a process outside the caller's
 * PID namespace and those below it, reaped or not, by the namespace the pidfd
 * holds; then the siginfo is copied (-EFAULT, -E2BIG), -EINVAL for a si_signo
 * other than the signal, and -EPERM for a code that only the kernel or tkill
 * gives (`queued_reserved`) unless the pidfd's thread is the calling thread and
 * the signal goes to it or to its process, as Linux compares task_pid(current)
 * with the pidfd's pid and the scope with PIDTYPE_TGID; then -ESRCH for a
 * process reaped, a thread that has let its id go, or an empty group, and only
 * then -EINVAL for a signal out of range and -EPERM from the permission, as
 * kill_pid_info_type's and __kill_pgrp_info's check_kill_permission tests them.
 * The pidfd's process is held across the copy, which may sleep while the
 * descriptor is closed, and found again after it, since it may have been reaped
 * meanwhile.
 */
long sys_pidfd_send_signal(isr_params_t *params)
{
    int signo = (int)SC_ARG(params, 1);
    uintptr_t uinfo = SC_ARG(params, 2);
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    struct pidfd_ref ref;
    process_t *target;
    struct k_siginfo info;
    uint32_t irq;
    int32_t given;
    int32_t rc;

    if ((flags & ~PIDFD_SIGNAL_SCOPES) != 0 || (flags & (flags - 1u)) != 0) {
        return -EINVAL;
    }
    rc = pidfd_ref_get((int)SC_ARG(params, 0), &ref);
    if (rc != 0) {
        return rc;
    }
    flags = pidfd_scope(flags, &ref);
    if (!pidfd_ref_seen(&ref)) {
        rc = -EINVAL;
        goto out;
    }
    if (uinfo) {
        rc = siginfo_from_caller(uinfo, signo, &given, &info);
        if (rc != 0) {
            goto out;
        }
        if (given != signo) {
            rc = -EINVAL;
            goto out;
        }
    }
    target = pidfd_ref_task(&ref);
    if (uinfo && queued_reserved(&info) &&
        (target != current_proc || flags == PIDFD_SIGNAL_PROCESS_GROUP)) {
        rc = -EPERM;
    } else if (flags == PIDFD_SIGNAL_PROCESS_GROUP) {
        irq = tasklist_read_lock();
        rc = kill_group(ref.pid, signo, uinfo ? &info : NULL, ref.tg->serial);
        tasklist_read_unlock(irq);
    } else if (!target) {
        rc = -ESRCH;
    } else if (signo < 0 || signo > KSIG_MAX) {
        rc = -EINVAL;
    } else if (!cred_may_signal(target, signo)) {
        rc = -EPERM;
    } else {
        if (!uinfo) {
            sender_info(&info, flags == PIDFD_SIGNAL_THREAD ? SI_TKILL : SI_USER, target);
        }
        if (signo != 0 && flags == PIDFD_SIGNAL_THREAD) {
            signal_post_thread(target, signo, &info);
        } else if (signo != 0 && target->tg->live != 0) {
            signal_post_info(target, signo, &info);
        }
    }
    proc_ref_put(target);
out:
    pidfd_ref_put(&ref);
    return rc;
}

/**
 * rt_tgsigqueueinfo takes tgid, tid, signal and the siginfo, posted to the
 * thread alone, as tgkill posts. The checks run in the order of Linux
 * 6.12's rt_tgsigqueueinfo: the siginfo is copied first, read as one of the
 * call's signal, valid or not (-EFAULT, -E2BIG); then -EINVAL for a tgid or tid
 * not above zero; -EPERM for a code that only the kernel or tkill gives
 * (`queued_reserved`) unless tid is the calling thread's, before the thread is
 * looked for, as do_rt_tgsigqueueinfo has them; -ESRCH for no such thread of
 * that process; and only then -EINVAL for a signal out of range and -EPERM from
 * the permission, as do_send_specific's check_kill_permission tests them. A
 * thread that has ended, an unreaped process's leader among them, is checked
 * and discards the signal, as for `do_tkill`.
 */
long sys_rt_tgsigqueueinfo(isr_params_t *params)
{
    int tgid = (int)SC_ARG(params, 0);
    int tid = (int)SC_ARG(params, 1);
    int signo = (int)SC_ARG(params, 2);
    process_t *t;
    struct k_siginfo info;
    int32_t rc;

    rc = siginfo_from_caller(SC_ARG(params, 3), signo, NULL, &info);
    if (rc != 0) {
        return rc;
    }
    if (tgid <= 0 || tid <= 0) {
        return -EINVAL;
    }
    if (queued_reserved(&info) && !named_self(tid)) {
        return -EPERM;
    }
    t = sig_target(tid);
    if (proc_pid_gone(t) || t->tgid != pid_named((uint32_t)tgid)) {
        rc = -ESRCH;
    } else if (signo < 0 || signo > KSIG_MAX) {
        rc = -EINVAL;
    } else if (!cred_may_signal(t, signo)) {
        rc = -EPERM;
    } else if (signo != 0) {
        signal_post_thread(t, signo, &info);
    }
    proc_ref_put(t);
    return rc;
}

/**
 * Block the current thread until a deliverable signal is pending, with
 * `name` as its wait's name for /proc/PID/wchan.
 *
 * The thread is marked PROC_BLOCKED before it tests the pending signals, so a
 * signal posted on any processor is either seen by the test or finds the
 * thread blocked and wakes it, as in `wait_queue.c`.
 */
static void sig_wait(const char *name)
{
    for (;;) {
        current_proc->wchan = name;
        sched_set_current_state(PROC_BLOCKED);
        if (signal_pending()) {
            break;
        }
        sig_sleep();
    }
    current_proc->state = PROC_RUNNING;
}

/**
 * Sleep until a signal is delivered (pause(2)). Returns -EINTR once a
 * deliverable signal is pending; the signal then acts on the return to user
 * mode. The call stands for Linux's ERESTARTNOHAND: a signal that runs no
 * handler, as a stop and a continue, restarts it.
 */
long sys_pause(isr_params_t *params)
{
    if (!current_proc) {
        return -ESRCH;
    }
    (void)params;
    /* Linux's entries share __do_sys_pause's address; nm -n lists it first. */
    sig_wait("__do_sys_pause");
    current_proc->restart_kind = RESTART_NOHAND;
    return -EINTR;
}

/**
 * Atomically install a signal mask and wait (rt_sigsuspend(2)).
 *
 * Its arguments are const sigset_t *mask and sigsetsize (8). Replaces the
 * blocked mask with *mask, waits for a deliverable signal, and returns -EINTR.
 * The handler the signal runs runs under *mask, and the frame it gets has the
 * old mask, which its return restores; without a handler the old mask comes
 * back on the return to user mode, and the call restarts (`signal_suspend`).
 * -EINVAL for another sigsetsize, -EFAULT when the mask cannot be read.
 */
long sys_rt_sigsuspend(isr_params_t *params)
{
    const void __user *umask = (const void __user *)SC_ARG(params, 0);
    uint32_t sigsetsize = USER_LEN32(SC_ARG(params, 1));
    uint64_t newmask = 0;

    if (!current_proc) {
        return -ESRCH;
    }
    if (sigsetsize != sizeof(uint64_t)) {
        return -EINVAL;
    }
    if (copy_from_user(&newmask, umask, sizeof(newmask)) != 0) {
        return -EFAULT;
    }
    return signal_suspend(newmask);
}

long signal_suspend(uint64_t mask)
{
    current_proc->saved_sigmask = current_proc->sig_blocked;
    current_proc->sigmask_saved = 1;
    proc_work_set(current_proc, WORK_SIGNAL);
    signal_set_blocked(mask);
    sig_wait("sigsuspend");
    current_proc->restart_kind = RESTART_NOHAND;
    return -EINTR;
}

/** The old action is read, the new one stored and the pending signals it
 * ignores discarded in one region, as Linux 6.18.67's do_sigaction does under
 * siglock (kernel/signal.c:4385-4452): no other thread's change comes between
 * the first two, and no signal is posted to the old one after them. */
long signal_action(int signo, const struct k_sigaction *act, struct k_sigaction *old)
{
    struct k_sigaction *sa;
    struct sig_hold h;

    if (signo < 1 || signo > KSIG_MAX) {
        return -EINVAL;
    }
    if (act && (signo == SIGKILL || signo == SIGSTOP)) {
        return -EINVAL; /* cannot be caught or ignored */
    }
    sa = &current_proc->sigacts[signo];
    sig_hold_take(&h, act ? current_proc->tg : NULL);
    if (old) {
        *old = *sa;
        old->flags &= ~(unsigned long)SA_IA32_ABI;
    }
    if (act) {
        *sa = *act;
#if defined(IA32_SYSCALL_TABLE_SIZE)
        sa->flags &= ~(unsigned long)SA_IA32_ABI;
        if (in_compat_syscall()) {
            sa->flags |= SA_IA32_ABI;
        }
#endif
        if (sig_handler_ignored(act->handler, signo)) {
            sig_discard(current_proc, KSIG_BIT(signo));
        }
    }
    sig_hold_give(&h);
    return 0;
}

/**
 * Install or query a signal disposition (rt_sigaction).
 *
 * Its arguments are signo, const struct k_sigaction* act, struct k_sigaction*
 * old and sigsetsize, which must be 8. The new action is read first and the
 * old one written after the new one is stored, as Linux does
 * (`signal_action`). -EINVAL for another sigsetsize, a signal out of range
 * or a new action for SIGKILL or SIGSTOP, which writes no old action;
 * -EFAULT.
 */
long sys_rt_sigaction(isr_params_t *params)
{
    int signo = (int)SC_ARG(params, 0);
    const struct k_sigaction __user *uact = (const struct k_sigaction __user *)SC_ARG(params, 1);
    struct k_sigaction __user *uold = (struct k_sigaction __user *)SC_ARG(params, 2);
    uint32_t setsize = USER_LEN32(SC_ARG(params, 3));
    struct k_sigaction act, old;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (setsize != 8) {
        return -EINVAL;
    }
    if (uact && copy_from_user(&act, uact, sizeof(act)) != 0) {
        return -EFAULT;
    }
    rc = signal_action(signo, uact ? &act : NULL, uold ? &old : NULL);
    if (rc == 0 && uold && copy_to_user(uold, &old, sizeof(old)) != 0) {
        return -EFAULT;
    }
    return rc;
}

/**
 * Examine or change the blocked-signal mask (rt_sigprocmask).
 *
 * Its arguments are how (KSIG_BLOCK, KSIG_UNBLOCK or KSIG_SETMASK), const
 * set*, old set* and sigsetsize. SIGKILL/SIGSTOP can never be blocked, and a
 * signal of the process that the new mask blocks is left to another thread
 * (`signal_set_blocked`). The new mask is read and set before the old one is
 * written, as Linux's (kernel/signal.c:3401-3429), so that one address may
 * name both. -EINVAL for another sigsetsize or an unknown `how`, -EFAULT.
 */
long sys_rt_sigprocmask(isr_params_t *params)
{
    int how = (int)SC_ARG(params, 0);
    const void __user *uset = (const void __user *)SC_ARG(params, 1);
    void __user *uold = (void __user *)SC_ARG(params, 2);
    uint32_t setsize = USER_LEN32(SC_ARG(params, 3));
    uint64_t old, set;

    if (!current_proc) {
        return -ESRCH;
    }
    if (setsize != sizeof(set)) {
        return -EINVAL;
    }
    old = current_proc->sig_blocked;
    if (uset) {
        if (copy_from_user(&set, uset, sizeof(set)) != 0) {
            return -EFAULT;
        }
        if (how == KSIG_BLOCK) {
            set |= old;
        } else if (how == KSIG_UNBLOCK) {
            set = old & ~set;
        } else if (how != KSIG_SETMASK) {
            return -EINVAL;
        }
        signal_set_blocked(set);
    }
    if (uold && copy_to_user(uold, &old, sizeof(old)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * The shared body of sigreturn and rt_sigreturn.
 *
 * The frame the handler returned from gives back the registers, the
 * floating-point state and the mask; a frame that cannot be read or that would
 * load a faulting state kills the process with SIGSEGV. Returns the restored
 * result register, so the dispatcher's store of the result leaves it as it was.
 * A call the handler's signal cut short is not resumed by restart_syscall
 * after it, as Linux clears the restart block here. The restored registers
 * are no longer those of a system call, so orig_nr becomes -1.
 */
static long signal_return(isr_params_t *tf, int rt)
{
    uint64_t mask;

    if (!current_proc) {
        return -ESRCH;
    }
    current_proc->restart.fn = NULL;
    if (sigframe_restore(tf, rt, &mask) != 0) {
        terminate_current_process(SIGSEGV | WCOREFLAG);
        return 0;
    }
    current_proc->orig_nr = -1;
    signal_set_blocked(mask);
    return (long)SC_RET(tf);
}

/**
 * rt_sigreturn: the return of an SA_SIGINFO handler, and of every handler on
 * x86-64, through a restorer that issues the call with the stack pointer one
 * word past the frame's start, 4 bytes on i686 and 8 on x86-64.
 */
long sys_rt_sigreturn(isr_params_t *tf)
{
    return signal_return(tf, 1);
}

/**
 * sigreturn, on i686 only: the return of a plain handler, through a restorer
 * that pops the signal number first, 8 bytes past the frame's start.
 */
long sys_sigreturn(isr_params_t *tf)
{
    return signal_return(tf, 0);
}

/* Linux's stack_t of sigaltstack. */
struct k_stack {
    uintptr_t ss_sp;
    int32_t ss_flags;
    unsigned long ss_size;
};

#define SS_ONSTACK    1
#define SS_DISABLE    2
#define SS_AUTODISARM 0x80000000u
#define MINSIGSTKSZ   2048u

long signal_altstack(const struct k_altstack *ss, struct k_altstack *old, uintptr_t sp)
{
    int on = sigframe_on_altstack(sp);
    int32_t flags;

    if (old) {
        old->sp = current_proc->altstack_sp;
        old->size = current_proc->altstack_size;
        old->flags = !current_proc->altstack_on ? SS_DISABLE : (on ? SS_ONSTACK : 0);
    }
    if (!ss) {
        return 0;
    }
    if (on) {
        return -EPERM;
    }
    flags = ss->flags & ~SS_AUTODISARM;
    if (flags != 0 && flags != SS_DISABLE && flags != SS_ONSTACK) {
        return -EINVAL;
    }
    if (flags == SS_DISABLE) {
        current_proc->altstack_on = 0;
        current_proc->altstack_sp = 0;
        current_proc->altstack_size = 0;
    } else {
        if (ss->size < MINSIGSTKSZ) {
            return -ENOMEM;
        }
        current_proc->altstack_sp = ss->sp;
        current_proc->altstack_size = ss->size;
        current_proc->altstack_on = 1;
    }
    return 0;
}

/**
 * sigaltstack: set or read the alternate stack a handler with
 * SA_ONSTACK runs on (`signal_altstack`). Its arguments are new stack or
 * NULL and old stack or NULL. The old settings are zeroed first, so that
 * the padding after x86-64's int flags gives no byte of the kernel's
 * stack, and written only when the call succeeds. EFAULT for a copy that
 * fails.
 */
long sys_sigaltstack(isr_params_t *params)
{
    const struct k_stack __user *uss = (const struct k_stack __user *)SC_ARG(params, 0);
    struct k_stack __user *uoss = (struct k_stack __user *)SC_ARG(params, 1);
    struct k_stack cur;
    struct k_stack ss;
    struct k_altstack in, old;
    long rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (uss) {
        if (copy_from_user(&ss, uss, sizeof(ss)) != 0) {
            return -EFAULT;
        }
        in.sp = ss.ss_sp;
        in.flags = ss.ss_flags;
        in.size = ss.ss_size;
    }
    rc = signal_altstack(uss ? &in : NULL, &old, FRAME_SP(params));
    if (rc != 0) {
        return rc;
    }
    k_memset(&cur, 0, sizeof(cur));
    cur.ss_sp = old.sp;
    cur.ss_flags = old.flags;
    cur.ss_size = old.size;
    if (uoss && copy_to_user(uoss, &cur, sizeof(cur)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * rt_sigpending: the signals pending while blocked. Its arguments are set
 * and size of the set in bytes, at most 8; -EINVAL for a larger size, -EFAULT.
 */
uint64_t signal_pending_blocked(void)
{
    uint32_t flags = sig_irq_save();
    uint64_t set = sig_pending_now() & current_proc->sig_blocked;

    sig_irq_restore(flags);
    return set;
}

long sys_rt_sigpending(isr_params_t *params)
{
    uint32_t size = USER_LEN32(SC_ARG(params, 1));
    uint32_t words[2];
    uint64_t set;

    if (!current_proc) {
        return -ESRCH;
    }
    if (size > sizeof(words)) {
        return -EINVAL;
    }
    set = signal_pending_blocked();
    words[0] = (uint32_t)set;
    words[1] = (uint32_t)(set >> 32);
    if (copy_to_user((void __user *)SC_ARG(params, 0), words, size) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * sigprocmask: the old form of rt_sigprocmask, with signals 1 to 32
 * in one word. Its arguments are how, new set or NULL and old set or NULL.
 * SIG_SETMASK replaces signals 1 to 32 and leaves the rest. -EINVAL for an
 * unknown `how`, -EFAULT.
 */
long sys_sigprocmask(isr_params_t *params)
{
    int how = (int)SC_ARG(params, 0);
    const uint32_t __user *uset = (const uint32_t __user *)SC_ARG(params, 1);
    uint32_t __user *uold = (uint32_t __user *)SC_ARG(params, 2);
    uint32_t old;
    uint32_t set;
    uint64_t mask;

    if (!current_proc) {
        return -ESRCH;
    }
    old = (uint32_t)current_proc->sig_blocked;
    if (uset) {
        if (copy_from_user(&set, uset, sizeof(set)) != 0) {
            return -EFAULT;
        }
        mask = current_proc->sig_blocked;
        switch (how) {
        case 0: /* SIG_BLOCK */
            mask |= set;
            break;
        case 1: /* SIG_UNBLOCK */
            mask &= ~(uint64_t)set;
            break;
        case 2: /* SIG_SETMASK */
            mask = (mask & 0xFFFFFFFF00000000ULL) | set;
            break;
        default:
            return -EINVAL;
        }
        signal_set_blocked(mask);
    }
    if (uold && copy_to_user(uold, &old, sizeof(old)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** Apply a restart code in `tf` after signal selection and its ptrace stops.
 * With `handler`, only ERESTARTNOINTR and ERESTARTSYS under SA_RESTART restart;
 * other codes become EINTR. Without a handler all four restart,
 * ERESTART_RESTARTBLOCK through restart_syscall. orig_nr -1 and results that
 * are not restart codes stay unchanged, as in Linux's handle_signal and
 * arch_do_signal_or_restart. */
static void signal_restart(isr_params_t *tf, int handler, uint32_t flags)
{
    long ret = (long)SC_RET(tf);
    uint32_t nr = (uint32_t)current_proc->orig_nr;

    if (SC_COMPAT(tf)) {
        ret = (long)(int32_t)SC_RET(tf);
    }
    if (current_proc->orig_nr == -1) {
        return;
    }
    switch (ret) {
    case -ERESTART_RESTARTBLOCK:
        nr = SC_RESTART_NR(tf);
        /* fall through */
    case -ERESTARTNOHAND:
        if (handler) {
            SC_RET(tf) = (unsigned long)-EINTR;
            return;
        }
        break;
    case -ERESTARTSYS:
        if (handler && !(flags & SA_RESTART)) {
            SC_RET(tf) = (unsigned long)-EINTR;
            return;
        }
        break;
    case -ERESTARTNOINTR:
        break;
    default:
        return;
    }
    SC_NR(tf) = nr;
    FRAME_PC(tf) -= SYSCALL_INSN_LEN;
}

/**
 * Stop the current thread, and with it its process, for the stop signal
 * `signo`: the first thread to stop records the stop for the parent's
 * wait4(WUNTRACED) and sends it SIGCHLD, and every thread parks as it next
 * returns to user mode, until a SIGCONT, or a SIGKILL to die, makes it
 * runnable. Mark and wake each sibling to leave its interruptible wait,
 * as Linux 6.12.115's do_signal_stop does (kernel/signal.c:2499-2511).
 * The real init (PID 1) is unstoppable, like Unix init: stopping
 * it would freeze the system with no reaper and no way back, so a
 * job-control stop aimed at it is dropped. The stop is made under
 * `sig_lock`, in one hold with the notice to the parent, and not once a
 * SIGCONT has come since the thread took the signal (`stop_due`), nor once
 * the process's end or another thread's execve has begun, as Linux 6.18.67's
 * do_signal_stop tests JOBCTL_STOP_DEQUEUED, SIGNAL_GROUP_EXIT and
 * group_exec_task under siglock (kernel/signal.c:2649-2651).
 */
static void sig_group_stop(int signo)
{
    struct tgroup *tg = current_proc->tg;
    process_t *t;
    uint32_t flags;

    if (current_proc->tgid == init_pid && !debug_shell_is_home) {
        return;
    }
    flags = sig_irq_save();
    if (!current_proc->stop_due || tg->stop || tg->exiting || tg->exec_task != NULL) {
        sig_irq_restore(flags);
        return;
    }
    tg->stop = (uint32_t)signo;
    proc_work_set(current_proc, WORK_SIGNAL);
    tgroup_for_each(t, tg)
    {
        if (t != current_proc && t->state != PROC_UNUSED && t->state != PROC_ZOMBIE) {
            t->sig_woken = 1;
            sig_wake(t, 0);
        }
    }
    tg->leader->jc_status = (uint32_t)(((signo & 0xff) << 8) | 0x7f);
    ptrace_group_change(tg);
    sig_tell_parent(tg, CLD_STOPPED, signo);
    sig_irq_restore(flags);
}

/**
 * Park the current thread while its process is stopped, no SIGKILL is
 * pending and no tracer has attached to it. The scheduler keeps a STOPPED
 * thread off the processor (it only flips RUNNING to READY);
 * `sig_job_control` makes it READY again, and so does an attach
 * (`ptrace_unpark`), after which the caller makes the stop the tracer's.
 * The thread judges and marks itself STOPPED in one region of `sig_lock`,
 * under which each of these ends the stop and wakes it, as Linux 6.18.67's
 * do_signal_stop marks itself under siglock (kernel/signal.c:2700). Interrupts
 * stay off from there to the switch or the halt, so that no wake is lost.
 */
static void sig_park(void)
{
    uint32_t irq = kirq_save(), flags;
    int stopped;

    for (;;) {
        flags = sig_irq_save();
        stopped = current_proc->tg->stop && !(sig_pending_now() & KSIG_BIT(SIGKILL)) &&
                  !(current_proc->ptrace & PT_TRACED);
        if (stopped) {
            sched_set_special_state(PROC_STOPPED);
        }
        sig_irq_restore(flags);
        if (!stopped) {
            break;
        }
        schedule();
        if (current_proc->state == PROC_STOPPED) {
            idle_wait_irq_off();
        }
    }
    current_proc->state = PROC_RUNNING;
    kirq_restore(irq);
}

/**
 * Take a signal of `wanted`, one of which is pending, off the current thread's
 * pending signals into `*info`, as Linux's `dequeue_signal` takes it: the
 * lowest of the thread's own, or, when the thread has none of `wanted`, the
 * lowest of its process's. The caller found it pending in the same region,
 * which it began for its process (`sig_hold_take`). A POSIX timer's signal has
 * its timer's late intervals added to its overrun and the timer armed between
 * ticks again, and so has each timer whose expirations waited for the signal's
 * number (`ptimer_rearm`), in the same region, so that no tick posts the
 * timer's signal between its dequeue and the count of its overrun; then the
 * mark that asks for it is cleared, so that a signal put back does not rearm it
 * twice, as dequeue_signal does (kernel/signal.c:682-699), and the timer's key
 * goes too, so that such a signal takes none of its timer's later expirations.
 * Returns the signal. A SIGALRM taken from the process's runs its stopped
 * periodic real-time timer again (`proc_alarm_taken`), as Linux 6.12.115's
 * `dequeue_signal` restarts it from the shared pending set
 * (kernel/signal.c:654-662). A signal taken leaves the thread's stop due
 * (`stop_due`) until a SIGCONT comes, whichever signal it is, since a tracer
 * may put a stop signal in its place, as Linux 6.18.67 sets
 * JOBCTL_STOP_DEQUEUED for a stop signal in dequeue_signal and for any in
 * ptrace_signal (kernel/signal.c:680, 2829).
 */
static int sig_dequeue(uint64_t wanted, struct k_siginfo *info)
{
    uint64_t own = current_proc->sig_pending & wanted;
    uint64_t from = own != 0 ? own : current_proc->tg->pending & wanted;
    int signo;

    for (signo = 1; signo < KSIG_MAX; signo++) {
        if (from & KSIG_BIT(signo)) {
            break;
        }
    }
    if (own != 0) {
        current_proc->sig_pending &= ~KSIG_BIT(signo);
        *info = current_proc->sig_info[signo];
    } else {
        current_proc->tg->pending &= ~KSIG_BIT(signo);
        *info = current_proc->tg->info[signo - 1];
        if (signo == SIGALRM) {
            proc_alarm_taken(current_proc->tg->leader);
        }
    }
    current_proc->stop_due = 1;
    signal_recalc();
    ptimer_rearm(current_proc->tg, signo, info);
    info->timer_gen = 0;
    info->timer_key = 0;
    return signo;
}

/** Take a signal of `set` that is pending for the current thread or its
 * process into `*info` (`sig_dequeue`): its number, or 0 when none is. */
static int sig_take(uint64_t set, struct k_siginfo *info)
{
    struct sig_hold h;
    uint64_t hit;
    int signo;

    sig_hold_take(&h, current_proc->tg);
    hit = sig_pending_now() & set;
    signo = hit != 0 ? sig_dequeue(hit, info) : 0;
    sig_hold_give(&h);
    return signo;
}

/**
 * Take the stop of the current thread's process, when one is in effect, no
 * SIGKILL is pending and the thread has not reported the stop: a traced
 * thread reports it to its tracer (`ptrace_group_stop`), and another parks
 * (`sig_park`). Returns 1 when it did either, so the caller looks at the
 * stop again: a thread its tracer detached meanwhile then parks. 0 when
 * there was nothing to take.
 */
static int group_stop_taken(void)
{
    if (!*(volatile uint32_t *)&current_proc->tg->stop || (sig_pending_now() & KSIG_BIT(SIGKILL)) ||
        current_proc->stop_seen) {
        return 0;
    }
    if (!ptrace_group_stop()) {
        sig_park();
    }
    return 1;
}

/* The park of the cgroup controllers (`signal_set_park`), or NULL. */
static int (*park_hook)(void);

void signal_set_park(int (*park)(void))
{
    park_hook = park;
}

int signal_kill_pending(void)
{
    return current_proc && (sig_pending_now() & KSIG_BIT(SIGKILL)) != 0;
}

void signal_park_kick(process_t *t)
{
    uint32_t flags = sig_irq_save();

    if (t->cgroup_freeze) {
        t->sig_woken = 1;
    }
    proc_work_set(t, WORK_SIGNAL);
    sched_mb();
    if (t->state == PROC_BLOCKED || t != current_proc) {
        sched_wake_signal(t);
    }
    sig_irq_restore(flags);
}

/** Take the park of the cgroup controllers when the current thread has one
 * and no SIGKILL is pending, which ends the process first. Returns 1 when
 * the thread slept there, so that its return looks at everything again. */
static int park_taken(void)
{
    if (!(current_proc->cgroup_freeze || current_proc->cgroup_throttle) || !park_hook ||
        signal_kill_pending()) {
        return 0;
    }
    return park_hook();
}

/**
 * Copy the action of the signal `signo` the current thread delivers into
 * `*act`, and put the default in its place for a handler with SA_RESETHAND,
 * under `sig_lock` as Linux 6.18.67's get_signal copies and resets it: the
 * delivery then acts on one whole action, whatever another thread's
 * rt_sigaction does meanwhile, and a signal for one call of a handler gives
 * it to one thread.
 */
static void sig_action_take(int signo, struct k_sigaction *act)
{
    struct k_sigaction *sa = &current_proc->sigacts[signo];
    uint32_t flags = sig_irq_save();

    *act = *sa;
    if (act->handler != KSIG_IGN && act->handler != KSIG_DFL && (act->flags & SA_RESETHAND)) {
        sa->handler = KSIG_DFL;
    }
    sig_irq_restore(flags);
}

/* A signal the current thread takes at its return to user mode. */
struct sig_due {
    int signo;  /* 0 for none */
    int traced; /* its tracer is told first, and `act` is not set yet */
    struct k_siginfo info;
    struct k_sigaction act; /* unset for a SIGKILL */
};

/**
 * Take the signal the current thread acts on next at its return to user mode
 * into `*due`; when it has none, its mark is recomputed. A deliverable signal
 * is one pending for the thread, or for its process while the thread is marked
 * (`sig_takeable_now`), and not blocked. A
 * SIGKILL comes before any other, and is taken off the thread's pending set
 * and its process's, as Linux 6.12.115's `get_signal` takes it off the
 * thread's (kernel/signal.c:2772-2777), so that the thread's exit event stops
 * it for its tracer: `ptrace_stop` ends at a SIGKILL pending in either set.
 * Every other thread of a process whose end has begun has a SIGKILL of its
 * own (`sig_complete`, `proc_group_exit`).
 *
 * An untraced thread takes the signal's action in the same hold, so that an
 * rt_sigaction that ignores the signal comes before the signal is taken, and
 * discards it, or after, and the action it had then runs. A traced one takes
 * it once its tracer has let the signal go, which may give another in its
 * place.
 */
static void sig_take_due(struct sig_due *due)
{
    struct sig_hold h;
    uint64_t set;

    due->signo = 0;
    sig_hold_take(&h, current_proc->tg);
    due->traced = current_proc->ptrace != 0;
    set = sig_takeable_now() & ~current_proc->sig_blocked;
    if (set & KSIG_BIT(SIGKILL)) {
        due->signo = SIGKILL;
        current_proc->sig_pending &= ~KSIG_BIT(SIGKILL);
        current_proc->tg->pending &= ~KSIG_BIT(SIGKILL);
    } else if (set != 0) {
        due->signo = sig_dequeue(set, &due->info);
        if (!due->traced) {
            sig_action_take(due->signo, &due->act);
        }
    } else if (current_proc->sig_woken) {
        signal_recalc();
    }
    sig_hold_give(&h);
}

/**
 * Act on the default action of the signal `signo` the current thread took:
 * ignore it, stop the process (`sig_group_stop`), or end the process, with
 * a core file for a signal that dumps core (`terminate_current_process`),
 * which does not return. An init (`unkillable`) passes over the default
 * action of any signal but SIGKILL and SIGSTOP, one `sig_ignored` let
 * through because the thread blocked it or was traced, as Linux 6.12.115's
 * `get_signal` does (kernel/signal.c:2857-2868).
 */
static void sig_act_default(int signo)
{
    enum ksig_default def = ksig_default_action(signo);

    if (def == KSIG_DEFAULT_IGNORE ||
        (current_proc->tg->unkillable && signo != SIGKILL && signo != SIGSTOP)) {
        return;
    }
    if (def == KSIG_DEFAULT_STOP) {
        sig_group_stop(signo);
        return;
    }
    terminate_current_process(def == KSIG_DEFAULT_CORE ? signo | WCOREFLAG : signo);
}

/**
 * Only a frame that returns to user mode is acted on, and one handler at most
 * is given a frame on each call; the return calls this again while the
 * thread's signal-work flag stays set (`isr_leave_work`). A pending SIGKILL
 * ends the process before anything else is taken, as Linux 6.12.115's
 * get_signal ends a thread of a process whose end has begun
 * (kernel/signal.c:2772-2784), since the SIGKILL of a fatal signal
 * (`sig_complete`) may share the pending set with a lower signal that has a
 * handler. Otherwise a deliverable signal is taken (`sig_take_due`), the
 * lowest-numbered of the thread's own or, when it has none, of its process's,
 * and is ignored, gets its default action (`sig_act_default`), or gets a
 * handler frame. The handler runs with its sa_mask blocked as well, and its own
 * signal unless SA_NODEFER; a signal still deliverable gets the next call's
 * frame, above this one, and those the handler's mask holds back are acted
 * on when its sigreturn comes back through here. The action is a copy, taken
 * with the signal, and SA_RESETHAND reset the process's then
 * (`sig_action_take`). A thread whose process is stopped parks
 * here first; a traced one reports the stop to its tracer instead and looks
 * at the stop again when it resumes, so one its tracer detached meanwhile
 * parks, as Linux's detach leaves a tracee to its group's stop. A thread
 * back from a stop or a park recomputes its mark, so that it takes what was
 * sent meanwhile, as Linux's get_signal goes round again after
 * do_signal_stop. Before
 * either, a thread its cgroup froze or throttled waits in the controllers'
 * park (`park_taken`), as Linux's get_signal enters do_freezer_trap.
 *
 * After signal work, `signal_restart` reads the live result and orig_nr to
 * restart a call or give it EINTR, after the tracer has made its changes. A
 * call the dispatcher translated into a restart code is signal work in
 * itself (`restart_due`), as Linux's TIF_SIGPENDING stays set until
 * get_signal runs, so a call whose signal another thread took first, or
 * that slept after its signal check, restarts. With no signal, stop or
 * translated call to take, a result the tracer wrote stays as it is. A mask
 * rt_sigsuspend, pselect6 or ppoll replaced goes into the handler's frame,
 * or back in place at once when no handler runs.
 */
void deliver_signals(isr_params_t *tf)
{
    int signal_work;

    if (!current_proc) {
        return;
    }
    if (!FRAME_USER(tf)) {
        return;
    }
    signal_work = current_proc->restart_due || (current_proc->ptrace & (PT_START | PT_INTERRUPT));
    current_proc->restart_due = 0;
    if (current_proc->ptrace) {
        ptrace_return_stops();
    }

    for (;;) {
        struct sig_due due;
        uint64_t oldmask, newblock;
        uint32_t handler_flags;
        int signo;

        if (park_taken() || group_stop_taken()) {
            signal_work = 1;
            signal_recalc();
            continue;
        }
        sig_take_due(&due);
        signo = due.signo;
        if (signo == 0) {
            break;
        }
        if (signo == SIGKILL) {
            terminate_current_process(SIGKILL);
            return; /* not reached */
        }
        signal_work = 1;
        if (due.traced) {
            signo = ptrace_signal_stop(signo, &due.info);
            if (signo == 0) {
                continue;
            }
            sig_action_take(signo, &due.act);
        }
        if (due.act.handler == KSIG_IGN) {
            continue;
        }
        if (due.act.handler == KSIG_DFL) {
            sig_act_default(signo);
            continue;
        }

        handler_flags = (uint32_t)due.act.flags;
        signal_restart(tf, 1, handler_flags);
        oldmask =
            current_proc->sigmask_saved ? current_proc->saved_sigmask : current_proc->sig_blocked;
        rseq_signal(tf, signo);
        if (sigframe_setup(tf, signo, &due.act, &due.info, oldmask) != 0) {
            terminate_current_process(SIGSEGV | WCOREFLAG);
            return;
        }
        current_proc->sigmask_saved = 0;
        newblock = current_proc->sig_blocked | sigact_mask(&due.act);
        if (!(handler_flags & SA_NODEFER)) {
            newblock |= KSIG_BIT(signo);
        }
        signal_set_blocked(newblock);
        return;
    }

    if (signal_work) {
        signal_restart(tf, 0, 0);
    }
    if (current_proc->sigmask_saved) {
        current_proc->sigmask_saved = 0;
        signal_set_blocked(current_proc->saved_sigmask);
    }
}

int signal_return_work(const isr_params_t *tf)
{
    const process_t *p = current_proc;

    if (!p || !FRAME_USER(tf)) {
        return 0;
    }
    return p->restart_due || (p->ptrace & (PT_START | PT_INTERRUPT)) || p->sigmask_saved ||
           p->sig_woken || p->tg->stop || p->cgroup_freeze || p->cgroup_throttle;
}

/**
 * Wait, as rt_sigtimedwait does, for a signal of `set` to be pending for the
 * current thread or its process until the tick `deadline` when `timed`, and
 * take it, its siginfo into `info`: its number, or -EINTR for another
 * signal the thread acts on, or -EAGAIN at the deadline. A signal that ends
 * the wait is looked for in `set` once more, since it may have come after the
 * first look, as Linux 6.18.67's do_sigtimedwait takes one again after its
 * sleep (kernel/signal.c:3828).
 */
static int32_t sigwait_take(uint64_t set, int timed, uint64_t deadline, struct k_siginfo *info)
{
    int32_t rc;

    for (;;) {
        current_proc->wakeup_tick = timed ? (deadline != 0 ? deadline : 1u) : 0;
        current_proc->wchan = "do_sigtimedwait";
        sched_set_current_state(PROC_BLOCKED);
        rc = sig_take(set, info);
        if (rc == 0 && signal_pending()) {
            rc = sig_take(set, info);
            rc = rc != 0 ? rc : -EINTR;
        } else if (rc == 0 && timed && tick_count() >= deadline) {
            rc = -EAGAIN;
        }
        if (rc != 0) {
            break;
        }
        sig_sleep();
    }
    current_proc->state = PROC_RUNNING;
    current_proc->wakeup_tick = 0;
    return rc;
}

/** `sigwait_take`, with the siginfo copied to `uinfo` unless it is null, in
 * the caller's layout; -EFAULT when it cannot be. */
static int32_t sigwait_set(uint64_t set, int timed, uint64_t deadline, void __user *uinfo)
{
    struct k_siginfo info;
    uint8_t buf[128];
    int32_t signo = sigwait_take(set, timed, deadline, &info);

    if (signo > 0 && uinfo) {
        siginfo_to_caller(buf, (int)signo, &info);
        if (copy_to_user(uinfo, buf, sizeof(buf)) != 0) {
            return -EFAULT;
        }
    }
    return signo;
}

/** Read the caller's `struct timespec` at `u` into `ts`: 0 or -EFAULT. */
static int32_t timespec_read(uintptr_t u, struct kernel_timespec *ts)
{
    return copy_from_user(ts, (const void __user *)u, sizeof(*ts)) == 0 ? 0 : -EFAULT;
}

/**
 * Wait for a signal of a set and take it (rt_sigtimedwait),
 * which sigwait, sigwaitinfo and sigtimedwait make.
 *
 * Its arguments are const sigset_t *set, siginfo_t *info or NULL, const struct
 * timespec *timeout or NULL and sigsetsize, which must be 8. A signal of `set`
 * pending for the thread or its process, the lowest of the thread's own or,
 * when it has none of them, the lowest of the process's, is taken off its
 * pending set without its handler running. While the call waits the signals of
 * `set` count as unblocked, as Linux counts them, so a signal sent to the
 * process wakes this thread; when it returns the old mask comes back, and a
 * signal of `set` that it blocks and that is still pending for the process is
 * left to another thread (`signal_set_blocked`). The timeout is rounded up to
 * whole ticks (`tick_span`), and the tick in progress added; one of zero
 * polls. SIGKILL and SIGSTOP cannot be waited
 * for. Returns the signal, -EAGAIN when the timeout passes, -EINTR for another
 * signal the thread acts on, -EINVAL for another sigsetsize or a timeout out
 * of range, -EFAULT.
 */
long sys_rt_sigtimedwait(isr_params_t *params)
{
    if (!current_proc) {
        return -ESRCH;
    }
    return signal_timedwait(SC_ARG(params, 3), SC_ARG(params, 0), SC_ARG(params, 1),
                            SC_ARG(params, 2), timespec_read);
}

long signal_timedwait(unsigned long setsize, uintptr_t uset, uintptr_t uinfo, uintptr_t uts,
                      int32_t (*read_ts)(uintptr_t u, struct kernel_timespec *ts))
{
    struct kernel_timespec ts;
    uint64_t set;
    uint64_t saved;
    uint64_t deadline = 0;
    int timed = 0;
    int32_t rc;

    if (setsize != sizeof(uint64_t)) {
        return -EINVAL;
    }
    if (copy_from_user(&set, (const void __user *)uset, sizeof(set)) != 0) {
        return -EFAULT;
    }
    if (uts) {
        uint64_t ticks;

        rc = read_ts(uts, &ts);
        if (rc != 0) {
            return rc;
        }
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
            return -EINVAL;
        }
        ticks = tick_span(ts.tv_sec, (uint32_t)ts.tv_nsec);
        deadline = rtc_ticks_now() + ticks + (ticks != 0 ? 1u : 0u);
        timed = 1;
    }
    set &= ~(uint64_t)KSIG_UNCATCHABLE;
    saved = current_proc->sig_blocked;
    signal_set_real_blocked(saved);
    signal_set_blocked(saved & ~set);
    rc = sigwait_set(set, timed, deadline, (void __user *)uinfo);
    signal_set_blocked(saved);
    signal_set_real_blocked(0);
    return rc;
}

#define SFD_NONBLOCK 04000
#define SFD_CLOEXEC  02000000

/* A signalfd: the signals its reads take, which signalfd(2) may change
 * while other threads read and poll it, under the signal state's lock. */
struct sigfd {
    struct anon_obj anon;
    uint64_t mask;
};

/** The signals of the mask of `sf` that are pending for the current thread
 * or its process, the mask and the pending sets read in one hold of the
 * signal state's lock, as Linux's signalfd_poll reads them under
 * `sighand->siglock` (fs/signalfd.c:71-76 of 6.18). */
static uint64_t sigfd_pending(const struct sigfd *sf)
{
    uint32_t flags = sig_irq_save();
    uint64_t hit = sig_pending_now() & sf->mask;

    sig_irq_restore(flags);
    return hit;
}

/** Whether a signal of the signalfd `arg`'s mask is pending for the current
 * thread or its process: the end of a signalfd read's wait. */
static int sigfd_ready(void *arg)
{
    return sigfd_pending((const struct sigfd *)arg) != 0;
}

/** Take a signal of the mask of `sf` into `*info`: its number, or 0 when
 * none is pending. */
static int sigfd_take(const struct sigfd *sf, struct k_siginfo *info)
{
    uint64_t set = sigfd_pending(sf);

    return set != 0 ? sig_take(set, info) : 0;
}

/**
 * read(2) of a signalfd: the pending signals of its mask, a 128-byte record
 * each, as many as fit, taken off the thread's or the process's pending set
 * as sigtimedwait takes them. With none pending it fails with EAGAIN when
 * non-blocking, or else sleeps on its process's signalfd queue, which every
 * signal sent wakes (`sig_notify_fd`), until one is pending, and fails with
 * EINTR when a signal the thread acts on ends the wait, as Linux 6.12.115's
 * `signalfd_dequeue` (fs/signalfd.c:154-194). The thread's mask stays as it
 * is: a signal of the mask that the thread blocks goes to another thread
 * that does not block it, or ends the process, as on Linux; only one that
 * no thread takes is left for the read. EINVAL for a buffer shorter than a
 * record, EFAULT when no record could be copied.
 */
static int32_t sigfd_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct sigfd *sf = (struct sigfd *)e->priv;
    uint8_t one[128];
    uint32_t done = 0;

    if (count < sizeof(one)) {
        return -EINVAL;
    }
    while (done + sizeof(one) <= count) {
        struct k_siginfo info;
        int signo = sigfd_take(sf, &info);
        int rc;

        if (signo == 0) {
            if (done > 0) {
                break;
            }
            if (e->ofd && (e->ofd->status_flags & OFD_NONBLOCK)) {
                return -EAGAIN;
            }
            rc = wq_wait_event_as(&current_proc->tg->sigfd, sigfd_ready, sf, "signalfd_dequeue");
            if (rc < 0) {
                return rc;
            }
            continue;
        }
        signalfd_fill_siginfo(one, signo, &info);
        if (copy_to_user((void __user *)(buf + done), one, sizeof(one)) != 0) {
            return done > 0 ? (int32_t)done : -EFAULT;
        }
        done += sizeof(one);
    }
    return (int32_t)done;
}

/** `sigfd_pending` for the thread that `whom` names and its process. A thread
 * that has ended is not among its process's and has no signal of its own. */
static uint64_t sigfd_pending_for(const struct sigfd *sf, const struct poll_for *whom)
{
    uint32_t flags = sig_irq_save();
    uint64_t set = whom->tg->pending;
    const process_t *t;

    tgroup_for_each(t, whom->tg)
    {
        if (t == whom->thread) {
            set |= t->sig_pending;
        }
    }
    set &= sf->mask;
    sig_irq_restore(flags);
    return set;
}

/** Readable while a signal of the mask is pending for the poller, or for the
 * thread it polls for (`poll_for`); its queue is that one's process's signalfd
 * queue, which every signal sent and every change of a mask wakes, as Linux
 * 6.12.115's `signalfd_poll` waits on `signalfd_wqh` (fs/signalfd.c:51-65). */
static short sigfd_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct sigfd *sf = (struct sigfd *)e->priv;
    const struct poll_for *whom = current_proc->poll_for;

    if (wq) {
        *wq = whom ? &whom->tg->sigfd : &current_proc->tg->sigfd;
    }
    return (short)((whom ? sigfd_pending_for(sf, whom) : sigfd_pending(sf)) ? (events & POLLIN)
                                                                            : 0);
}

/** Free the signalfd's record when its last descriptor closes: no call is on it
 * any more, since a call holds its descriptor (`fd_get`), and an epoll
 * registration of it is gone (`epoll_release_file`).
 * The queue its pollers wait on is their process's, not the record's. */
static void sigfd_close(fd_entry_t *e)
{
    kfree(e->priv);
    e->priv = NULL;
}

static const struct file_ops sigfd_ops = {sigfd_read,  NULL, sigfd_poll, NULL,
                                          sigfd_close, NULL, NULL,       0};

/**
 * signalfd and signalfd4 take -1 for a new signalfd or the descriptor of one to
 * change, the mask and its size, which must be 8, and for signalfd4 the flags
 * SFD_NONBLOCK and SFD_CLOEXEC. SIGKILL and SIGSTOP are left out of the mask,
 * as Linux leaves them. A change wakes the process's readers and pollers of
 * signalfds, since a signal of the new mask may be pending already, as
 * Linux's do_signalfd4 does (fs/signalfd.c:312-316 of 6.18). Returns the
 * descriptor, or -EINVAL for another size,
 * an unknown flag or an open descriptor that is not a signalfd, -EBADF for a
 * descriptor that is not open, -EFAULT, -ENOMEM, or `fd_alloc`'s error.
 */
static int32_t signalfd_common(isr_params_t *params, uint32_t flags)
{
    int fd = (int)SC_ARG(params, 0);
    uint64_t mask;
    struct sigfd *sf;
    fd_entry_t *e;
    uint32_t irq;

    if (SC_ARG(params, 2) != sizeof(mask) || (flags & ~(uint32_t)(SFD_NONBLOCK | SFD_CLOEXEC))) {
        return -EINVAL;
    }
    if (copy_from_user(&mask, (const void __user *)SC_ARG(params, 1), sizeof(mask)) != 0) {
        return -EFAULT;
    }
    mask &= ~(uint64_t)KSIG_UNCATCHABLE;
    if (fd != -1) {
        e = fd_get(current_proc->fds, fd);
        if (!e) {
            return -EBADF;
        }
        if (e->ops != &sigfd_ops) {
            return -EINVAL;
        }
        irq = sig_irq_save();
        ((struct sigfd *)e->priv)->mask = mask;
        sig_irq_restore(irq);
        wq_wake(&current_proc->tg->sigfd, WQ_DATA);
        return fd;
    }
    sf = kzalloc(sizeof(*sf));
    if (!sf) {
        return -ENOMEM;
    }
    sf->anon.name = "[signalfd]";
    sf->mask = mask;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(sf);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_ANON;
    e->ops = &sigfd_ops;
    e->priv = sf;
    e->flags = FD_FLAG_READ | ((flags & SFD_CLOEXEC) ? FD_FLAG_CLOEXEC : 0u);
    if (flags & SFD_NONBLOCK) {
        e->ofd->status_flags |= OFD_NONBLOCK;
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/** signalfd: `signalfd_common` with no flags. */
long sys_signalfd(isr_params_t *params)
{
    return signalfd_common(params, 0);
}

/** signalfd4: `signalfd_common` with the flags of the fourth argument. */
long sys_signalfd4(isr_params_t *params)
{
    return signalfd_common(params, (uint32_t)SC_ARG(params, 3));
}

/**
 * The calling process's PID (getpid(2)), which is its thread group's id, in its
 * PID namespace (`pid_seen`), as every id these calls give and take is. getpid
 * and gettid take no lock (`pid_seen_of`): the leader's record lasts until its
 * process is reaped, and an exec that puts the caller in its place is the
 * caller's own, made when the other threads have ended (`exec_take_leader`).
 * getppid and getpgrp name another process, which may go meanwhile
 * (`pid_seen_now`).
 */
long sys_getpid(isr_params_t *params)
{
    (void)params;

    if (!current_proc) {
        return -ESRCH;
    }
    return (int32_t)pid_seen_of(current_proc->tg->leader);
}

/**
 * The calling thread's id (gettid(2)); the process id for the thread that
 * began the process.
 */
long sys_gettid(isr_params_t *params)
{
    (void)params;

    if (!current_proc) {
        return -ESRCH;
    }
    return (int32_t)pid_seen_of(current_proc);
}

/** The `pgrp_serial` of the process group `pgid` in the session `sid`,
 * which a member has, or 0 when the session has no such group. The caller
 * holds the list lock. */
static uint64_t pgrp_serial_in_session(uint32_t pgid, uint32_t sid)
{
    const process_t *p;

    pgrp_for_each(p, pgid)
    {
        if (p->sid == sid) {
            return p->pgrp_serial;
        }
    }
    return 0;
}

/**
 * Create a new session (setsid(2)).
 *
 * The caller becomes the leader of a new session and of a new process group,
 * both numbered with its pid. Fails with -EPERM while any process, the
 * caller or another, has the caller's pid as its process group, as Linux's
 * ksys_setsid refuses while pid_task(sid, PIDTYPE_PGID) finds one: a
 * leader cannot take its group into a new session, and a leader that left
 * its group for another while members stayed in it cannot make a second
 * group of that id. Returns the new session id (the caller's pid). The new
 * session has no controlling terminal, and the caller is no longer detached
 * from one (`tty_detached` in tgroup.h). The session has a scheduling group
 * of its own, into which every thread of the caller's process moves
 * (`autogroup_setsid`), as Linux's ksys_setsid calls
 * sched_autogroup_create_attach (kernel/sys.c:1252). The check and the
 * change are one hold of the list lock, as there.
 */
long sys_setsid(isr_params_t *params)
{
    uint32_t flags;
    int held;

    (void)params;

    if (!current_proc) {
        return -ESRCH;
    }
    flags = tasklist_write_lock();
    held = proc_group_held(current_proc->tgid, 0, 1);
    if (!held) {
        proc_set_group_all(current_proc->tg, current_proc->tgid, current_proc->tgid,
                           current_proc->tg->serial);
        current_proc->tg->tty_detached = 0;
    }
    tasklist_write_unlock(flags);
    if (held) {
        return -EPERM;
    }
    autogroup_setsid(current_proc);
    return (int32_t)pid_seen(current_proc->tgid);
}

/** Move the process of `target`, NULL for none, to the process group the
 * caller names `named`, 0 for one of its own: what `sys_setpgid` returns. The
 * caller holds the list lock to write. */
static int32_t setpgid_locked(process_t *target, uint32_t named)
{
    uint64_t serial;
    uint32_t pgid;

    if (!target || target->state == PROC_UNUSED || target->tg->live == 0) {
        return -ESRCH;
    }
    if (target->tg != current_proc->tg) {
        if (target->parent_pid != current_proc->tgid) {
            return -ESRCH;
        }
        if (target->sid != current_proc->sid) {
            return -EPERM;
        }
        if (target->tg->execed) {
            return -EACCES;
        }
    }
    if (target->sid == target->tgid) {
        return -EPERM;
    }
    pgid = named == 0 ? target->tgid : pid_named_locked(named);
    if (pgid == 0) {
        return -EPERM;
    }
    serial = pgid == target->tgid ? target->tg->serial : pgrp_serial_in_session(pgid, target->sid);
    if (serial == 0) {
        return -EPERM;
    }
    proc_set_group_all(target->tg, target->sid, pgid, serial);
    return 0;
}

/**
 * Set a process's process group (setpgid(2)).
 *
 * Its arguments are pid (0 = caller) and pgid (0 = the target's own pid, i.e.
 * make it a group leader). The target must be the caller or a child of the
 * caller, else -ESRCH. A child must be in the caller's session, else -EPERM.
 * The target must not be a session leader, whose group is fixed with its
 * session, else -EPERM. A group other than the target's own must already
 * exist in the target's session, else -EPERM: some process must be in it,
 * whether or not its leader is still alive (`pgrp_serial_in_session`), and
 * the target takes that group's lifetime of the id. Returns 0;
 * -EINVAL for a negative pgid, -EPERM for a pgid the caller cannot see, and
 * -ESRCH for no such process. A child that has successfully executed a new
 * image cannot be moved by its parent; the call returns -EACCES. The checks
 * and the change are one hold of the list lock, as in Linux's setpgid.
 */
long sys_setpgid(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    int pgid = (int)SC_ARG(params, 1);
    uint32_t flags;
    int32_t rc;

    if (!current_proc) {
        return -ESRCH;
    }
    if (pgid < 0) {
        return -EINVAL;
    }
    flags = tasklist_write_lock();
    rc = setpgid_locked(pid == 0 ? current_proc : proc_named((uint32_t)pid), (uint32_t)pgid);
    tasklist_write_unlock(flags);
    return rc;
}

/** The process group of the process the caller names `pid`, 0 for itself, or
 * its session when `session` is nonzero, as the caller sees it, for getpgid
 * and getsid; -ESRCH for no such process. */
static int32_t pgrp_of(int pid, int session)
{
    const process_t *p;
    int32_t id = -ESRCH;

    rcu_read_lock();
    p = pid == 0 ? current_proc : proc_named((uint32_t)pid);
    if (p) {
        id = (int32_t)pid_seen_now(session ? &p->sid : &p->pgid);
        if (id == 0 && proc_pid_gone(p)) {
            id = -ESRCH; /* reaped meanwhile, its group's number with it */
        }
    }
    rcu_read_unlock();
    return id;
}

/**
 * A process's process-group id (getpgid(2)). Its argument is pid (0 =
 * caller); -ESRCH for no such process.
 */
long sys_getpgid(isr_params_t *params)
{
    return current_proc ? pgrp_of((int)SC_ARG(params, 0), 0) : -ESRCH;
}

/** The caller's process-group id (getpgrp(2), the no-arg form). */
long sys_getpgrp(isr_params_t *params)
{
    (void)params;

    if (!current_proc) {
        return -ESRCH;
    }
    return (int32_t)pid_seen_now(&current_proc->pgid);
}

/**
 * A process's session id (getsid(2)). Its argument is pid (0 = caller);
 * -ESRCH for no such process.
 */
long sys_getsid(isr_params_t *params)
{
    return current_proc ? pgrp_of((int)SC_ARG(params, 0), 1) : -ESRCH;
}

/** The parent's PID (getppid(2)). The parent's exit moves the caller to a
 * new parent under the list lock, and a call beside it reads the old PID or the
 * new one, as Linux's reads `real_parent` under RCU alone; below the first PID
 * namespace one already freed is read again (`pid_seen_now`). */
long sys_getppid(isr_params_t *params)
{
    (void)params;

    if (!current_proc) {
        return -ESRCH;
    }
    return (int32_t)pid_seen_now(&current_proc->parent_pid);
}

/**
 * Set the file-creation mask, returning the previous value (umask(2)). Its
 * argument is the new mask, of which only the low 9 permission bits are kept.
 * The two are one exchange, as Linux's, since the threads of a process share
 * the mask and each must get back the one its own replaced.
 */
long sys_umask(isr_params_t *params)
{
    if (!current_proc) {
        return -ESRCH;
    }
    return (long)arch_atomic_xchg(&current_proc->fs->umask, (uint32_t)SC_ARG(params, 0) & 0777u);
}

/**
 * setuid takes a user ID. A caller with CAP_SETUID in its user namespace
 * (`id_capable`) gets it as its real, effective and saved IDs; another may
 * make its real or saved ID its effective one. The change is the calling
 * thread's alone, as on Linux; a new effective ID loses what `cred_commit`
 * takes away, and the capabilities move with the ids (`uids_commit`).
 * -EINVAL for -1 or an ID the namespace does not map (`ids_named`), -EPERM
 * otherwise, or -ENOMEM.
 */
long sys_setuid(isr_params_t *params)
{
    uint32_t uid = (uint32_t)SC_ARG(params, 0);
    struct cred *c;

    if (uid == SC_ID_KEEP || ids_named(&uid, 1, 0) != 0) {
        return -EINVAL;
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (id_capable(CAP_SETUID)) {
        c->ruid = uid;
        c->suid = uid;
    } else if (uid != c->ruid && uid != c->suid) {
        cred_put(c);
        return -EPERM;
    }
    c->euid = uid;
    return uids_commit(c);
}

/** setgid: setuid's rule over the group IDs, with CAP_SETGID; the
 * capabilities stay as they are. */
long sys_setgid(isr_params_t *params)
{
    uint32_t gid = (uint32_t)SC_ARG(params, 0);
    struct cred *c;

    if (gid == SC_ID_KEEP || ids_named(&gid, 1, 1) != 0) {
        return -EINVAL;
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (id_capable(CAP_SETGID)) {
        c->rgid = gid;
        c->sgid = gid;
    } else if (gid != c->rgid && gid != c->sgid) {
        cred_put(c);
        return -EPERM;
    }
    c->egid = gid;
    return gids_commit(c);
}

/**
 * setreuid takes a real and an effective user ID, -1 keeping either. A caller
 * without CAP_SETUID (`id_capable`) may set the real ID to its real or
 * effective one, and the effective ID to any of its three. The saved ID takes
 * the new effective one when the real ID is set, or when the effective ID is
 * set to other than the old real one. The capabilities move with the ids
 * (`caps_fix_setuid`). -EINVAL for an ID the namespace does not map,
 * -EPERM.
 */
long sys_setreuid(isr_params_t *params)
{
    const struct cred *old = current_proc->cred;
    struct cred *c;
    uint32_t v[2];

    v[0] = (uint32_t)SC_ARG(params, 0);
    v[1] = (uint32_t)SC_ARG(params, 1);
    if (ids_named(v, 2, 0) != 0) {
        return -EINVAL;
    }
    if (!id_capable(CAP_SETUID) &&
        ((v[0] != SC_ID_KEEP && v[0] != old->ruid && v[0] != old->euid) ||
         (v[1] != SC_ID_KEEP && v[1] != old->ruid && v[1] != old->euid && v[1] != old->suid))) {
        return -EPERM;
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (v[0] != SC_ID_KEEP) {
        c->ruid = v[0];
    }
    if (v[1] != SC_ID_KEEP) {
        c->euid = v[1];
    }
    if (v[0] != SC_ID_KEEP || (v[1] != SC_ID_KEEP && v[1] != old->ruid)) {
        c->suid = c->euid;
    }
    return uids_commit(c);
}

/** setregid: setreuid's rule over the group IDs, with CAP_SETGID; the
 * capabilities stay as they are. */
long sys_setregid(isr_params_t *params)
{
    const struct cred *old = current_proc->cred;
    struct cred *c;
    uint32_t v[2];

    v[0] = (uint32_t)SC_ARG(params, 0);
    v[1] = (uint32_t)SC_ARG(params, 1);
    if (ids_named(v, 2, 1) != 0) {
        return -EINVAL;
    }
    if (!id_capable(CAP_SETGID) &&
        ((v[0] != SC_ID_KEEP && v[0] != old->rgid && v[0] != old->egid) ||
         (v[1] != SC_ID_KEEP && v[1] != old->rgid && v[1] != old->egid && v[1] != old->sgid))) {
        return -EPERM;
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (v[0] != SC_ID_KEEP) {
        c->rgid = v[0];
    }
    if (v[1] != SC_ID_KEEP) {
        c->egid = v[1];
    }
    if (v[0] != SC_ID_KEEP || (v[1] != SC_ID_KEEP && v[1] != old->rgid)) {
        c->sgid = c->egid;
    }
    return gids_commit(c);
}

/**
 * setresuid takes a real, an effective and a saved user ID, -1 keeping any of
 * them. A caller without CAP_SETUID (`id_capable`) may set each only to one
 * of its current three. A call that would change no id, the file-system one
 * included, returns 0 at once, as Linux's does, and so leaves an id that
 * setfsuid set apart, the capabilities, the dumpable flag and the
 * parent-death signal. Otherwise the capabilities move with the ids
 * (`caps_fix_setuid`). -EINVAL for an ID the namespace does not map,
 * -EPERM.
 */
long sys_setresuid(isr_params_t *params)
{
    const struct cred *old = current_proc->cred;
    struct cred *c;
    uint32_t v[3];
    int i;

    v[0] = (uint32_t)SC_ARG(params, 0);
    v[1] = (uint32_t)SC_ARG(params, 1);
    v[2] = (uint32_t)SC_ARG(params, 2);
    if (ids_named(v, 3, 0) != 0) {
        return -EINVAL;
    }
    if ((v[0] == SC_ID_KEEP || v[0] == old->ruid) &&
        (v[1] == SC_ID_KEEP || (v[1] == old->euid && v[1] == cred_fsuid(old))) &&
        (v[2] == SC_ID_KEEP || v[2] == old->suid)) {
        return 0;
    }
    for (i = 0; !id_capable(CAP_SETUID) && i < 3; i++) {
        if (v[i] != SC_ID_KEEP && v[i] != old->ruid && v[i] != old->euid && v[i] != old->suid) {
            return -EPERM;
        }
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (v[0] != SC_ID_KEEP) {
        c->ruid = v[0];
    }
    if (v[1] != SC_ID_KEEP) {
        c->euid = v[1];
    }
    if (v[2] != SC_ID_KEEP) {
        c->suid = v[2];
    }
    return uids_commit(c);
}

/** setresgid: setresuid's rule over the group IDs, with CAP_SETGID and its
 * early return for a call that would change no group id; the capabilities
 * stay as they are. */
long sys_setresgid(isr_params_t *params)
{
    const struct cred *old = current_proc->cred;
    struct cred *c;
    uint32_t v[3];
    int i;

    v[0] = (uint32_t)SC_ARG(params, 0);
    v[1] = (uint32_t)SC_ARG(params, 1);
    v[2] = (uint32_t)SC_ARG(params, 2);
    if (ids_named(v, 3, 1) != 0) {
        return -EINVAL;
    }
    if ((v[0] == SC_ID_KEEP || v[0] == old->rgid) &&
        (v[1] == SC_ID_KEEP || (v[1] == old->egid && v[1] == cred_fsgid(old))) &&
        (v[2] == SC_ID_KEEP || v[2] == old->sgid)) {
        return 0;
    }
    for (i = 0; !id_capable(CAP_SETGID) && i < 3; i++) {
        if (v[i] != SC_ID_KEEP && v[i] != old->rgid && v[i] != old->egid && v[i] != old->sgid) {
            return -EPERM;
        }
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (v[0] != SC_ID_KEEP) {
        c->rgid = v[0];
    }
    if (v[1] != SC_ID_KEEP) {
        c->egid = v[1];
    }
    if (v[2] != SC_ID_KEEP) {
        c->sgid = v[2];
    }
    return gids_commit(c);
}

/** `cred_prepare` for a call that gives no error: a request that was refused
 * memory waits for it here and asks again (`refusal_wait`). NULL once the wait
 * is over in vain. With no lock held. May sleep. */
static struct cred *cred_prepare_wait(void)
{
    struct cred *c;
    uint64_t since = 0;

    refusals_forget();
    while ((c = cred_prepare()) == NULL && refusal_wait(&since)) {
    }
    return c;
}

/**
 * setfsuid's work on the user ID `uid`, as the caller's user namespace
 * names it: it becomes the caller's file-system user ID when it is the
 * caller's real, effective, saved or file-system ID, or the caller holds
 * CAP_SETUID in its user namespace (`id_capable`). The call has no error,
 * as on Linux: an ID that is refused, or that the namespace does not map, -1
 * among them, and one for which a wait finds no memory, changes nothing, and
 * the previous file-system user ID comes back either way, as the namespace sees
 * it, which is how a program reads it. The ID is the calling thread's alone
 * and stays apart from the effective one until the next call that sets user
 * IDs or an exec (`uids_commit`); a change loses what `cred_commit` takes
 * away. A change
 * from root takes the capabilities of CAP_FS_SET out of the effective set
 * and one to root gives back those permitted (`caps_fix_setfsuid`); a call
 * that sets user IDs and so brings the file-system ID back to root leaves
 * the effective set as it is, as on Linux.
 */
static long fsuid_set(uint32_t uid)
{
    const struct cred *old = current_proc->cred;
    uint32_t was = cred_fsuid(old);
    int64_t k = uid == SC_ID_KEEP ? -1 : uid_named(uid);
    struct cred *c;

    uid = (uint32_t)k;
    if (k >= 0 && uid != was &&
        (uid == old->ruid || uid == old->euid || uid == old->suid || id_capable(CAP_SETUID)) &&
        (c = cred_prepare_wait()) != NULL) {
        caps_fix_setfsuid(c, was, uid);
        c->fsuid = uid;
        c->fs_own |= PROC_FSUID_OWN;
        cred_commit(c);
    }
    return (long)uid_seen(was);
}

/** `fsuid_set` for the file-system group ID, with CAP_SETGID, which also
 * decides the group class of the file access checks; the capabilities stay
 * as they are. */
static long fsgid_set(uint32_t gid)
{
    const struct cred *old = current_proc->cred;
    uint32_t was = cred_fsgid(old);
    int64_t k = gid == SC_ID_KEEP ? -1 : gid_named(gid);
    struct cred *c;

    gid = (uint32_t)k;
    if (k >= 0 && gid != was &&
        (gid == old->rgid || gid == old->egid || gid == old->sgid || id_capable(CAP_SETGID)) &&
        (c = cred_prepare_wait()) != NULL) {
        c->fsgid = gid;
        c->fs_own |= PROC_FSGID_OWN;
        cred_commit(c);
    }
    return (long)gid_seen(was);
}

/** The 32-bit ID of a 16-bit ID argument, as Linux's low2highuid: its low
 * 16 bits, the 16-bit -1 becoming the 32-bit one. */
static uint32_t id16_wide(unsigned long v)
{
    return (uint16_t)v == 0xFFFFu ? SC_ID_KEEP : (uint32_t)(uint16_t)v;
}

/** setfsuid (setfsuid32 on i386) takes a user ID and returns the previous
 * file-system user ID (`fsuid_set`). */
long sys_setfsuid(isr_params_t *params)
{
    return fsuid_set((uint32_t)SC_ARG(params, 0));
}

/** setfsgid (setfsgid32 on i386) takes a group ID and returns the previous
 * file-system group ID (`fsgid_set`). */
long sys_setfsgid(isr_params_t *params)
{
    return fsgid_set((uint32_t)SC_ARG(params, 0));
}

/** i386's setfsuid, call 138, with a 16-bit ID (`id16_wide`). The previous
 * ID comes back whole, not cut to 16 bits, as Linux's setfsuid16 returns
 * it. */
long sys_setfsuid16(isr_params_t *params)
{
    return fsuid_set(id16_wide(SC_ARG(params, 0)));
}

/** i386's setfsgid, call 139, as `sys_setfsuid16`. */
long sys_setfsgid16(isr_params_t *params)
{
    return fsgid_set(id16_wide(SC_ARG(params, 0)));
}

/** getresuid (getresuid32 on i686): the real, effective and saved user IDs, as
 * the caller's user namespace sees them, through the three user pointers;
 * -EFAULT. */
long sys_getresuid(isr_params_t *params)
{
    const struct cred *c = current_proc->cred;
    uint32_t r = uid_seen(c->ruid), e = uid_seen(c->euid), s = uid_seen(c->suid);

    if (copy_to_user((void __user *)SC_ARG(params, 0), &r, sizeof(r)) != 0 ||
        copy_to_user((void __user *)SC_ARG(params, 1), &e, sizeof(e)) != 0 ||
        copy_to_user((void __user *)SC_ARG(params, 2), &s, sizeof(s)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** getresgid: getresuid's report of the group IDs. */
long sys_getresgid(isr_params_t *params)
{
    const struct cred *c = current_proc->cred;
    uint32_t r = gid_seen(c->rgid), e = gid_seen(c->egid), s = gid_seen(c->sgid);

    if (copy_to_user((void __user *)SC_ARG(params, 0), &r, sizeof(r)) != 0 ||
        copy_to_user((void __user *)SC_ARG(params, 1), &e, sizeof(e)) != 0 ||
        copy_to_user((void __user *)SC_ARG(params, 2), &s, sizeof(s)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * setgroups (setgroups32 on i686) takes a count and a list of group IDs, at
 * most NGROUPS_MAX, Linux's 65536, as the calling thread's supplementary
 * groups, which a new list holds sorted (`proc_groups_alloc`), as Linux
 * keeps them, so that getgroups gives them back in order. -EINVAL for a
 * longer list, -1 or an ID the user namespace does not map, -EPERM for a caller
 * without CAP_SETGID there (`id_capable`) or one whose namespace denies
 * setgroups or has no group map yet (`ns_may_setgroups`), -EFAULT, or -ENOMEM.
 */
long sys_setgroups(isr_params_t *params)
{
    uint32_t size = USER_LEN32(SC_ARG(params, 0));
    uintptr_t list_ptr = SC_ARG(params, 1);
    struct group_list *list;
    struct cred *c;
    uint32_t i;

    if (size > NGROUPS_MAX) {
        return -EINVAL; /* sized before privilege, the order Linux reports */
    }
    if (!id_capable(CAP_SETGID) || !ns_may_setgroups(proc_userns(current_proc))) {
        return -EPERM;
    }
    list = proc_groups_alloc(size);
    if (!list) {
        return -ENOMEM;
    }
    if (size != 0 &&
        copy_from_user(list->gid, (const void __user *)list_ptr, size * sizeof(uint32_t)) != 0) {
        proc_groups_put(list);
        return -EFAULT;
    }
    for (i = 0; i < size; i++) {
        if (list->gid[i] == SC_ID_KEEP) {
            break; /* -1 is no group, as Linux's gid_valid has it */
        }
    }
    if (i < size || ids_named(list->gid, (int)size, 1) != 0) {
        proc_groups_put(list);
        return -EINVAL;
    }
    c = cred_prepare();
    if (!c) {
        proc_groups_put(list);
        return -ENOMEM;
    }
    proc_groups_sort(list);
    cred_groups_set(c, list);
    cred_commit(c);
    return 0;
}

/**
 * getgroups (getgroups32 on i686) takes a count and a list to fill with the
 * supplementary groups, as the user namespace sees them, and returns their
 * number; a count of 0 returns the number alone, the POSIX sizing idiom.
 * -EINVAL for a negative count or one smaller than the number, -EFAULT.
 */
long sys_getgroups(isr_params_t *params)
{
    const struct cred *c = current_proc->cred;
    uint32_t size = USER_LEN32(SC_ARG(params, 0));
    uintptr_t list_ptr = SC_ARG(params, 1);
    uint32_t i;

    if ((int32_t)size < 0) {
        return -EINVAL; /* the ABI size is signed; a negative is not a count */
    }
    if (size == 0) {
        return (int32_t)c->ngroups;
    }
    if (size < c->ngroups) {
        return -EINVAL;
    }
    for (i = 0; i < c->ngroups; i++) {
        uint32_t g = gid_seen(c->groups[i]);

        if (copy_to_user((void __user *)(list_ptr + i * 4), &g, sizeof(g)) != 0) {
            return -EFAULT;
        }
    }
    return (int32_t)c->ngroups;
}

/* The resources: nine are kept in the record and enforced, and the rest
 * are unlimited. */
#define RLIMIT_FSIZE_RES 1

#define RLIMIT_STACK_RES 3

#define RLIMIT_CORE_RES 4

#define RLIMIT_NPROC_RES 6

#define RLIMIT_NOFILE_RES 7

#define RLIMIT_MEMLOCK_RES 8

#define RLIMIT_AS_RES 9

#define RLIMIT_NICE_RES 13

#define RLIMIT_RTPRIO_RES 14

/* Linux's count of resources; a resource number at or past it is EINVAL. */
#define RLIM_NLIMITS 16u

/** The record's slot for `resource`, or -1 for one that is not kept. */
static int rlimit_slot(uint32_t resource)
{
    switch (resource) {
    case RLIMIT_NPROC_RES:
        return RLIM_NPROC;
    case RLIMIT_NOFILE_RES:
        return RLIM_NOFILE;
    case RLIMIT_AS_RES:
        return RLIM_AS;
    case RLIMIT_STACK_RES:
        return RLIM_STACK;
    case RLIMIT_CORE_RES:
        return RLIM_CORE;
    case RLIMIT_FSIZE_RES:
        return RLIM_FSIZE;
    case RLIMIT_MEMLOCK_RES:
        return RLIM_MEMLOCK;
    case RLIMIT_NICE_RES:
        return RLIM_NICE;
    case RLIMIT_RTPRIO_RES:
        return RLIM_RTPRIO;
    default:
        return -1;
    }
}

/**
 * Give the limit `resource` of `p`'s process as it is in `*was`, and set it to
 * `*set`; either may be NULL. The two are one step under the list lock, as
 * Linux's do_prlimit takes task_lock of the group's leader, so that no other
 * call sets the limit between what `*was` says and `*set`, and a hard limit
 * lowered meanwhile is not raised again by the check of the old one. The new
 * limit goes in the record of each of the process's threads: the soft value at
 * most the hard, the hard raised only with CAP_SYS_RESOURCE and lowered by
 * anyone, and RLIMIT_NOFILE never above `fd_nr_open`, fs.nr_open, as Linux
 * refuses it with EPERM even to root. A limit that is not kept is RLIM_INFINITY
 * in both values, and a new one is accepted and not kept. RLIMIT_NOFILE is the
 * process's own even when it shares its descriptor table with another under
 * CLONE_FILES, since each allocation reads the caller's (`fd_limit`). 0, or
 * -EINVAL and -EPERM as POSIX names them, with `*was` left as it was.
 */
static int rlimit_change(process_t *p, uint32_t resource, const struct proc_rlimit *set,
                         struct proc_rlimit *was)
{
    int slot = rlimit_slot(resource), rc = 0;
    struct proc_rlimit old;
    process_t *t;
    uint32_t flags;

    if (set && set->cur > set->max) {
        return -EINVAL;
    }
    if (set && slot == RLIM_NOFILE && set->max > (unsigned long)fd_nr_open) {
        return -EPERM;
    }
    old.cur = old.max = RLIM_INFINITY;
    if (slot >= 0) {
        flags = tasklist_read_lock();
        old = p->rlim[slot];
        if (set && set->max > old.max && !proc_capable(current_proc, CAP_SYS_RESOURCE)) {
            rc = -EPERM;
        } else if (set) {
            tgroup_for_each(t, p->tg)
            {
                t->rlim[slot] = *set;
            }
        }
        tasklist_read_unlock(flags);
    }
    if (rc == 0 && was) {
        *was = old;
    }
    return rc;
}

/**
 * Find the process `pid` names for a limit call and store it in `*out`: the
 * caller for 0 or its own pid; another process, as Linux's
 * `check_prlimit_permission` allows it, only to a caller of its user
 * namespace whose real uid is each of its three and whose real gid each of
 * its three, so that no user changes the limits of a set-id program it
 * started, or to one with CAP_SYS_RESOURCE in its user namespace. A zombie
 * counts until it is reaped, since its record
 * keeps its limits and its thread group until then, as a Linux zombie keeps
 * its `signal_struct`. Returns 0, with a reference to the process that the
 * caller drops with `proc_ref_put`, -ESRCH for a pid the caller's PID
 * namespace does not show or no record has, or -EPERM.
 */
static int rlimit_target(uint32_t pid, process_t **out)
{
    const struct cred *me = current_proc->cred, *c;
    process_t *p;
    int own;

    *out = NULL;
    if (pid == 0) {
        proc_ref_get(current_proc);
        *out = current_proc;
        return 0;
    }
    p = proc_named_ref(pid);
    if (proc_pid_gone(p)) {
        proc_ref_put(p);
        return -ESRCH;
    }
    rcu_read_lock();
    c = proc_cred(p);
    own = p->pid == current_proc->tgid ||
          (c->userns == me->userns && cred_ids_all(c, me->ruid, me->rgid));
    own = own || ns_capable(current_proc, c->userns, CAP_SYS_RESOURCE);
    rcu_read_unlock();
    if (!own) {
        proc_ref_put(p);
        return -EPERM;
    }
    *out = p;
    return 0;
}

/** getrlimit/ugetrlimit: struct rlimit { unsigned long rlim_cur, rlim_max },
 * the record's own width, with RLIM_INFINITY all ones in either; -EINVAL
 * for a resource of RLIM_NLIMITS or more, then -EFAULT. */
long sys_getrlimit(isr_params_t *params)
{
    uint32_t resource = (uint32_t)SC_ARG(params, 0);
    struct proc_rlimit out;

    if (resource >= RLIM_NLIMITS) {
        return -EINVAL;
    }
    (void)rlimit_change(current_proc, resource, NULL, &out);
    return copy_to_user((void __user *)SC_ARG(params, 1), &out, sizeof(out)) != 0 ? -EFAULT : 0;
}

/* The old getrlimit's largest value, which an unlimited one reads as. */
#define OLD_RLIM_MAX 0x7FFFFFFFul

/**
 * The old getrlimit of i386, number 76: two 32-bit limits, each at most
 * 0x7FFFFFFF, unlimited among them, as Linux's old_getrlimit gives them, on
 * the i686 kernel and for an i386 caller on x86-64. -EINVAL for a resource
 * of RLIM_NLIMITS or more, -EFAULT.
 */
long sys_old_getrlimit(isr_params_t *params)
{
    uint32_t resource = (uint32_t)SC_ARG(params, 0);
    struct proc_rlimit now;
    uint32_t out[2];

    if (resource >= RLIM_NLIMITS) {
        return -EINVAL;
    }
    (void)rlimit_change(current_proc, resource, NULL, &now);
    out[0] = (uint32_t)(now.cur > OLD_RLIM_MAX ? OLD_RLIM_MAX : now.cur);
    out[1] = (uint32_t)(now.max > OLD_RLIM_MAX ? OLD_RLIM_MAX : now.max);
    if (copy_to_user((void __user *)SC_ARG(params, 1), out, sizeof(out)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** setrlimit: limits in the form getrlimit writes, set by `rlimit_change`;
 * -EFAULT, then -EINVAL for a resource of RLIM_NLIMITS or more. */
long sys_setrlimit(isr_params_t *params)
{
    uint32_t resource = (uint32_t)SC_ARG(params, 0);
    struct proc_rlimit in;

    if (copy_from_user(&in, (const void __user *)SC_ARG(params, 1), sizeof(in)) != 0) {
        return -EFAULT;
    }
    if (resource >= RLIM_NLIMITS) {
        return -EINVAL;
    }
    return rlimit_change(current_proc, resource, &in, NULL);
}

/** A 64-bit limit as the record holds it: a value as large as the record's
 * RLIM_INFINITY or larger is no limit, as Linux's `rlim64_is_infinity`
 * reads it, so on i686 a value past 32 bits is kept as no limit. */
static unsigned long rlimit_from64(uint64_t v)
{
    return v >= (uint64_t)RLIM_INFINITY ? RLIM_INFINITY : (unsigned long)v;
}

/** The record's limit as prlimit64 gives it: RLIM_INFINITY as the 64-bit
 * one, all ones. */
static uint64_t rlimit_to64(unsigned long v)
{
    return v == RLIM_INFINITY ? ~(uint64_t)0 : (uint64_t)v;
}

/**
 * prlimit64 takes pid (0 for the caller), resource, new (rlimit64* or NULL) and
 * old (rlimit64* or NULL); a struct rlimit64 is two 64-bit words, cur and max.
 * The old limits are those the new replace (`rlimit_change`), written to the
 * caller once the new are set: a copy that fails leaves the new limits in
 * place, and one refused writes nothing, as on Linux. The copies may sleep, and
 * the target may end while they do, so the new limits are read before the
 * target is looked up, and the old are written after its last use. Returns 0,
 * the error of `rlimit_target`, -EINVAL for a resource of RLIM_NLIMITS or more,
 * the error of `rlimit_change`, or -EFAULT. This is the form musl issues for
 * both.
 */
long sys_prlimit64(isr_params_t *params)
{
    uint32_t pid = (uint32_t)SC_ARG(params, 0);
    uint32_t resource = (uint32_t)SC_ARG(params, 1);
    uintptr_t newp = SC_ARG(params, 2);
    uintptr_t oldp = SC_ARG(params, 3);
    process_t *p;
    struct proc_rlimit set, was;
    uint64_t in[2]; /* cur, max */
    uint64_t out[2];
    int rc;

    if (newp) {
        if (copy_from_user(in, (const void __user *)newp, sizeof(in)) != 0) {
            return -EFAULT;
        }
        set.cur = rlimit_from64(in[0]);
        set.max = rlimit_from64(in[1]);
    }
    rc = rlimit_target(pid, &p);
    if (rc != 0) {
        return rc;
    }
    if (resource >= RLIM_NLIMITS) {
        proc_ref_put(p);
        return -EINVAL;
    }
    rc = rlimit_change(p, resource, newp ? &set : NULL, &was);
    proc_ref_put(p);
    if (rc != 0 || !oldp) {
        return rc;
    }
    out[0] = rlimit_to64(was.cur);
    out[1] = rlimit_to64(was.max);
    return copy_to_user((void __user *)oldp, out, sizeof(out)) != 0 ? -EFAULT : 0;
}

/*
 * The protection bits and flags of mmap, mmap2 and mprotect, Linux's values
 * on i386 and x86-64 alike. The PROT_* bits become VMA permissions
 * (`vm_prot_of`).
 */
#define PROT_READ 0x1

#define PROT_WRITE 0x2

#define PROT_EXEC 0x4

#define PROT_SEM 0x8 /* accepted by mprotect and given no meaning, as on x86 Linux */

#define PROT_GROWSDOWN 0x01000000 /* mprotect: start at the main stack region's start */

#define PROT_GROWSUP 0x02000000 /* mprotect: refused, since no x86 region grows up */

#define MAP_SHARED 0x01

#define MAP_PRIVATE 0x02

#define MAP_SHARED_VALIDATE 0x03

#define MAP_TYPE 0x0F

#define MAP_FIXED 0x10

#define MAP_ANONYMOUS 0x20

#define MAP_32BIT 0x40 /* x86-64: below 2 GiB; i386 has every address so */

/* Where MAP_32BIT looks for room, Linux's 1 GiB to 2 GiB, which leaves the
 * first gigabyte to a program's own image and heap. */
#define MAP_32BIT_LO 0x40000000UL
#define MAP_32BIT_HI 0x80000000UL

#define MAP_LOCKED    0x2000
/* Linux's VM_NORESERVE for the mapping, which overcommit_memory 0 allows */
#define MAP_NORESERVE 0x4000

#define MAP_POPULATE 0x8000

#define MAP_NONBLOCK 0x10000 /* turns MAP_POPULATE off, as on Linux */

#define MAP_FIXED_NOREPLACE 0x100000

/* Round 'v' up to the next page boundary. */
#define PAGE_UP(v) (((v) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))

/** Whether the caller may lock memory at all, Linux's can_do_mlock: its
 * soft RLIMIT_MEMLOCK is above 0, or it holds CAP_IPC_LOCK. */
static int mlock_allowed(void)
{
    return current_proc->rlim[RLIM_MEMLOCK].cur != 0 || proc_capable(current_proc, CAP_IPC_LOCK);
}

/* What `populate_wait` does besides bringing in the pages of locked regions. */
#define POPULATE_ALL  1u /* bring in those of regions that are not locked too */
#define POPULATE_PAST 2u /* go on past a region that failed */

/**
 * Bring in the pages of the regions of [start, end) that are locked, or with
 * POPULATE_ALL of all, but for those locked on fault, as Linux's
 * populate_vma_page_range passes over VM_LOCKONFAULT. It goes region by region,
 * so that a lock over a large reservation walks only what is mapped, as Linux's
 * __mm_populate. A region of memfd_secret fails, since Linux's get_user_pages
 * refuses one with EFAULT. The first failure ends the walk, the regions before
 * it brought in, or with POPULATE_PAST the walk goes on past each, as Linux's
 * mm_populate does for mmap, brk, mremap and mlockall.
 *
 * A page refused memory is asked for again once reclaim has had a turn
 * (`refusal_wait`), as Linux's allocator reclaims before the populate fails,
 * for four seconds at most in which no page came in. The wait is here, with no
 * lock held, and not where the call returns, since the pages that came in stay
 * and all callers but mlock drop the error. Once it was in vain the walk waits
 * for no other, and a page left out comes at its first touch. The caller holds
 * no lock. 0, or the first failure: -ENOMEM for memory, -EFAULT at a region of
 * memfd_secret or a guard page, -EINTR once a SIGKILL is pending, which ends
 * every walk, or -EIO (`vm_populate`).
 */
static int populate_wait(uintptr_t start, uintptr_t end, uint32_t how)
{
    struct mm *mm = current_proc->mm;
    uintptr_t at = start, refused = end;
    uint64_t since = 0;
    int rc = 0, vain = 0;

    while (at < end) {
        const vma_t *r;
        uintptr_t stop, stopped;
        uint32_t prot;
        int got = 0;

        mmap_read_lock(mm);
        r = vm_lower(&mm->vm, at);
        if (!r || r->start >= end) {
            mmap_unlock(mm);
            break;
        }
        if (r->start > at) {
            at = r->start;
        }
        stop = r->end < end ? r->end : end;
        stopped = at;
        prot = r->prot;
        mmap_unlock(mm);
        if (prot & VM_PROT_LOCKONFAULT) {
            got = 0;
        } else if (prot & VM_PROT_SECRET) {
            got = -EFAULT;
        } else if ((how & POPULATE_ALL) || (prot & VM_PROT_LOCKED)) {
            got = vm_populate(at, stop, &stopped);
        }
        if (got == -ENOMEM && !vain && current_proc->call_refused) {
            at = stopped;
            if (at != refused) {
                refused = at;
                since = 0;
            }
            vain = !refusal_wait(&since);
            continue;
        }
        if (got != 0 && rc == 0) {
            rc = got;
        }
        if (got == -EINTR || (got != 0 && !(how & POPULATE_PAST))) {
            break;
        }
        at = stop;
    }
    return rc;
}

/**
 * The change of `sys_brk` to the break `req` of the regions `vm`, under
 * the regions' lock held to write: the break the call returns, with
 * `*populate` set when [*old_top, *new_top) is to be brought in once the
 * lock is let go. The old break has changed nothing; when it is for want of
 * memory the call is marked (`call_refused`), since no other refusal here
 * asks for any.
 */
static long brk_change(vm_space_t *vm, uintptr_t req, uintptr_t *old_top_out,
                       uintptr_t *new_top_out, int *populate)
{
    uintptr_t old_top, new_top;

    if (req < vm->heap_start || req > vm->stack_limit) {
        return (long)vm->brk;
    }

    old_top = PAGE_UP(vm->brk);
    new_top = PAGE_UP(req);
    *old_top_out = old_top;
    *new_top_out = new_top;

    if (new_top > old_top) {
        if (vm_overlaps(vm, old_top, new_top)) {
            return (long)vm->brk;
        }
        if (vm_total(vm) + (new_top - old_top) > current_proc->rlim[RLIM_AS].cur) {
            return (long)vm->brk; /* RLIMIT_AS: brk reports the break unchanged */
        }
        if ((vm->def_prot & VM_PROT_LOCKED) &&
            !mem_lock_room(vm_locked(vm) / PAGE_SIZE, (new_top - old_top) / PAGE_SIZE)) {
            return (long)vm->brk;
        }
        if (commit_check(vm, (new_top - old_top) / PAGE_SIZE, 0) != 0) {
            return (long)vm->brk;
        }
        mm_note_anon(current_proc->mm, old_top, new_top);
        if (vm_insert(vm, old_top, new_top,
                      VM_PROT_READ | VM_PROT_WRITE | VM_PROT_ACCOUNT | vm->def_prot,
                      VM_HEAP) != 0) {
            return (long)vm->brk;
        }
        *populate = (vm->def_prot & VM_PROT_LOCKS) == VM_PROT_LOCKED;
    } else if (new_top < old_top) {
        if (vm_sealed_at(vm, new_top, old_top) < old_top ||
            regions_unmap(current_proc->mm, new_top, old_top) != 0) {
            return (long)vm->brk;
        }
    }

    vm->brk = req;
    return (long)req;
}

/**
 * Set the program break, the heap's top (brk(2)). Its argument is the
 * requested break. Returns the resulting break: the new value on success, or
 * the unchanged current break if the request is below the heap's start or into
 * the stack's growth window, if growing would meet another region or pass
 * RLIMIT_AS, or if there is no room for a region. brk(0) is below the heap's
 * start, so it reads the break. This is the contract musl's allocator relies
 * on when it issues SYS_brk (it compares the return to its request; musl's
 * public brk() never issues the call). The call gives no error, so one that
 * was refused memory for the region waits for it here, with the lock let go,
 * and tries again (`refusal_wait`), as Linux's allocator reclaims before it
 * fails. The heap is the demand-paged range [heap_start, page_up(brk)), which
 * mprotect may have cut into regions of different protection: growing adds a
 * read-write region at the top, which merges with a read-write top piece, and
 * shrinking removes the range above the new top and frees its pages. Under
 * mlockall(MCL_FUTURE) the growth is locked and counts against RLIMIT_MEMLOCK,
 * past which the break stays, and its pages are brought in unless MCL_ONFAULT
 * was given, with a wait for memory (`populate_wait`), as on Linux.
 */
long sys_brk(isr_params_t *params)
{
    uintptr_t req = SC_ARG(params, 0);
    struct mm *mm;
    long rc;
    int populate = 0;
    uintptr_t old_top, new_top;
    uint64_t since = 0;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    do {
        regions_balance();
        mm = regions_begin();
        refusals_forget();
        rc = brk_change(&mm->vm, req, &old_top, &new_top, &populate);
        regions_end(mm);
    } while (rc != (long)req && refusal_wait(&since));
    if (populate) {
        (void)populate_wait(old_top, new_top, POPULATE_PAST);
    }
    return rc;
}

/**
 * Log that the current process ran out of mappings in the call `what`, once
 * per process.
 *
 * `vm.c` uses none of the kernel's globals, so it cannot say which process
 * ran out; here the caller is known. Without the line, a program whose
 * library ran out of mappings looks like a program whose library failed for
 * its own reasons. It is logged once per process, because a program that
 * meets the limit meets it in a loop and a flood of lines would bury the
 * first one. The mark is in the process record, since a pid is reused, and
 * the next process to have that number would go unreported.
 *
 * `vm_reserve` fails both at the limit and when the heap has no node for a
 * region, so the line is said only when the count is within the two regions
 * a change can need of the limit; a failure with room under it was the
 * heap's, which `kheap` reports.
 */
static void vma_exhausted(const char *what)
{
    uint32_t limit = vm_max_map_count > 0 ? (uint32_t)vm_max_map_count : 0;

    if (!current_proc || current_proc->vma_reported || !current_proc->mm ||
        (limit >= 2u && current_proc->mm->vm.count <= limit - 2u)) {
        return;
    }
    current_proc->vma_reported = 1;
    klog(KLOG_WARN, "vm", "%s: pid %d (%s) has used all %d of its mappings", what,
         (int)current_proc->pid, current_proc->comm, vm_max_map_count);
}

/* pkey_alloc's access rights, PKEY_DISABLE_ACCESS and PKEY_DISABLE_WRITE. */
#define PKEY_DISABLE_ACCESS 1u
#define PKEY_DISABLE_WRITE  2u
#define PKEY_ACCESS_MASK    3u

/** Give the key `key` the rights `rights`, of PKEY_ACCESS_MASK, in the
 * calling thread's PKRU, keeping every other key's, as Linux's
 * arch_set_user_pkey_access does. */
static void pkey_rights(int key, uint32_t rights)
{
    uint32_t pkru = fpu_pkru() & ~(PKRU_AD(key) | PKRU_WD(key));

    if (rights & PKEY_DISABLE_ACCESS) {
        pkru |= PKRU_AD(key);
    }
    if (rights & PKEY_DISABLE_WRITE) {
        pkru |= PKRU_WD(key);
    }
    fpu_pkru_set(pkru);
}

/** Allocate the lowest free protection key of `mm`, as Linux's
 * mm_pkey_alloc: the key, or -1 when the keys are off or all sixteen are
 * taken. */
static int pkey_take(struct mm *mm)
{
    int key;

    if (!fpu_pkeys()) {
        return -1;
    }
    for (key = 0; key < FPU_PKEYS; key++) {
        if (!(mm->pkeys & (1u << key))) {
            mm->pkeys |= 1u << key;
            return key;
        }
    }
    return -1;
}

/** Whether a program may name the key `key` of `mm`, as Linux's
 * mm_pkey_is_allocated: one it allocated, or the default key 0 until it
 * frees it, but never the execute-only key; none with the keys off. */
static int pkey_named(const struct mm *mm, int key)
{
    return fpu_pkeys() && key >= 0 && key < FPU_PKEYS && key != mm->pkey_exec &&
           (mm->pkeys & (1u << key)) != 0;
}

/**
 * The key of `mm` for a mapping made execute-only, by mmap or mprotect with
 * PROT_EXEC alone, as Linux's __execute_only_pkey: allocated the first
 * time, and then denied every data access in the calling thread's PKRU,
 * as it is again whenever the thread allows it reads. The pages can then
 * be run and not read. -1 with the keys off or no key free; the mapping
 * then keeps the key it would have had.
 */
static int pkey_exec_only(struct mm *mm)
{
    int key = mm->pkey_exec;

    if (key < 0) {
        key = pkey_take(mm);
        if (key < 0) {
            return -1;
        }
        mm->pkey_exec = key;
    } else if (fpu_pkru() & PKRU_AD(key)) {
        return key;
    }
    pkey_rights(key, PKEY_DISABLE_ACCESS);
    return key;
}

/** The protection key bits of a new mapping of the mmap `prot`: the
 * execute-only key for PROT_EXEC alone where there is one, as Linux's
 * do_mmap takes it, and key 0 otherwise. */
static uint32_t mmap_key(uint32_t prot)
{
    int key = prot == PROT_EXEC ? pkey_exec_only(current_proc->mm) : -1;

    return key > 0 ? (uint32_t)key << VM_PROT_PKEY_SHIFT : 0u;
}

/** The VMA protection of an mmap or mprotect `prot`. Write and execute each
 * grant read, which x86 paging cannot withhold from them, and without
 * PROT_READ the region is marked VM_PROT_NOREAD, as Linux's lacks VM_READ. */
static uint32_t vm_prot_of(uint32_t prot)
{
    uint32_t vmprot =
        (prot & (PROT_WRITE | PROT_EXEC)) && !(prot & PROT_READ) ? VM_PROT_NOREAD : 0u;

    if (prot & PROT_READ) {
        vmprot |= VM_PROT_READ;
    }
    if (prot & PROT_WRITE) {
        vmprot |= VM_PROT_WRITE | VM_PROT_READ;
    }
    if (prot & PROT_EXEC) {
        vmprot |= VM_PROT_EXEC | VM_PROT_READ;
    }
    return vmprot;
}

/** Put in `*path` a copy in the heap of the path /proc/PID/fd would give the
 * current process's descriptor `fd`, whose entry is `e`, for /proc/PID/maps to
 * name the file a region maps, or NULL for none. 0, or -ENOMEM. May sleep in
 * the disk. */
static int32_t fd_path_copy(const fd_entry_t *e, int fd, char **path)
{
    char *buf = kmalloc(VFS_PATH_MAX);
    int n;

    *path = NULL;
    if (!buf) {
        return -ENOMEM;
    }
    n = procfs_object_path(e, buf, VFS_PATH_MAX - 1);
    if (n == 0) {
        n = procfs_readlink_fd((int)current_proc->tgid, fd, buf, VFS_PATH_MAX - 1);
    }
    if (n > 0) {
        *path = kmalloc((uint32_t)n + 1u);
        if (*path) {
            k_memcpy(*path, buf, (uint32_t)n);
            (*path)[n] = '\0';
        } else {
            n = -ENOMEM;
        }
    }
    kfree(buf);
    return n == -ENOMEM ? n : 0;
}

/* How a new mapping is aligned to a 2 MiB huge page, as Linux 6.12's
 * get_unmapped_area aligns it (`mmap_thp_pad`): not at all; by its file
 * offset, for a file whose file system gives `thp_get_unmapped_area`, as
 * ext2 and ext4 do; or as offset 0, for private anonymous memory, which
 * Linux aligns when it has no hint and its length is a multiple of 2 MiB.
 * Shared anonymous memory, tmpfs, /dev/zero and devices are not aligned,
 * as Linux leaves them with tmpfs's huge pages off. */
#define MAP_THP_NONE 0u
#define MAP_THP_FILE 1u
#define MAP_THP_ANON 2u

/* Linux's HPAGE_PMD_SIZE on x86-64, the alignment of MAP_THP_FILE and
 * MAP_THP_ANON. */
#define MAP_THP_SIZE ((uintptr_t)2u << 20)

/* What a new mapping maps, which `mmap_backing` finds: the file or shared
 * memory, NULL for private anonymous memory; the region kind; the file's
 * page at the region's start; the region's protection; and its alignment,
 * a MAP_THP_ value. */
struct map_source {
    struct vm_file *file;
    vm_type_t type;
    uint32_t pgoff;
    uint32_t prot;
    uint32_t thp;
};

/**
 * The rules of a mapping through `e` of a file whose memory is `sh`, when
 * it is a file of memfd_secret: shared alone, else -EINVAL, and never
 * executable, else -EPERM, as Linux's noexec mount of the files answers
 * first; the region gets VM_PROT_SECRET in `src`, and VM_PROT_DONTDUMP as
 * Linux's secretmem_mmap_prepare marks it. 0 or the error; 0 for any other
 * file.
 */
static int32_t mmap_secret(const fd_entry_t *e, struct shmem *sh, int shared,
                           struct map_source *src)
{
    if (!sh || !tmpfs_secret(e->ofd->vnode)) {
        return 0;
    }
    if (src->prot & VM_PROT_EXEC) {
        return -EPERM;
    }
    if (!shared) {
        return -EINVAL;
    }
    src->prot |= VM_PROT_SECRET | VM_PROT_DONTDUMP;
    return 0;
}

/**
 * The marks of the rights mprotect may never give a mapping through `e`,
 * shared or not, as Linux's mmap clears VM_MAYWRITE and VM_MAYEXEC:
 * VM_PROT_NOWRITE for a shared one through a descriptor not open for
 * writing, or whose stores would not reach the file since it is served as
 * a private one (`served` 1), and VM_PROT_NOEXEC for one of a file or a
 * device opened through a noexec mount (`filemap_noexec`).
 */
static uint32_t mmap_never(const fd_entry_t *e, int shared, int served)
{
    uint32_t marks = 0;

    if (shared && (!(e->flags & FD_FLAG_WRITE) || served)) {
        marks |= VM_PROT_NOWRITE;
    }
    if (filemap_noexec(e)) {
        marks |= VM_PROT_NOEXEC;
    }
    return marks;
}

/**
 * What a shared mapping of the protection `*prot`, through the descriptor
 * `e`, may do to the file in memory it shows (`filemap_mapped`), whose pages
 * are `sh`: one sealed against writing is mapped writable by no descriptor,
 * -EPERM, and its mapping to read is never made writable, as Linux's
 * memfd_check_seals_mmap has it. 1 for a mapping that may be written, which
 * is counted (`shmem_map_writable`) and refuses the seal while it lives, and
 * 0 for any other. -EBUSY while the file backs a loop device, which is asked
 * after the count, as `loop_publish` needs.
 */
static int mmap_writable(const fd_entry_t *e, struct shmem *sh, uint32_t *prot)
{
    if (tmpfs_seals(filemap_mapped(e)->ofd->vnode) & (TMPFS_SEAL_WRITE | TMPFS_SEAL_FUTURE_WRITE)) {
        if (*prot & VM_PROT_WRITE) {
            return -EPERM;
        }
        *prot |= VM_PROT_NOWRITE;
    }
    if (*prot & VM_PROT_NOWRITE) {
        return 0;
    }
    if (shmem_map_writable(sh) != 0) {
        return -EPERM; /* sealed since the look */
    }
    if (loop_backs(e->ofd->vmnt, e->ofd->vnode)) {
        shmem_unmap_writable(sh);
        return -EBUSY;
    }
    return 1;
}

/**
 * Make the mapping `mmap_file` has checked, of the file of `e`, shared or not,
 * into `src->file`: of the pages `sh` of a file in memory, `writable` when it
 * is counted as one that may write them (`mmap_writable`), of a file on ext2
 * (`disk`), or of any other. 0; -EBUSY for a
 * mapping whose stores would reach a file on ext2 that backs a loop device, one
 * attached since the look here too, which the making finds under the file's
 * lock; or -ENOMEM, with the count given back.
 */
static int32_t mmap_file_make(const fd_entry_t *e, int shared, struct shmem *sh, int writable,
                              int disk, struct map_source *src)
{
    int stores = shared && disk && (e->flags & FD_FLAG_WRITE);
    int32_t rc = 0;

    if (stores && loop_backs(e->ofd->vmnt, e->ofd->vnode)) {
        rc = -EBUSY;
    } else {
        src->file = !shared ? filemap_private(e, sh, disk)
                    : sh    ? filemap_shared(e, sh, writable)
                    : disk  ? filemap_disk_shared(e)
                            : filemap_new(e);
        if (!src->file) {
            rc = stores && loop_backs(e->ofd->vmnt, e->ofd->vnode) ? -EBUSY : -ENOMEM;
        }
    }
    if (rc != 0 && writable) {
        shmem_unmap_writable(sh);
    }
    return rc;
}

/**
 * The file half of `mmap_backing`: the file the descriptor `e`, number `fd`, is
 * open on, mapped shared or not. A private mapping of it is VM_FILE, and a
 * shared mapping of a file in memory is VM_SHARED, the file's own pages; a
 * descriptor that fails `filemap_check` is not mapped. A shared mapping of a
 * file on ext2 is VM_SHARED too, the file's pages in memory, which its stores
 * are written back from (`filemap_disk_shared`): ext2's inode number names one
 * file for as long as anything holds it, which is what the pages are found by.
 * Private tmpfs and ext2 mappings borrow those same pages until their first
 * store makes a copy. A shared mapping of a tmpfs or ext2 file through a
 * descriptor open for writing fails with EBUSY while the file backs a loop
 * device, as write(2) to the file does. A shared mapping of a file of another
 * disk file system, whose inode numbers follow names, is served as a private
 * one when it is read-only, which reads the same bytes, and fails with ENODEV
 * when it may be written. The rights mprotect may never give the mapping are
 * marked (`mmap_never`). A file of memfd_secret maps as `mmap_secret` says, and
 * a file in memory shared as `mmap_writable` says. The file's path is built at
 * each reading of /proc/PID/maps (`procfs_maps_names`), as Linux's d_path at
 * that read. A file on ext2 is aligned as MAP_THP_FILE, as Linux's ext2 and
 * ext4 align theirs and its overlay does not. A FUSE file that passes through
 * to a backing file maps that file in its place (`fuse_map_backing`), as
 * Linux's `backing_file_mmap` does, keeping the noexec of the FUSE mount. A
 * file of an overlay maps the pages of the file behind it (`filemap_mapped`),
 * and the overlay's mount and the descriptor alone say what the mapping may do.
 */
static int32_t mmap_file(fd_entry_t *e, int shared, struct map_source *src)
{
    const fd_entry_t *mapped;
    struct open_file *via;
    struct shmem *sh;
    int disk, writable = 0;
    int32_t rc = filemap_check(e, shared, src->prot);

    if (rc != 0) {
        return rc;
    }
    via = fuse_map_backing(e);
    if (via) {
        fd_entry_t backing = *e;

        backing.ofd = via;
        src->prot |= mmap_never(e, shared, 0) & VM_PROT_NOEXEC;
        return mmap_file(&backing, shared, src);
    }
    mapped = filemap_mapped(e);
    sh = mapped->ofd->vmnt->type == &vfs_tmpfs_type ? tmpfs_shmem(mapped->ofd->vnode) : NULL;
    rc = mmap_secret(mapped, sh, shared, src);
    if (rc != 0) {
        return rc;
    }
    disk = ext2_drives(mapped->ofd->vmnt->type) ||
           overlay_map_upper(mapped->ofd->vmnt, mapped->ofd->fhandle);
    if (shared && !sh && !disk && (src->prot & VM_PROT_WRITE)) {
        return -ENODEV;
    }
    src->prot |= mmap_never(e, shared, !sh && !disk);
    if (shared && sh && (writable = mmap_writable(e, sh, &src->prot)) < 0) {
        return writable;
    }
    src->type = shared && (sh || disk) ? VM_SHARED : VM_FILE;
    src->thp = ext2_drives(e->ofd->vmnt->type) ? MAP_THP_FILE : MAP_THP_NONE;
    return mmap_file_make(e, shared, sh, writable, disk, src);
}

/**
 * The half of `mmap_backing` for a descriptor `e`, number `fd`, whose object
 * maps itself (`file_ops.mmap`): a region of `len` bytes with the protection
 * and page offset in `src`, VM_SHARED for a shared mapping and VM_FILE for a
 * private one, is given to the operation, which sets its file, kind and
 * protection, and those go into `src`. The region is given the marks of the
 * rights mprotect may never give it first (`mmap_never`). The region the call
 * builds is not in the address space, so its start is 0 and its end the length.
 * The operation takes the locks of its object. The region is named for
 * /proc/PID/maps by the
 * descriptor's link target now, once: every kind of descriptor with its own
 * mmap, a device, an anonymous inode or a file of /sys, has a target that names
 * the object and is the same from every root, so a reader with another root
 * would build the same path; with no room for the path the region has none. The
 * operation's error, or `filemap_check`'s.
 */
static int32_t mmap_object(fd_entry_t *e, int fd, int shared, uintptr_t len, struct map_source *src)
{
    vma_t vma;
    int32_t rc = filemap_check(e, shared, src->prot);

    if (rc != 0) {
        return rc;
    }
    k_memset(&vma, 0, sizeof(vma));
    vma.end = len;
    vma.prot = src->prot | mmap_never(e, shared, 0);
    vma.type = shared ? VM_SHARED : VM_FILE;
    vma.pgoff = src->pgoff;
    rc = e->ops->mmap(e, &vma);
    if (rc != 0) {
        return rc;
    }
    src->file = vma.file;
    src->type = vma.type;
    src->prot = vma.prot;
    src->pgoff = vma.pgoff;
    if (src->file && !src->file->path) {
        rc = fd_path_copy(e, fd, &src->file->path);
    }
    if (rc != 0) {
        vm_file_unmap(src->file);
        src->file = NULL;
    }
    return rc;
}

/** Whether a mapping with mmap's `flags` is charged to the committed
 * memory as Linux charges one: always under overcommit_memory 2, which
 * ignores MAP_NORESERVE, and otherwise without MAP_NORESERVE. */
static int mmap_reserves(uint32_t flags)
{
    return !(flags & MAP_NORESERVE) || vm_overcommit_memory == OVERCOMMIT_NEVER;
}

/**
 * The file or shared memory a new mapping of `len` bytes maps, with the
 * region kind it makes, into `src`, whose protection and page offset the
 * caller set from its arguments: an object that maps itself, a device's or
 * a driver's (`mmap_object`), a mapping of a file (`mmap_file`), shared
 * anonymous memory (VM_SHARED), or NULL for private anonymous memory
 * (VM_ANON). /dev/zero maps as anonymous memory, after the access checks a
 * file's mapping makes (`filemap_access`) and with the marks of the rights
 * mprotect may never give it (`mmap_never`), as Linux's do_mmap checks and
 * clears VM_MAYWRITE and VM_MAYEXEC before /dev/zero's mmap runs.
 * Anonymous memory has its pages from its own first on, so its offset is
 * set to 0, as Linux ignores it. The alignment is MAP_THP_ANON for private
 * anonymous memory but /dev/zero's, `mmap_file`'s for a file, and
 * MAP_THP_NONE for any other. Shared anonymous memory charges its length to
 * the committed memory, or each page as it is touched when the policy
 * takes MAP_NORESERVE (`mmap_reserves`), as Linux's shmem_zero_setup does,
 * and is -ENOMEM when the overcommit policy refuses the charge. The call's
 * hold of the descriptor (`fd_get`) keeps the file. It may sleep.
 */
static int32_t mmap_backing(uint32_t flags, int fd, uintptr_t len, struct map_source *src)
{
    int shared = (flags & MAP_TYPE) != MAP_PRIVATE;
    fd_entry_t *e;
    int32_t rc = 0;

    src->file = NULL;
    src->type = VM_ANON;
    src->thp = MAP_THP_NONE;
    if (!(flags & MAP_ANONYMOUS)) {
        e = fd_get(current_proc->fds, fd);
        if (!e) {
            return -EBADF;
        }
        if (e->ops && e->ops->mmap) {
            return mmap_object(e, fd, shared, len, src);
        }
        if (devfs_rdev(e) != ((1u << 8) | 5u)) { /* /dev/zero, 1:5, maps as anonymous memory */
            return mmap_file(e, shared, src);
        }
        rc = filemap_access(e, shared, src->prot);
        if (rc != 0) {
            return rc;
        }
        src->prot |= mmap_never(e, shared, 0);
    }
    src->pgoff = 0;
    if (shared) {
        src->file = filemap_anon_shared();
        src->type = VM_SHARED;
        if (!src->file) {
            rc = -ENOMEM;
        } else if (!mmap_reserves(flags)) {
            filemap_shmem(src->file)->commit_each = 1;
        } else if ((rc = shmem_commit(filemap_shmem(src->file), (uint32_t)(len / PAGE_SIZE))) !=
                   0) {
            vm_file_unmap(src->file);
            src->file = NULL;
        }
        return rc;
    }
    if (flags & MAP_ANONYMOUS) {
        src->thp = MAP_THP_ANON;
    }
    return 0;
}

/**
 * The end of the calling process's address space, Linux's TASK_SIZE:
 * IA32_TASK_SIZE for an i386 program on x86-64, whose every mapping lies
 * below 4 GiB, and USER_ADDR_MAX for any other.
 */
static uintptr_t task_size(void)
{
#if ELF_IA32
    if (current_proc->mm->compat) {
        return IA32_TASK_SIZE;
    }
#endif
    return USER_ADDR_MAX;
}

/**
 * The highest free range of `vm` that holds `len` bytes, for a mapping
 * without a usable hint, or 0: below the mmap base, down to the bottom of
 * user space whatever the heap's place, as Linux's top-down search goes, and
 * when that has no room, as Linux then falls back to its bottom-up search,
 * over the whole range below the stack's growth window and its guard gap.
 * In an i386 call the mmap base is at most IA32_MMAP_BASE, Linux's
 * mmap_compat_base, and the
 * range ends by IA32_TASK_SIZE, so that the call's 32-bit result holds the
 * address. The search goes below the heap's top: an i386 Wine reserves
 * nearly all that lies above its loader's heap until its program starts.
 */
static uintptr_t mmap_free(vm_space_t *vm, uintptr_t len)
{
    uintptr_t hi = vm->mmap_base;
    uintptr_t end = vm->stack_limit > VM_STACK_GUARD_GAP ? vm->stack_limit - VM_STACK_GUARD_GAP : 0;

#if ELF_IA32
    if (in_compat_syscall()) {
        hi = hi < IA32_MMAP_BASE ? hi : IA32_MMAP_BASE;
        end = end < IA32_TASK_SIZE ? end : IA32_TASK_SIZE;
    }
#endif
    return vm_find_mmap(vm, len, USER_ADDR_MIN, hi, end);
}

/**
 * The padding a search for a new mapping of `len` bytes from `src` at the
 * hint `addr` takes, so that the mapping can then be aligned to a 2 MiB huge
 * page, or 0 for none, as Linux 6.12's `__thp_get_unmapped_area` pads it: in
 * a 64-bit call, MAP_THP_SIZE for a MAP_THP_FILE file when the mapping holds
 * MAP_THP_SIZE bytes from the first boundary of that size at or past its
 * file offset, and for MAP_THP_ANON memory with no hint whose length is a
 * multiple of it. Linux aligns nothing in a 32-bit kernel or call.
 */
static uintptr_t mmap_thp_pad(const struct map_source *src, uintptr_t addr, uintptr_t len)
{
    uintptr_t off, aligned;

    if (sizeof(void *) <= 4u || in_compat_syscall()) {
        return 0;
    }
    if (src->thp == MAP_THP_ANON) {
        return addr == 0 && (len & (MAP_THP_SIZE - 1u)) == 0 ? MAP_THP_SIZE : 0;
    }
    if (src->thp != MAP_THP_FILE) {
        return 0;
    }
    off = (uintptr_t)src->pgoff << PAGE_SHIFT;
    aligned = (off + MAP_THP_SIZE - 1u) & ~(MAP_THP_SIZE - 1u);
    return off + len > aligned && off + len - aligned >= MAP_THP_SIZE ? MAP_THP_SIZE : 0;
}

/**
 * The free range of `len` bytes for a mapping without MAP_FIXED, or 0: the
 * page-aligned hint `addr` when its range is free and ends by `top`, and
 * otherwise the range `mmap_free` finds, or with `low`, for MAP_32BIT, the
 * highest free range from 1 GiB to 2 GiB.
 */
static uintptr_t mmap_search(vm_space_t *vm, uintptr_t addr, uintptr_t len, uintptr_t top, int low)
{
    if (addr != 0 && addr >= USER_ADDR_MIN && len <= top && addr <= top - len &&
        !vm_overlaps(vm, addr, addr + len)) {
        return addr;
    }
    return low ? vm_find_free(vm, len, MAP_32BIT_LO, MAP_32BIT_HI) : mmap_free(vm, len);
}

/**
 * Where a new mapping of `len` bytes from `src` goes, in `*base`: `addr`
 * itself under MAP_FIXED or MAP_FIXED_NOREPLACE, which fails with EEXIST for
 * a range in use and with ENOMEM for one past the address space's end
 * (`task_size`); otherwise the hint rounded down to its page when that range
 * is free below the stack's growth window and guard gap, and without one the
 * range `mmap_free` finds, so the ranges munmap frees are used again.
 * MAP_32BIT in a 64-bit call, as on Linux, rounds the hint up, takes it only
 * when its range ends by 2 GiB, and otherwise takes the highest free range
 * from 1 GiB to 2 GiB; a 32-bit call ignores it, its every address being
 * below 4 GiB.
 *
 * A mapping that `mmap_thp_pad` pads is aligned as Linux 6.12's
 * `__thp_get_unmapped_area` aligns it: the search is for the padded length,
 * and unless it gave the hint as it was passed, the mapping is moved up in
 * the range found to the first address congruent to its file offset modulo
 * 2 MiB, or to the top of the range when the range's start already is, as
 * Linux's top-down layout takes it; with no padded range free, the search
 * is made again for the length alone. Libraries of 2 MiB or more so start
 * on 2 MiB boundaries and leave holes above them as on Linux, which decides
 * where the libraries loaded after them go and whether a library loaded
 * again comes back to its first address.
 *
 * RLIMIT_AS counts the range, less what a fixed mapping replaces. 0, -ENOMEM
 * or -EEXIST. Nothing here sleeps, so the range is still as it was found
 * when the caller inserts the region straight after.
 */
static int32_t mmap_place(vm_space_t *vm, uintptr_t addr, uintptr_t len, uint32_t flags,
                          const struct map_source *src, uintptr_t *base)
{
    unsigned long limit = current_proc->rlim[RLIM_AS].cur;
    uintptr_t top = vm->stack_limit > VM_STACK_GUARD_GAP ? vm->stack_limit - VM_STACK_GUARD_GAP : 0;
    uintptr_t hint = addr;
    uintptr_t pad, sub;
    int low = 0;

    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (addr < USER_ADDR_MIN || len > task_size() || addr > task_size() - len) {
            return -ENOMEM;
        }
        if ((flags & MAP_FIXED_NOREPLACE) && vm_overlaps(vm, addr, addr + len)) {
            return -EEXIST;
        }
        *base = addr;
        return vm_total(vm) - vm_covered(vm, addr, addr + len) + len > limit ? -ENOMEM : 0;
    }
    pad = mmap_thp_pad(src, addr, len);
    if ((flags & MAP_32BIT) && sizeof(void *) > 4u && !in_compat_syscall()) {
        low = 1;
        top = top < MAP_32BIT_HI ? top : MAP_32BIT_HI;
        addr = PAGE_UP(addr);
    }
    addr &= ~(uintptr_t)(PAGE_SIZE - 1);
    *base = 0;
    if (pad != 0 && len <= (uintptr_t)-1 - pad) {
        *base = mmap_search(vm, addr, len + pad, top, low);
        if (*base != 0 && *base != hint) {
            sub = ((src->thp == MAP_THP_FILE ? (uintptr_t)src->pgoff << PAGE_SHIFT : 0u) - *base) &
                  (MAP_THP_SIZE - 1u);
            *base += sub != 0 ? sub : MAP_THP_SIZE;
        }
    }
    if (*base == 0) {
        *base = mmap_search(vm, addr, len, top, low);
    }
    return *base == 0 || vm_total(vm) + len > limit ? -ENOMEM : 0;
}

/**
 * Put the region `src` describes, `len` bytes, where `mmap_place` finds for
 * `addr` and `flags`, replacing what a MAP_FIXED range held, or failing with
 * EPERM when a region of that range is sealed (mseal). The region takes its
 * own reference to the file, and the caller's is put here. `mprot` is mmap's
 * protection, whose PROT_EXEC alone gives the region the execute-only key
 * (`mmap_key`), or 0 for a caller that maps no such region. The regions'
 * lock is held to write across the key's allocation, the placing and the
 * insertion (`regions_begin`), since the keys of the address space are
 * under it too (`pkey_take`). Returns the address, or -errno.
 * Under MAP_FIXED the two entries that a split in the removal and the new
 * region take are reserved before the old mapping is removed, so that a
 * failure leaves the old mapping in place.
 */
static long mmap_install(uintptr_t addr, uintptr_t len, uint32_t flags, uint32_t mprot,
                         struct map_source *src)
{
    struct mm *mm = regions_begin();
    vm_space_t *vm = &mm->vm;
    uintptr_t base = 0;
    int32_t rc = mmap_place(vm, addr, len, flags, src, &base);

    src->prot |= mmap_key(mprot);
    if (rc == 0 && (flags & MAP_FIXED) && vm_sealed_at(vm, base, base + len) < base + len) {
        rc = -EPERM;
    }
    if (rc == 0 && (src->prot & VM_PROT_ACCOUNT)) {
        uintptr_t held = (flags & MAP_FIXED) ? vm_committed_in(vm, base, base + len) : 0;

        rc = commit_check(vm, (len - held) / PAGE_SIZE, 0);
    }
    if (rc == 0 && (flags & MAP_FIXED)) {
        if (vm_reserve(vm, 2) == 0) {
            (void)regions_unmap(mm, base, base + len);
        } else {
            rc = -ENOMEM;
            vma_exhausted("mmap");
        }
    }
    if (rc == 0 && src->type != VM_SHARED) {
        mm_note_anon(mm, base, base + len);
    }
    if (rc == 0 &&
        vm_insert_file(vm, base, base + len, src->prot, src->type, src->file, src->pgoff) != 0) {
        rc = -ENOMEM;
        vma_exhausted("mmap");
    }
    vm_file_unmap(src->file);
    regions_end(mm);
    return rc == 0 ? (long)base : rc;
}

/**
 * The charge mark of a new mapping with mmap's `flags` and the kind and
 * protection in `src`: VM_PROT_NORESERVE for MAP_NORESERVE that the policy
 * takes, as Linux sets VM_NORESERVE (`mmap_reserves`); VM_PROT_ACCOUNT for
 * any other private writable mapping, as Linux's accountable_mapping
 * charges one; or none.
 */
static uint32_t mmap_charge(uint32_t flags, const struct map_source *src)
{
    if (!mmap_reserves(flags)) {
        return VM_PROT_NORESERVE;
    }
    return src->type != VM_SHARED && (src->prot & VM_PROT_WRITE) ? VM_PROT_ACCOUNT : 0u;
}

/** Whether a new mapping of `len` bytes with the VM_PROT_LOCKS bits `locks`
 * keeps the caller's locked pages within its RLIMIT_MEMLOCK
 * (`mem_lock_room`); one that is not locked does. */
static int mmap_lock_room(uint32_t locks, uintptr_t len)
{
    struct mm *mm = current_proc->mm;
    int room;

    if (!(locks & VM_PROT_LOCKED)) {
        return 1;
    }
    mmap_read_lock(mm);
    room = mem_lock_room(vm_locked(&mm->vm) / PAGE_SIZE, len / PAGE_SIZE);
    mmap_unlock(mm);
    return room;
}

/**
 * The core of mmap(2) and mmap2(2): map memory. Its arguments are addr,
 * length, prot, flags, fd and pgoff, the offset in the file in pages, which
 * anonymous memory ignores. The offset and the length in pages must sum to a
 * value an unsigned long holds, as Linux has it, whatever is mapped, and for
 * a file or shared memory, whose pages the kernel numbers in 32 bits, to less
 * than 2^32, which on i686 is the same bound; else EOVERFLOW. Private
 * anonymous memory on x86-64 has only the first bound. Returns the mapped
 * base address, or -errno.
 *
 * What is mapped is `mmap_backing`'s: anonymous memory, private or shared, a
 * file, private or shared, or an object that maps itself, such as /dev/mem;
 * where it goes is `mmap_place`'s. The backing is found first, since
 * finding it may sleep, and the place after, so
 * that nothing sleeps between the checks on the range and the insertion: a
 * thread sharing the address space cannot map the range meanwhile, and
 * MAP_FIXED_NOREPLACE cannot replace what it put there. MAP_FIXED replaces
 * whatever the range held. Pages are backed on first touch: zeroed, read from
 * the file, or the shared page itself; with MAP_POPULATE, unless
 * MAP_NONBLOCK is given too, or with MAP_LOCKED, they are backed before the
 * call returns, waiting for memory (`populate_wait`); a device's pages
 * are always backed on first touch.
 *
 * A mapping with PROT_EXEC alone takes the execute-only protection key, which
 * the calling thread may run and not read, where the keys are on
 * (`pkey_exec_only`); any other has key 0.
 *
 * MAP_LOCKED locks the mapping, as mlock does, and so does mlockall's
 * MCL_FUTURE, with its MCL_ONFAULT; a device's mapping is never locked.
 * MAP_LOCKED is EPERM for a process without privilege whose RLIMIT_MEMLOCK
 * is 0, and a locked mapping that would take the locked pages past the
 * limit is EAGAIN, as on Linux, which counts the new length whatever a
 * MAP_FIXED range replaces.
 */
long ksys_mmap_pgoff(uintptr_t addr, uintptr_t length, uint32_t prot, uint32_t flags, int fd,
                     unsigned long pgoff)
{
    struct map_source src;
    uintptr_t len;
    uint32_t locks;
    int32_t rc;
    long base;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    if (length == 0 || (prot & ~(uint32_t)(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0) {
        return -EINVAL;
    }
    if ((flags & MAP_TYPE) != MAP_SHARED && (flags & MAP_TYPE) != MAP_PRIVATE &&
        (flags & MAP_TYPE) != MAP_SHARED_VALIDATE) {
        return -EINVAL;
    }
    if (length > task_size() - USER_ADDR_MIN) {
        return -ENOMEM;
    }
    len = PAGE_UP(length);
    if ((flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && (addr & (PAGE_SIZE - 1)) != 0) {
        return -EINVAL;
    }
    if (pgoff + len / PAGE_SIZE < pgoff ||
        (((flags & MAP_TYPE) != MAP_PRIVATE || !(flags & MAP_ANONYMOUS)) &&
         pgoff + len / PAGE_SIZE > 0xFFFFFFFFul)) {
        return -EOVERFLOW;
    }
    locks = current_proc->mm->vm.def_prot;
    if (flags & MAP_LOCKED) {
        if (!mlock_allowed()) {
            return -EPERM;
        }
        locks = VM_PROT_LOCKED;
    }
    if (!mmap_lock_room(locks, len)) {
        return -EAGAIN;
    }
    regions_balance();
    src.prot = vm_prot_of(prot);
    src.pgoff = (uint32_t)pgoff;
    rc = mmap_backing(flags, fd, len, &src);
    if (rc != 0) {
        return rc;
    }
    if (!(src.prot & VM_PROT_IO)) {
        src.prot |= locks;
    }
    src.prot |= mmap_charge(flags, &src);
    base = mmap_install(addr, len, flags, prot, &src);
    if ((unsigned long)base < (unsigned long)-4095L &&
        ((locks & VM_PROT_LOCKS) == VM_PROT_LOCKED ||
         (flags & (MAP_POPULATE | MAP_NONBLOCK)) == MAP_POPULATE)) {
        (void)populate_wait((uintptr_t)base, (uintptr_t)base + len, POPULATE_ALL | POPULATE_PAST);
    }
    return base;
}

/** mmap2(2), on i686: addr, length, prot, flags, fd and the offset in pages. */
long sys_mmap2(isr_params_t *params)
{
    return ksys_mmap_pgoff(SC_ARG(params, 0), SC_ARG(params, 1), (uint32_t)SC_ARG(params, 2),
                           (uint32_t)SC_ARG(params, 3), (int)SC_ARG(params, 4), SC_ARG(params, 5));
}

/** mmap(2), on x86-64: mmap2's arguments with the offset in bytes, a multiple
 * of the page, or EINVAL. */
long sys_mmap(isr_params_t *params)
{
    if (SC_ARG(params, 5) & (PAGE_SIZE - 1u)) {
        return -EINVAL;
    }
    return ksys_mmap_pgoff(SC_ARG(params, 0), SC_ARG(params, 1), (uint32_t)SC_ARG(params, 2),
                           (uint32_t)SC_ARG(params, 3), (int)SC_ARG(params, 4),
                           SC_ARG(params, 5) >> PAGE_SHIFT);
}

/** The segment is mapped as a shared mapping of its tmpfs file, through a
 * descriptor made here and open for reading and writing; `access` limits the
 * region instead. */
long mmap_shm(struct open_file *ofd, uintptr_t addr, uintptr_t len, uint32_t access, int place,
              char *path)
{
    static const uint32_t places[] = {0, MAP_FIXED_NOREPLACE, MAP_FIXED};
    uint32_t prot = PROT_READ | ((access & SHM_MAP_WRITE) ? PROT_WRITE : 0u) |
                    ((access & SHM_MAP_EXEC) ? PROT_EXEC : 0u);
    struct map_source src;
    fd_entry_t e;
    uint32_t locks;
    int writable;
    long base;

    if (!current_proc || !current_proc->mm) {
        kfree(path);
        return -ESRCH;
    }
    locks = current_proc->mm->vm.def_prot;
    if (!mmap_lock_room(locks, PAGE_UP(len))) {
        kfree(path);
        return -EAGAIN;
    }
    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_FILE;
    e.ofd = ofd;
    e.flags = FD_FLAG_READ | FD_FLAG_WRITE;
    src.prot = vm_prot_of(prot) | ((prot & PROT_WRITE) ? 0u : VM_PROT_NOWRITE) | locks;
    src.pgoff = 0;
    src.type = VM_SHARED;
    src.thp = MAP_THP_NONE;
    writable = !(src.prot & VM_PROT_NOWRITE);
    if (writable && shmem_map_writable(tmpfs_shmem(ofd->vnode)) != 0) {
        kfree(path);
        return -EACCES; /* no seal is ever added to a segment */
    }
    src.file = filemap_shared(&e, tmpfs_shmem(ofd->vnode), writable);
    if (!src.file) {
        if (writable) {
            shmem_unmap_writable(tmpfs_shmem(ofd->vnode));
        }
        kfree(path);
        return -ENOMEM;
    }
    src.file->path = path;
    mem_balance();
    base = mmap_install(addr, PAGE_UP(len), places[place], 0, &src);
    if ((unsigned long)base < (unsigned long)-4095L && (locks & VM_PROT_LOCKS) == VM_PROT_LOCKED) {
        (void)populate_wait((uintptr_t)base, (uintptr_t)base + PAGE_UP(len), POPULATE_PAST);
    }
    return base;
}

long mmap_device(uintptr_t len, uint32_t prot, int32_t (*map)(vma_t *vma, void *arg), void *arg)
{
    struct map_source src;
    vma_t vma;
    int32_t rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    if (len == 0 || len > task_size()) {
        return len == 0 ? -EINVAL : -ENOMEM;
    }
    k_memset(&vma, 0, sizeof(vma));
    vma.end = PAGE_UP(len);
    vma.prot = prot;
    vma.type = VM_SHARED;
    rc = map(&vma, arg);
    if (rc != 0) {
        return rc;
    }
    src.file = vma.file;
    src.type = vma.type;
    src.prot = vma.prot;
    src.pgoff = vma.pgoff;
    src.thp = MAP_THP_NONE;
    mem_balance();
    return mmap_install(0, PAGE_UP(len), MAP_SHARED, 0, &src);
}

/** The unmap of `munmap_shm` in the regions `vm`, whose lock the caller
 * holds to write. */
static int32_t munmap_shm_locked(vm_space_t *vm, uintptr_t addr, const struct shmem *sh,
                                 size_t size)
{
    vma_t *r = vm_find(vm, addr);
    uintptr_t end = addr;
    int32_t rc = -EPERM;

    if (!r || r->start != addr || r->pgoff != 0 || filemap_shmem(r->file) != sh) {
        return -EINVAL;
    }
    while (r && r->start == end && filemap_shmem(r->file) == sh && end - addr < PAGE_UP(size)) {
        end = r->end;
        r = vm_find(vm, end);
    }
    while (addr < end) {
        uintptr_t next = vm_find(vm, addr)->end;

        if (vm_find(vm, addr)->prot & VM_PROT_SEALED) {
            addr = next; /* kept, as Linux's shmdt ignores the unmap's EPERM */
            continue;
        }
        if (regions_unmap(current_proc->mm, addr, next) != 0) {
            vma_exhausted("shmdt");
            rc = rc == 0 ? 0 : -ENOMEM; /* 0 once a region went */
            break;
        }
        rc = 0;
        addr = next;
    }
    return rc;
}

int32_t munmap_shm(uintptr_t addr, const struct shmem *sh, size_t size)
{
    struct mm *mm = regions_begin();
    int32_t rc = munmap_shm_locked(&mm->vm, addr, sh, size);

    regions_end(mm);
    return rc;
}

/* One count of a segment's attachments at a time, since each space has room
 * for the mark of one walk. */
static struct mutex shm_walk_lock = {0,
                                     -1,
                                     0,
                                     {0}
#ifdef RACH2_LOCKDEP
                                     ,
                                     LOCKDEP_MAP_STATIC("shm_walk")
#endif
};

/**
 * Count each address space once, however many threads share it
 * (`struct space_walk`). The caller holds the segment. A segment with no file
 * mappings has no attachments. The count is of a moment for each space alone:
 * one that attaches or detaches while the walk is elsewhere is counted as it
 * was or as it is.
 */
uint32_t shm_attaches(const struct shmem *sh)
{
    static uint32_t walks;
    struct space_walk w;
    struct mm *mm;
    uint32_t n = 0;
    const vma_t *r;

    if (sh->maps == 0) {
        return 0;
    }
    mutex_lock(&shm_walk_lock);
    walks = SPACE_MARK_NEXT(walks);
    space_walk_begin(&w, offsetof(struct mm, shm_walk), walks, mm_put_async);
    while ((mm = space_walk_next(&w)) != NULL) {
        mmap_read_lock(mm);
        for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
            n += r->pgoff == 0 && filemap_shmem(r->file) == sh;
        }
        mmap_unlock(mm);
    }
    mutex_unlock(&shm_walk_lock);
    return n;
}

/**
 * Unmap a range (munmap(2)). Its arguments are addr (page-aligned) and
 * length. Drops the VMA bookkeeping (trimming or splitting partial overlaps)
 * and frees the backing frames; unmapping never-faulted or never-mapped pages
 * is a no-op, as on Linux. Returns 0; -EINVAL for a zero length, an unaligned
 * address, or a range that leaves user space or wraps, which is judged before
 * the end is rounded up so that the rounding cannot wrap to a smaller end;
 * -EPERM, with nothing unmapped, when a region of the range is sealed
 * (mseal); -ENOMEM when a split finds no room for its region.
 */
long sys_munmap(isr_params_t *params)
{
    uintptr_t addr = SC_ARG(params, 0);
    uintptr_t length = SC_ARG(params, 1);
    struct mm *mm;
    vm_space_t *vm;
    uintptr_t start, end;
    long rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    vm = &current_proc->mm->vm;

    if (length == 0 || (addr & (PAGE_SIZE - 1)) != 0) {
        return -EINVAL;
    }
    if (addr >= task_size() || length > task_size() - addr) {
        return -EINVAL;
    }

    start = addr;
    end = PAGE_UP(addr + length);

    mm = regions_begin();
    rc = 0;
    if (vm_sealed_at(vm, start, end) < end) {
        rc = -EPERM;
    } else if (regions_unmap(mm, start, end) != 0) {
        vma_exhausted("munmap");
        rc = -ENOMEM;
    }
    regions_end(mm);
    return rc;
}

/** Bring the resident pages of [start, end) to their regions' protection,
 * `prot` where no region holds them, region by region, so that a shared
 * region's pages stay shared, a page whose file counts its stores gains
 * write access only at its write fault, and each page takes its region's
 * key. */
static void protect_resident(uintptr_t start, uintptr_t end, uint32_t prot)
{
    while (start < end) {
        vma_t *r = vm_find(&current_proc->mm->vm, start);
        uintptr_t stop = (r && r->end < end) ? r->end : end;
        uint32_t shared = 0;

        if (r && r->type == VM_SHARED) {
            shared = VM_PROT_SHARED | (r->file && r->file->mkwrite ? VM_PROT_MKWRITE : 0u);
        }
        paging_protect_range(_curr_dir, start, stop, r ? r->prot | shared : prot);
        start = stop;
    }
}

/** The checks of `mprotect_key` before it looks at the regions, in Linux's
 * order, of the `prot` it was given, PROT_GROWSDOWN or PROT_GROWSUP among
 * its bits: 1 to go on, 0 for an empty range, or -errno. */
static long mprotect_refused(const struct mm *mm, uintptr_t addr, uintptr_t length, uint32_t prot,
                             int key)
{
    if ((prot & (PROT_GROWSDOWN | PROT_GROWSUP)) == (PROT_GROWSDOWN | PROT_GROWSUP)) {
        return -EINVAL;
    }
    if ((addr & (PAGE_SIZE - 1)) != 0) {
        return -EINVAL;
    }
    if (length == 0) {
        return 0;
    }
    if (PAGE_UP(length) == 0 || addr + PAGE_UP(length) <= addr) {
        return -ENOMEM;
    }
    if ((prot & ~(uint32_t)(PROT_READ | PROT_WRITE | PROT_EXEC | PROT_SEM | PROT_GROWSDOWN |
                            PROT_GROWSUP)) != 0 ||
        (key != -1 && !pkey_named(mm, key))) {
        return -EINVAL;
    }
    if (addr < USER_ADDR_MIN || addr >= task_size() || length > task_size() - addr) {
        return -ENOMEM;
    }
    return 1;
}

/**
 * Where mprotect's change of [addr, stop) to the access bits `prot` stops
 * for the overcommit policy: the start, `addr` at the least, of the first
 * region that the change charges (`vm_protect_charges`) and whose charge
 * the policy refuses beside those of the regions before it, with `*why` -1,
 * as Linux's mprotect_fixup answers ENOMEM for that region after it changed
 * those before; `stop` when every charge fits.
 */
static uintptr_t mprotect_commit_stop(const vm_space_t *vm, uintptr_t addr, uintptr_t stop,
                                      uint32_t prot, int *why)
{
    uintptr_t pending = 0;
    const vma_t *r;

    for (r = vm_lower(vm, addr); r && r->start < stop; r = vm_next(r)) {
        uintptr_t s = r->start > addr ? r->start : addr;
        uintptr_t e = r->end < stop ? r->end : stop;

        if (!vm_protect_charges(r, prot)) {
            continue;
        }
        if (commit_check(vm, (e - s) / PAGE_SIZE, (long)(pending / PAGE_SIZE)) != 0) {
            *why = -1;
            return s;
        }
        pending += e - s;
    }
    return stop;
}

/**
 * Change the protection of a range under the protection key `key`, or -1
 * for mprotect's: the core of mprotect(2) and pkey_mprotect(2). Its
 * arguments are addr (page aligned), length and prot. The checks run in
 * Linux's order: EINVAL for PROT_GROWSDOWN and PROT_GROWSUP together, for
 * an unaligned address, 0 for an empty range, ENOMEM for one that wraps,
 * EINVAL for an unknown protection bit or a key the caller may not name
 * (`pkey_named`), and ENOMEM when no region meets the range or the first
 * begins above it. PROT_GROWSDOWN moves the start down to that of the
 * first region, which must be the main stack (EINVAL otherwise), as
 * glibc's _dl_make_stack_executable asks; PROT_GROWSUP is EINVAL, since no
 * x86 region grows up. PROT_SEM is accepted and means nothing.
 *
 * The regions then change one after another, as Linux's do, and the first
 * that cannot stops the call (`vm_protect_stop`): ENOMEM at a page that no
 * region holds; EACCES for write asked of a shared mapping that may never
 * be written (the VM_PROT_NOWRITE `mmap_file` and `mmap_shm` give) or for
 * execute asked of a mapping of memfd_secret or of a file on a noexec mount
 * (VM_PROT_NOEXEC); EPERM at a sealed region
 * (mseal). The regions and resident pages before the stop keep the new
 * protection, and their notifiers run, before the error is returned; a
 * split with no room for its region is ENOMEM with nothing changed. The
 * regions take the new protection first and the resident pages after, so
 * a fault in between reads the protection the call is setting.
 *
 * The regions take `key`; with -1, PROT_EXEC alone takes the execute-only
 * key where the keys are on (`pkey_exec_only`), once the range is known to
 * begin in a region, any other protection moves a region of that key back
 * to key 0, and every other region keeps its own, as Linux's
 * arch_override_mprotect_pkey chooses. The caller holds the regions' lock
 * to write.
 */
static long mprotect_key_locked(isr_params_t *params, int key)
{
    uintptr_t addr = SC_ARG(params, 0);
    uintptr_t length = SC_ARG(params, 1);
    uint32_t prot = (uint32_t)SC_ARG(params, 2);
    uint32_t grows = prot & (PROT_GROWSDOWN | PROT_GROWSUP);
    uintptr_t end, stop;
    const vma_t *first;
    uint32_t vmprot;
    int exec_key = -1;
    struct mm *mm;
    long rc;
    int why;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mm = current_proc->mm;
    rc = mprotect_refused(mm, addr, length, prot, key);
    if (rc <= 0) {
        return rc;
    }
    prot &= ~grows;
    end = PAGE_UP(addr + length);
    first = vm_lower(&mm->vm, addr);
    if (!first || first->start >= end) {
        return -ENOMEM;
    }
    if (grows == PROT_GROWSDOWN) {
        addr = first->start;
        if (first->type != VM_STACK) {
            return -EINVAL;
        }
    } else if (first->start > addr) {
        return -ENOMEM;
    } else if (grows == PROT_GROWSUP) {
        return -EINVAL;
    }
    vmprot = vm_prot_of(prot);
    if (key == -1 && prot == PROT_EXEC) {
        int xo = pkey_exec_only(mm);

        key = xo > 0 ? xo : -1;
    } else if (key == -1) {
        exec_key = mm->pkey_exec;
    }
    stop = vm_protect_stop(&mm->vm, addr, end, vmprot, &why);
    stop = mprotect_commit_stop(&mm->vm, addr, stop, vmprot, &why);
    mm_note_anon(mm, addr, stop);
    rc = vm_protect_key(&mm->vm, addr, stop, vmprot, key, exec_key);
    if (rc != 0) {
        vma_exhausted("mprotect");
        return -ENOMEM;
    }
    if (stop > addr) {
        mmn_notify(mm, MMN_PROTECT, addr, stop);
        protect_resident(addr, stop, vmprot);
    }
    return why == -1 ? -ENOMEM : why == -3 ? -EACCES : why == -4 ? -EPERM : 0;
}

/** `mprotect_key_locked` under the regions' lock held to write
 * (`regions_begin`). */
static long mprotect_key(isr_params_t *params, int key)
{
    struct mm *mm;
    long rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mm = regions_begin();
    rc = mprotect_key_locked(params, key);
    regions_end(mm);
    return rc;
}

/** Change the protection of a range (mprotect(2)): `mprotect_key` with no
 * key named. */
long sys_mprotect(isr_params_t *params)
{
    return mprotect_key(params, -1);
}

#define MREMAP_MAYMOVE   1
#define MREMAP_FIXED     2
#define MREMAP_DONTUNMAP 4

/** Give [addr, addr + len), which lies in the region `r`, a region at `to`
 * of `new_len` bytes, moving the resident pages and the guard pages there
 * (`vm_guard_copy`). Returns `to`, or -ENOMEM with no room for the regions,
 * the guards or a page table. The file the region
 * maps, its policy and its anonymous identity, which the new region keeps as
 * Linux's copy_vma keeps them, are held across the move, which removes the
 * old region's holds before the new region takes its own. Anonymous memory
 * with no identity takes the page number of `to`, as copy_vma gives it to
 * an anonymous region not yet faulted. */
static long remap_move(vm_space_t *vm, vma_t *r, uintptr_t addr, uintptr_t len, uintptr_t to,
                       uintptr_t new_len)
{
    vma_t like;
    uint32_t pgoff;
    uintptr_t moved = len < new_len ? len : new_len;
    int rc;

    mm_note_anon(current_proc->mm, addr, addr + len);
    pgoff = r->file || r->anon ? r->pgoff + (uint32_t)((addr - r->start) / PAGE_SIZE)
                               : (uint32_t)(to / PAGE_SIZE);
    like = *r;
    if (vm_reserve(vm, 3) != 0) {
        vma_exhausted("mremap");
        return -ENOMEM;
    }
    if (vm_guard_copy(vm, addr, moved, to) != 0) {
        return -ENOMEM;
    }
    if (paging_move_range(current_proc->mm, addr, to, moved) != 0) {
        (void)vm_guard_set(vm, to, to + moved, 0);
        return -ENOMEM;
    }
    mmn_notify(current_proc->mm, MMN_UNMAP, addr, addr + len);
    vm_file_map(like.file);
    (void)vm_policy_get(like.policy);
    (void)vm_detach(vm, addr, addr + len);
    unmap_user_range(current_proc->mm, addr, addr + len);
    vm_release_detached(vm);
    mm_note_anon(current_proc->mm, to, to + new_len);
    rc = vm_insert_like(vm, to, to + new_len, &like, pgoff);
    if (rc != 0) {
        (void)vm_guard_set(vm, to, to + moved, 0);
        unmap_user_range_as(current_proc->mm, to, to + moved, &like);
    }
    vm_file_unmap(like.file);
    vm_policy_put(like.policy);
    return rc != 0 ? -ENOMEM : (long)to;
}

/**
 * mremap with MREMAP_FIXED: give [addr, addr + old_len), which lies in one
 * region, the range [to, to + new_len), whatever was mapped there going
 * first. EINVAL for a new address not page-aligned, outside user space or
 * overlapping the old range; ENOMEM with no room for the regions, or past
 * RLIMIT_AS, which counts what the move leaves: every region but the old
 * range and what the destination held, and the new range. The two ranges
 * do not overlap and the old one is mapped whole, so the subtraction cannot
 * wrap. The destination's removal does not sleep, so the old range is still
 * in its region when the move starts.
 */
static long remap_fixed(vm_space_t *vm, uintptr_t addr, uintptr_t old_len, uintptr_t to,
                        uintptr_t new_len)
{
    unsigned long limit = current_proc->rlim[RLIM_AS].cur;
    uintptr_t rest;

    if ((to & (PAGE_SIZE - 1)) != 0 || to < USER_ADDR_MIN || to > task_size() - new_len ||
        (to < addr + old_len && addr < to + new_len)) {
        return -EINVAL;
    }
    if (vm_sealed_at(vm, to, to + new_len) < to + new_len) {
        return -EPERM;
    }
    rest = vm_total(vm) - vm_covered(vm, to, to + new_len) - old_len;
    if (new_len > limit || rest > limit - new_len) {
        return -ENOMEM;
    }
    if (vm_reserve(vm, 4) != 0) {
        vma_exhausted("mremap");
        return -ENOMEM;
    }
    (void)regions_unmap(current_proc->mm, to, to + new_len);
    return remap_move(vm, vm_find(vm, addr), addr, old_len, to, new_len);
}

/**
 * Whether mremap's arguments name ranges it can work on: a page-aligned
 * address and two lengths that are not zero, flags it knows with
 * MREMAP_FIXED only beside MREMAP_MAYMOVE, an old range that ends inside
 * the caller's address space (`task_size`) and a new length that fits in
 * it. The lengths are judged as
 * they are given, before they are rounded up to pages, so that neither
 * range can wrap past the end of the address space: with an old length
 * near 4 GiB the old range would seem to end below its start, and a fixed
 * move onto its own address would remove its source.
 */
static int remap_args_valid(uintptr_t addr, uintptr_t old_len, uintptr_t new_len, uint32_t flags)
{
    return (addr & (PAGE_SIZE - 1)) == 0 && old_len != 0 && new_len != 0 &&
           (flags & ~(uint32_t)(MREMAP_MAYMOVE | MREMAP_FIXED)) == 0 &&
           (!(flags & MREMAP_FIXED) || (flags & MREMAP_MAYMOVE)) && addr <= task_size() &&
           old_len <= task_size() - addr && new_len <= task_size() - USER_ADDR_MIN;
}

/**
 * The change `sys_mremap` makes once its arguments are checked: give
 * [addr, addr + old_len), which lies in the region `r`, `new_len` bytes, at
 * `to` under MREMAP_FIXED, in place when it shrinks or the range after it
 * is free, and elsewhere under MREMAP_MAYMOVE. Returns the mapping's
 * address, or -ENOMEM. The caller reaps the files the change let go.
 */
static long remap_resize(vma_t *r, uintptr_t addr, uintptr_t old_len, uintptr_t new_len,
                         uint32_t flags, uintptr_t to)
{
    vm_space_t *vm = &current_proc->mm->vm;

    if (flags & MREMAP_FIXED) {
        return remap_fixed(vm, addr, old_len, to, new_len);
    }
    if (new_len <= old_len) {
        if (regions_unmap(current_proc->mm, addr + new_len, addr + old_len) != 0) {
            vma_exhausted("mremap");
            return -ENOMEM;
        }
        return (long)addr;
    }
    if (vm_total(vm) + (new_len - old_len) > current_proc->rlim[RLIM_AS].cur) {
        return -ENOMEM;
    }
    if (addr + old_len == r->end && addr <= task_size() - new_len &&
        addr + new_len <= vm->stack_limit && !vm_overlaps(vm, addr + old_len, addr + new_len)) {
        mm_note_anon(current_proc->mm, addr, addr + new_len);
        if (vm_insert_like(vm, addr + old_len, addr + new_len, r,
                           r->pgoff + (uint32_t)((addr + old_len - r->start) / PAGE_SIZE)) != 0) {
            vma_exhausted("mremap");
            return -ENOMEM;
        }
        return (long)addr;
    }
    if (!(flags & MREMAP_MAYMOVE)) {
        return -ENOMEM;
    }
    to = mmap_free(vm, new_len);
    if (to == 0) {
        return -ENOMEM;
    }
    return remap_move(vm, r, addr, old_len, to, new_len);
}

/** The change of `sys_mremap` in the regions `vm`, under their lock held
 * to write: the call's answer, with `*populate` set when the grown part of
 * a locked region is to be brought in once the lock is let go. */
static long mremap_locked(isr_params_t *params, vm_space_t *vm, int *populate)
{
    uintptr_t addr = SC_ARG(params, 0);
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    uintptr_t to = SC_ARG(params, 4);
    uintptr_t old_len, new_len;
    vma_t *r;
    int locked;
    long rc;

    if (!remap_args_valid(addr, SC_ARG(params, 1), SC_ARG(params, 2), flags)) {
        return -EINVAL;
    }
    old_len = PAGE_UP(SC_ARG(params, 1));
    new_len = PAGE_UP(SC_ARG(params, 2));
    r = vm_find(vm, addr);
    if (!r) {
        return -EFAULT;
    }
    if (r->prot & VM_PROT_SEALED) {
        return -EPERM;
    }
    if (addr + old_len > r->end) {
        return -EFAULT;
    }
    if (r->file && new_len / PAGE_SIZE > 0xFFFFFFFFu - (r->pgoff + (addr - r->start) / PAGE_SIZE)) {
        return -EINVAL;
    }
    if ((r->prot & VM_PROT_IO) && new_len > old_len) {
        return -EFAULT; /* device memory does not grow, as Linux's VM_DONTEXPAND */
    }
    locked = (r->prot & VM_PROT_LOCKS) == VM_PROT_LOCKED;
    if ((r->prot & VM_PROT_LOCKED) && new_len > old_len &&
        !mem_lock_room(vm_locked(vm) / PAGE_SIZE, (new_len - old_len) / PAGE_SIZE)) {
        return -EAGAIN;
    }
    if ((r->prot & VM_PROT_ACCOUNT) && new_len > old_len &&
        commit_check(vm, (new_len - old_len) / PAGE_SIZE, 0) != 0) {
        return -ENOMEM;
    }
    rc = remap_resize(r, addr, old_len, new_len, flags, to);
    *populate = locked && new_len > old_len;
    return rc;
}

/**
 * Resize a mapping, or move it (mremap(2)). Its arguments are old address, old
 * length, new length, flags and new address with MREMAP_FIXED. The old range
 * must lie in one region. With MREMAP_FIXED the mapping moves, pages and all,
 * to the new address, whatever was there going first (`remap_fixed`). Otherwise
 * a shrink cuts its end, and a growth takes the range after it when that is
 * free, or with MREMAP_MAYMOVE moves the whole mapping to a free range of the
 * new length. Returns the mapping's address, or -errno: EINVAL for arguments
 * that fail `remap_args_valid`, and for a mapping of a file whose last page at
 * the new length would not fit in 32 bits; EFAULT for a range not in one
 * region, or for a growth of device memory; EPERM when the region at the old
 * address is sealed (mseal), or under MREMAP_FIXED a region of the new range
 * is; ENOMEM when it cannot grow in place and may not move, when no range is
 * free, or past RLIMIT_AS; EAGAIN when the growth of a locked mapping would
 * take the locked pages past RLIMIT_MEMLOCK. The growth of a locked mapping is
 * locked and brought in, with a wait for memory (`populate_wait`), unless it
 * was locked on fault, as on Linux.
 * MREMAP_DONTUNMAP is not implemented, and is EINVAL.
 */
long sys_mremap(isr_params_t *params)
{
    uintptr_t old_len = PAGE_UP(SC_ARG(params, 1));
    uintptr_t new_len = PAGE_UP(SC_ARG(params, 2));
    struct mm *mm;
    int populate = 0;
    long rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mm = regions_begin();
    rc = mremap_locked(params, &mm->vm, &populate);
    regions_end(mm);
    if (populate && (unsigned long)rc < (unsigned long)-4095L) {
        (void)populate_wait((uintptr_t)rc + old_len, (uintptr_t)rc + new_len, POPULATE_PAST);
    }
    return rc;
}

#define MADV_NORMAL          0
#define MADV_RANDOM          1
#define MADV_SEQUENTIAL      2
#define MADV_DONTNEED        4
#define MADV_FREE            8
#define MADV_HUGEPAGE        14
#define MADV_NOHUGEPAGE      15
#define MADV_REMOVE          9
#define MADV_DONTFORK        10
#define MADV_DOFORK          11
#define MADV_DONTDUMP        16
#define MADV_DODUMP          17
#define MADV_WIPEONFORK      18
#define MADV_KEEPONFORK      19
#define MADV_COLD            20
#define MADV_PAGEOUT         21
#define MADV_DONTNEED_LOCKED 24
#define MADV_COLLAPSE        25
#define MADV_GUARD_INSTALL   102
#define MADV_GUARD_REMOVE    103

/**
 * Whether `sys_madvise` takes `advice`: one Linux defines from MADV_NORMAL (0)
 * to MADV_COLLAPSE, except MADV_REMOVE, which would free the blocks of a file
 * under a shared mapping and is not implemented, and the two of guard regions,
 * which Linux 6.13 added. Linux leaves 5 to 7 undefined, and its MADV_HWPOISON
 * (100) and MADV_SOFT_OFFLINE (101) inject memory faults, which Rach2 does
 * not.
 */
static int madvise_known(uint32_t advice)
{
    return advice <= MADV_DONTNEED || advice == MADV_FREE ||
           (advice >= MADV_DONTFORK && advice <= MADV_COLLAPSE) || advice == MADV_GUARD_INSTALL ||
           advice == MADV_GUARD_REMOVE;
}

/**
 * Whether the region `r` may be wiped at a fork, as Linux's MADV_WIPEONFORK
 * takes it: anonymous and private, the memory of mmap's MAP_ANONYMOUS, the
 * heap or the stack, and not device memory.
 */
static int madvise_wipe_allowed(const vma_t *r)
{
    return r->file == NULL && (r->type == VM_ANON || r->type == VM_HEAP || r->type == VM_STACK) &&
           !(r->prot & VM_PROT_IO);
}

/** Whether Linux marks the region `r` VM_SPECIAL: device memory and the vDSO's
 * two regions. */
static int madvise_special(const vma_t *r)
{
    return (r->prot & (VM_PROT_IO | VM_PROT_VVAR)) || vdso_region_name(r->file);
}

/**
 * Whether the region `r` may hold guard pages, as Linux 6.18's
 * is_valid_guard_vma has it: any that is not special (`madvise_special`), and
 * for a guard's `install` none that is locked, whose pages Linux will not
 * drop, memfd_secret's among them, which Linux maps locked.
 */
static int madvise_guard_allowed(const vma_t *r, int install)
{
    return !madvise_special(r) && !(install && (r->prot & (VM_PROT_LOCKED | VM_PROT_SECRET)));
}

int madvise_refused(vm_space_t *vm, uintptr_t start, uintptr_t end, uint32_t advice)
{
    int drop = advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_COLD ||
               advice == MADV_PAGEOUT;
    int guard = advice == MADV_GUARD_INSTALL || advice == MADV_GUARD_REMOVE;
    uintptr_t at;

    if (!drop && !guard && advice != MADV_WIPEONFORK && advice != MADV_DONTNEED_LOCKED &&
        advice != MADV_DOFORK && advice != MADV_DODUMP) {
        return 0;
    }
    for (at = start; at < end; at = vm_find(vm, at)->end) {
        const vma_t *r = vm_find(vm, at);
        int refused;

        if (guard) {
            refused = !madvise_guard_allowed(r, advice == MADV_GUARD_INSTALL);
        } else if (advice == MADV_WIPEONFORK) {
            refused = !madvise_wipe_allowed(r);
        } else if (advice == MADV_DODUMP) {
            refused = madvise_special(r);
        } else {
            refused = (r->prot & VM_PROT_IO) || (drop && (r->prot & VM_PROT_LOCKED));
        }
        if (refused) {
            return 1;
        }
    }
    return 0;
}

/**
 * Where `advice` over [start, end), which regions of `vm` cover, must stop
 * with EPERM, as Linux's can_modify_vma_madv has it: at the first sealed
 * region (mseal) of anonymous, private memory without write, for the advice
 * that would discard its pages, MADV_DONTNEED, MADV_DONTNEED_LOCKED,
 * MADV_FREE, MADV_REMOVE, MADV_DONTFORK, MADV_WIPEONFORK and, as Linux 6.13
 * adds, MADV_GUARD_INSTALL. The start of
 * that region, or `start` when it begins below, or `end` when the advice may
 * go over the whole range. A region of a program's segment counts as a
 * file's.
 */
static uintptr_t madvise_sealed_at(vm_space_t *vm, uintptr_t start, uintptr_t end, uint32_t advice)
{
    const vma_t *r;

    if (advice != MADV_DONTNEED && advice != MADV_DONTNEED_LOCKED && advice != MADV_FREE &&
        advice != MADV_REMOVE && advice != MADV_DONTFORK && advice != MADV_WIPEONFORK &&
        advice != MADV_GUARD_INSTALL) {
        return end;
    }
    for (r = vm_lower(vm, start); r && r->start < end; r = vm_next(r)) {
        if ((r->prot & VM_PROT_SEALED) && !(r->prot & VM_PROT_WRITE) && r->file == NULL &&
            r->type != VM_SHARED && r->type != VM_CODE && r->type != VM_DATA) {
            return r->start > start ? r->start : start;
        }
    }
    return end;
}

/** Give each region of anonymous memory that meets [start, end) an
 * anonymous identity for its guard pages, as Linux 6.18 prepares an anon_vma
 * there: two anonymous pages guarded apart and moved together stay two
 * regions on it, and two private pages of a file merge. */
static void madvise_guard_identity(vm_space_t *vm, uintptr_t start, uintptr_t end)
{
    vma_t *r;

    for (r = vm_lower(vm, start); r && r->start < end; r = vm_next(r)) {
        if (!r->file) {
            vm_anon_prepare(vm, r);
        }
    }
}

/** The marks of a region (vm.h) that `advice` sets, in `*set`, and those it
 * clears first, in `*clear`: 1, or 0 for an advice that marks none.
 * MADV_HUGEPAGE and MADV_NOHUGEPAGE mark none where the page directory maps no
 * huge page (MMU_HUGE 0). */
static int madvise_marks(uint32_t advice, uint32_t *set, uint32_t *clear)
{
    *set = 0;
    *clear = VM_PROT_SEQREAD | VM_PROT_RANDREAD;
    switch (advice) {
    case MADV_NORMAL:
        return 1;
    case MADV_SEQUENTIAL:
        *set = VM_PROT_SEQREAD;
        return 1;
    case MADV_RANDOM:
        *set = VM_PROT_RANDREAD;
        return 1;
    case MADV_DONTFORK:
    case MADV_DOFORK:
        *clear = VM_PROT_DONTFORK;
        *set = advice == MADV_DONTFORK ? *clear : 0u;
        return 1;
    case MADV_WIPEONFORK:
    case MADV_KEEPONFORK:
        *clear = VM_PROT_WIPEONFORK;
        *set = advice == MADV_WIPEONFORK ? *clear : 0u;
        return 1;
    case MADV_DONTDUMP:
    case MADV_DODUMP:
        *clear = VM_PROT_DONTDUMP;
        *set = advice == MADV_DONTDUMP ? *clear : 0u;
        return 1;
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
        *clear = VM_PROT_HUGEPAGE | VM_PROT_NOHUGEPAGE;
        *set = advice == MADV_HUGEPAGE ? VM_PROT_HUGEPAGE : VM_PROT_NOHUGEPAGE;
        return MMU_HUGE;
    default:
        return 0;
    }
}

/** Whether a region that meets [addr, end), which regions of `vm` cover, has
 * marks other than `set` among those `clear` names, so that an advice that
 * changes nothing splits nothing, as Linux's madvise_update_vma leaves a region
 * whose flags stay as they are. */
static int madvise_changes(vm_space_t *vm, uintptr_t addr, uintptr_t end, uint32_t set,
                           uint32_t clear)
{
    const vma_t *r;

    for (r = vm_lower(vm, addr); r && r->start < end; r = vm_next(r)) {
        if ((r->prot & clear) != set) {
            return 1;
        }
    }
    return 0;
}

/**
 * Give the regions of `vm` over [addr, end) the marks `set` in place of those
 * `clear` names, as `advice` asks (`madvise_marks`); MADV_HUGEPAGE wakes
 * khugepaged. A huge page across an edge of the range where the change made
 * one region two is split, as Linux splits one across a region it splits
 * (vma_adjust_trans_huge). 0, or -1 when a region cannot be split.
 */
static int madvise_mark(vm_space_t *vm, uintptr_t addr, uintptr_t end, uint32_t advice,
                        uint32_t set, uint32_t clear)
{
    int rc = 0;

    if (madvise_changes(vm, addr, end, set, clear)) {
        if (advice != MADV_HUGEPAGE && advice != MADV_NOHUGEPAGE) {
            mm_note_anon(current_proc->mm, addr, end);
        }
        rc = vm_advise(vm, addr, end, set, clear);
        paging_huge_split_edges(current_proc->mm, addr, end);
    }
    if (rc != 0) {
        vma_exhausted("madvise");
        return -1;
    }
    if (advice == MADV_HUGEPAGE) {
        thp_policy_changed();
    }
    return 0;
}

#if MMU_HUGE
/**
 * MADV_COLLAPSE over [lo, hi) of the region `r` of `mm`, as Linux 6.12's
 * madvise_collapse over one region: a region that cannot hold a huge page
 * whatever `enabled` says (`thp_region_allows`, THP_COLLAPSE), or that has
 * no 2 MiB from a boundary inside it, is -EINVAL; otherwise each 2 MiB from
 * a boundary inside [lo, hi) is collapsed into a huge page
 * (`paging_collapse`), and no huge page to be had stops the walk. 0 when
 * each is a huge page after, or the errno of the last that is not: -ENOMEM
 * when no huge page could be had, -EAGAIN for a pinned page, -EINVAL for
 * any other refusal.
 */
static int madvise_collapse_region(struct mm *mm, const vma_t *r, uintptr_t lo, uintptr_t hi)
{
    uintptr_t addr = (r->start + HUGE_SPAN - 1) & ~(uintptr_t)(HUGE_SPAN - 1);
    uint32_t total = 0, made = 0;
    int rc, last = 0;

    if (addr < r->start || addr >= r->end || r->end - addr < HUGE_SPAN ||
        !thp_region_allows(mm, r, addr, THP_COLLAPSE)) {
        return -EINVAL;
    }
    lo = (lo + HUGE_SPAN - 1) & ~(uintptr_t)(HUGE_SPAN - 1);
    for (addr = lo; addr >= lo && addr < hi && hi - addr >= HUGE_SPAN; addr += HUGE_SPAN) {
        total++;
        rc = paging_collapse(mm, addr, THP_COLLAPSE);
        if (rc == -ENOMEM) {
            return rc;
        }
        made += rc == 0;
        last = rc != 0 ? rc : last;
    }
    return made == total ? 0 : last;
}
#endif

/**
 * MADV_COLLAPSE over [start, end) of `mm`, region by region, as Linux
 * 6.12's madvise_walk_vmas walks it (`madvise_collapse_region`): the first
 * region's error ends the advice, and a part of the range that no region
 * covers is -ENOMEM once the rest is done. 0 where the page directory maps
 * no huge page, which leaves the pages as they are.
 */
static int madvise_collapse(struct mm *mm, uintptr_t start, uintptr_t end)
{
#if MMU_HUGE
    const vma_t *r = vm_lower(&mm->vm, start);
    uintptr_t at = start;
    int rc, gap = 0;

    for (; at < end; r = vm_next(r)) {
        if (!r || r->start >= end) {
            return -ENOMEM;
        }
        gap |= r->start > at;
        rc = madvise_collapse_region(mm, r, r->start > start ? r->start : start,
                                     r->end < end ? r->end : end);
        if (rc != 0) {
            return rc;
        }
        at = r->end;
    }
    return gap ? -ENOMEM : 0;
#else
    (void)mm;
    (void)start;
    (void)end;
    return 0;
#endif
}

/** The change of `sys_madvise` in the regions `vm`, under their lock held
 * to write. */
static long madvise_locked(isr_params_t *params, vm_space_t *vm)
{
    uintptr_t addr = SC_ARG(params, 0);
    uint32_t advice = (uint32_t)SC_ARG(params, 2), set, clear;
    uintptr_t len, end;

    if ((addr & (PAGE_SIZE - 1)) != 0 || addr > USER_ADDR_MAX ||
        SC_ARG(params, 1) > USER_ADDR_MAX - addr || !madvise_known(advice)) {
        return -EINVAL;
    }
    len = PAGE_UP(SC_ARG(params, 1));
    if (len == 0) {
        return 0;
    }
    if (MMU_HUGE && advice == MADV_COLLAPSE) { /* past a gap, as Linux's walk goes */
        return madvise_collapse(current_proc->mm, addr, addr + len);
    }
    if (vm_covered(vm, addr, addr + len) != len) {
        return -ENOMEM;
    }
    end = madvise_sealed_at(vm, addr, addr + len, advice);
    if (madvise_refused(vm, addr, end, advice)) {
        return -EINVAL;
    }
    if (advice == MADV_GUARD_INSTALL || advice == MADV_GUARD_REMOVE) {
        mm_note_anon(current_proc->mm, addr, end);
        if (vm_guard_set(vm, addr, end, advice == MADV_GUARD_INSTALL) != 0) {
            return -ENOMEM;
        }
        if (advice == MADV_GUARD_INSTALL) {
            madvise_guard_identity(vm, addr, end);
            paging_zap_note(current_proc->mm);
            mmn_notify(current_proc->mm, MMN_DROP, addr, end);
            unmap_user_range(current_proc->mm, addr, end);
        }
    } else if (madvise_marks(advice, &set, &clear)) {
        if (madvise_mark(vm, addr, end, advice, set, clear) != 0) {
            return -ENOMEM;
        }
    } else if (advice == MADV_DONTNEED || advice == MADV_DONTNEED_LOCKED || advice == MADV_FREE) {
        mm_note_anon(current_proc->mm, addr, end);
        mmn_notify(current_proc->mm, MMN_DROP, addr, end);
        unmap_user_range(current_proc->mm, addr, end);
    }
    return end < addr + len ? -EPERM : 0;
}

/**
 * Advice about a range (madvise(2)). Its arguments are address, length and
 * advice. MADV_DONTNEED, MADV_DONTNEED_LOCKED and MADV_FREE let the resident
 * pages go: a private anonymous page reads as zeros again, a private page of a
 * file reads the file again, and a shared page reads what the shared memory
 * holds. Those three are EINVAL over device memory, which has no pages to read
 * again, as on Linux for VM_PFNMAP, and MADV_DONTNEED and MADV_FREE are EINVAL
 * over a locked region, whose pages MADV_DONTNEED_LOCKED alone drops, as on
 * Linux for VM_LOCKED; MADV_COLD and MADV_PAGEOUT, which change nothing here,
 * are EINVAL over either, as Linux's can_madv_lru_vma refuses them. Over a
 * sealed region of anonymous memory without write (mseal) the advice that
 * discards pages stops with EPERM, the regions below it in the range advised
 * first, as Linux advises region by region. MADV_DONTFORK marks the regions so
 * that a fork's child does not get them, and MADV_DOFORK clears the mark;
 * DOFORK is EINVAL over device memory, as on Linux for VM_IO, and either is
 * ENOMEM when a region cannot be split. MADV_WIPEONFORK marks the regions so
 * that a fork's child gets them without their pages, reading zeros, and
 * MADV_KEEPONFORK clears the mark (VM_PROT_WIPEONFORK, vm.h); WIPEONFORK is
 * EINVAL over a region that is not private anonymous memory, as on Linux, and
 * either is ENOMEM when a region cannot be split. MADV_DONTDUMP marks the
 * regions so that a core file leaves their memory out (VM_PROT_DONTDUMP, vm.h),
 * and MADV_DODUMP clears the mark, memfd_secret's too, whose pages a core file
 * has as a hole then; DODUMP is EINVAL over device memory and the vDSO, as on
 * Linux for VM_SPECIAL, and either is ENOMEM when a region cannot be split.
 * MADV_HUGEPAGE marks the regions so that their faults and khugepaged may give
 * them huge pages while `enabled` is madvise, and MADV_NOHUGEPAGE marks them so
 * that neither does, each clearing the other's mark and leaving device memory
 * as it is (VM_PROT_HUGEPAGE, vm.h); either is ENOMEM when a region cannot be
 * split, and leaves the huge pages there. MADV_COLLAPSE makes each 2 MiB of
 * private anonymous memory in the range one huge page now, whatever `enabled`
 * says (`madvise_collapse`); it is EINVAL over a region that cannot hold one,
 * and changes nothing on i686. MADV_GUARD_INSTALL makes the range's pages guard
 * pages (`vm_guard_set`, vm.h), which lose their frames and whose every access
 * is SIGSEGV with SEGV_MAPERR, and MADV_GUARD_REMOVE makes them ordinary pages
 * again, which read as zeros in anonymous memory and as the file in a mapping
 * of one; both are EINVAL over a region that may not hold a guard
 * (`madvise_guard_allowed`) and ENOMEM when the record of the guards has no
 * room. As Linux 6.13 and later mark guard pages in the page tables, no region
 * is split, so a guard adds nothing to /proc/PID/maps or to the count
 * vm.max_map_count bounds. MADV_SEQUENTIAL and MADV_RANDOM mark the regions so
 * that a fault of a disk file's page there reads the pages from its own on, or
 * its own alone, in place of those round it (VM_PROT_SEQREAD, vm.h), and
 * MADV_NORMAL clears both marks; each is ENOMEM when a region cannot be split.
 * Any other advice `madvise_known` takes changes nothing, and the rest is
 * EINVAL, as Linux refuses an advice it does not define. A range with a page in
 * no region is ENOMEM, as in Linux. A range that runs past user space is
 * EINVAL, judged by the length as given: a length within a page of 4 GiB rounds
 * up to 0, which would pass for an empty range.
 */
long sys_madvise(isr_params_t *params)
{
    struct mm *mm;
    long rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mm = regions_begin();
    rc = madvise_locked(params, &mm->vm);
    regions_end(mm);
    return rc;
}

/**
 * Seal a range (mseal(2)), as Linux 6.12's mm/mseal.c does. Its arguments are
 * address, length and flags. Each region of the range takes VM_PROT_SEALED
 * (vm.h), split at the range's ends; sealing a sealed region again is no
 * error, and no call unseals. Returns 0, or -errno: EINVAL for flags that are
 * not 0, an unaligned address, or a range that wraps; ENOMEM, with nothing
 * sealed, for a range with a page in no region, or when a split finds no
 * room. An empty range is 0. Linux has seals on 64-bit kernels alone: the
 * i686 kernel answers EPERM to every call, as Linux's i386 kernel does, and
 * the x86-64 kernel seals for an i386 program too.
 */
long sys_mseal(isr_params_t *params)
{
    uintptr_t start = SC_ARG(params, 0);
    uintptr_t len_in = SC_ARG(params, 1);
    struct mm *mm;
    vm_space_t *vm;
    uintptr_t len;
    long rc;

    if (sizeof(uintptr_t) < 8u) {
        return -EPERM;
    }
    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    vm = &current_proc->mm->vm;
    if (SC_ARG(params, 2) != 0 || (start & (PAGE_SIZE - 1)) != 0) {
        return -EINVAL;
    }
    len = PAGE_UP(len_in);
    if ((len_in != 0 && len == 0) || start + len < start) {
        return -EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    mm = regions_begin();
    rc = 0;
    if (vm_covered(vm, start, start + len) != len) {
        rc = -ENOMEM;
    } else {
        mm_note_anon(mm, start, start + len);
        if (vm_advise(vm, start, start + len, VM_PROT_SEALED, 0u) != 0) {
            vma_exhausted("mseal");
            rc = -ENOMEM;
        }
        paging_huge_split_edges(mm, start, start + len);
    }
    regions_end(mm);
    return rc;
}

/**
 * Change the protection of a range under a protection key (pkey_mprotect(2)).
 * Its arguments are mprotect's and the key, an int: -1 is mprotect itself,
 * and any other must be one the caller may name (`pkey_named`), a key it
 * allocated or the default key 0, which the range then takes, or EINVAL
 * after mprotect's checks of the address (EINVAL), an empty range (0) and
 * one that wraps (ENOMEM), as `mprotect_key` orders them. With the keys
 * off no key may be named, as on Linux where the processor has none. Linux
 * builds the keys' calls on x86-64 alone, so the i686 kernel has no row for
 * this one and its two companions, and answers ENOSYS.
 */
long sys_pkey_mprotect(isr_params_t *params)
{
    return mprotect_key(params, (int32_t)SC_ARG(params, 3));
}

/**
 * Allocate a protection key (pkey_alloc(2)). Its arguments are flags, which
 * must be 0, and the key's first access rights, of PKEY_ACCESS_MASK; either
 * otherwise is EINVAL. The answer is the lowest key, 1 to 15 or 0 once the
 * program freed it, that the address space has not allocated, with its
 * rights written into the calling thread's PKRU, as Linux's; ENOSPC when
 * every key is taken, the execute-only key among them, and always with the
 * keys off.
 */
long sys_pkey_alloc(isr_params_t *params)
{
    uintptr_t rights = SC_ARG(params, 1);
    struct mm *mm;
    int key;

    if (SC_ARG(params, 0) != 0 || (rights & ~(uintptr_t)PKEY_ACCESS_MASK) != 0) {
        return -EINVAL;
    }
    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mm = regions_begin();
    key = pkey_take(mm);
    regions_end(mm);
    if (key < 0) {
        return -ENOSPC;
    }
    pkey_rights(key, (uint32_t)rights);
    return key;
}

/**
 * Free a protection key (pkey_free(2)): its argument, an int, must be a key
 * the caller may name (`pkey_named`), or the answer is EINVAL. The key may
 * be allocated again; the regions that have it keep it, and PKRU keeps its
 * rights, as on Linux. With the keys off every key is EINVAL.
 */
long sys_pkey_free(isr_params_t *params)
{
    int key = (int32_t)SC_ARG(params, 0);
    struct mm *mm;
    long rc = 0;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mm = regions_begin();
    if (!pkey_named(mm, key)) {
        rc = -EINVAL;
    } else {
        mm->pkeys &= ~(1u << key);
    }
    regions_end(mm);
    return rc;
}

/**
 * Map a shadow stack (map_shadow_stack(2)). Linux builds the call on x86-64
 * with CONFIG_X86_USER_SHADOW_STACK, as the distributions do, and answers
 * EOPNOTSUPP before any check of its arguments where the processor's shadow
 * stacks for user mode are not enabled, which Rach2 never enables: to 64-bit
 * and i386 programs alike. The i686 kernel has no row, as Linux cannot build
 * the call there, and answers ENOSYS.
 */
long sys_map_shadow_stack(isr_params_t *params)
{
    (void)params;
    return -EOPNOTSUPP;
}

/**
 * Write back the shared mappings of disk files among the regions of
 * [addr, end), which the caller found covered: each region's file whole
 * (`filemap_msync`), and with `flush` the file system's fsync of it after.
 * The writes sleep and may wait for a file's lock, which comes before the
 * regions' lock, so each region is found again by address under the
 * regions' lock held to read and its file held across its write, with the
 * lock let go. 0; -EIO when a write failed; or -ENOMEM with `flush` when one
 * found no memory and none failed, on which the walk ends: its pages are dirty
 * still and no error is recorded, so the call waits and runs again
 * (`syscall_refused_again`), as Linux's do_writepages goes on for WB_SYNC_ALL
 * (mm/page-writeback.c). Without `flush` such pages are left to the flusher.
 */
static int32_t msync_range(uintptr_t addr, uintptr_t end, int flush)
{
    struct mm *mm = current_proc->mm;
    int32_t rc = 0, err;

    while (addr < end && rc != -ENOMEM) {
        const vma_t *r;
        struct vm_file *f;

        mmap_read_lock(mm);
        r = vm_find(&mm->vm, addr);
        f = r && r->type == VM_SHARED ? r->file : NULL;
        if (r) {
            addr = r->end;
        }
        if (f) {
            vm_file_get(f);
        }
        mmap_unlock(mm);
        if (!r) {
            break;
        }
        if (f) {
            err = filemap_msync(f, flush);
            if (err == -ENOMEM) {
                rc = flush && rc == 0 ? err : rc;
            } else if (err != 0) {
                rc = -EIO;
            }
            vm_file_put(f);
        }
    }
    mm_reap();
    return rc;
}

/**
 * Write a mapping back (msync(2)). Its arguments are address, length and
 * flags. A shared mapping of a disk file has its file's pages written back
 * (`msync_range`), at once with MS_ASYNC too, and with MS_SYNC the file
 * system's fsync after; a shared mapping of a file in memory maps the file's
 * pages themselves, and a private one has nothing to write. Returns 0, EIO for
 * a failed write, ENOMEM for a range with a page in no region or for an MS_SYNC
 * that waited for memory in vain, or EINVAL for an unaligned address, an
 * unknown flag, MS_ASYNC with MS_SYNC, or a range that runs past user space,
 * judged by the length as given, as `sys_madvise` judges it.
 */
long sys_msync(isr_params_t *params)
{
    uintptr_t addr = SC_ARG(params, 0);
    uint32_t flags = (uint32_t)SC_ARG(params, 2);
    uintptr_t len, covered;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    if ((addr & (PAGE_SIZE - 1)) != 0 || (flags & ~7u) != 0 || (flags & 5u) == 5u ||
        addr > USER_ADDR_MAX || SC_ARG(params, 1) > USER_ADDR_MAX - addr) {
        return -EINVAL;
    }
    len = PAGE_UP(SC_ARG(params, 1));
    mmap_read_lock(current_proc->mm);
    covered = vm_covered(&current_proc->mm->vm, addr, addr + len);
    mmap_unlock(current_proc->mm);
    if (covered != len) {
        return -ENOMEM;
    }
    return msync_range(addr, addr + len, (flags & 4u) != 0); /* MS_SYNC */
}

/* The three kinds of target setpriority(2) and getpriority(2) take. */
#define PRIO_PROCESS 0

#define PRIO_PGRP 1

#define PRIO_USER 2

/* The range of a nice value. */
#define NICE_MIN (-20)

#define NICE_MAX 19

/** Whether the caller's effective uid is the real or the effective one of
 * `p`, which lets it change `p`'s scheduling without CAP_SYS_NICE. */
static int sched_ids_may(const process_t *p)
{
    uint32_t euid = current_proc->cred->euid;
    const struct cred *c;
    int may;

    rcu_read_lock();
    c = proc_cred(p);
    may = euid == c->ruid || euid == c->euid;
    rcu_read_unlock();
    return may;
}

/**
 * Whether `p` is a target of a priority call: the process `who` names for
 * PRIO_PROCESS, a member of group `who` for PRIO_PGRP, and a process of real
 * user `who` for PRIO_USER, where `who` 0 is the caller, its group or its
 * real uid. Zombies count, as Linux counts them until they are reaped, and
 * the kernel's own record, pid 0, does not.
 */
static int prio_target(const process_t *p, int which, uint32_t who)
{
    if (p->pid == 0) {
        return 0;
    }
    switch (which) {
    case PRIO_PROCESS:
        return p->pid == (who != 0 ? who : current_proc->pid);
    case PRIO_PGRP:
        return p->pgid == (who != 0 ? who : current_proc->pgid);
    default:
        return proc_ruid(p) == (who != 0 ? who : current_proc->cred->ruid);
    }
}

/**
 * The kernel's id of the target `who` that a priority call of kind `which`
 * names in the caller's namespaces: 0 stays the caller's own, and an id the
 * caller cannot see matches nothing.
 */
static uint32_t prio_who(int which, uint32_t who)
{
    int64_t uid;

    if (who == 0) {
        return 0;
    }
    if (which != PRIO_USER) {
        who = pid_named(who);
        return who != 0 ? who : 0xFFFFFFFFu;
    }
    uid = uid_named(who);
    return uid >= 0 ? (uint32_t)uid : 0xFFFFFFFFu;
}

/** The first record a priority call of kind `which` for `who`, as `prio_who`
 * gives it, looks at: the one process PRIO_PROCESS names, found by its id, or
 * the head of the list. `prio_next` gives the ones after it. */
static process_t *prio_first(int which, uint32_t who)
{
    return which != PRIO_PROCESS ? proc_list : who != 0 ? get_process(who) : current_proc;
}

/** The record after `p` in the walk `prio_first` began: none for
 * PRIO_PROCESS. */
static process_t *prio_next(const process_t *p, int which)
{
    return which == PRIO_PROCESS ? NULL : p->next;
}

/**
 * Read a priority (getpriority).
 *
 * Its arguments are which and who. Returns the highest priority among the
 * targets, as Linux's raw call returns it, 20 less the nice value, so 1 for
 * nice 19 and 40 for nice -20; the C library turns it back into the nice value.
 * -EINVAL for an unknown `which`, -ESRCH when nothing matches.
 */
long sys_getpriority(isr_params_t *params)
{
    int which = (int)SC_ARG(params, 0);
    uint32_t who = prio_who(which, (uint32_t)SC_ARG(params, 1));
    process_t *p;
    int32_t best = -ESRCH;
    uint32_t flags;

    if (which < PRIO_PROCESS || which > PRIO_USER) {
        return -EINVAL;
    }
    flags = tasklist_read_lock();
    for (p = prio_first(which, who); p; p = prio_next(p, which)) {
        if (prio_target(p, which, who) && 20 - p->nice > best) {
            best = 20 - p->nice;
        }
    }
    tasklist_read_unlock(flags);
    return best;
}

int proc_nice_allowed(const process_t *p, int32_t nice)
{
    return proc_capable(current_proc, CAP_SYS_NICE) ||
           (unsigned long)(20 - nice) <= p->rlim[RLIM_NICE].cur;
}

/**
 * Set a priority (setpriority).
 *
 * Its arguments are which, who and the nice value, clamped to -20 through 19 as
 * Linux clamps it. Each target is changed on Linux's terms: a caller whose
 * effective uid is neither the target's real nor its effective uid gets -EPERM,
 * and one that would lower the target's nice value, raising its priority,
 * past what the target's `RLIMIT_NICE` allows gets -EACCES
 * (`proc_nice_allowed`); a caller with CAP_SYS_NICE may do both. The targets
 * that pass are changed even when others fail, and the call returns the error
 * of the last that failed, 0 when none did, or -ESRCH when nothing matched;
 * -EINVAL for an unknown `which`. The value is kept and inherited, and is the
 * thread's weight on its fair queue (`sched_set_nice`).
 */
long sys_setpriority(isr_params_t *params)
{
    int which = (int)SC_ARG(params, 0);
    uint32_t who = prio_who(which, (uint32_t)SC_ARG(params, 1));
    int32_t nice = (int32_t)SC_ARG(params, 2);
    process_t *p;
    int32_t rc = -ESRCH;
    uint32_t flags;

    if (which < PRIO_PROCESS || which > PRIO_USER) {
        return -EINVAL;
    }
    if (nice < NICE_MIN) {
        nice = NICE_MIN;
    }
    if (nice > NICE_MAX) {
        nice = NICE_MAX;
    }
    flags = tasklist_read_lock();
    rcu_read_lock(); /* for the user namespace of a target */
    for (p = prio_first(which, who); p; p = prio_next(p, which)) {
        if (!prio_target(p, which, who)) {
            continue;
        }
        if (!ns_capable(current_proc, proc_userns(p), CAP_SYS_NICE) && !sched_ids_may(p)) {
            rc = -EPERM;
            continue;
        }
        if (nice < p->nice && !proc_nice_allowed(p, nice)) {
            rc = -EACCES;
            continue;
        }
        if (rc == -ESRCH) {
            rc = 0;
        }
        sched_set_nice(p, nice);
    }
    rcu_read_unlock();
    tasklist_read_unlock(flags);
    return rc;
}

/* The kinds of target ioprio_set(2) and ioprio_get(2) take, one more than
 * the priority calls' numbers for the same kinds. */
#define IOPRIO_WHO_PROCESS 1

#define IOPRIO_WHO_USER 3

/* The I/O classes, in the top three bits of a priority, and the level of
 * the best-effort class a process without a class is compared at. */
#define IOPRIO_CLASS_NONE 0

#define IOPRIO_CLASS_RT 1

#define IOPRIO_CLASS_BE 2

#define IOPRIO_CLASS_IDLE 3

#define IOPRIO_BE_NORM (IOPRIO_CLASS_BE << 13 | 4)

/** Whether `ioprio` is a priority Linux takes from this caller: 0 when it
 * is, else the error. The real-time class needs CAP_SYS_NICE or
 * CAP_SYS_ADMIN, as Linux's `ioprio_check_cap` asks. */
static int32_t ioprio_check(uint32_t ioprio)
{
    uint32_t level = ioprio & 7u;

    switch (ioprio >> 13) {
    case IOPRIO_CLASS_RT:
        if (!proc_capable(current_proc, CAP_SYS_NICE) &&
            !proc_capable(current_proc, CAP_SYS_ADMIN)) {
            return -EPERM;
        }
        return (ioprio & 0x1fffu) > 7u ? -EINVAL : 0;
    case IOPRIO_CLASS_BE:
        return (ioprio & 0x1fffu) > 7u ? -EINVAL : 0;
    case IOPRIO_CLASS_IDLE:
        return 0;
    case IOPRIO_CLASS_NONE:
        return level != 0 ? -EINVAL : 0;
    default:
        return -EINVAL;
    }
}

/**
 * Set an I/O priority (ioprio_set).
 *
 * Its arguments are which, who and the priority. The targets are those of
 * `setpriority`: a thread, a process group or a real user, `who` 0 being the
 * caller's own. A caller may change a target whose real uid is its own real or
 * effective uid, and one with CAP_SYS_NICE any. The targets are changed in turn
 * until one the caller may not change, which ends the call with -EPERM, as
 * Linux stops; 0 when every target took it, -ESRCH when nothing matched, and
 * the error of `ioprio_check` for a priority it does not pass, or -EINVAL for
 * an unknown `which`. The value is kept and inherited, and no disk queue reads
 * it.
 */
long sys_ioprio_set(isr_params_t *params)
{
    int which = (int)SC_ARG(params, 0);
    uint32_t who = prio_who(which - 1, (uint32_t)SC_ARG(params, 1));
    process_t *p;
    int32_t rc;
    uint32_t flags;

    if (which < IOPRIO_WHO_PROCESS || which > IOPRIO_WHO_USER) {
        return -EINVAL;
    }
    rc = ioprio_check((uint32_t)SC_ARG(params, 2));
    if (rc != 0) {
        return rc;
    }
    rc = -ESRCH;
    flags = tasklist_read_lock();
    proc_for_each(p)
    {
        if (!prio_target(p, which - 1, who)) {
            continue;
        }
        if (!proc_capable(current_proc, CAP_SYS_NICE) && proc_ruid(p) != current_proc->cred->euid &&
            proc_ruid(p) != current_proc->cred->ruid) {
            rc = -EPERM;
            break;
        }
        p->ioprio = (uint16_t)SC_ARG(params, 2);
        rc = 0;
    }
    tasklist_read_unlock(flags);
    return rc;
}

/**
 * Read an I/O priority (ioprio_get).
 *
 * Its arguments are which and who. Returns the priority of the one target, or
 * the best of a group's or a user's: the lowest value, with a target of no
 * class compared as the normal best-effort level, as Linux's `ioprio_best`
 * does. A process never given one has class none, level 0. -EINVAL for an
 * unknown `which`, -ESRCH when nothing matches.
 */
long sys_ioprio_get(isr_params_t *params)
{
    int which = (int)SC_ARG(params, 0);
    uint32_t who = prio_who(which - 1, (uint32_t)SC_ARG(params, 1));
    process_t *p;
    int32_t best = -ESRCH;
    uint32_t flags;

    if (which < IOPRIO_WHO_PROCESS || which > IOPRIO_WHO_USER) {
        return -EINVAL;
    }
    flags = tasklist_read_lock();
    proc_for_each(p)
    {
        int32_t prio, a, b;

        if (!prio_target(p, which - 1, who)) {
            continue;
        }
        prio = p->ioprio;
        if (best == -ESRCH) {
            best = prio;
            continue;
        }
        a = best >> 13 == IOPRIO_CLASS_NONE ? IOPRIO_BE_NORM : best;
        b = prio >> 13 == IOPRIO_CLASS_NONE ? IOPRIO_BE_NORM : prio;
        best = a < b ? a : b;
    }
    tasklist_read_unlock(flags);
    return best;
}

/* The flag of a policy that clears itself in a fork's child, which keeps
 * the policy, as Linux keeps SCHED_BATCH and SCHED_IDLE. */
#define SCHED_RESET_ON_FORK 0x40000000

/* The highest real-time priority Linux gives SCHED_FIFO and SCHED_RR. */
#define SCHED_RT_PRIO_MAX 99

/** The bytes of a long of the caller's CPU mask: 4 for an i386 caller on
 * x86-64, whose mask is of 32-bit longs, as Linux's compat calls read it. */
static unsigned long cpu_mask_unit(void)
{
#if defined(IA32_SYSCALL_TABLE_SIZE)
    if (in_compat_syscall()) {
        return 4u;
    }
#endif
    return sizeof(unsigned long);
}

/**
 * The bytes of a CPU mask as Linux sizes the one it copies: a long of the
 * caller's (`cpu_mask_unit`) for every bits-of-that-long processors up to
 * the highest started. The mask's bytes are the same little-endian bits in
 * either size of long.
 */
static unsigned long cpu_mask_bytes(void)
{
    unsigned long unit = cpu_mask_unit();
    unsigned long bits = unit * 8u;
    unsigned long highest = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (cpu_table[c].online) {
            highest = (unsigned long)c;
        }
    }
    return (highest / bits + 1u) * unit;
}

/** The processors started, a bit for each. */
static uint64_t cpu_online_mask(void)
{
    uint64_t mask = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (cpu_table[c].online) {
            mask |= (uint64_t)1 << c;
        }
    }
    return mask;
}

/**
 * The process a scheduling call names: the caller for pid 0, otherwise the
 * process with that pid, zombies included as Linux includes them, or NULL. It
 * comes with a reference, which the caller drops with `proc_ref_put`, as
 * Linux's find_get_task gives one.
 */
static process_t *sched_target(int pid)
{
    if (pid == 0) {
        proc_ref_get(current_proc);
        return current_proc;
    }
    return proc_named_ref((uint32_t)pid);
}

/**
 * Whether the caller may change `p`'s scheduling: CAP_SYS_NICE, or an
 * effective uid equal to the target's effective or real uid, Linux's rule for
 * a caller without that capability.
 */
static int sched_may_change(const process_t *p)
{
    return proc_capable(current_proc, CAP_SYS_NICE) || sched_ids_may(p);
}

/**
 * Give way to the other ready processes (sched_yield).
 *
 * A real-time caller goes behind its peers of the same priority; an
 * ordinary one has its virtual runtime moved to its deadline, as Linux's
 * yield_task_fair (`fair_yield`), and runs again when EEVDF picks it. With
 * no other thread ready it returns at once, which needs no selection and
 * takes no lock (`sched_yield_alone`). Returns 0.
 */
long sys_sched_yield(isr_params_t *params)
{
    (void)params;
    sched_note_yield();
    if (sched_yield_alone()) {
        return 0;
    }
    current_proc->sched_yielded = 1;
    schedule();
    return 0;
}

/* struct sched_attr of sched_setattr(2) and sched_getattr(2), Linux's
 * layout, the same for an i386 caller: SCHED_ATTR_SIZE_VER0 bytes up to
 * the period, SCHED_ATTR_SIZE_VER1 with the utilization clamps. */
struct sched_attr {
    uint32_t size;           /* the bytes the caller's structure has */
    uint32_t sched_policy;   /* SCHED_ */
    uint64_t sched_flags;    /* SCHED_FLAG_ */
    int32_t sched_nice;      /* the ordinary policies' nice value */
    uint32_t sched_priority; /* FIFO's and RR's priority, else 0 */
    uint64_t sched_runtime;  /* nanoseconds: DEADLINE's, or the slice asked */
    uint64_t sched_deadline; /* nanoseconds, DEADLINE's relative deadline */
    uint64_t sched_period;   /* nanoseconds, DEADLINE's, 0 for the deadline */
    uint32_t sched_util_min; /* the clamps, which this kernel does not have */
    uint32_t sched_util_max;
};

#define SCHED_ATTR_SIZE_VER0 48u
#define SCHED_ATTR_SIZE_VER1 56u

/* The flags of struct sched_attr, Linux's values. SCHED_FLAG_SUGOV is the
 * kernel's own, which the flags' check lets by and a later one refuses, as
 * Linux's __sched_setscheduler does. */
#define SCHED_FLAG_RESET_ON_FORK 0x01u
#define SCHED_FLAG_RECLAIM       0x02u
#define SCHED_FLAG_DL_OVERRUN    0x04u
#define SCHED_FLAG_KEEP_POLICY   0x08u
#define SCHED_FLAG_KEEP_PARAMS   0x10u
#define SCHED_FLAG_UTIL_CLAMP    0x60u
#define SCHED_FLAG_ALL           0x7Fu
#define SCHED_FLAG_SUGOV         0x10000000u
#define SCHED_DL_FLAGS           (SCHED_FLAG_RECLAIM | SCHED_FLAG_DL_OVERRUN)

/* SCHED_DEADLINE's bounds, Linux's defaults: a period of 100 us to 2^22 us
 * (sched_deadline_period_min_us and _max_us), a runtime of 1024 ns at
 * least. */
#define SCHED_DL_PERIOD_MIN  ((uint64_t)100000u)
#define SCHED_DL_PERIOD_MAX  (((uint64_t)1 << 22) * 1000u)
#define SCHED_DL_RUNTIME_MIN 1024u

/* The slice an ordinary thread may ask for, Linux's clamp of 0.1 to 100 ms,
 * and the default one before its scaling by the processors. */
#define SCHED_SLICE_MIN 100000u
#define SCHED_SLICE_MAX 100000000u

/* What a call asks of a thread's scheduling, as Linux's struct sched_attr
 * reaches __sched_setscheduler. */
struct sched_req {
    int policy;        /* -1 keeps the thread's, with its reset flag */
    uint32_t flags;    /* SCHED_FLAG_, the high word refused before */
    int32_t nice;      /* -20 to 19 */
    uint32_t priority; /* as the caller gave it */
    uint64_t runtime;
    uint64_t deadline;
    uint64_t period;
};

/** Whether `policy` is one Linux's valid_policy takes; SCHED_EXT is not, as
 * for a kernel without sched_ext. */
static int sched_policy_valid(int policy)
{
    return policy == SCHED_OTHER || policy == SCHED_BATCH || policy == SCHED_IDLE ||
           policy == SCHED_FIFO || policy == SCHED_RR || policy == SCHED_DEADLINE;
}

/** Whether `policy` is one of the ordinary ones, Linux's fair_policy. */
static int sched_policy_fair(int policy)
{
    return policy == SCHED_OTHER || policy == SCHED_BATCH;
}

/** Whether `policy` is SCHED_FIFO or SCHED_RR. */
static int sched_policy_rt(int policy)
{
    return policy == SCHED_FIFO || policy == SCHED_RR;
}

/** Whether `a` has deadline parameters Linux's __checkparam_dl takes. */
static int sched_dl_valid(const struct sched_req *a)
{
    uint64_t period = a->period ? a->period : a->deadline;

    if (a->flags & SCHED_FLAG_SUGOV) {
        return 1;
    }
    if (a->deadline == 0 || a->runtime < SCHED_DL_RUNTIME_MIN || (a->deadline >> 63) != 0 ||
        (a->period >> 63) != 0) {
        return 0;
    }
    return period >= a->deadline && a->deadline >= a->runtime && period >= SCHED_DL_PERIOD_MIN &&
           period <= SCHED_DL_PERIOD_MAX;
}

/**
 * Linux's checks of a caller without CAP_SYS_NICE
 * (user_check_sched_setscheduler), by the target's RLIMIT_NICE and
 * RLIMIT_RTPRIO: no nice value lower than the first allows; no entry to a
 * real-time policy while the second is 0, and no priority past both the
 * present one and the second; no SCHED_DEADLINE; no leaving SCHED_IDLE,
 * unless the first allows the present nice value; no target of another
 * user; and no clearing of SCHED_RESET_ON_FORK. 0, or -EPERM.
 */
static int32_t sched_user_check(const process_t *p, const struct sched_req *a, int policy,
                                int reset)
{
    unsigned long rtprio = p->rlim[RLIM_RTPRIO].cur;

    if (sched_policy_fair(policy) && a->nice < p->nice && !proc_nice_allowed(p, a->nice)) {
        return -EPERM;
    }
    if (sched_policy_rt(policy) && ((policy != p->sched_policy && rtprio == 0) ||
                                    (a->priority > p->rt_priority && a->priority > rtprio))) {
        return -EPERM;
    }
    if (policy == SCHED_DEADLINE ||
        (p->sched_policy == SCHED_IDLE && policy != SCHED_IDLE && !proc_nice_allowed(p, p->nice)) ||
        !sched_may_change(p) || (p->sched_reset && !reset)) {
        return -EPERM;
    }
    return 0;
}

/**
 * The checks of `a` that come before any look at the processors, in Linux's
 * order (__sched_setscheduler), for `policy`, the one `p` is to have: a
 * flag Linux does not know, a priority past 99 or one that does not suit
 * the policy, or deadline parameters out of their bounds, -EINVAL; what the
 * caller may not do without privilege (`sched_user_check`), -EPERM; the
 * kernel's SCHED_FLAG_SUGOV, -EINVAL; the utilization clamps, -EOPNOTSUPP,
 * as from a kernel without them. 0 when they pass.
 */
static int32_t sched_check(const process_t *p, const struct sched_req *a, int policy, int reset)
{
    int32_t rc;

    if ((a->flags & ~(SCHED_FLAG_ALL | SCHED_FLAG_SUGOV)) != 0 || a->priority > SCHED_RT_PRIO_MAX ||
        (policy == SCHED_DEADLINE && !sched_dl_valid(a)) ||
        sched_policy_rt(policy) != (a->priority != 0)) {
        return -EINVAL;
    }
    if (!proc_capable(current_proc, CAP_SYS_NICE)) {
        rc = sched_user_check(p, a, policy, reset);
        if (rc != 0) {
            return rc;
        }
    }
    if (a->flags & SCHED_FLAG_SUGOV) {
        return -EINVAL;
    }
    return (a->flags & SCHED_FLAG_UTIL_CLAMP) ? -EOPNOTSUPP : 0;
}

/** The change of a thread that `a` asks for under `policy`, whose checks
 * read the thread's policy `from`, or -1 when they read none, with an
 * ordinary thread's slice clamped to 0.1 to 100 ms. */
static void sched_change_of(struct sched_change *to, const struct sched_req *a, int policy,
                            int from, int reset)
{
    to->policy = policy;
    to->from = from;
    to->reset = reset;
    to->keep = (a->flags & SCHED_FLAG_KEEP_PARAMS) != 0;
    to->rt_priority = a->priority;
    to->nice = a->nice;
    to->slice = a->runtime == 0                ? 0
                : a->runtime < SCHED_SLICE_MIN ? SCHED_SLICE_MIN
                : a->runtime > SCHED_SLICE_MAX ? SCHED_SLICE_MAX
                                               : (uint32_t)a->runtime;
}

/**
 * Give `p` the scheduling `a` asks for, in Linux's order and with its
 * errors (__sched_setscheduler): a policy Linux does not take, -EINVAL;
 * `sched_check`'s errors; SCHED_DEADLINE for a thread whose affinity leaves
 * out a processor started, -EPERM; and bandwidth the deadline threads do
 * not have, -EBUSY. SCHED_FLAG_KEEP_PARAMS changes only the reset flag
 * after those checks.
 *
 * The checks hold no lock. A call that keeps the policy judges by the one it
 * read, so it starts again when the thread has another by the time the change
 * is stored (`sched_change`), as Linux's does at `recheck`. A thread that
 * owns or waits for a priority-inheriting futex passes its new priority on.
 *
 * The scheduler has no deadline class, so no deadline bandwidth is
 * available: every otherwise valid request for that policy is -EBUSY,
 * as Linux's sched_dl_overflow refuses bandwidth it cannot provide.
 */
static int32_t sched_apply(process_t *p, const struct sched_req *a)
{
    uint64_t online = cpu_online_mask();
    struct sched_change to;
    int policy, from, reset;
    int32_t rc;

    do {
        policy = a->policy;
        from = -1;
        if (policy < 0) {
            reset = p->sched_reset;
            policy = from = p->sched_policy;
        } else {
            reset = (a->flags & SCHED_FLAG_RESET_ON_FORK) != 0;
            if (!sched_policy_valid(policy)) {
                return -EINVAL;
            }
        }
        rc = sched_check(p, a, policy, reset);
        if (rc != 0) {
            return rc;
        }
        if (policy == SCHED_DEADLINE) {
            return (p->affinity & online) != online ? -EPERM : -EBUSY;
        }
        sched_change_of(&to, a, policy, from, reset);
    } while (!sched_change(p, &to));
    if (!to.keep) {
        pi_mutex_adjust(p);
    }
    return 0;
}

/**
 * Change a thread's policy and priority (sched_setscheduler(2)), or its
 * priority alone (sched_setparam, which passes `policy` -1 and keeps the
 * policy and its SCHED_RESET_ON_FORK).
 *
 * `uparam` points at a struct sched_param, one int. No parameter or a
 * negative pid, -EINVAL; an unreadable parameter, -EFAULT; no such thread,
 * -ESRCH; then `sched_apply`, with the thread's nice value and slice kept
 * as Linux's _sched_setscheduler keeps them, and SCHED_RESET_ON_FORK in
 * `policy` taken as the flag. SCHED_DEADLINE takes its parameters from
 * sched_setattr alone, and is -EINVAL here.
 */
static int32_t sched_set(int pid, int policy, const void __user *uparam)
{
    struct sched_req a;
    int32_t priority, rc;
    process_t *p;

    if (!uparam || pid < 0) {
        return -EINVAL;
    }
    if (copy_from_user(&priority, uparam, sizeof(priority)) != 0) {
        return -EFAULT;
    }
    p = sched_target(pid);
    if (!p) {
        return -ESRCH;
    }
    k_memset(&a, 0, sizeof(a));
    a.policy = policy;
    if (policy >= 0 && (policy & SCHED_RESET_ON_FORK)) {
        a.flags = SCHED_FLAG_RESET_ON_FORK;
        a.policy = policy & ~SCHED_RESET_ON_FORK;
    }
    a.priority = (uint32_t)priority;
    a.nice = p->nice;
    a.runtime = p->sched_slice;
    rc = sched_apply(p, &a);
    proc_ref_put(p);
    return rc;
}

/** sched_setscheduler takes pid, policy and the struct sched_param; see
 * `sched_set`. A negative policy is -EINVAL first. */
long sys_sched_setscheduler(isr_params_t *params)
{
    if ((int)SC_ARG(params, 1) < 0) {
        return -EINVAL;
    }
    return sched_set((int)SC_ARG(params, 0), (int)SC_ARG(params, 1),
                     (const void __user *)SC_ARG(params, 2));
}

/** sched_setparam takes pid and the struct sched_param; see `sched_set`. */
long sys_sched_setparam(isr_params_t *params)
{
    return sched_set((int)SC_ARG(params, 0), -1, (const void __user *)SC_ARG(params, 1));
}

/** Fill in `k` the parameters of `p`'s present policy, as Linux's
 * get_params: a deadline thread's parameters and flags, a real-time
 * thread's priority, or an ordinary thread's nice value and slice. The
 * caller holds the locks of a change of `p`. */
static void sched_get_params(const process_t *p, struct sched_attr *k)
{
    if (p->sched_policy == SCHED_DEADLINE) {
        k->sched_priority = p->rt_priority;
        k->sched_runtime = p->dl_runtime;
        k->sched_deadline = p->dl_deadline;
        k->sched_period = p->dl_period;
        k->sched_flags = (k->sched_flags & ~(uint64_t)SCHED_DL_FLAGS) | p->dl_flags;
    } else if (sched_policy_rt(p->sched_policy)) {
        k->sched_priority = p->rt_priority;
    } else {
        k->sched_nice = p->nice;
        k->sched_runtime = sched_slice_ns(p);
    }
}

/** Fill in `k` the policy of `p`, its SCHED_RESET_ON_FORK and its parameters
 * (`sched_get_params`), all of one moment, since every change of them is one
 * hold of the locks taken here (`sched_change`). */
static void sched_get_attr(process_t *p, struct sched_attr *k)
{
    uint32_t flags = sched_thread_lock(p);

    k->sched_policy = p->sched_policy;
    if (p->sched_reset) {
        k->sched_flags |= SCHED_FLAG_RESET_ON_FORK;
    }
    sched_get_params(p, k);
    sched_thread_unlock(p, flags);
}

/**
 * Copy the caller's struct sched_attr into `k`, as Linux's sched_copy_attr:
 * a size of 0 is SCHED_ATTR_SIZE_VER0's, one below that or past a page is
 * -E2BIG, and so is a larger structure than this kernel's whose further
 * bytes are not all 0, either with this kernel's size written back into
 * the caller's; the utilization clamps in a structure without them are
 * -EINVAL; and the nice value is clamped to -20 to 19. -EFAULT for bytes
 * that cannot be read.
 */
static int32_t sched_copy_attr(struct sched_attr __user *uattr, struct sched_attr *k)
{
    uint32_t size, at, n, ksize = SCHED_ATTR_SIZE_VER1;
    unsigned char buf[64];

    k_memset(k, 0, sizeof(*k));
    if (copy_from_user(&size, uattr, sizeof(size)) != 0) {
        return -EFAULT;
    }
    if (size == 0) {
        size = SCHED_ATTR_SIZE_VER0;
    }
    if (size < SCHED_ATTR_SIZE_VER0 || size > PAGE_SIZE) {
        goto too_big;
    }
    for (at = ksize; at < size; at += n) {
        uint32_t i;

        n = size - at < sizeof(buf) ? size - at : (uint32_t)sizeof(buf);
        if (copy_from_user(buf, (const char __user *)uattr + at, n) != 0) {
            return -EFAULT;
        }
        for (i = 0; i < n; i++) {
            if (buf[i] != 0) {
                goto too_big;
            }
        }
    }
    if (copy_from_user(k, uattr, size < ksize ? size : ksize) != 0) {
        return -EFAULT;
    }
    if ((k->sched_flags & SCHED_FLAG_UTIL_CLAMP) && size < SCHED_ATTR_SIZE_VER1) {
        return -EINVAL;
    }
    k->sched_nice = k->sched_nice < -20 ? -20 : (k->sched_nice > 19 ? 19 : k->sched_nice);
    return 0;

too_big:
    (void)copy_to_user(uattr, &ksize, sizeof(ksize));
    return -E2BIG;
}

/**
 * sched_setattr(pid, attr, flags): set a thread's policy and its
 * parameters from a struct sched_attr, as Linux's. No structure, a negative
 * pid or flags, -EINVAL; then `sched_copy_attr`'s errors; a policy with its
 * top bit set, -EINVAL; no such thread, -ESRCH; then `sched_apply`'s.
 * SCHED_FLAG_KEEP_POLICY keeps the thread's policy and its reset flag, and
 * SCHED_FLAG_KEEP_PARAMS checks the thread's present parameters in place of
 * the structure's and changes nothing but the reset flag.
 */
long sys_sched_setattr(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    struct sched_attr __user *uattr = (struct sched_attr __user *)SC_ARG(params, 1);
    struct sched_attr k;
    struct sched_req a;
    process_t *p;
    int32_t rc;

    if (!uattr || pid < 0 || (uint32_t)SC_ARG(params, 2) != 0) {
        return -EINVAL;
    }
    rc = sched_copy_attr(uattr, &k);
    if (rc != 0) {
        return rc;
    }
    if ((int32_t)k.sched_policy < 0) {
        return -EINVAL;
    }
    p = sched_target(pid);
    if (!p) {
        return -ESRCH;
    }
    if (k.sched_flags & SCHED_FLAG_KEEP_PARAMS) {
        uint32_t flags = sched_thread_lock(p);

        sched_get_params(p, &k);
        sched_thread_unlock(p, flags);
    }
    if ((k.sched_flags >> 32) != 0) {
        proc_ref_put(p);
        return -EINVAL; /* no flag Linux knows is there */
    }
    a.policy = (k.sched_flags & SCHED_FLAG_KEEP_POLICY) ? -1 : (int)k.sched_policy;
    a.flags = (uint32_t)k.sched_flags;
    a.nice = k.sched_nice;
    a.priority = k.sched_priority;
    a.runtime = k.sched_runtime;
    a.deadline = k.sched_deadline;
    a.period = k.sched_period;
    rc = sched_apply(p, &a);
    proc_ref_put(p);
    return rc;
}

/**
 * sched_getattr(pid, attr, size, flags): a thread's policy and parameters
 * as a struct sched_attr, as Linux's: its policy, SCHED_FLAG_RESET_ON_FORK
 * when it has it, the parameters of its policy (`sched_get_params`), and
 * no utilization clamps. As much of the structure as `size` holds is
 * written, and its size field gives that, at most this kernel's. No
 * structure, a negative pid, a size below SCHED_ATTR_SIZE_VER0 or past a
 * page, or flags, -EINVAL; no such thread, -ESRCH; -EFAULT.
 */
long sys_sched_getattr(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    uintptr_t uattr = SC_ARG(params, 1);
    uint32_t usize = (uint32_t)SC_ARG(params, 2);
    struct sched_attr k;
    process_t *p;

    if (!uattr || pid < 0 || usize > PAGE_SIZE || usize < SCHED_ATTR_SIZE_VER0 ||
        (uint32_t)SC_ARG(params, 3) != 0) {
        return -EINVAL;
    }
    p = sched_target(pid);
    if (!p) {
        return -ESRCH;
    }
    k_memset(&k, 0, sizeof(k));
    sched_get_attr(p, &k);
    proc_ref_put(p);
    k.sched_flags &= SCHED_FLAG_ALL;
    k.size = usize < SCHED_ATTR_SIZE_VER1 ? usize : SCHED_ATTR_SIZE_VER1;
    if (!user_span_ok(uattr, usize) || copy_to_user((void __user *)uattr, &k, k.size) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * A thread's policy (sched_getscheduler), with SCHED_RESET_ON_FORK when it
 * was set with it. -EINVAL for a negative pid, -ESRCH for no process.
 */
long sys_sched_getscheduler(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    process_t *p;
    long policy;

    if (pid < 0) {
        return -EINVAL;
    }
    p = sched_target(pid);
    if (!p) {
        return -ESRCH;
    }
    policy = (long)p->sched_policy | (p->sched_reset ? SCHED_RESET_ON_FORK : 0);
    proc_ref_put(p);
    return policy;
}

/**
 * A process's base scheduling priority, without PI donations, written to
 * the struct sched_param the second
 * argument points at. -EINVAL for no parameter or a negative pid, -ESRCH,
 * -EFAULT.
 */
long sys_sched_getparam(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    void __user *uparam = (void __user *)SC_ARG(params, 1);
    int32_t priority;
    process_t *p;

    if (!uparam || pid < 0) {
        return -EINVAL;
    }
    p = sched_target(pid);
    if (!p) {
        return -ESRCH;
    }
    priority = p->rt_priority;
    proc_ref_put(p);
    return copy_to_user(uparam, &priority, sizeof(priority)) != 0 ? -EFAULT : 0;
}

/**
 * The priority range of a policy, as Linux gives it whether the policy runs
 * here or not: 1 to 99 for SCHED_FIFO and SCHED_RR, 0 to 0 for the other
 * policies Linux has, and -EINVAL for a number that is none. `max` picks the
 * top of the range.
 */
static int32_t sched_priority_bound(int policy, int max)
{
    switch (policy) {
    case SCHED_FIFO:
    case SCHED_RR:
        return max ? SCHED_RT_PRIO_MAX : 1;
    case SCHED_OTHER:
    case SCHED_BATCH:
    case SCHED_IDLE:
    case SCHED_DEADLINE:
    case SCHED_EXT:
        return 0;
    default:
        return -EINVAL;
    }
}

/** sched_get_priority_max takes policy. */
long sys_sched_get_priority_max(isr_params_t *params)
{
    return sched_priority_bound((int)SC_ARG(params, 0), 1);
}

/** sched_get_priority_min takes policy. */
long sys_sched_get_priority_min(isr_params_t *params)
{
    return sched_priority_bound((int)SC_ARG(params, 0), 0);
}

/**
 * A process's round-robin time slice (sched_rr_get_interval, a timespec of
 * two longs), as `sched_rr_interval_ns` gives it. -EINVAL for a negative
 * pid, -ESRCH, -EFAULT.
 */
long sys_sched_rr_get_interval(isr_params_t *params)
{
    int pid = (int)SC_ARG(params, 0);
    struct kernel_timespec slice;
    uint64_t ns, rem;
    process_t *p;

    if (pid < 0) {
        return -EINVAL;
    }
    p = sched_target(pid);
    if (!p) {
        return -ESRCH;
    }
    ns = sched_rr_interval_ns(p);
    proc_ref_put(p);
    slice.tv_sec = (long)tick_div64(ns, 1000000000u, &rem);
    slice.tv_nsec = (long)rem;
    if (copy_to_user((void __user *)SC_ARG(params, 1), &slice, sizeof(slice)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * The CPUs a process may run on (sched_getaffinity).
 *
 * Its arguments are the pid, the size of the mask and the mask. The mask has
 * a bit for each processor the process may run on of those started, and the
 * call writes `cpu_mask_bytes()` of it and returns that count, as Linux
 * returns the bytes it wrote; the C library clears the rest of a larger
 * set. -EINVAL for a length shorter than that or not a multiple of the
 * caller's long,
 * -ESRCH for no process, -EFAULT.
 */
long sys_sched_getaffinity(isr_params_t *params)
{
    unsigned long len = SC_ARG(params, 1);
    unsigned long bytes = cpu_mask_bytes();
    process_t *p;
    uint64_t mask;
    uint32_t flags;

    if (len < bytes || (len & (cpu_mask_unit() - 1u)) != 0) {
        return -EINVAL;
    }
    p = sched_target((int)SC_ARG(params, 0));
    if (!p) {
        return -ESRCH;
    }
    flags = spin_lock_irqsave(&p->pi_lock);
    mask = p->affinity & cpu_online_mask();
    spin_unlock_irqrestore(&p->pi_lock, flags);
    proc_ref_put(p);
    if (copy_to_user((void __user *)SC_ARG(params, 2), &mask, bytes) != 0) {
        return -EFAULT;
    }
    return (long)bytes;
}

/**
 * The page-aligned range of [`addr`, `addr` + `len`) in `*start` and `*end`,
 * as the mlock calls take it: the address rounded down and the length,
 * with what that adds, rounded up. 0, or -EINVAL for a range that wraps
 * past the end of the address space.
 */
static int32_t lock_range(uintptr_t addr, uintptr_t len, uintptr_t *start, uintptr_t *end)
{
    *start = addr & ~(uintptr_t)(PAGE_SIZE - 1);
    *end = addr + len;
    if (*end < addr) {
        return -EINVAL;
    }
    *end = (*end + PAGE_SIZE - 1) & ~(uintptr_t)(PAGE_SIZE - 1);
    return *end < *start ? -EINVAL : 0;
}

/** The change of `do_mlock` in the regions `vm`, under their lock held to
 * write: 0 or -errno, with the range, page-aligned, in `*start` and
 * `*end`. */
static int32_t mlock_change(vm_space_t *vm, uintptr_t addr, uintptr_t len, uint32_t bits,
                            uintptr_t *start, uintptr_t *end)
{
    uintptr_t have;
    int32_t rc = lock_range(addr, len, start, end);

    if (rc != 0 || *start == *end) {
        return rc;
    }
    if (bits) {
        have = (vm_locked(vm) - vm_locked_in(vm, *start, *end)) / PAGE_SIZE;
        if (!mem_lock_room(have, (*end - *start) / PAGE_SIZE)) {
            return -ENOMEM;
        }
    }
    mm_note_anon(current_proc->mm, *start, *end);
    rc = vm_lock(vm, *start, *end, bits);
    paging_huge_split_edges(current_proc->mm, *start, *end);
    if (rc == -2) {
        vma_exhausted("mlock");
    }
    return rc != 0 ? -ENOMEM : 0;
}

/**
 * Lock [addr, addr + len) with the lock bits `bits`, VM_PROT_LOCKED with or
 * without VM_PROT_LOCKONFAULT, or unlock it with 0, as Linux's do_mlock and
 * munlock: the range must be mapped without a gap, and a device's regions
 * in it are left as they are. A lock is EPERM for a process without
 * privilege whose RLIMIT_MEMLOCK is 0, and ENOMEM when the pages the range
 * would add to those already locked pass it; the pages are then brought in
 * unless locked on fault, and EAGAIN tells that memory ran out first, with
 * the range locked, after a wait for reclaim (`populate_wait`). -ENOMEM for
 * a gap, when a split has no room, or, with the rest of the range locked, for
 * a region of memfd_secret, which is left unlocked and uncounted: Linux's
 * mlock_fixup passes such a region over and its populate then fails on it, and
 * for a guard page, which the populate stops at, the range locked. An unlock
 * leaves such a region as it is.
 */
static long do_mlock(uintptr_t addr, uintptr_t len, uint32_t bits)
{
    uintptr_t start = 0, end = 0;
    struct mm *mm;
    int32_t rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    if (bits && !mlock_allowed()) {
        return -EPERM;
    }
    mm = current_proc->mm;
    mmap_write_lock(mm);
    rc = mlock_change(&mm->vm, addr, len, bits, &start, &end);
    mmap_unlock(mm);
    mm_reap();
    if (rc != 0 || start == end || !bits) {
        return rc;
    }
    rc = populate_wait(start, end, 0);
    return rc == -EFAULT ? -ENOMEM : rc != 0 ? -EAGAIN : 0;
}

/**
 * mlock(addr, len): lock the pages of a range in memory, as `do_mlock`
 * says. Swap passes a locked page over; the lock brings the pages in,
 * counts them in VmLck, holds them to RLIMIT_MEMLOCK and keeps madvise from
 * dropping them.
 */
long sys_mlock(isr_params_t *params)
{
    return do_mlock(SC_ARG(params, 0), SC_ARG(params, 1), VM_PROT_LOCKED);
}

/** munlock(addr, len): unlock the pages of a range, which must be mapped
 * without a gap; -ENOMEM otherwise. */
long sys_munlock(isr_params_t *params)
{
    return do_mlock(SC_ARG(params, 0), SC_ARG(params, 1), 0);
}

/** mlock2(addr, len, flags): mlock, or with MLOCK_ONFAULT (1) a lock of
 * the pages as they are touched; -EINVAL for another flag. */
long sys_mlock2(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 2);

    if (flags & ~1u) {
        return -EINVAL;
    }
    return do_mlock(SC_ARG(params, 0), SC_ARG(params, 1),
                    VM_PROT_LOCKED | (flags ? VM_PROT_LOCKONFAULT : 0u));
}

/**
 * mlockall(flags): lock every region now with MCL_CURRENT (1), and every
 * region mmap and brk make from now on with MCL_FUTURE (2), each on fault
 * with MCL_ONFAULT (4); a device's regions are never locked. -EINVAL for
 * no flag, MCL_ONFAULT alone or an unknown one; -EPERM for a process
 * without privilege whose RLIMIT_MEMLOCK is 0; -ENOMEM under MCL_CURRENT
 * when the whole address space is larger than the limit, as Linux compares
 * total_vm. A flag set replaces the last: MCL_FUTURE given and then left
 * out stops locking new regions. MCL_CURRENT brings the pages in unless
 * MCL_ONFAULT is given, waiting for memory (`populate_wait`), and succeeds
 * though a page could not be had, as Linux's does.
 */
long sys_mlockall(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 0);
    uint32_t bits = VM_PROT_LOCKED | ((flags & 4u) ? VM_PROT_LOCKONFAULT : 0u);
    struct mm *mm;
    vm_space_t *vm;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    if (flags == 0 || (flags & ~7u) || flags == 4u) {
        return -EINVAL;
    }
    if (!mlock_allowed()) {
        return -EPERM;
    }
    mm = current_proc->mm;
    vm = &mm->vm;
    mmap_write_lock(mm);
    if ((flags & 1u) && !mem_lock_room(0, vm_total(vm) / PAGE_SIZE)) {
        mmap_unlock(mm);
        return -ENOMEM;
    }
    vm->def_prot = (flags & 2u) ? bits : 0u;
    if (flags & 1u) {
        mm_note_anon(mm, 0, ~(uintptr_t)0);
        vm_lock_all(vm, bits);
    }
    mmap_unlock(mm);
    if ((flags & 1u) && !(flags & 4u)) {
        (void)populate_wait(USER_ADDR_MIN, USER_ADDR_MAX, POPULATE_PAST);
    }
    return 0;
}

/** munlockall(): unlock every region and stop locking new ones; 0. */
long sys_munlockall(isr_params_t *params)
{
    (void)params;
    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    mmap_write_lock(current_proc->mm);
    current_proc->mm->vm.def_prot = 0;
    mm_note_anon(current_proc->mm, 0, ~(uintptr_t)0);
    vm_lock_all(&current_proc->mm->vm, 0);
    mmap_unlock(current_proc->mm);
    return 0;
}

/* What mincore finds of a page in the page tables: no page in memory, whether
 * it is in swap alone or was never brought in; a page, mapped or in the swap
 * cache; or none in a region of a file, which is then asked. */
#define INCORE_OUT 0u
#define INCORE_IN  1u
#define INCORE_ASK 2u

/** Whether mincore tells the caller which pages of the mapped file `f` are in
 * memory: only for a file the caller owns or could write, since the pages of
 * another tell what other processes read, as Linux's can_do_mincore judges
 * (mm/mincore.c). Shared anonymous memory has no file to ask about. */
static int mincore_may(const struct vm_file *f)
{
    const fd_entry_t *e = filemap_entry(f);
    struct vfs_stat st;
    struct vfs_ref r;

    if (!e || !e->ofd->vmnt) {
        return 1;
    }
    r.mnt = e->ofd->vmnt;
    r.node = e->ofd->vnode;
    return vfs_getattr(r.mnt, r.node, &st) == 0 &&
           (inode_owner_or_capable(st.uid) || cred_access_attrs(&r, &st, CRED_W, 0) == 0);
}

/** Answer for the `count` pages of the file `f` from `pgoff` on, whose `in` has
 * what the page tables say: each page they lack by the file's pages in memory
 * (`filemap_incore`), and every page as in memory when the caller may not know
 * (`mincore_may`). May sleep. */
static void mincore_file(const struct vm_file *f, uint32_t pgoff, uint8_t *in, uint32_t count)
{
    int may = mincore_may(f);
    uint32_t i, have = 0;

    for (i = 0; i < count; i++) {
        if (may && i % 32u == 0) {
            have = filemap_incore(f, pgoff + i, count - i < 32u ? count - i : 32u);
        }
        if (!may) {
            in[i] = INCORE_IN;
        } else if (in[i] == INCORE_ASK) {
            in[i] = (uint8_t)(have >> (i % 32u) & 1u);
        }
    }
}

/**
 * Fill `in` for the pages of the current process from `addr` on, at most
 * `count` and none past the end of the region there, as `sys_mincore` answers.
 * The page tables are read in a read hold of the regions' lock, and the file
 * is asked with the lock let go, since that may sleep, and only when the
 * tables lack a page. Returns the pages filled, or 0 when no region has `addr`.
 */
static uint32_t mincore_chunk(uintptr_t addr, uint8_t *in, uint32_t count)
{
    struct mm *mm = current_proc->mm;
    struct vm_file *f = NULL;
    uint32_t i, pgoff = 0, asked = 0;
    const vma_t *r;

    mmap_read_lock(mm);
    r = vm_find(&mm->vm, addr);
    if (!r) {
        mmap_unlock(mm);
        return 0;
    }
    if (count > (r->end - addr) / PAGE_SIZE) {
        count = (uint32_t)((r->end - addr) / PAGE_SIZE);
    }
    for (i = 0; i < count; i++) {
        int have = paging_user_incore(mm->dir, addr + (uintptr_t)i * PAGE_SIZE);

        if (have > 0) {
            in[i] = INCORE_IN;
        } else {
            in[i] = r->file && have < 0 ? INCORE_ASK : INCORE_OUT;
            asked = 1;
        }
    }
    if (r->file && asked) {
        f = r->file;
        pgoff = r->pgoff + (uint32_t)((addr - r->start) / PAGE_SIZE);
        vm_file_get(f);
    }
    mmap_unlock(mm);
    if (f) {
        mincore_file(f, pgoff, in, count);
        vm_file_put(f);
    }
    return count;
}

/**
 * mincore takes a page-aligned address, a length and a byte for each page,
 * which gets 1 when the page is in memory and 0 when it is not. A page the
 * caller has no entry for is in memory when its file has it there
 * (`mincore_file`), as Linux asks the page cache: one that another process
 * read, or that a fork left to the child to fault in. The pages are answered
 * some at a time, and the bytes stored outside every lock, as Linux's fills
 * a page of bytes at a time (mm/mincore.c).
 * -EINVAL for an address not page-aligned, -ENOMEM for a range with a gap,
 * -EFAULT.
 */
long sys_mincore(isr_params_t *params)
{
    uintptr_t addr = SC_ARG(params, 0);
    uint8_t in[256];
    uintptr_t pages, i, start, end, covered;
    uint32_t n;
    int32_t rc;

    if (!current_proc || !current_proc->mm) {
        return -ESRCH;
    }
    if (addr & (PAGE_SIZE - 1)) {
        return -EINVAL;
    }
    rc = lock_range(addr, SC_ARG(params, 1), &start, &end);
    if (rc != 0) {
        return rc;
    }
    mmap_read_lock(current_proc->mm);
    covered = vm_covered(&current_proc->mm->vm, start, end);
    mmap_unlock(current_proc->mm);
    if (covered != end - start) {
        return -ENOMEM;
    }
    pages = (end - start) / PAGE_SIZE;
    for (i = 0; i < pages && rc == 0; i += n) {
        n = pages - i < sizeof(in) ? (uint32_t)(pages - i) : (uint32_t)sizeof(in);
        n = mincore_chunk(addr + i * PAGE_SIZE, in, n);
        if (n == 0) {
            rc = -ENOMEM; /* unmapped meanwhile */
        } else if (copy_to_user((void __user *)(SC_ARG(params, 2) + i), in, n) != 0) {
            rc = -EFAULT;
        }
        sched_give_way();
    }
    mm_reap();
    return rc;
}

/**
 * The CPU and NUMA node the caller runs on (getcpu): the processor's number
 * and node 0, the one node, stored where the first two arguments point
 * unless either is null. The processor may change as soon as the call
 * returns, as on Linux. The third, the old cache argument, is ignored, as
 * Linux ignores it. -EFAULT for a word that cannot be written.
 */
long sys_getcpu(isr_params_t *params)
{
    uint32_t cpu = arch_cpu_id();
    uint32_t zero = 0;

    if ((SC_ARG(params, 0) &&
         copy_to_user((void __user *)SC_ARG(params, 0), &cpu, sizeof(cpu)) != 0) ||
        (SC_ARG(params, 1) &&
         copy_to_user((void __user *)SC_ARG(params, 1), &zero, sizeof(zero)) != 0)) {
        return -EFAULT;
    }
    return 0;
}

/**
 * personality, the execution domain, takes the new value, or 0xFFFFFFFF to read
 * it, and the old value is returned. The domain, the low byte, must be
 * PER_LINUX (0) or PER_LINUX32 (8), the domains of Linux programs on x86, else
 * -EINVAL. The flag bits above it are kept, and the next exec reads one:
 * ADDR_NO_RANDOMIZE, which GDB and `setarch -R` set, places the new image
 * at fixed addresses (`exec_layout`). The others change nothing.
 */
long sys_personality(isr_params_t *params)
{
    uint32_t old;

    if (!current_proc) {
        return -ESRCH;
    }
    old = current_proc->persona;
    if (SC_ARG(params, 0) != 0xFFFFFFFFu) {
        if ((SC_ARG(params, 0) & 0xFFu) != 0 && (SC_ARG(params, 0) & 0xFFu) != 8u) {
            return -EINVAL;
        }
        current_proc->persona = (uint32_t)SC_ARG(params, 0);
    }
    return (int32_t)old;
}

/**
 * Set the CPUs a process may run on (sched_setaffinity).
 *
 * Its arguments are the pid, the size of the mask and the mask. At most
 * `cpu_mask_bytes()` are read, as Linux reads no more than its own mask's
 * size, and a shorter mask is zero past its end. The process is bound to the
 * started processors the mask has (`sched_set_affinity`), and moves off one
 * it no longer has; a mask with none fails with -EINVAL. -EFAULT, then
 * -ESRCH, then -EPERM for a caller that may not change the target, then
 * -EBUSY for a SCHED_DEADLINE target and a mask without every processor
 * started, whose bandwidth was admitted against them all, in Linux's order.
 */
long sys_sched_setaffinity(isr_params_t *params)
{
    unsigned long len = SC_ARG(params, 1);
    uint64_t mask = 0;
    process_t *p;
    int32_t rc = 0;

    if (len > cpu_mask_bytes()) {
        len = cpu_mask_bytes();
    }
    if (copy_from_user(&mask, (const void __user *)SC_ARG(params, 2), len) != 0) {
        return -EFAULT;
    }
    p = sched_target((int)SC_ARG(params, 0));
    if (!p) {
        return -ESRCH;
    }
    mask &= cpu_online_mask();
    if (!sched_may_change(p)) {
        rc = -EPERM;
    } else if (p->sched_policy == SCHED_DEADLINE && mask != cpu_online_mask()) {
        rc = -EBUSY; /* Linux's dl_task_check_affinity */
    } else if (mask == 0) {
        rc = -EINVAL;
    } else {
        sched_set_affinity(p, mask);
    }
    proc_ref_put(p);
    return rc;
}

/* The prctl options this kernel has; every other is EINVAL, as Linux returns
 * for an option it does not have. */
#define PR_SET_PDEATHSIG 1

#define PR_GET_PDEATHSIG 2

#define PR_GET_DUMPABLE 3

#define PR_SET_DUMPABLE 4

#define PR_SET_NAME 15

#define PR_GET_SECCOMP 21

#define PR_SET_SECCOMP 22

#define PR_GET_TIMERSLACK 30

#define PR_SET_TIMERSLACK 29

#define PR_GET_NAME 16

#define PR_SET_CHILD_SUBREAPER 36

#define PR_GET_CHILD_SUBREAPER 37

#define PR_SET_NO_NEW_PRIVS 38

#define PR_GET_NO_NEW_PRIVS 39

#define PR_CAPBSET_READ 23

#define PR_CAPBSET_DROP 24

#define PR_CAP_AMBIENT 47

#define PR_GET_KEEPCAPS 7

#define PR_SET_KEEPCAPS 8

#define PR_GET_SECUREBITS 27

#define PR_SET_SECUREBITS 28

#define PR_SET_THP_DISABLE 41

#define PR_GET_THP_DISABLE 42

/* PR_CAP_AMBIENT's operations, its second argument. */
#define PR_CAP_AMBIENT_IS_SET    1
#define PR_CAP_AMBIENT_RAISE     2
#define PR_CAP_AMBIENT_LOWER     3
#define PR_CAP_AMBIENT_CLEAR_ALL 4

/** Whether `cap` is in the two words of the set `set`. */
static int cap_in(const uint32_t *set, unsigned long cap)
{
    return (set[cap >> 5] & (1u << (cap & 31u))) != 0;
}

/**
 * prctl's PR_CAP_AMBIENT, the operation `op` with the capability `cap` and
 * the last two arguments `rest`, which must be 0, as Linux's `cap_task_prctl`
 * takes it. PR_CAP_AMBIENT_IS_SET answers whether `cap` is in the ambient
 * set, 1 or 0; PR_CAP_AMBIENT_RAISE adds it, for a thread that has it in
 * its permitted (`cap_word`) and inheritable sets and no
 * SECBIT_NO_CAP_AMBIENT_RAISE, else -EPERM; PR_CAP_AMBIENT_LOWER takes it
 * out, and PR_CAP_AMBIENT_CLEAR_ALL, whose `cap` must be 0 too, empties the
 * set. -EINVAL for another operation or a capability past CAP_LAST_CAP,
 * -ENOMEM.
 */
static long prctl_ambient(unsigned long op, unsigned long cap, unsigned long rest)
{
    const struct cred *old = current_proc->cred;
    uint32_t word = (uint32_t)cap >> 5, bit = 1u << (cap & 31u);
    struct cred *c;

    if (op == PR_CAP_AMBIENT_CLEAR_ALL ? cap != 0 || rest != 0 : cap > CAP_LAST_CAP || rest != 0) {
        return -EINVAL;
    }
    switch (op) {
    case PR_CAP_AMBIENT_IS_SET:
        return cap_in(old->cap_amb, cap);
    case PR_CAP_AMBIENT_RAISE:
        if (!(cap_word(current_proc, word) & bit) || !cap_in(old->cap_inh, cap) ||
            (old->securebits & SECBIT_NO_CAP_AMBIENT_RAISE)) {
            return -EPERM;
        }
        break;
    case PR_CAP_AMBIENT_LOWER:
    case PR_CAP_AMBIENT_CLEAR_ALL:
        break;
    default:
        return -EINVAL;
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    if (op == PR_CAP_AMBIENT_RAISE) {
        c->cap_amb[word] |= bit;
    } else if (op == PR_CAP_AMBIENT_LOWER) {
        c->cap_amb[word] &= ~bit;
    } else {
        c->cap_amb[0] = c->cap_amb[1] = 0;
    }
    cred_commit(c);
    return 0;
}

/** Commit the calling thread's credentials with the securebits `bits`: 0, or
 * -ENOMEM. */
static long securebits_set(uint32_t bits)
{
    struct cred *c = cred_prepare();

    if (!c) {
        return -ENOMEM;
    }
    c->securebits = bits;
    cred_commit(c);
    return 0;
}

/**
 * prctl's PR_SET_THP_DISABLE: set the address space's `thp_disable` to `on`
 * under the regions' lock held to write, whose wait SIGKILL ends, as Linux's
 * `mmap_write_lock_killable`, so that no fault or collapse maps a huge page
 * across the change. 0, or -EINTR, which restarts nothing, when SIGKILL ended
 * the wait.
 */
static long prctl_thp_disable(int on)
{
    long rc = mmap_write_lock_killable(current_proc->mm);

    if (rc == 0) {
        current_proc->mm->thp_disable = on;
        mmap_unlock(current_proc->mm);
    } else {
        current_proc->restart_kind = RESTART_NONE;
    }
    return rc;
}

/**
 * prctl's PR_SET_SECUREBITS, which makes `bits` the calling thread's
 * securebits, as Linux's `cap_task_prctl` takes them: -EPERM for a thread
 * without CAP_SETPCAP in its user namespace, a change of a locked bit, a
 * lock taken off, or a bit Linux has not defined among the four it keeps
 * (SECBIT_ALL_BITS) and their locks.
 */
static long prctl_securebits(unsigned long bits)
{
    uint32_t old = current_proc->cred->securebits;

    if ((((old & SECBIT_ALL_LOCKS) >> 1) & (old ^ bits)) != 0 ||
        (old & SECBIT_ALL_LOCKS & ~bits) != 0 ||
        (bits & ~(unsigned long)(SECBIT_ALL_LOCKS | SECBIT_ALL_BITS)) != 0 ||
        !cap_holds(current_proc, CAP_SETPCAP)) {
        return -EPERM;
    }
    return securebits_set((uint32_t)bits);
}

/**
 * prctl's PR_SET_KEEPCAPS, which sets SECBIT_KEEP_CAPS when `on` is 1 and
 * clears it when it is 0, so that a change of every user id from root keeps
 * the permitted set (`caps_fix_setuid`) until the next exec. -EINVAL for
 * another value, -EPERM while SECBIT_KEEP_CAPS_LOCKED is set.
 */
static long prctl_keepcaps(unsigned long on)
{
    uint32_t old = current_proc->cred->securebits;

    if (on > 1) {
        return -EINVAL;
    }
    if (old & SECBIT_KEEP_CAPS_LOCKED) {
        return -EPERM;
    }
    return securebits_set(on ? old | SECBIT_KEEP_CAPS : old & ~SECBIT_KEEP_CAPS);
}

/**
 * prctl's PR_CAPBSET_READ and PR_CAPBSET_DROP, for the option `option` with
 * the capability `cap`. PR_CAPBSET_READ answers whether `cap` is in the
 * bounding set, 1 or 0, and PR_CAPBSET_DROP takes it out for good, for a
 * thread that holds CAP_SETPCAP in its user namespace, else -EPERM; an exec
 * then gives the capability to no image that has it neither inheritable
 * nor ambient (`exec_ids`). A capability past CAP_LAST_CAP is -EINVAL.
 */
static long prctl_bset(unsigned long option, unsigned long cap)
{
    struct cred *c;

    if (cap > CAP_LAST_CAP) {
        return -EINVAL;
    }
    if (option == PR_CAPBSET_READ) {
        return cap_in(current_proc->cred->bset_lost, cap) ? 0 : 1;
    }
    if (!cap_holds(current_proc, CAP_SETPCAP)) {
        return -EPERM;
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    c->bset_lost[cap >> 5] |= 1u << (cap & 31u);
    cred_commit(c);
    return 0;
}

/** PR_SET_TIMERSLACK: give the caller the timer slack `ns`, or its default
 * for 0; nothing under a real-time or deadline policy, which has none. The
 * thread's lock is held, under which another thread's scheduling call stores
 * the policy with the slack that belongs to it (`sched_change`). */
static void prctl_set_slack(unsigned long ns)
{
    process_t *p = current_proc;
    uint32_t flags = spin_lock_irqsave(&p->pi_lock);

    if (!sched_policy_rt(p->sched_policy) && p->sched_policy != SCHED_DEADLINE) {
        p->timer_slack_ns = ns == 0 ? p->default_timer_slack_ns : ns;
    }
    spin_unlock_irqrestore(&p->pi_lock, flags);
}

/**
 * Operations on the calling process (prctl).
 *
 * Its arguments are the option and four more, each as Linux takes it:
 *
 * PR_SET_PDEATHSIG sets the signal, 1 to 64 or 0 for none, that this
 * process receives when its parent exits (`reparent_children` posts it), and
 * PR_GET_PDEATHSIG stores it as an int at the second argument.
 *
 * PR_GET_DUMPABLE returns whether the process is dumpable, and
 * PR_SET_DUMPABLE sets it to 0 or 1. The flag is the address space's, so
 * every thread of the process has the one flag; it decides whether the
 * process may leave a core file (`terminate_core`), and whether a caller
 * without effective uid 0 may trace it or open its /proc/PID/mem.
 *
 * PR_SET_NAME sets the program name `/proc/<pid>/stat` and ps show from the
 * string at the second argument, cut to 15 bytes, and PR_GET_NAME stores the
 * name's 16 bytes, NUL-padded, at the second argument.
 *
 * PR_SET_CHILD_SUBREAPER marks the process a child subreaper when the
 * second argument is not 0 and clears the mark when it is, and
 * PR_GET_CHILD_SUBREAPER stores the mark, 0 or 1, as an int at the second
 * argument. The mark is the process's, for all its threads: when a
 * descendant's parent ends, the orphan goes to the nearest ancestor so
 * marked rather than to init (`reparent_children`).
 *
 * PR_SET_NO_NEW_PRIVS, with the second argument 1 and the rest 0, sets
 * no_new_privs for good: fork passes it on and exec then ignores set-id bits.
 * PR_GET_NO_NEW_PRIVS, with every argument 0, returns it.
 *
 * PR_GET_SECCOMP returns the thread's seccomp mode, and PR_SET_SECCOMP sets
 * the strict mode, or adds the filter at the third argument, as seccomp(2)
 * does.
 *
 * PR_CAPBSET_READ and PR_CAPBSET_DROP read and drop a capability of the
 * bounding set (`prctl_bset`), and PR_CAP_AMBIENT reads and changes the
 * ambient set (`prctl_ambient`). PR_GET_SECUREBITS returns the securebits
 * and PR_SET_SECUREBITS sets them (`prctl_securebits`); PR_GET_KEEPCAPS
 * returns SECBIT_KEEP_CAPS, 0 or 1, and PR_SET_KEEPCAPS sets it
 * (`prctl_keepcaps`).
 *
 * PR_SET_THP_DISABLE, with the last three arguments 0, turns transparent huge
 * pages off in the address space when the second argument is not 0 and back on
 * when it is, under the regions' lock held to write, as Linux sets it, so that
 * no fault or collapse under way maps a huge page after it returns, -EINTR when
 * SIGKILL ends the wait for that lock; PR_GET_THP_DISABLE, with every argument
 * 0, returns the setting, 0 or 1 (mm.h, `thp_disable`).
 *
 * PR_SET_TIMERSLACK sets the thread's timer slack to the second argument in
 * nanoseconds, or with 0 to its default, the slack it had at fork, and
 * changes nothing for a real-time or deadline thread, whose slack stays 0;
 * PR_GET_TIMERSLACK returns the slack, as Linux's prctl does.
 *
 * Returns 0 or the value asked for; -EINVAL for any other option, a signal
 * past 64, a dumpable value other than 0 and 1, or arguments not as above;
 * -EFAULT for a pointer that cannot be read or written.
 *
 * An option reads or stores a word or the name of
 * the calling thread, its process or its address space, which other threads
 * read as Linux's do, replaces the thread's own credentials, or changes its
 * filters under the signal state's lock.
 */
long sys_prctl(isr_params_t *params)
{
    uintptr_t arg2 = SC_ARG(params, 1);
    unsigned long rest = SC_ARG(params, 2) | SC_ARG(params, 3) | SC_ARG(params, 4);
    int32_t value;
    uint32_t irq;
    char name[sizeof(current_proc->comm)];

    switch (SC_ARG(params, 0)) {
    case PR_SET_PDEATHSIG:
        if (arg2 > KSIG_MAX) {
            return -EINVAL;
        }
        /* Under the list lock, so that the end of the parent finds the
         * signal set, or this thread finds its new parent. */
        irq = tasklist_write_lock();
        current_proc->pdeath_signal = (uint32_t)arg2;
        tasklist_write_unlock(irq);
        return 0;
    case PR_GET_PDEATHSIG:
        value = (int32_t)current_proc->pdeath_signal;
        return copy_to_user((void __user *)arg2, &value, sizeof(value)) != 0 ? -EFAULT : 0;
    case PR_GET_DUMPABLE:
        return (int32_t)current_proc->mm->dumpable;
    case PR_SET_DUMPABLE:
        if (arg2 > 1) {
            return -EINVAL;
        }
        current_proc->mm->dumpable = (uint32_t)arg2;
        return 0;
    case PR_SET_NAME:
        k_memset(name, 0, sizeof(name));
        if (strncpy_from_user(name, (const char __user *)arg2, sizeof(name) - 1) == -EFAULT) {
            return -EFAULT;
        }
        name[sizeof(name) - 1] = '\0';
        k_memcpy(current_proc->comm, name, sizeof(name));
        return 0;
    case PR_GET_NAME:
        k_memcpy(name, current_proc->comm, sizeof(name));
        return copy_to_user((void __user *)arg2, name, sizeof(name)) != 0 ? -EFAULT : 0;
    case PR_SET_CHILD_SUBREAPER:
        current_proc->tg->child_subreaper = arg2 != 0;
        return 0;
    case PR_GET_CHILD_SUBREAPER:
        value = current_proc->tg->child_subreaper ? 1 : 0;
        return copy_to_user((void __user *)arg2, &value, sizeof(value)) != 0 ? -EFAULT : 0;
    case PR_SET_NO_NEW_PRIVS:
        if (arg2 != 1 || rest != 0) {
            return -EINVAL;
        }
        current_proc->no_new_privs = 1;
        return 0;
    case PR_GET_NO_NEW_PRIVS:
        if (arg2 != 0 || rest != 0) {
            return -EINVAL;
        }
        return current_proc->no_new_privs ? 1 : 0;
    case PR_GET_SECCOMP:
        return (int32_t)current_proc->seccomp_mode;
    case PR_SET_SECCOMP:
        return seccomp_prctl_set((uint32_t)arg2, SC_ARG(params, 2));
    case PR_CAPBSET_READ:
    case PR_CAPBSET_DROP:
        return prctl_bset(SC_ARG(params, 0), arg2);
    case PR_CAP_AMBIENT:
        return prctl_ambient(arg2, SC_ARG(params, 2), SC_ARG(params, 3) | SC_ARG(params, 4));
    case PR_GET_SECUREBITS:
        return (long)current_proc->cred->securebits;
    case PR_SET_SECUREBITS:
        return prctl_securebits(arg2);
    case PR_GET_KEEPCAPS:
        return (current_proc->cred->securebits & SECBIT_KEEP_CAPS) ? 1 : 0;
    case PR_SET_KEEPCAPS:
        return prctl_keepcaps(arg2);
    case PR_SET_THP_DISABLE:
        if (rest != 0) {
            return -EINVAL;
        }
        return prctl_thp_disable(arg2 != 0);
    case PR_GET_THP_DISABLE:
        if (arg2 != 0 || rest != 0) {
            return -EINVAL;
        }
        return current_proc->mm->thp_disable ? 1 : 0;
    case PR_GET_TIMERSLACK:
        return current_proc->timer_slack_ns > (uint64_t)(unsigned long)-1
                   ? (long)(unsigned long)-1
                   : (long)(unsigned long)current_proc->timer_slack_ns;
    case PR_SET_TIMERSLACK:
        prctl_set_slack(arg2);
        return 0;
    default:
        return -EINVAL;
    }
}

/* The versions of capget's and capset's header: the first has one word of
 * each set, the other two two words. */
#define CAP_VERSION_1 0x19980330u

#define CAP_VERSION_2 0x20071026u

#define CAP_VERSION_3 0x20080522u

struct cap_data {
    uint32_t effective;
    uint32_t permitted;
    uint32_t inheritable;
};

/**
 * Read the version at the start of the header at `uhdr` and the number of
 * words it gives each set into `*words`. An unknown version is -EINVAL,
 * with the version this kernel prefers written back into the header, which
 * is how Linux tells a program the version to use. The pid after it is read
 * only by a call that needs it (`cap_pid_in`), so a query of the version
 * through a header whose version word ends a page works as on Linux. -EFAULT
 * for a null header or one that cannot be read or written.
 */
static int32_t cap_version_in(uintptr_t uhdr, uint32_t *words)
{
    uint32_t version, preferred = CAP_VERSION_3;

    if (!uhdr || copy_from_user(&version, (const void __user *)uhdr, sizeof(version)) != 0) {
        return -EFAULT;
    }
    if (version == CAP_VERSION_1) {
        *words = 1;
        return 0;
    }
    if (version == CAP_VERSION_2 || version == CAP_VERSION_3) {
        *words = 2;
        return 0;
    }
    if (copy_to_user((void __user *)uhdr, &preferred, sizeof(preferred)) != 0) {
        return -EFAULT;
    }
    return -EINVAL;
}

/** The pid in the header at `uhdr`, after its version, into `*pid`. */
static int32_t cap_pid_in(uintptr_t uhdr, int32_t *pid)
{
    if (copy_from_user(pid, (const void __user *)(uhdr + 4u), sizeof(*pid)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** The capability sets of the thread `pid` names, the caller for 0, as the
 * two words of each in `d`, read from one record of its credentials; 0, or
 * -ESRCH for a pid that names no thread. */
static int32_t cap_read(uint32_t pid, struct cap_data *d)
{
    const process_t *p;
    const struct cred *c;
    int32_t rc = -ESRCH;
    uint32_t i;

    rcu_read_lock();
    p = pid == 0 ? current_proc : proc_named(pid);
    if (!proc_pid_gone(p)) {
        c = proc_cred(p);
        for (i = 0; i < 2; i++) {
            d[i].permitted = cred_cap_prm(c, i);
            d[i].effective = cred_cap_eff(c, i);
            d[i].inheritable = c->cap_inh[i];
        }
        rc = 0;
    }
    rcu_read_unlock();
    return rc;
}

/**
 * capget takes header and the sets' words.
 *
 * The sets of the thread the header's pid names, the caller for 0: the
 * effective set (`cap_eff_word`), the permitted set (`cap_word`) and the
 * inheritable set (`cap_inh`). With a null
 * second argument the call is a query of the version alone, and returns 0 even
 * for an unknown version, over which the preferred one is written
 * (`cap_version_in`). -ESRCH for a pid that names no thread, -EINVAL for a
 * negative one or an unknown version, -EFAULT for memory that cannot be read
 * or written.
 */
long sys_capget(isr_params_t *params)
{
    struct cap_data d[2];
    uint32_t words;
    int32_t pid;
    int32_t rc = cap_version_in(SC_ARG(params, 0), &words);

    if (rc != 0 || SC_ARG(params, 1) == 0) {
        return (SC_ARG(params, 1) == 0 && rc == -EINVAL) ? 0 : rc;
    }
    rc = cap_pid_in(SC_ARG(params, 0), &pid);
    if (rc != 0) {
        return rc;
    }
    if (pid < 0) {
        return -EINVAL;
    }
    k_memset(d, 0, sizeof(d));
    rc = cap_read((uint32_t)pid, d);
    if (rc != 0) {
        return rc;
    }
    if (copy_to_user((void __user *)SC_ARG(params, 1), d, words * sizeof(d[0])) != 0) {
        return -EFAULT;
    }
    return 0;
}

/**
 * capset takes header and the sets' words.
 *
 * The calling thread's effective, permitted and inheritable sets become
 * those it gives, as Linux's `cap_capset` takes them: bits past
 * CAP_LAST_CAP are ignored; a pid other than 0 and the caller's is -EPERM,
 * as is a permitted set wider than the thread's, an effective set wider
 * than the new permitted one, or an inheritable set with a capability not
 * already inheritable that is outside the bounding set or, for a thread
 * without CAP_SETPCAP in its effective set, outside its permitted set. The
 * ambient set keeps only what is in both the new permitted and inheritable
 * sets. Chromium's zygote gives up every capability in each process it
 * forks; bubblewrap and systemd keep those a command is to have, in the
 * inheritable set too, and raise them ambient (`prctl_ambient`) so that an
 * exec keeps them. An unknown version is -EINVAL, and memory that cannot be
 * read -EFAULT.
 */
long sys_capset(isr_params_t *params)
{
    struct cap_data d[2];
    const process_t *p = current_proc;
    const struct cred *old = p->cred;
    struct cred *c;
    uint32_t words, i;
    int32_t pid;
    int32_t rc = cap_version_in(SC_ARG(params, 0), &words);
    int setpcap = cap_holds(p, CAP_SETPCAP);

    if (rc != 0) {
        return rc;
    }
    rc = cap_pid_in(SC_ARG(params, 0), &pid);
    if (rc != 0) {
        return rc;
    }
    if (pid != 0 && pid != (int32_t)pid_seen(p->pid)) {
        return -EPERM;
    }
    k_memset(d, 0, sizeof(d));
    if (!SC_ARG(params, 1) ||
        copy_from_user(d, (const void __user *)SC_ARG(params, 1), words * sizeof(d[0])) != 0) {
        return -EFAULT;
    }
    for (i = 0; i < 2; i++) {
        uint32_t valid = CAP_FULL_WORD(i);
        uint32_t held = cap_word(p, i);
        uint32_t inh_room = valid & ~old->bset_lost[i];

        d[i].effective &= valid;
        d[i].permitted &= valid;
        d[i].inheritable &= valid;
        if (!setpcap && (d[i].inheritable & ~(old->cap_inh[i] | held)) != 0) {
            return -EPERM;
        }
        if ((d[i].permitted & ~held) != 0 || (d[i].effective & ~d[i].permitted) != 0 ||
            (d[i].inheritable & ~(old->cap_inh[i] | inh_room)) != 0) {
            return -EPERM;
        }
    }
    c = cred_prepare();
    if (!c) {
        return -ENOMEM;
    }
    c->caps_own = 1;
    for (i = 0; i < 2; i++) {
        c->cap_prm[i] = d[i].permitted;
        c->cap_eff[i] = d[i].effective;
        c->cap_inh[i] = d[i].inheritable;
        c->cap_amb[i] &= d[i].permitted & d[i].inheritable;
    }
    cred_commit(c);
    return 0;
}
