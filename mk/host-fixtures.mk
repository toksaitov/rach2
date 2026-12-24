# Extracted host fixtures use the ordinary compiler and the extractor of
# tests/host/fixtures/extract.c.
HOST_FIXTURE_PREFIX ?= build/tests/host-suite/scripts
HOST_VFS_PREFIX ?= build/tests/host-suite
HOST_KERNEL_COMMON = -std=c99 -D_DEFAULT_SOURCE -D_FORTIFY_SOURCE=0
ifeq ($(OS),Windows_NT)
HOST_KERNEL_COMMON += -g -O1 -D_WIN32_WINNT=0x0A00 -static
HOST_KERNEL_THREADS =
else
HOST_KERNEL_COMMON += -fsanitize=address,undefined -fno-sanitize-recover=all -g -O1
HOST_KERNEL_THREADS = -pthread
endif
HOST_KERNEL_REPRODUCIBLE = $(if $(filter Darwin,$(shell uname -s)),-Wl$(comma)-reproducible)
comma := ,

# The extractor that copies kernel definitions into the fixtures' .inc files.
HOST_EXTRACT ?= $(HOST_FIXTURE_PREFIX)/extract
$(HOST_EXTRACT): tests/host/fixtures/extract.c mk/host-fixtures.mk
	@mkdir -p $(@D)
	$(HOSTCC) -std=c99 -O1 -Wall -Wextra -Werror -o $@ tests/host/fixtures/extract.c
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif

$(HOST_FIXTURE_PREFIX)/chown-sources/chown_plan.inc: rach2/sys/fs/vfs.h rach2/sys/lib/kerrno.h rach2/sys/proc/process.h rach2/sys/syscall_fs.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/fs/vfs.h '#define VFS_SET_' 'struct vfs_stat' -f rach2/sys/lib/kerrno.h '#define EPERM' -f rach2/sys/proc/process.h '#define proc_privileged|PROC_FS|current_fs' cred_fsuid cred_fsgid -f rach2/sys/syscall_fs.c cred_in_suppl cred_in_group chown_setid_bits write_setid_bits chown_rule vfs_chown_plan

$(HOST_FIXTURE_PREFIX)/chown: tests/host/fixtures/chown_plan.c $(HOST_FIXTURE_PREFIX)/chown-sources/chown_plan.inc $(HOST_EXTRACT) rach2/sys/fs/vfs.h rach2/sys/lib/kerrno.h rach2/sys/proc/process.h rach2/sys/syscall_fs.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/chown-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/chown-sources -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/chown-sources/00-chown_plan.o.d -MT $@ -c tests/host/fixtures/chown_plan.c -o $(HOST_FIXTURE_PREFIX)/chown-sources/00-chown_plan.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/chown-sources/00-chown_plan.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/chown-sources/00-chown_plan.o.d

