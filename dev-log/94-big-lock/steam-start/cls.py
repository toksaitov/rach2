import sys,re; sys.path.insert(0,'.')
import d,t
from collections import Counter
G=[('sockets, pipes, reads, writes',r'unix_|sock_|_skb|skb_|sendmsg|recvmsg|do_writev|vfs_writev|__sys_recv|__sys_send|vfs_read|vfs_write|ksys_read|ksys_write|pipe_|send_core|recv_core|file_read|file_write|sys_read$|sys_write$|sys_pread|eventfd_|writev'),
('names: open, stat, access, close',r'openat|filename_|path_openat|link_path_walk|statx|vfs_getattr|fstat|access|readlink|getname|walk_|resolve_|__fput|dentry_open|open_flags|init_file|canonical|cached_|close_fd|iterate_dir|getdents'),
('mmap, mprotect, munmap, madvise',r'mmap|munmap|unmap|unmapped_area|mprotect|madvise|vma_|mas_|mab_|mtree|regions_|zap_|folios?_|free_pages|paging_|ptl_|get_user_pages'),
('ptrace',r'ptrace|access_remote_vm'),
('poll, epoll, select',r'poll'),('futex',r'futex'),('fork, exec, exit',r'fork|clone|exec|exit_mm|do_exit|copy_process'),
('entry and return of all calls',r'^(do_syscall_64|x64_sys_call|entry_|exit_to_user_mode_loop|_syscall_handler|isr_syscall|syscall_entry|isr_syscall_at|do_fast_syscall_32|__do_fast_syscall_32|syscall_enter_from|ia32_|\.fast32_call|syscall_run)')]
ENTRY={'do_syscall_64','x64_sys_call','exit_to_user_mode_loop','_syscall_handler','isr_syscall','syscall_entry','isr_syscall_at','ia32_fast_syscall','.fast32_call','syscall_run','entry_SYSCALL_64_after_hwframe','do_fast_syscall_32','__do_fast_syscall_32','syscall_enter_from_user_mode_prepare','entry_SYSENTER_compat_after_hwframe','isr_leave','isr_leave_work','isr_router_locked','_dispatch','chain_action','seccomp_check','__seccomp_filter','bpf_prog_run'}
def cls(cs,en,fr):
    n=en.split()[-1]
    if en in('syscall 999',) or cs=='other calls':
        if en.startswith('syscall') and fr and fr[0] in ENTRY: return 'entry and return of all calls'
        for g,r in G:
            if any(re.search(r,x) for x in fr): return g
        return 'other calls'
    if en.startswith('syscall') and fr and fr[0] in ENTRY: return 'entry and return of all calls'
    if cs in('sockets','read, write'): return G[0][0]
    if cs in('interrupts','kernel threads'): return 'interrupts and kernel threads'
    return cs
def table():
    T={}
    for k in ('new','linux'):
        c=Counter()
        for cs,en,fr,ms in d.rows(k,d.S[k]): c[cls(cs,en,fr)]+=ms
        T[k]=c
    return T
if __name__=='__main__':
    T=table()
    for g,v in T['new'].most_common(): print('%-40s %6.0f %6.0f %6.0f'%(g,v,T['linux'][g],v-T['linux'][g]))
    print([g for g in T['linux'] if g not in T['new']], sum(T['new'].values()),sum(T['linux'].values()))
    for k in('new','linux'):
        c=Counter()
        for cs,en,fr,ms in d.rows(k,d.S[k]):
            if cls(cs,en,fr)=='other calls': c[en+': '+' < '.join(fr[:3])]+=ms
        print(k,[(a,round(b)) for a,b in c.most_common(14)])
