# One Steam start with no toplevel

The disk round 2 of the paired run on 2026-12-23 failed to bring up the sign-in window. The Rach2 guest ran the x86-64 kernel of 2109e501ce, whose `uname` reports Linux 6.18.0-rach2, with 4 processors and 8 GiB and free flushes. The runtime was on the disk, after two starts with the bound tmpfs runtime. The host load was 28.06, 34.52, 25.53. Start was 08:06:39 UTC+6; the window was still missing at 08:09:05, at least 146 s later. The run was stopped after its cgroup was killed.

At that point the reader of the toplevels of the benchmark's compositor returned an empty list. The sampler's Python process was in `do_select`, the outer Steam and pv-adverb in `do_wait`, the inner Steam and several webhelper processes in `do_sys_poll`, and two webhelper processes in `futex_wait_queue`. All processes were of the test guest.

Steam's web helper log, on the guest's clock (UTC+5):

```
[2026-12-23 07:06:52] SP DesktopLoginWindow_uid0: STARTUP BrowserCreated t=2.315 +0.0ms from create
[2026-12-23 07:06:52] SP DesktopLoginWindow_uid0: WasHidden 1: (0, 0) 700x440
[2026-12-23 07:06:52] SP DesktopLoginWindow_uid0: STARTUP LoadStart t=2.320 +4.9ms from create
[2026-12-23 07:06:52] SP DesktopLoginWindow_uid0: STARTUP LoadEnd t=2.324 +8.6ms from create
[2026-12-23 07:06:52] SP DesktopLoginWindow_uid0-'Sign in to': WasHidden 0: (0, 0) 700x440
[2026-12-23 07:06:55] Disabling GPU acceleration due to runtime detect
[2026-12-23 07:06:55] Disabling GPU acceleration: Disabled/RuntimeDetect
```

The client later checked its update manifest and found the installed version 1797911173 current. The preceding two successful memory starts had the corresponding login-window creation and `WasHidden 0` lines, as well as the same logged initial window position.

The kernel log from uptime 500 to 680 s contained only the routine unmounts, tmpfs mounts, pivots and detaches, ending before the wait with these lines:

```
[  512.600000] vfs: mounted: tmpfs on /tmp/newroot/tmp/newroot/var/pressure-vessel/ldso (tmpfs)
[  512.600000] vfs: mounted: tmpfs on /tmp/newroot/tmp/newroot/run/host/fonts-cache (tmpfs)
[  512.600000] vfs: mounted: tmpfs on /tmp/newroot/tmp/newroot/tmp/.X11-unix (tmpfs)
[  512.604000] vfs: detached: /tmp/newroot/tmp/oldroot
[  512.604000] vfs: pivoted: /tmp/newroot/tmp/newroot
[  512.604000] vfs: detached: /tmp/newroot/tmp
```

The labwc and Xwayland journal queries for the interval both returned `-- No entries --`. I restarted the desktop without first preserving labwc's redirected log in `/run/start6858`, which `desk.sh down` removed, so that evidence is missing. The result file for the failed start was not made before the forced stop. The retry after a new `desk.sh up` and a new tmpfs copy drew the window in 13.382 s, and the remaining pairs all drew it. The cause of the first failure is unresolved. A recurrence needs the live compositor log, toplevels, the Xwayland window tree, the process states and a picture before restarting anything.