$(HOST_FIXTURE_PREFIX)/krffs_open-sources/vfs_open.inc: rach2/sys/fs/vfs.c rach2/sys/fs/sleeplock.c rach2/sys/fs/nodelock.c rach2/sys/block/loop.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/block/loop.c 'struct loop_device' loop_backs -f rach2/sys/fs/sleeplock.c '#define DEP_CALLER|SLEEP_LOCK_' sleep_caller sleep_killed sleep_should_ask sleep_lets sleep_may_turn sleep_raise sleep_count sleep_count_wait sleep_count_late sleep_wake sleep_state sleep_unlist sleep_admit sleep_pass sleep_settle sleep_enqueue sleep_turn sleep_spin sleep_own sleep_wait sleep_note sleep_take sleep_lock_take sleep_record_hold sleep_lock_give sleep_lock_held -f rach2/sys/fs/vfs.c '#define VFS_S_IF|MOUNT_HASH|WALK_SYNTH|WALK_REST_|WALK_AGAIN|WALK_ENDS|WALK_OTHER|WALK_NAMED|WALK_READS|WALK_KEEPS|WALK_BIG|WALK_DONE|WALK_DOTS' '#define DRAIN_SLOTS' '#define HOP_' vfs_mount_slots mount_slot mount_chain vfs_mount_gone mount_base mount_rdonly nodes_big node_lock node_unlock node_hold node_put vfs_ref_hold vfs_ref_put mount_count_add vfs_mount_index enter_draining enter_refused mount_line mount_visit lines_sum lines_open kernel_visits vfs_mount_visits vfs_mount_refs vfs_mount_get vfs_mount_put drain_slot outlasted_left mount_leave vfs_leave vfs_kernel_leave vfs_enter enter_again vfs_ns_lock vfs_ns_unlock walk_attrs vfs_may_access may_search_as may_search may_follow_link mount_in_view mount_covering streq path_under path_last mount_entry_name mount_named_at covering_enter named_enter walk_unlock vfs_walk_unlock walk_root walk_call_again walk_seen_take walk_goes_again walk_answer walk_hold_add walk_hold_drop walk_top ref_move_node walk_to_mount_root named_in_rest climbs walk_leaf walk_pages walk_splice walk_last_comp walk_is_link walk_rest_through walk_rest_len walk_name_root walk_name_add walk_name_text nameless_up walk_name_end 'struct walk_record' 'struct walk_rules' walk_rules_init walk_magic walk_link_ok mount_link_ok walk_follow_ok walk_name_anchor walk_anchor_root walk_scope_begin walk_xdev_begin walk_xdev walk_dotdot_ok walk_end_ok text_climbs walk_jump walk_target walk_at_end walk_creates walk_sys_link_kept walk_rest_kind walk_rest_follow_ok walk_record_clear walk_by_table walk_cacheable walk_starts cached_end_ok attrs_ns_locked cached_put cached_take vfs_place_len cached_hop_root 'struct hop_memo' hop_memo_slot hop_memo_find mount_stacked cached_hop_match cached_hop_take cached_hop_node cached_stands cached_reach cached_cross cached_hop walk_component 'struct walk_dots' 'struct walk_links' 'struct walk' walk_put walk_drop walk_dots_put walk_dots_drop walk_dots_shift walk_dots_push walk_grab walk_take_holds walk_unlazy walk_big walk_small walk_whole walk_event walk_go_entered walk_go walk_go_up walk_cross_big walk_cross walk_root_of walk_hops walk_hop walk_to_root walk_from_cwd walk_start walk_search_held walk_search walk_lookup_free walk_lookup_big walk_lookup walk_spliced walk_link_text walk_link_read walk_follow vfs_getattr walk_keep_last walk_down walk_tables 'struct synth_node' synth_dir_kind synth_walk_mode walk_found path_has_dots name_enters cached_named walk_into_named walk_named walk_up_mount synth_count synth_hold proc_walk_parent walk_up walk_past_file walk_leaves_link walk_step walk_rest_judge walk_rest_back walk_rest_link walk_rest_found 'struct synth_tail' proc_walk_rest walk_rest proc_walk_dot walk_takes_rest search_by_all node_covered walk_plain_here walk_plain_search walk_plain_to walk_plain_name walk_plain_last walk_plain walk_path walk_end walk_open walk_close walk_run vfs_walk_begin vfs_root_mounted resolve_path resolve_once vfs_resolve_cached vfs_resolve_attrs vfs_resolve replay_found vfs_resolve_entry vfs_ref_release vfs_desc_open vfs_release vfs_desc_close handle_node vfs_write vfs_truncate watched_node guard_flags guard_node vfs_fallocate vfs_open_node vfs_open_cut name_begin name_end names_kind names_begin names_end name_left create_named vfs_create vfs_create_open synth_object_link proc_child -f rach2/sys/fs/nodelock.c base_of vfs_file_locked ref_node vfs_node_lock vfs_node_unlock vfs_write_lock vfs_write_unlock

