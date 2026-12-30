#!/usr/bin/python3
"""wsl-worktree-build.py: give each new worktree of a team loop its `build` link.

Runs as root on the testing host, as the unit rach2-worktree-build. The kernel
reports a new directory under a loop's ~/rach2/build/worktrees, and `build` in
it becomes a link to a directory in /tmp, which is memory, before git has
checked a file out. The sources stay in the worktree. The link and the directory
are made with the loop's own rights. A worktree that has a `build` is left as it is.
After a restart of WSL, copy it to /tmp/worktree-build.py there and start it,
before the loops:

    systemd-run --unit=rach2-worktree-build -p Restart=always \
        /usr/bin/python3 /tmp/worktree-build.py
"""
import ctypes, os, pwd, struct, sys, time

LOOPS = ["toksaitov-" + x for x in "admsv"]
IN_MOVED_TO, IN_CREATE, IN_IGNORED, IN_ISDIR = 0x80, 0x100, 0x8000, 0x40000000

libc = ctypes.CDLL(None, use_errno=True)


def link(user, tree):
    """As `user`, make tree/build a link into memory unless it exists."""
    pid = os.fork()
    if pid:
        os.waitpid(pid, 0)
        return
    try:
        who = pwd.getpwnam(user)
        os.initgroups(user, who.pw_gid)
        os.setgid(who.pw_gid)
        os.setuid(who.pw_uid)
        os.umask(0o002)
        build, to = tree + "/build", "/tmp/build-tmp-" + user + tree + "/build"
        if os.path.lexists(build):
            own = "a link" if os.path.islink(build) else "ON THE DISK"
            print("%s: has a build already, %s" % (tree, own), flush=True)
        else:
            os.makedirs(to + "/tmp", exist_ok=True)
            os.symlink(to, build)
            print("%s: build is in memory" % tree, flush=True)
    except OSError as e:
        print("%s: failed: %s" % (tree, e), flush=True)
    os._exit(0)


def watch(fd, user):
    """Watch the loop's worktrees; -1 while the directory is not there."""
    path = "/home/%s/rach2/build/worktrees" % user
    return libc.inotify_add_watch(fd, path.encode(), IN_CREATE | IN_MOVED_TO)


def main():
    fd = libc.inotify_init()
    if fd < 0:
        sys.exit("worktree-build: inotify_init failed")
    names = {}
    for user in LOOPS:
        wd = watch(fd, user)
        if wd < 0:
            sys.exit("worktree-build: no worktrees of " + user)
        names[wd] = user
    print("watching the worktrees of " + ", ".join(LOOPS), flush=True)
    while True:
        data, at = os.read(fd, 65536), 0
        while at < len(data):
            wd, mask, _, size = struct.unpack_from("iIII", data, at)
            name = data[at + 16:at + 16 + size].rstrip(b"\0").decode()
            at += 16 + size
            if mask & IN_IGNORED and wd in names:
                user = names.pop(wd)
                new = watch(fd, user)
                while new < 0:
                    time.sleep(1)
                    new = watch(fd, user)
                names[new] = user
            elif mask & IN_ISDIR and wd in names:
                user = names[wd]
                link(user, "/home/%s/rach2/build/worktrees/%s" % (user, name))


main()
