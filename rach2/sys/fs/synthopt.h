/*
 * synthopt.h: the mount options of proc, devpts and devtmpfs, as mount(2),
 * a remount and fsconfig(2) give them.
 */
#ifndef _SYNTHOPT_H_
#define _SYNTHOPT_H_

#include "synthfs.h"
#include "vfs.h"
#include "../tty/pty.h"

/** Take the options of `options`, NULL for none, into the view `v` of a
 * mount of proc, which keeps what no option names, as a remount on Linux
 * does: hidepid=, gid= and subset=pid (proc(5)). 0, -EINVAL with `v` as it
 * was for another option or a value that cannot be, or -ENOMEM. */
int proc_options_take(const char *options, struct synth_view *v);
/** Judge one option of proc for fsconfig(2): 0 or -EINVAL. */
int proc_option(const char *key, const char *value);
/** Emit the options of the view `v` of a mount of proc. */
void proc_options_emit(const struct synth_view *v, vfs_option_emit emit, void *out);

/** Take the options of `options`, NULL for none, into `o`, Linux's defaults
 * for what none names: uid=, gid=, mode=, ptmxmode=, max= and newinstance,
 * which every mount is. 0, -EINVAL with `o` as it was, or -ENOMEM. */
int devpts_options_take(const char *options, struct pts_options *o);
/** Judge one option of devpts for fsconfig(2): 0 or -EINVAL. */
int devpts_option(const char *key, const char *value);
/** Emit the options `o` of an instance of devpts. */
void devpts_options_emit(const struct pts_options *o, vfs_option_emit emit, void *out);

/** Judge the options of devtmpfs: mode=, size= and nr_inodes=, which systemd
 * and mount(8) give and which change nothing, since /dev takes no memory for
 * its nodes and has its own mode. 0, -EINVAL, or -ENOMEM. */
int devtmpfs_options_take(const char *options);
/** Judge one option of devtmpfs for fsconfig(2): 0 or -EINVAL. */
int devtmpfs_option(const char *key, const char *value);

#endif /* _SYNTHOPT_H_ */