$(HOST_FIXTURE_PREFIX)/krffs_open-sources/syscall_open.inc: rach2/sys/syscall_fs.c rach2/sys/syscall_internal.h rach2/sys/syscall_fs.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/syscall_fs.c '#define O_|CRED_|S_IF|RECHECK_|CALL_|OPEN_GO' -f rach2/sys/syscall_internal.h '#define CRED_' -f rach2/sys/syscall_fs.c name_is device_name open_device_name leaf_is_dot walk_handoff link_through open_link_target mode_strip_umask node_make file_locks_changes file_lock file_unlock open_truncate dir_recheck dir_lock 'struct unlocked_path' 'struct name_walk' create_in open_create open_mounted_check open_mounted_node path_starts name_has_objects recorded_text ofd_record_path open_direct_refused open_install_kind open_install open_synth_node 'struct handle_want' open_found open_file do_open

$(HOST_FIXTURE_PREFIX)/krffs_open: tests/host/fixtures/krffs_open.c rach2/sys/fs/fd.c tests/host/compat/vfs_name_none.c tests/host/compat/dir_held_host.c rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c tests/host/fixtures/krffs_open_threads.c tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c tests/host/compat/bkl_none.c tests/host/compat/kirq_none.c tests/host/compat/rcu_none.c $(HOST_FIXTURE_PREFIX)/krffs_open-sources/vfs_open.inc $(HOST_FIXTURE_PREFIX)/krffs_open-sources/syscall_open.inc $(HOST_EXTRACT) rach2/sys/fs/vfs.c rach2/sys/fs/nodelock.c rach2/sys/block/loop.c rach2/sys/syscall_fs.c rach2/sys/syscall_internal.h $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/krffs_open-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/00-krffs_open.o.d -MT $@ -c tests/host/fixtures/krffs_open.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/00-krffs_open.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/01-fd.o.d -MT $@ -c rach2/sys/fs/fd.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/01-fd.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/02-vfs_name_none.o.d -MT $@ -c tests/host/compat/vfs_name_none.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/02-vfs_name_none.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/03-kstring.o.d -MT $@ -c rach2/sys/lib/kstring.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/03-kstring.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/04-kctypes.o.d -MT $@ -c rach2/sys/lib/kctypes.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/04-kctypes.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/05-krffs_open_threads.o.d -MT $@ -c tests/host/fixtures/krffs_open_threads.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/05-krffs_open_threads.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/06-spinlock_host.o.d -MT $@ -c tests/host/compat/spinlock_host.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/06-spinlock_host.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/07-atomic_host.o.d -MT $@ -c tests/host/compat/atomic_host.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/07-atomic_host.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/08-bkl_none.o.d -MT $@ -c tests/host/compat/bkl_none.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/08-bkl_none.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/09-kirq_none.o.d -MT $@ -c tests/host/compat/kirq_none.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/09-kirq_none.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/10-rcu_none.o.d -MT $@ -c tests/host/compat/rcu_none.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/10-rcu_none.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_open-sources -DRACH2_HOSTTEST -DRACH2_HOST_CPU -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_open-sources/11-dir_held_host.o.d -MT $@ -c tests/host/compat/dir_held_host.c -o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/11-dir_held_host.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/krffs_open-sources/00-krffs_open.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/01-fd.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/02-vfs_name_none.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/03-kstring.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/04-kctypes.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/05-krffs_open_threads.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/06-spinlock_host.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/07-atomic_host.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/08-bkl_none.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/09-kirq_none.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/10-rcu_none.o $(HOST_FIXTURE_PREFIX)/krffs_open-sources/11-dir_held_host.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/krffs_open-sources/00-krffs_open.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/01-fd.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/02-vfs_name_none.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/03-kstring.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/04-kctypes.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/05-krffs_open_threads.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/06-spinlock_host.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/07-atomic_host.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/08-bkl_none.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/09-kirq_none.o.d $(HOST_FIXTURE_PREFIX)/krffs_open-sources/10-rcu_none.o.d

$(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/kfs_data.inc: rach2/sys/fs/vfs.c rach2/sys/fs/sleeplock.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/fs/sleeplock.c '#define DEP_CALLER|SLEEP_LOCK_' sleep_caller sleep_killed sleep_should_ask sleep_lets sleep_may_turn sleep_raise sleep_count sleep_count_wait sleep_count_late sleep_wake sleep_state sleep_unlist sleep_admit sleep_pass sleep_settle sleep_enqueue sleep_turn sleep_spin sleep_own sleep_wait sleep_note sleep_take sleep_lock_take sleep_record_hold sleep_lock_give sleep_lock_held -f rach2/sys/fs/vfs.c mount_base vfs_ns_lock vfs_ns_unlock kfs_read_locked kfs_write_locked kfs_truncate_locked kfs_fsync_locked kfs_readdir_locked kfs_read kfs_write kfs_truncate kfs_fsync kfs_readdir

$(HOST_FIXTURE_PREFIX)/krffs_root_lock: tests/host/fixtures/krffs_root_lock.c rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c tests/host/fixtures/krffs_open_threads.c tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c tests/host/compat/atomic_host.c $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/kfs_data.inc $(HOST_EXTRACT) rach2/sys/fs/vfs.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/00-krffs_root_lock.o.d -MT $@ -c tests/host/fixtures/krffs_root_lock.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/00-krffs_root_lock.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/01-kstring.o.d -MT $@ -c rach2/sys/lib/kstring.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/01-kstring.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/02-kctypes.o.d -MT $@ -c rach2/sys/lib/kctypes.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/02-kctypes.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/03-krffs_open_threads.o.d -MT $@ -c tests/host/fixtures/krffs_open_threads.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/03-krffs_open_threads.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/04-spinlock_host.o.d -MT $@ -c tests/host/compat/spinlock_host.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/04-spinlock_host.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/05-kirq_none.o.d -MT $@ -c tests/host/compat/kirq_none.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/05-kirq_none.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc $(HOST_KERNEL_THREADS) -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/06-atomic_host.o.d -MT $@ -c tests/host/compat/atomic_host.c -o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/06-atomic_host.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/00-krffs_root_lock.o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/01-kstring.o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/02-kctypes.o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/03-krffs_open_threads.o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/04-spinlock_host.o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/05-kirq_none.o $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/06-atomic_host.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/00-krffs_root_lock.o.d $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/01-kstring.o.d $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/02-kctypes.o.d $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/03-krffs_open_threads.o.d $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/04-spinlock_host.o.d $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/05-kirq_none.o.d $(HOST_FIXTURE_PREFIX)/krffs_root_lock-sources/06-atomic_host.o.d

$(HOST_FIXTURE_PREFIX)/krffs_stat-sources/krffs_stat_types.inc: rach2/sys/arch/i686/uabi.h rach2/sys/fs/vfs.h rach2/sys/arch/i686/uabi.h rach2/sys/syscall_fs.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/arch/i686/uabi.h 'struct linux_stat' 'struct user_stat' -f rach2/sys/fs/vfs.h 'struct vfs_stat' -f rach2/sys/arch/i686/uabi.h '#define STAT_SET_INO' -f rach2/sys/syscall_fs.c 'struct kstat'

$(HOST_FIXTURE_PREFIX)/krffs_stat-sources/krffs_stat_funcs.inc: rach2/sys/syscall_fs.c rach2/sys/fs/vfs.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/syscall_fs.c path_names_dir stat64_put stat64_node_times stat64_root_times krffs_fill_stat64 stat_times_from_stat64 stat_node_times stat_root_times stat64_locked old_stat_put old_stat_root_node do_old_stat -f rach2/sys/fs/vfs.c kfs_getattr

# This fixture resolves only KRFFS nodes. Its synth_stat stub also serves
# the synthetic branch of the stat calls that now take a held reference.
$(HOST_FIXTURE_PREFIX)/krffs_stat: tests/host/fixtures/krffs_stat.c rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/krffs_stat_types.inc $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/krffs_stat_funcs.inc $(HOST_EXTRACT) rach2/sys/arch/i686/uabi.h rach2/sys/fs/vfs.h rach2/sys/syscall_fs.c rach2/sys/fs/vfs.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/krffs_stat-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -I $(HOST_FIXTURE_PREFIX)/krffs_stat-sources -DRACH2_HOSTTEST -ffreestanding '-Dsynth_stat_ref(ref,vp,kst,follow)=synth_stat(vp,kst,follow)' -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/00-krffs_stat.o.d -MT $@ -c tests/host/fixtures/krffs_stat.c -o $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/00-krffs_stat.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -I $(HOST_FIXTURE_PREFIX)/krffs_stat-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/01-kstring.o.d -MT $@ -c rach2/sys/lib/kstring.c -o $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/01-kstring.o
	$(HOSTCC) $(HOST_KERNEL_COMMON) -I $(HOST_FIXTURE_PREFIX)/krffs_stat-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/02-kctypes.o.d -MT $@ -c rach2/sys/lib/kctypes.c -o $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/02-kctypes.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/00-krffs_stat.o $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/01-kstring.o $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/02-kctypes.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/00-krffs_stat.o.d $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/01-kstring.o.d $(HOST_FIXTURE_PREFIX)/krffs_stat-sources/02-kctypes.o.d

$(HOST_FIXTURE_PREFIX)/pagecache-sources/syscall_sync.inc: rach2/sys/syscall_fs.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/syscall_fs.c pc_sync_wait sync_all sys_sync

$(HOST_FIXTURE_PREFIX)/pagecache-sources/disk_recovery.inc: rach2/kernel.c rach2/sys/fs/bcache.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/kernel.c krffs_window_write krffs_disk_write krffs_root_mark_and_reap -f rach2/sys/fs/bcache.c flush_firsts write_failed_mark

$(HOST_FIXTURE_PREFIX)/pagecache: tests/host/pagecache_hosttest.c $(HOST_FIXTURE_PREFIX)/pagecache-sources/disk_recovery.inc $(HOST_FIXTURE_PREFIX)/pagecache-sources/syscall_sync.inc $(HOST_EXTRACT) rach2/sys/syscall_fs.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/pagecache-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/pagecache-sources -DRACH2_HOSTTEST -ffreestanding -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -iquote rach2/sys -iquote rach2/sys/lib -iquote rach2/sys/proc -DPAGECACHE_SYNC_HOSTTEST -Wno-empty-body -I rach2/sys/arch/x86 -I rach2/sys/arch/i686 -I utils -I krffs -I tests/host/compat -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/pagecache-sources/00-pagecache_hosttest.o.d -MT $@ -c tests/host/pagecache_hosttest.c -o $(HOST_FIXTURE_PREFIX)/pagecache-sources/00-pagecache_hosttest.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/pagecache-sources/00-pagecache_hosttest.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/pagecache-sources/00-pagecache_hosttest.o.d

$(HOST_FIXTURE_PREFIX)/kstack-sources/kstack.inc: rach2/sys/arch/i686/cpu.h rach2/sys/syscall_proc.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/arch/i686/cpu.h '#define PAGE_SIZE|KERNEL_STACK_SIZE' -f rach2/sys/syscall_proc.c kstack_alloc kstack_free kstack_overrun_pid

$(HOST_FIXTURE_PREFIX)/kstack: tests/host/fixtures/kstack.c $(HOST_FIXTURE_PREFIX)/kstack-sources/kstack.inc $(HOST_EXTRACT) rach2/sys/proc/process.h rach2/sys/arch/i686/cpu.h rach2/sys/syscall_proc.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/kstack-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/kstack-sources -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/kstack-sources/00-kstack.o.d -MT $@ -c tests/host/fixtures/kstack.c -o $(HOST_FIXTURE_PREFIX)/kstack-sources/00-kstack.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/kstack-sources/00-kstack.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/kstack-sources/00-kstack.o.d

$(HOST_FIXTURE_PREFIX)/endothers-sources/endothers.inc: rach2/sys/proc/process.c rach2/sys/syscall_proc.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/proc/process.c proc_is_kthread -f rach2/sys/syscall_proc.c proc_end_others exec_alone exec_one_thread

$(HOST_FIXTURE_PREFIX)/endothers: tests/host/fixtures/endothers.c $(HOST_FIXTURE_PREFIX)/endothers-sources/endothers.inc $(HOST_EXTRACT) rach2/sys/proc/process.c rach2/sys/syscall_proc.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_FIXTURE_PREFIX)/endothers-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_FIXTURE_PREFIX)/endothers-sources -MMD -MP -MF $(HOST_FIXTURE_PREFIX)/endothers-sources/00-endothers.o.d -MT $@ -c tests/host/fixtures/endothers.c -o $(HOST_FIXTURE_PREFIX)/endothers-sources/00-endothers.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_FIXTURE_PREFIX)/endothers-sources/00-endothers.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_FIXTURE_PREFIX)/endothers-sources/00-endothers.o.d

$(HOST_VFS_PREFIX)/vfs_unmount-sources/unmount.inc: rach2/sys/fs/vfs.c $(HOST_EXTRACT)
	@mkdir -p $(@D)
	$(HOST_EXTRACT) $@ -f rach2/sys/fs/vfs.c streq log_path vfs_mount_gone mount_permanent mount_state_set 'struct drain_wait' drain_on drained drained_kernel drain_wait mount_remove unmount_abandoned unmount_target unmount_below_gone unmount_found mount_loose mount_kept detached_free op_keeps op_outlasts reap_pass vfs_reap_detached 'struct umount_walk' umount_walk_begin umount_walk_drop umount_walk_end umount_walk umount_force volume_note mount_last volume_last volume_going unmount_over volume_settle vfs_do_umount unmount_bind unmount_write unmount_hide unmount_shut unmount_drained mounts_off places_put unmount_whole unmount_mount

$(HOST_VFS_PREFIX)/vfs_unmount: tests/system/fixtures/vfs_unmount.c $(HOST_VFS_PREFIX)/vfs_unmount-sources/unmount.inc $(HOST_EXTRACT) rach2/sys/fs/vfs.c $(HOST_KERNEL_FIXTURE_INPUTS)
	@mkdir -p $(HOST_VFS_PREFIX)/vfs_unmount-sources
	$(HOSTCC) $(HOST_KERNEL_COMMON) -Wall -Wextra -Werror -I $(HOST_VFS_PREFIX)/vfs_unmount-sources -MMD -MP -MF $(HOST_VFS_PREFIX)/vfs_unmount-sources/00-vfs_unmount.o.d -MT $@ -c tests/system/fixtures/vfs_unmount.c -o $(HOST_VFS_PREFIX)/vfs_unmount-sources/00-vfs_unmount.o
	$(HOSTCC) $(filter -fsanitize=% -g -pthread -static,$(HOST_KERNEL_COMMON) $(HOST_KERNEL_THREADS)) $(HOST_KERNEL_REPRODUCIBLE) -o $@ $(HOST_VFS_PREFIX)/vfs_unmount-sources/00-vfs_unmount.o
ifeq ($(OS),Windows_NT)
	@if test -f $@.exe; then mv $@.exe $@; fi
endif
-include $(HOST_VFS_PREFIX)/vfs_unmount-sources/00-vfs_unmount.o.d
