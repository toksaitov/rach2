#!/bin/sh
#
# release.sh: release milestone M at commit SHA: test SHA with a full run on
# each machine, install it on the Lenovo, move master to it and close M.
#
# Usage: release.sh [-r] [-o] [-c N]... [-s STATE] M SHA
#        release.sh -i [-r] [-o] -f DETAIL [-s STATE] M SHA
#        release.sh -p [-o] [-s STATE] M SHA
#        release.sh -a MACHINE [-s STATE] M SHA
#
# M is the number of a GitHub milestone, whose description names its branch
# as `board.sh milestone M` reads it, and SHA a commit already pushed to
# that branch that contains origin/master, so that master can move to it by
# fast-forward. Each -c N names another open milestone whose branch SHA
# contains, released with M: the record says `also N`, and the close closes N
# and archives its cards after M's, so that milestones whose branches were
# joined at their end, or that share M's branch as a stack, take one
# release. The manager starts the script detached in the tmux session
# `rach2-release`, and starts it again with the same arguments when it ended
# without finishing; it then resumes from its record. It runs on the owner's
# computer, which reaches the testing host as `ssh testing` and the Lenovo on
# its network. A release has these steps,
# each of which the record below lists once it is done:
#
# * full: `full.yml` of M's branch runs every suite on both architectures
#   from clean at SHA, and then the i686 cases on the x86-64 kernel, the ia32
#   profile of tests/Readme.md, on a runner of the one machine that SHA's
#   `tools/ci/site` selects. The run is found by its title, `Release tests
#   of SHORT for milestone M` with SHORT the first eight digits of SHA, and a
#   start after the record was made, so a release started again does not
#   start a second. A run that fails gives the failures of its artifact
#   `failures`, `ARCH:ITEM` words, ARCH being i686, x86_64 or ia32, or
#   `runner` when it has none. A run that is cancelled or does not finish is
#   started again, at most three runs in all. GitHub runs no suites while
#   its runners are off: where the machines file has `release full wsl`, the
#   release starts no run of `full.yml`, and the step is done by -f.
# * The other machines: tools/flow/machines names them and gives each run's
#   settings. Each runs every case of both architectures but those of the
#   style suite, which the full run checks once, and those of a suite none of
#   whose cases runs on the machine's host system, with the selection that
#   `etude run -N` allocates in the same copy just before, on the in-house
#   build that the copy keeps between releases. The Mac's run, mac, is `etude
#   run routine-sequence phase_first_run`, started with the full run,
#   detached as `release.sh -m ID M SHA`, in the copy and the admission site
#   under build/machines/mac of this clone. Windows' run, windows, is on the
#   same testing host, in the copy the machines file names, which a bundle of
#   M's branch updates to SHA, and has two parts. `etude run routine-prepare
#   phase_first_run` builds its preparation from the start of the full run,
#   under a claim in WSL's admission, `etude-launch build` with Windows'
#   JOBS, of the memory and the block of ports that WSL's tests then leave to
#   it. Once the full run has ended and the preparation has passed, `etude
#   run routine-collect phase_first_run` runs its cases while a claim of the
#   whole host in WSL's admission, `etude-launch alone`, keeps WSL's tests
#   from starting; WSL refusing either claim ends the release. Each part runs
#   on Windows apart from the ssh session that starts it, as windows_detach
#   says, and each claim in WSL apart from its own, as claim_start says, so that
#   a dropped link ends neither and a claim lasts as long as its part: the
#   release polls the part each minute, over ssh with keepalives, notes each
#   lost link in its output, and says why a part ended without a status, with
#   the last lines of its console. A release that exits or is stopped stops
#   Windows' preparation and cases, and once winclean.sh has confirmed that
#   nothing of them runs, ends both claims, a claim that still waits for
#   admission included, as claim_stop says; a claim of a run that is not
#   confirmed stopped stays, and ends once the run's ID.alive has not grown
#   for ten minutes. Each run, on the Mac and in each Windows part, has a
#   directory of its own, build/tmp/ID in its copy,
#   ID ending in the time and a random suffix, which ETUDE_RUN_DIR names and
#   which holds its TMPDIR and etude's scratch. A failure first writes ID/KEPT,
#   with the reason and the evidence, as etude does when it keeps evidence; a
#   run that passed removes the directory unless it holds KEPT. A Windows run
#   that a stop ends is stopped there too, and its directory removed unless
#   kept, as winclean.sh says; a stopped Mac run's directory is removed the
#   same way. sweep.sh removes a kept one once its milestone's release
#   closed.
#   The Lenovo's run, lenovo, is the native cases of tests/native on the
#   trial boot, which `native-deploy run` starts from here with the payload
#   the build makes, after the acceptance. The trial boot's console session
#   is `term`, which holds the framebuffer that the cases of `console` open,
#   so the run stops it first; init then starts the kernel console's login in
#   its place, and ending that login once the run is over starts `term`
#   again. Before a run that has cases `bed/*`, of a tree that has
#   tests/native/bedcopy.sh, that script copies the disks of the test bed's
#   virtual machines from the directory of the `lenovo bed` setting to the
#   machine's data partition and checks them there; a run again keeps those
#   that are there. A run that ends without a status, in Windows' preparation
#   or its cases, runs again, at most three runs in all. No Windows run, nor
#   -p's preparation there, starts before winclean.sh has confirmed that no
#   part of an earlier one still runs in Windows' copy; while that is not
#   confirmed, the release waits, as exit 75 says.
# * A failed run adds a line `failure MACHINE RUN WORD...` to the record, the
#   WORDs being the failed `ARCH:SUITE`s or native cases, the Lenovo's
#   selected cases with no result among them when the machine is lost
#   mid-run, or `runner` when the run named none, and the release goes on
#   with the other machines' runs. Once the runs of WSL, the Mac and Windows
#   have ended, a failure of any of them ends the release before the install,
#   and a failure of the Lenovo's ends it with the trial uncommitted. The last
#   line printed is then `release: failed: MACHINE run RUN: WORD...; ...`.
# * -r: the new record keeps the passes of WSL, the Mac and Windows that the
#   last record of M has, and runs again on each machine only what failed
#   there, at SHA: the record says `again MACHINE WORD...`. A machine whose
#   failures are not all `ARCH:SUITE`s of suites that SHA's tests/registry
#   has for ARCH, i686 for ia32, or native cases, runs again what its own
#   `again` line in that record named, or everything when it had none. Of
#   the suites of WSL and the Mac it runs only the cases that did not pass,
#   as the record's `cases MACHINE CASE...` line names them: those whose
#   lines in the failed run say failure, incomplete or cancelled. A machine
#   runs its suites whole when that run named no case of one of them. A Mac
#   or Windows run that the record started last and that has no result there,
#   as a run of -a may not, is taken over: the new record keeps a Mac run that
#   has since passed and runs again only the suites of one that has failed,
#   and it waits for a run that still runs; one that no longer runs and left
#   no status runs again what its `again` line named, as does the Lenovo's
#   run when the release ended during it. A machine that has neither a run
#   nor a result there, since the rerun that made the record ended before its
#   step, runs again what its `again` line named, or everything when it had
#   none. A run that -a started
#   at a commit of which SHA is an earlier commit is not kept, and its machine
#   runs again what its `again` line named; a SHA that a rebase onto master
#   made keeps it, as -r keeps any pass. The native cases run on every
#   install, so the Lenovo's pass is not kept, but for one case: when the
#   last release had committed the GNU root and failed after it, at the new
#   system's step, and the new build gives the same kernels, bootctl,
#   recovery image and root, as one that changes only nix/ does, the steps up
#   to that commit are kept, and the release writes /etc/rach2/release anew
#   and goes on with the new system. With `lenovo beside previous`, below, the
#   GNU root's cases are kept in the same way once they have passed. Without
#   -r everything runs.
# * -p: prepare, which the manager runs at the end of a milestone or a stack,
#   before the release, to find what would stop the release at its setup. It
#   reads no record and writes none, and touches neither GitHub's runners nor
#   the Lenovo. Three parts run at once. wsl: in a copy on the testing host,
#   `build/worktrees/prepare` of the owner's, which it keeps between runs and
#   syncs from a worktree of SHA here, so that the copy is checked out at SHA in
#   place and keeps its build, it builds both architectures incrementally as the
#   full run does and then runs `tests/run style host` on both, or the command
#   that RACH2_PREPARE_TESTS holds. windows:
#   Windows' preparation as the release makes it, in its copy and under its
#   claim in WSL's admission, with `routine-prepare`. mac: the Mac's run as the
#   release makes it, with `routine-prepare` in place of `routine-sequence`,
#   detached as `release.sh -p -m ID M SHA`. Both select as the release does,
#   from every suite. SHA must be on M's branch, but need not contain master. A
#   line `release: prepare: MACHINE: passed` or `failed` reports each part, a
#   failed one followed by the lines of its output that say what failed, which
#   STATE/prepare/MACHINE.log keeps whole; the last line is `release: prepare:
#   passed SHA` or `release: prepare: failed: MACHINE...`. On every exit it
#   stops what still runs and removes the worktree, the runs' output on Windows
#   and the Mac, and their run directories unless kept, which sweep.sh removes
#   later; the copy on the host stays with its build, as sweep.sh keeps it, and
#   the vendor and GNU builds stay in each machine's step store. It takes the
#   release's lock and STATE/again.lock, and waits while a release's run on the
#   Mac, or a Windows run of -a, still runs.
# * -o: only WSL and the Lenovo: the release, or -p, leaves out the Mac and
#   Windows, whatever the machines file names, and files no cards for them.
#   The record says `only wsl lenovo`. Every later start of the same release,
#   -r among them, takes -o again; the owner decides when a release may skip
#   them. The line `release full wsl` of the machines file gives every start
#   -o, so that the release's full run is WSL's alone.
# * -f DETAIL: the suites have passed at SHA on Ubuntu in WSL, in a run that
#   the manager started by hand as the `milestone` skill says, and DETAIL,
#   one line, names that run and what it ran. The full step is recorded as
#   done with DETAIL and no run of `full.yml` is started. Where the machines
#   file has `release full wsl`, a release whose full step is not yet done
#   stops there without -f, with status 75, and says so.
# * -i: install only, on the owner's order to put SHA on the Lenovo before
#   the suites or the review have passed. The release runs as without -i up
#   to its close, its full step taken as done by -f, but for the acceptance and
#   the native cases on the GNU root's trial boot, which the release runs: the
#   trial boot's own checks stand for them, and on a machine with no GNU root
#   none is started. It then frees the Lenovo
#   and ends with `release: installed SHA`: it files no card, needs no SHA that
#   contains origin/master, and neither moves master nor closes a milestone. A
#   STATE of its own keeps its record apart from the release's. Every later
#   start of the same install, -r among them, takes -i again.
# * -n: no tests, on the owner's order to release SHA before they have run.
#   -f's DETAIL then says what was not run and names the last full run, the
#   record's line of the full step says `not run` before it, no card is filed
#   for the suites and the native cases, and the release's card says that the
#   tests were not run. The acceptance, the native cases on both
#   systems and the workloads are left out; the trial boots' own checks, the
#   read-backs and the way back to the installed system stay. Every later
#   start of the same release, -r among them, takes -n again.
# * -x MACHINE: leave out MACHINE, mac or windows, as -o leaves out both, and
#   file no card for it. The record says `skip MACHINE`. Every later start of
#   the same release takes the same -x again; the owner decides when a release
#   may skip a machine.
# * -a MACHINE: while the release of M runs, or after it ended on a failure,
#   start the failed run of MACHINE, mac or windows, again at SHA, a commit of
#   M's branch that contains the record's SHA; it need not contain
#   origin/master, which a release of SHA with -r checks. MACHINE's
#   last run must have failed, as a failure in the record or as the status of
#   a Mac run that ended. The record says `MACHINE started ID` of the new run,
#   as for any run, so that the release under way waits for it as for its own
#   and records its pass or failure. When SHA is not the record's commit the
#   record first says `failure newer MACHINE ID SHA`: the release then ends
#   once its runs are over, before the build, and a release of SHA with -r
#   keeps the run's pass. The Mac's run starts as the release starts its own.
#   Windows' run, preparation and cases, runs detached as `release.sh -w ID
#   M SHA` under a hold.pl that leads a process group of its own, in a run
#   directory of its own that STATE/windows.run names, with
#   the claims in WSL that the release's own run takes; it writes its result
#   to the record itself. A release under way that has recorded Windows'
#   failure waits for it after the Mac's run; a release started on new
#   arguments that does not take it over stops it.
# * build: SHA is built for the Lenovo on the testing host, in the copy
#   `build/worktrees/release` of the owner's, /home/testing/rach2, with
#   `ARCH=x86_64 make -j16 machine GNU_AGENTS=all GNU_APPS=all`, whose GNU root
#   has every package of the agents and apps layers and Doom's WAD, the host's
#   /etc/rach2/doom1.wad copied into the copy before the build. The build is
#   incremental, in the copy as the last release left it, with no make clean:
#   testing.sh replaces the copy's tracked files with SHA's, and a file that
#   differs lands with the time it arrives, newer than every object built from
#   its older text; each object depends on its sources and the headers the
#   compiler lists, each vendored project on its pinned tarball, patches and
#   stamp, and the GNU root on its
#   manifests, scripts and packages' stamps, so make rebuilds whatever SHA
#   changed and reuses the rest. The build fails without that file, or when the
#   root's /demo/doom1.wad, read with debugfs, differs from it. Then `make
#   native-assets` runs when the machines file names the Lenovo, and the kernel,
#   the recovery kernel and image, the GNU root, compressed, and the native
#   cases' payload are fetched with their SHA-256 into a worktree of SHA,
#   STATE/wt. With `lenovo beside DIGEST`, below, nothing installs or starts the
#   GNU root, and only its digest is fetched, as with `lenovo beside previous`
#   and -i or -n. The build starts while the Mac's run goes on,
#   once the runs on the testing host have passed and the Lenovo has answered
#   as itself and, before the release has touched it, as running its system
#   with no trial armed, so that a Lenovo that does not answer holds up no
#   machine's run.
# * hold: while STATE/hold exists, the release does not first touch the
#   Lenovo; it says the file's line and exits 75, and is started again once a
#   person's check of a trial boot there has ended and the file is removed.
# * lock: each time it comes to the Lenovo, before the preflight and again
#   before its first step there, the release takes the Lenovo's lock with
#   lenovo_lock.sh, as the machine skill says, for `release M`, or finds it
#   its own, and exits 75 while another holds it or it cannot be read. An
#   exit 75 before the release has touched the Lenovo removes the lock. It
#   keeps the lock through a failure, which may leave a trial armed, and
#   through a release started again, and removes it once the Lenovo runs the
#   committed release and names SHA.
# * keptcopy: before anything is installed, put back the native cases' kept
#   files from `lenovo kept` with the tested tree's keptcopy.sh. The preflight
#   checks the local copies against that tree's lists, and that kept.sha256
#   names the save of games/crysis.load when that case will run; a failed copy
#   stops the release before the recovery or install steps.
# * recovery: the Lenovo boots its recovery system from its recovery
#   partition; the recovery kernel and image on that partition are replaced
#   when they differ from the build's, keeping the partition's recovery key
#   and the archive of the machine's accounts, and the machine boots the
#   recovery system again, which is then the build's. The old kernel and
#   root stay as they were, so a recovery system that does not start leaves
#   a machine that a power cycle returns to them.
# * transfer: the kernel goes to the recovery system's /dev/shm and the
#   gzip-compressed root to its /tmp, each checked by SHA-256, with the
#   uncompressed root's digest beside it in root.ext2.sha256. The root and
#   the installer's copy of the old root's homes, which it keeps in /dev/shm,
#   are each a tmpfs of half the machine's memory, and together they do not
#   fit in one.
# * kernel and install: a build whose `rach2-install` has `--slots` moves a
#   disk with kernel slots smaller than the build's to them first, since the
#   build's bootctl refuses a kernel in a smaller slot; the move saves the
#   machine to recovery while it runs, so a reset returns there, and the run
#   again finishes it. Then `bootctl kernel` writes the kernel to the
#   candidate slot, and `rach2-install --console term --update` writes the
#   root, keeps the accounts and keys, sets term as its console and arms the
#   candidate for one trial boot; with `--i915`, which the script passes
#   when the build's installer has it, the root's lines also bind the Intel
#   graphics driver, `rach2.i915`, so that the native cases run on the GPU;
#   with `--zone`, passed in the same way, the root shows the time of this
#   computer's zone, as its /etc/localtime names it; and with `--root-key`,
#   passed in the same way, root takes the machine's key, below, and the
#   installer takes every published key out of the accounts' lists.
#   That installer is the one that runs, from the build's recovery system,
#   and the step fails unless every line of the menu on the boot partition
#   that boots the candidate or fallback slot then carries the word. The
#   installer runs detached on the machine, with its log and its status in
#   /dev/shm, so that a lost connection does not stop it; it is started once,
#   and a release started again finds it by its log and waits for it. An
#   install that a reboot interrupted, or that ended without success, is
#   never started again by this script: it ends the release for a person.
#   While the record has its `install started` line and no `install done`,
#   every later start of the script stops before it changes anything; the
#   person checks the machine's root by hand and then deletes that line.
#   Once the installer has passed, tools/flow/bootwords.sh gives those lines
#   the words of the `lenovo boot` setting in tools/flow/machines, ramoops's
#   region, and `netconsole=6665@MACHINE/,PORT@PEER/STATION`, PORT being the
#   `lenovo netconsole` setting, PEER this computer's address on the way to
#   the machine and STATION the station address that the machine's
#   /proc/net/arp holds for PEER on the interface of its route there, so that
#   a reset during the release, or later, leaves the log of the boot it ended:
#   in the next boot's /sys/fs/pstore, and, from the release's steps on the
#   machine to its end, in STATE/netconsole.log, which a process of the
#   release writes and which a passed release keeps beside its record. The
#   lines also get rach2.desktop=console, so that the trial boot, whose checks
#   and native cases expect the console, starts no desktop session
#   (desktop(7)); the commit takes it away.
# * trial: the machine boots the trial, its /proc/cmdline must have
#   rach2.slot=candidate and rach2.console=term, which the install's
#   `--console term` puts in the menu, rach2.i915 when the install was given
#   `--i915`, the words of `lenovo boot`, rach2.desktop=console and a
#   netconsole word to PORT on this computer; machine_identity.sh must find
#   the new kernel running from the candidate slot; and
#   tests/graphics/bootscreen.sh, run there, must find no Weston, the console
#   holding its card with the keyboard, `term -l` as init's console session
#   with its login started and every backlight lit. A line without one of
#   these words, or a boot that fails that check, fails the step, naming
#   what is missing, and commits nothing, so the next boot falls back to the
#   release the machine had.
# * accept: `tests/system/accept/metal_accept.sh` must pass on the trial
#   boot, before the native cases, since it reads the boot's records out of
#   /dev/bootlog, a ring that their messages overwrite.
# * commit: once the acceptance and the native cases have passed, restore
#   term and check that it has started its login and Weston has ended.
#   The accounts that `lenovo drop-accounts` in tools/flow/machines names
#   then leave the trial boot's root, with their homes and groups: an update
#   brings the image's accounts to the root, and the native cases sign in as
#   them on the trial boot, but the owner's machine keeps none of them.
#   Then `bootctl commit` makes the candidate the saved default and
#   `bootctl fallback` copies it into the fallback slot. A later trial
#   that overwrites the candidate can then fall back to this release.
#   Last, bootwords.sh gives the lines their words again without
#   rach2.desktop=console, so that the machine's next boot starts the
#   desktop that its menu's entry names.
# * record: /etc/rach2/release on the machine, which runs the committed
#   candidate, is written with SHA, the milestone, the full run and the
#   root's digest, flushed to the disk with the directories that hold it, and
#   read back. A flush that fails fails the step, since the read-back may
#   come from the buffer cache.
# * system: where the machines file has `lenovo system nixos`, the release
#   also installs the new system, NixOS on the data partition (nix/Readme.md),
#   beside the GNU root, which stays as the fallback. The build, and -p's,
#   then make the system of the modules that `lenovo system-modules` names and
#   its root image too, `make nix-release`, with the list of its store paths,
#   their sizes and what Nix's database says of them. The steps before this
#   one are the same, and leave the kernel in both slots, proved on the GNU
#   root. This step makes the fallback slot, whose bytes must be the build's
#   kernel, the saved default, so that from here to the commit any reboot
#   starts the GNU root; runs the command of `lenovo system-first`, if the
#   machines file has one, in the worktree of SHA with RACH2_MACHINE_ADDRESS
#   in its environment, which is the place for a milestone's own trials of the
#   new system on the machine, whose menu now boots root images, and whose
#   failure fails the step; checks that /data is the data partition of the
#   machine's disk, as each later write there checks again, and that it can
#   take the whole install, in blocks and in inodes, and keep a twentieth of
#   both; copies the store paths that the machine lacks, each renamed into the
#   store whole; has tools/flow/nixstage.sh keep what the machine has selected,
#   register the paths, hash each against the build's and put the root image in
#   place, or, on a machine that has an image already, give that image the new
#   generation as its candidate, since the image holds the machine's accounts
#   and state; names the image with `bootctl image` and arms one trial of the
#   candidate. Only an image that a release made and did not come to commit is
#   replaced. On that boot the system's own checks must pass, which clears
#   the failure mark that the menu's entry set (nix/activation);
#   tools/flow/nixcheck.sh must find the boot running the generation itself,
#   with the data partition's /nix and /home, and not only its record; each
#   command of `lenovo system-programs` must be there and each unit of `lenovo
#   system-units` active; and then the native cases of `lenovo system-cases`,
#   staged in `lenovo system-target`, must pass, and the workloads of `lenovo
#   system-checks`, each a verb of nixcheck.sh, which use the system's own
#   programs, Docker and FUSE among them. Before the native cases, the store
#   path of the Nix file that `lenovo system-tools` names, which the build
#   makes and the install copies beside the system without selecting it, is
#   linked at /run/rach2-checks for that boot alone, as a root of Nix's
#   collector, for the cases and the workloads that need programs the system
#   lacks; a later collect removes it. The running system then commits
#   itself, `bootctl booted` and `bootctl commit`, and gets an
#   /etc/rach2/release of its own, with a line `system` that names its store
#   path. An ordinary reboot must bring it up again, its checks passed, running
#   the generation by nixcheck.sh, its commands and units there and that file
#   as written, and only then is the step done.
#   Whatever fails in the step, before the commit or after it, the release
#   brings the machine back to the GNU root, with the fallback as the saved
#   default, no root image named, and the image's records, the pins and the
#   system profile as they were before the step, says so in its last line, and
#   keeps the new system's journal in STATE/system.journal. A release started
#   again during the step does that first too, does not go on when it cannot,
#   and begins the step anew; the store paths copied so far stay.
# * beside: where the machines file has `lenovo beside DIGEST` beside `lenovo
#   system nixos`, the machine keeps an older system, the demo, on partition 3
#   and its kernel, of SHA-256 DIGEST, in the fallback slot, and the release
#   leaves both alone. It runs no install of the GNU root, no `bootctl
#   fallback`, no bootwords.sh, no trial, acceptance, native case or commit on
#   the GNU root and writes no /etc/rach2/release there; the record says `left
#   out gnu` with the reason, the new system's /etc/rach2/release has a line
#   `gnu left out` in place of `root`, and the last line ends `; the GNU root
#   was left out beside the demo`. The preflight, on every start, and the
#   release before its first write to the machine, at the step system and at
#   its end, read the kernel in the fallback slot, whose size its ELF header
#   gives, and fail unless it hashes as DIGEST. The machine may be on
#   recovery at the preflight. Before its first write the record gets `before
#   image SPEC:/PATH`, or `before image none`, the root image the machine's
#   candidate named. The step recovery is as above; then the step system runs
#   from the build's recovery system and not from the GNU root: the fallback
#   is made the saved default, nixstage.sh checks and mounts the data
#   partition, the partition labelled `Rach2 data` of the boot partition's
#   disk, and gives a new root image this computer's time zone. After the
#   stage the image is named, the kernel sent to /dev/shm and written to the
#   candidate slot alone with `bootctl kernel`, which arms its trial; the rest
#   of the step is as above. A failure of the step recovery or system, after
#   the first write, leaves the demo as the next start: from the new system
#   or the demo the machine is rebooted to recovery, which mounts nothing of
#   partition 3, and there the fallback is made the saved default, the trial
#   cancelled, the image of `before image` named again, the new system's
#   one-boot record dropped and what it had selected put back, and the
#   machine stays there. A trial of the new system that does not come up
#   falls back to the demo by itself.
#   `lenovo beside previous` is for a machine with no GNU root, whose two slots
#   both start the root image. The release then takes the same way from
#   recovery, installs no GNU root, and leaves alone the previous kernel in the
#   fallback slot. The acceptance and the GNU root's native cases run all the
#   same, before the step system, on one start of that root from an image: with
#   tools/flow/oldroot.sh the machine's own system puts the build's image under
#   /data/trial/release, 8 GiB larger and with root's key in it, and recovery
#   writes the build's kernel to the candidate slot and arms the start beside
#   what else is in the slot of `bootctl config`. The steps trial, accept and
#   lenovo are as above on that start, whose slot is trialroot, with the cases'
#   directory on the data partition. The step system then takes the start out of
#   the menu and removes the image, that directory and the test bed's disks, and
#   so does a failure of any of these steps. The record's
#   `oldroot put` and `oldroot removed` say which of the two came last, for a
#   release started again. games/crysis.load is left out, and named at the end,
#   while the tree's kept.sha256 names no save for it. Before its first write
#   the release checks that the menu's fallback entry starts the image and,
#   when the machine runs its committed candidate and that boot's checks have
#   passed, copies its kernel to the fallback slot with `bootctl fallback`; the
#   record gets `before fallback DIGEST`, the kernel that the slot must keep. A
#   failure puts back the same as beside the demo, and the machine is then
#   restarted from recovery into the previous kernel, with the image and the
#   generation it had; it stays in recovery when these could not be put back.
# * collect: the machine, which runs the system just proved, forgets each
#   generation but the running one, the fallback and what else is selected,
#   and Nix removes the store paths that only those needed. The blocks and
#   inodes recovered are in the record and at the head of the sweep's output.
#   A failure here is said and fails nothing.
# * close: the record says `closing`; SHA is pushed to master by
#   fast-forward, `git push origin SHA:refs/heads/master`, milestone M and
#   each N of -c are closed when no issue of theirs but the release's own
#   cards is open, their cards are archived with `board.sh archive`,
#   sweep.sh removes what the release left, with its output kept beside the
#   record, and the last line printed is `release: passed SHA`. A milestone
#   with an open issue, such as a task that needs the installed release,
#   stays open, and the last line ends `; milestone N stays open for #A #B`;
#   the task that closes its last issue closes the milestone. A start of the
#   script that finds a record with `closing` that did not end finishes that
#   release first, whatever M and SHA it was given.
#
# The machine must report the station address RACH2_MACHINE_MAC,
# 28:d2:44:7e:e0:af by default, and its disk the serial RACH2_MACHINE_SERIAL,
# S6P2NX0T381638Z by default, the Lenovo's (dev-log/43-machine/hardware.md),
# at RACH2_MACHINE_ADDRESS, 192.168.0.106 by default; the disk is found by
# that serial before every write. Host keys are not checked, since the
# recovery system makes new ones at every boot; the address and the serial
# identify the machine.
#
# The release signs in to the machine with the key that
# tools/flow/machine_key.sh names, the owner's and outside the repository,
# which the machine's root and its recovery system must take before the
# release starts. The build gets its public half: the recovery image's list is
# that key alone, and root's of the new system is that key and the team's,
# which take root only from Tailscale's addresses; its other accounts take
# none (nix/system/owner.nix).
#
# STATE, `build/flow/release` of the clone's main working tree unless given,
# holds `record`, the record of the release under way, one line per fact:
# `milestone M`, `sha SHA`, `branch NAME`, `chosen TIME`, `again MACHINE
# WORD...` when only those run again on MACHINE, `dispatched TIME`, `run ID
# RESULT` for a full run, `MACHINE started RUN` for a run on another machine,
# `failure MACHINE RUN WORD...`, `failure newer MACHINE RUN SHA` for a run of -a
# at another commit, `card STEP N` for the card of each step on the board, and
# `card release N` for the release's, `STEP done TIME DETAIL`, `touched TIME`
# before the first change to the machine, `oldroot put TIME` and `oldroot
# removed TIME` for the GNU root's one start, `install started TIME`, `closing
# TIME`, `windows stopped RUN` for a Windows run that a stop ended, `products
# HASH`, the digest of the build's digests that the GNU root's steps install,
# `keep products HASH` and `keep STEP done ...`, what -r may take over of the
# last record, `kept TIME` once it has, and last
# `failed STEP: WHY` or `closed TIME`; `record.lock`, which each append to the
# record and -r's rewrite of it hold; `log`, everything the script prints;
# `wt`, the worktree; `held`, a run directory for each start of the release
# and each Windows run of -a, made new, as `release-STAMP` and as the run's
# ID, each of a hold.pl that holds its run and alone signals it, as hold.pl
# says, with a run directory under its `jobs` for each job of the run's
# shell, which hold.pl holds and signals, and so on for a job's own jobs,
# each removed once hold.pl's state says that it and every job under it
# ended; `run`, the directory of the hold.pl whose child is the release that
# holds `lock`, which sends it TERM once that directory's stop exists, as
# stop.sh -r asks; `windows.run`, the directory of the hold.pl that leads
# the group of a Windows run of -a, which the release removes with the
# record once that hold.pl has ended; `prepare/windows`, the ID of -p's
# Windows preparation until its cleanup confirmed it stopped; `again.lock`,
# which one -a holds at a time; and the records of releases that ended, as
# `M-SHA-TIME`, with the build's digests beside each closed one as
# `M-SHA-TIME.sha256`. A release that closes its milestone copies the digests
# out of `wt` and then removes `wt`, with the build's products in it, last. A
# record that ended, or that belongs to another milestone or commit, is copied
# aside when the script starts on new arguments, and the new record then
# replaces it in one rename. The new record keeps the old one's `touched`
# line unless the old release closed, since the machine may still run what
# that release left, and its `card` lines when it is of the same milestone
# and did not close, so that the steps keep their cards. A done step is
# skipped when the script runs again, a transfer whose files still hash right
# on the machine is kept, and a step that writes the machine first asks it
# what it runs and which disk has the serial. A reboot counts as done when a
# boot younger than the request answers, by /proc/uptime. One release runs at
# a time, under a lock on STATE/lock.
#
# The run directories under `held`, the Mac's build/machines/mac/held and
# the flat `jobs` of releases before jobs nested under their runs are the
# registry of the runs not yet proved ended, and `hold.pl clear` alone
# decides what they permit, as held_clear asks it: no release, -p or -a
# starts beside a run that is lost, or that runs and no record names. The
# refusals that follow from them live in helpers: wt_new and wt_drop
# alone change a worktree, discard alone removes a part's files, and
# job_wait alone reads a job's result, 127 until it and every job under it
# have ended.
#
# The exit status is 0 when the milestone was released; 1 when a step or a
# run failed, as the record's last line says; 2 when the arguments are
# refused, such as a SHA that is not on M's branch; and 75 when the release
# could not start or go on for a reason that passes, such as an unreachable
# host or a busy build copy, and the manager starts it again later. With -p
# the status is 0 when every part passed and 1 when one failed.

REPO=toksaitov/rach2
OWNER=/home/testing/rach2
COPY=$OWNER/build/worktrees/release
ARCH_DIR=build/x86_64
RECOVERY_IMAGE=images/rach2-recovery-with-key.krffs
WSL='MSYS_NO_PATHCONV=1 wsl.exe -- bash -s'
USAGE='usage: release.sh [-r] [-o] [-x MACHINE]... [-c N]... [[-n] -f DETAIL] [-s STATE] M SHA
       release.sh -i [-r] [-o] [-x MACHINE]... -f DETAIL [-s STATE] M SHA
       release.sh -p [-o] [-x MACHINE]... [-s STATE] M SHA
       release.sh -a MACHINE [-s STATE] M SHA'
PREPARE_COPY=$OWNER/build/worktrees/prepare
# The commands that put the testing host's Doom WAD in a copy there. Git
# keeps no WAD and a sync from a fresh worktree sends none, so the copy takes
# the host's.
WAD="{ cmp -s /etc/rach2/doom1.wad ports/doom/doom1.wad ||
            cp /etc/rach2/doom1.wad ports/doom/doom1.wad ||
            { echo 'release: wad: the testing host has no /etc/rach2/doom1.wad' >&2; false; }; } &&
        sh ports/doom/fetch_wad.sh"

# stamp: print the end of a run's ID that makes it unique, the time in UTC and
# six random hex digits, since the ID names the run's directory, which its
# cleanup removes whole.
stamp()
{
    printf '%s-%s\n' "$(date -u '+%m%d-%H%M%S')" "$(od -An -N3 -tx1 /dev/urandom | tr -d ' \n')"
}

# say TEXT: print TEXT and append it to the log, with the time in UTC.
say()
{
    echo "$(date -u '+%F %T') release: $*" | tee -a "$log"
}

# finish TEXT: print the release's last line, `release: TEXT`, and log it.
finish()
{
    echo "release: $*"
    echo "$(date -u '+%F %T') release: $*" >> "$log"
}

# record_lock: wait for STATE/record.lock, which each append to the record
# and -r's rewrite of it hold, so that a -w process's line never goes to a
# record that -r is replacing. record_unlock lets it go.
record_lock()
{
    exec 7>> "$state/record.lock"
    perl -MFcntl=:flock -e 'open(L, ">&=7") && flock(L, LOCK_EX) or exit 1'
}

record_unlock()
{
    exec 7>&-
}

# note LINE: append LINE to the record, and report what it says of a step
# to that step's card.
note()
{
    record_lock
    echo "$*" >> "$state/record"
    record_unlock
    line=$*
    case $line in
        'dispatched '*) report full progress "The run on Ubuntu in WSL started." ;;
        'mac started '*|'windows started '*) report "${line%% *}" progress "The run ${line##* } started." ;;
        'lenovo started '*) report accept progress "The native cases' run ${line##* } started." ;;
        'build done '*) report trial progress "The build is done: $(echo "$line" | cut -d ' ' -f 4-)." ;;
        'full done '*|'mac done '*|'windows done '*|'trial done '*)
            report "${line%% *}" pass "Passed: $(echo "$line" | cut -d ' ' -f 4-)." ;;
        'accept done '*) report accept progress "Acceptance passed." ;;
        'commit done '*) report accept pass "Passed; the trial boot is committed and copied to the fallback slot." ;;
        'lenovo done '*) ! one_image || report accept pass "Passed on the GNU root's one start from an image: $(echo "$line" | cut -d ' ' -f 4-)." ;;
        'system done '*) report system pass "Passed: $(echo "$line" | cut -d ' ' -f 4-)." ;;
        'failure newer '*)
            report "$(echo "$line" | cut -d ' ' -f 3)" progress \
                "The run $(echo "$line" | cut -d ' ' -f 4) tests $(echo "$line" | cut -d ' ' -f 5), not the release's commit, so this release ends before the install; a release of that commit with -r keeps the run." ;;
        'failure '*)
            m=$(echo "$line" | cut -d ' ' -f 2)
            [ "$m" != lenovo ] || m=accept
            report "$m" fail "The run $(echo "$line" | cut -d ' ' -f 3) failed: $(echo "$line" | cut -d ' ' -f 4-)." ;;
        'failed tests: '*) ;;
        'failed '*)
            m=$(echo "$line" | sed 's/^failed \([a-z]*\):.*/\1/')
            case $m in
                build|recovery|transfer|install|trial) m=trial ;;
                lenovo|accept|commit|record) m=accept ;;
                full|mac|windows|system) ;;
                *) m=release ;;
            esac
            report "$m" fail "Failed: ${line#failed }." ;;
        'closing '*) report close progress "Moving master to $sha." ;;
    esac
}

# report STEP STATE TEXT: report STEP to its card, the record's `card STEP N`,
# as `board.sh step N STATE TEXT` does. A card that cannot be reported is
# logged and does not stop the release.
report()
{
    n=$(sed -n "s/^card $1 //p" "$state/record" | tail -n 1)
    [ -n "$n" ] || return 0
    sh "$repo/tools/flow/board.sh" step "$n" "$2" "$3" > /dev/null 2>&1 ||
        echo "$(date -u '+%F %T') release: board: #$n: the $1 step could not be reported" >> "$state/log"
}

# cards: file on the board, in the milestone, the release's card and a card
# under it for each of its steps that the record has no card for, and pass
# each step the record has done.
cards()
{
    [ -z "$installonly" ] || return 0
    board=$repo/tools/flow/board.sh
    if ! grep -q '^card release ' "$state/record"; then
        n=$(sh "$board" card "$milestone" - \
            "Release milestone $milestone on every machine and move master to it" 2>> "$state/log")
        [ -n "$n" ] || { say "board: the release's card could not be filed"; return 0; }
        note "card release $n"
    fi
    report release progress "Releasing $sha."
    parent=$(sed -n 's/^card release //p' "$state/record" | tail -n 1)
    for s in full mac windows trial accept system close; do
        case $s in
            full) [ -z "$untested" ] || continue; t="Run every suite on Ubuntu in WSL" ;;
            mac) has mac || continue; t="Run every suite but style on the Mac" ;;
            windows) has windows || continue; t="Run every suite but style on Windows" ;;
            trial) [ -z "$beside" ] || continue; t="Install the release on the Lenovo and start it on a trial boot" ;;
            accept) on_gnu || continue; t="Run the Lenovo's native cases and acceptance on the trial boot" ;;
            system) new_system || continue; t="Install the new system on the Lenovo and prove it by a trial boot and a reboot" ;;
            close) t="Move master to the release and close the milestone" ;;
        esac
        grep -q "^card $s " "$state/record" && continue
        n=$(sh "$board" card "$milestone" "$parent" "$t" 2>> "$state/log")
        [ -n "$n" ] || { say "board: the card \"$t\" could not be filed"; continue; }
        note "card $s $n"
        ! done_ "$s" || report "$s" pass "Passed in an earlier run of this release."
    done
}

# done_ STEP: succeed when the record says STEP is done.
done_()
{
    grep -q "^$1 done " "$state/record"
}

# latest MACHINE: print the last line of the record that starts, passes or
# fails a run of MACHINE: `MACHINE started ID`, `MACHINE done ...` or `failure
# MACHINE ...`. The last of them gives the state of MACHINE's run, since -a
# starts a run again after its failure.
latest()
{
    awk -v m="$1" '($1 == "failure" && $2 == m) ||
        ($1 == m && ($2 == "done" || $2 == "started")) { l = $0 }
        END { if (l != "") print l }' "$state/record"
}

# failed_ MACHINE: succeed when the last run of MACHINE that the record has
# ended failed, and no run was started after it.
failed_()
{
    case $(latest "$1") in
        "failure $1 "*) return 0 ;;
    esac
    return 1
}

# runs_failed: succeed when a machine's run has failed, or a run started by
# -a tested a commit other than the release's, as its `failure newer` line
# says.
runs_failed()
{
    grep -q '^failure newer ' "$state/record" && return 0
    for m in full mac windows lenovo; do
        ! failed_ "$m" || return 0
    done
    return 1
}

# starts MACHINE: print how many runs of MACHINE the record has started since
# its last pass or failure, less those that a stop ended.
starts()
{
    awk -v m="$1" '($1 == "failure" && $2 == m) || ($1 == m && $2 == "done") { n = 0 }
        $1 == m && $2 == "started" { n++ }
        $1 == m && $2 == "stopped" { n-- }
        END { print n + 0 }' "$state/record"
}

# mark STEP DETAIL: record STEP as done now.
mark()
{
    note "$1 done $(date -u '+%FT%TZ') $2"
    say "$1: done: $2"
}

# fail STEP WHY: record that STEP failed, and exit 1. A Windows run that -a
# started fails as a run, so that the release it belongs to goes on. A failure
# of the step `system` first brings the machine back to the GNU root, and says
# how it stands. Beside a system that stays, so does a failure of any step on
# the machine, which it brings back to that system.
fail()
{
    [ -z "$detached" ] || { failure windows "$wid" runner; say "windows: $2"; exit 1; }
    set -- "$1" "$(printf '%s' "$2" | tr -d '\r')"
    if [ -n "$beside" ] && grep -q '^touched ' "$state/record" 2> /dev/null &&
        case $1 in recovery|trial|accept|lenovo|system) ;; *) false ;; esac; then
        say "$1: failed: $2; leaving ${before:-the demo} as the machine's next start"
        demo_next
        set -- "$1" "$2; $stands"
    elif [ "$1" = system ]; then
        say "system: failed: $2; bringing the machine back to the GNU root"
        gnu_root
        set -- system "$2; $stands"
    fi
    note "failed $1: $2"
    finish "failed: $1: $2"
    exit 1
}

# later WHY: say why the release cannot go on now, and exit 75. A Windows run
# that -a started fails as a run instead, since nobody starts it again.
later()
{
    [ -z "$detached" ] || { failure windows "$wid" runner; say "windows: $1"; exit 1; }
    grep -q '^touched ' "$state/record" 2> /dev/null || free_lenovo
    say "waiting: $1"
    exit 75
}

# net COMMAND...: run COMMAND, a gh or git call over the network, and while it
# fails for want of a connection run it again every 15 seconds, for up to five
# minutes, so that a short outage of GitHub does not stop the release. Any
# other failure returns COMMAND's status at once. COMMAND's standard error
# goes to the release's.
net()
{
    net_tries=20
    while :; do
        net_rc=0
        "$@" 2> "$state/net.$$" || net_rc=$?
        net_err=$(cat "$state/net.$$")
        rm -f "$state/net.$$"
        [ -z "$net_err" ] || printf '%s\n' "$net_err" >&2
        [ "$net_rc" -ne 0 ] || return 0
        net_tries=$((net_tries - 1))
        [ "$net_tries" -gt 0 ] &&
            printf '%s\n' "$net_err" | grep -qiE 'error connecting|could not resolve|failed to connect|connection (reset|refused|timed out)|timed out|tls handshake|http (502|503|504)' ||
            return "$net_rc"
        say "waiting: $1 cannot reach the network; trying again in 15 seconds" >&2
        sleep 15
    done
}

# refuse WHY: refuse the arguments for WHY, and exit 2.
refuse()
{
    echo "release: refused: $1" >&2
    exit 2
}

# failure MACHINE RUN WORD...: record that the run RUN on MACHINE failed the
# WORDs, once.
# failed_in CONSOLE: print the suites that a machine's run in CONSOLE failed,
# as ARCH:SUITE words, ARCH being i686, x86_64 or ia32, or nothing when it
# names none. The runner's line
# `run: result: failed: SUITE...` gives them while each of its words is one.
# On Windows the processes of a run share the console and can write into one
# another's lines, so when the line is broken the suites come from the lines
# that begin with a suite's own failure, `run: ARCH:SUITE: CASE: failure:` or
# `incomplete:`, CASE with no colon, or `run: ARCH:SUITE: FAIL in` or
# `INCOMPLETE in`, of which every failed suite prints at least two.
failed_in()
{
    words=$(tr -d '\r' < "$1" 2> /dev/null | grep '^run: result: failed: ' |
        tail -n 1 | sed 's/^run: result: failed: //')
    # shellcheck disable=SC2086 # the suites are words
    if [ -n "$words" ] && ! printf '%s\n' $words | grep -qvE '^(i686|x86_64|ia32):[a-z0-9-]+$'; then
        # shellcheck disable=SC2086 # the suites are words
        echo $words
        return 0
    fi
    tr -d '\r' < "$1" 2> /dev/null |
        sed -nE 's/^run: ((i686|x86_64|ia32):[a-z0-9-]+): ([^:]+: (failure|incomplete): |FAIL in |INCOMPLETE in ).*/\1/p' |
        sort -u | tr '\n' ' ' | sed 's/ $//'
}

failure()
{
    grep -q "^failure $1 $2 " "$state/record" || note "failure $*"
    m=$1 id=$2
    shift 2
    say "$m: run $id failed: $*"
}

# tests_failed: end the release on the failures of the record: each machine's
# run that failed last, and each run that -a started at another commit.
tests_failed()
{
    what=$({
        for m in full mac windows lenovo; do
            ! failed_ "$m" || latest "$m"
        done
        grep '^failure newer ' "$state/record"
    } | sed -e 's/^failure newer \([a-z]*\) \([^ ]*\) \([^ ]*\)$/\1 run \2: tested \3, not the release'"'"'s commit; release that commit with -r/' \
        -e 's/^failure \([a-z]*\) \([^ ]*\) /\1 run \2: /' |
        awk '{ printf "%s%s", (NR > 1 ? "; " : ""), $0 }')
    note "failed tests: $what"
    stands=''
    if [ -n "$lenovo_mine" ] && old_left; then
        say "lenovo: failed; leaving $before as the machine's next start"
        demo_next
    fi
    finish "failed: $what${stands:+; $stands}"
    exit 1
}

# lenovo COMMAND: run COMMAND on the machine as root.
lenovo()
{
    ssh -i "$key" -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=4 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no \
        "root@$address" "$@"
}

# The machine's bootctl, for a command that either of its systems may run:
# NixOS's own bootctl is systemd's, and Rach2's is rach2-bootctl there.
# shellcheck disable=SC2016 # the machine's shell expands it
BOOTCTL='$(command -v rach2-bootctl || echo bootctl)'

# where: ask the machine what it runs, and set `now` to `system SLOT` or
# `recovery`, `cmdline` to its /proc/cmdline, `disk` to the number of the disk
# with the serial, and `up` to the seconds since it booted; set `now` empty
# when it does not answer. Fail, with the reason on stderr, when it answers as
# another machine.
where()
{
    now='' cmdline='' disk='' up=''
    facts=$(lenovo 'cat /sys/class/net/eth0/address; cat /proc/cmdline; cat /proc/uptime; cat /proc/disk' 2> /dev/null) ||
        return 0
    [ "$(printf '%s\n' "$facts" | sed -n 1p)" = "$mac" ] || {
        say "the machine at $address reports station address $(printf '%s\n' "$facts" | sed -n 1p), not $mac" >&2
        return 1
    }
    disk=$(printf '%s\n' "$facts" | awk -v s="$serial" '$1 == "identity" && $NF == s { print $2 }')
    [ -n "$disk" ] || {
        say "the machine at $address has no disk with serial $serial" >&2
        return 1
    }
    up=$(printf '%s\n' "$facts" | sed -n 3p | cut -d . -f 1)
    cmdline=$(printf '%s\n' "$facts" | sed -n 2p)
    slot=$(printf '%s\n' "$cmdline" | tr ' ' '\n' | sed -n 's/^rach2\.slot=//p')
    case $slot in
        recovery) now=recovery ;;
        *) now="system $slot" ;;
    esac
}

# reboot_into WANT: reboot the machine and wait up to ten minutes for a new
# boot, one whose uptime is shorter than the time since the reboot was asked
# for, to answer running WANT, `recovery` or `system`; fail the step STEP
# otherwise.
reboot_into()
{
    asked=$(date +%s)
    lenovo 'setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &' > /dev/null 2>&1
    sleep 30
    while :; do
        where || fail "$step" "the machine answered as another machine"
        if [ -n "$now" ] && [ "$up" -lt $(($(date +%s) - asked)) ]; then
            case $now in
                "$1"*)
                    # HDA and the panel start at 100; the owner works beside it.
                    # The new system has no mixer; nixstage.sh keeps one for it.
                    lenovo 'mixer vol 1 || /data/nixos/mixer vol 1' > /dev/null 2>&1 ||
                        say "lenovo: its volume could not be set"
                    lenovo 'echo 1 > /sys/class/backlight/intel_backlight/brightness' > /dev/null 2>&1 ||
                        say "lenovo: its backlight could not be set"
                    return 0 ;;
                *) fail "$step" "the machine came up running $now, not $1" ;;
            esac
        fi
        [ $(($(date +%s) - asked)) -lt 600 ] ||
            fail "$step" "no new boot has answered in the ten minutes since the machine was rebooted to $1; it needs a person to power-cycle it"
        sleep 10
    done
}

# digest FILE: print FILE's SHA-256 as the build listed it.
digest()
{
    awk -v f="$1" '$2 == f { print $1 }' "$files/release.sha256"
}

# plain ARCH:SUITE...: print the suites as `SUITE on ARCH, ...`.
plain()
{
    printf '%s\n' "$@" | awk -F: '{ printf "%s%s on %s", (NR > 1 ? ", " : ""), $2, $1 }'
}

# suites WORD...: succeed when each WORD is `ARCH:SUITE` of a suite that SHA's
# tests/registry has for ARCH, or `ia32:SUITE` of one it has for i686, which
# the ia32 profile runs on the x86-64 kernel.
suites()
{
    registry=$(git -C "$repo" show "$sha:tests/registry" 2> /dev/null) || return 1
    for w in "$@"; do
        case $w in
            i686:?*|x86_64:?*|ia32:?*) ;;
            *) return 1 ;;
        esac
        sarch=${w%%:*}
        [ "$sarch" != ia32 ] || sarch=i686
        printf '%s\n' "$registry" | awk -F'|' -v a="$sarch" -v s="${w#*:}" '
            /^[a-z]/ && $1 == s && ($6 == "" || index("," $6 ",", "," a ",")) { found = 1 }
            END { exit !found }' || return 1
    done
}

# failed_cases FILE: print, one a line, the identities of the cases that did
# not pass in the run whose lines FILE holds: those of the lines
# `run: ARCH:SUITE: CASE: failure:`, `incomplete:` or `cancelled:`, CASE
# followed by ` on ARCH` when it has an architecture.
failed_cases()
{
    tr -d '\r' < "$1" 2> /dev/null |
        sed -nE 's/^run: (i686|x86_64|ia32):[a-z0-9-]+: ([a-z0-9_.-]+)( on [a-z0-9_]+)?: (failure|incomplete|cancelled):.*/\2/p' |
        sort -u
}

# cases_line MACHINE ID WORD...: print `cases MACHINE CASE...`, the cases of
# the failed run ID of MACHINE, full or mac, that did not pass, or a Mac run's
# RUNS/ID.cases when none ended, when they name
# at least one case of each suite of the ARCH:SUITE WORDs; a case identity's
# second part is its suite. Print nothing otherwise, so that the suites run
# whole.
cases_line()
{
    cl_m=$1 cl_id=$2
    shift 2
    case $cl_m in
        mac)
            cl_ids=$(failed_cases "$runs/$cl_id.console")
            # A run that failed before any case ended carries its selection.
            [ -n "$cl_ids" ] || cl_ids=$(tr -s ' ' '\n' < "$runs/$cl_id.cases" 2> /dev/null | grep . | sort -u) ;;
        full) cl_ids=$(awk 'NF == 2 { print $2 }' "$state/full-$cl_id/cases" 2> /dev/null | sort -u) ;;
        *) return 0 ;;
    esac
    [ -n "$cl_ids" ] || return 0
    for w in "$@"; do
        printf '%s\n' "$cl_ids" | awk -F. -v s="${w#*:}" '$2 == s { found = 1 } END { exit !found }' ||
            return 0
    done
    echo "cases $cl_m $(printf '%s\n' "$cl_ids" | tr '\n' ' ' | sed 's/ $//')"
}

# again: print the lines that make the new record of -r run again only what
# failed in the last record, as the header says: `again MACHINE WORD...` for
# each machine whose failures can run alone, the passes the new record keeps,
# and the runs it waits for.
again()
{
    for m in full mac windows lenovo; do
        last=$(latest "$m")
        # shellcheck disable=SC2086 # the line is words
        set -- $last
        case $last in
            "failure $m "*)
                ag_id=$3
                shift 3
                # A run that ended without naming failed suites runs again
                # what the machine's earlier run did.
                case $m in
                    lenovo)
                        case " $* " in
                            *" runner "*) previous "$m"; continue ;;
                        esac ;;
                    *) suites "$@" || { previous "$m"; continue; } ;;
                esac
                echo "again $m $*"
                cases_line "$m" "$ag_id" "$@" ;;
            "$m done "*)
                [ "$m" != lenovo ] || continue
                if newer "$m" "$(echo "$last" | awk '{ print $NF }')"; then
                    previous "$m"
                    continue
                fi
                echo "$last"
                [ "$m" != full ] || grep -E '^run [0-9]+ success$' "$state/record" | tail -n 1 ;;
            "$m started "*) adopt "$m" "$3" ;;
            # A rerun that ended before MACHINE's step ran nothing on it.
            *) previous "$m" ;;
        esac
    done
    # What the GNU root's steps on the machine proved, which build takes over
    # when it gives the same files. A release that ended before its build
    # hands on what it was given.
    new_system || return 0
    if done_ commit; then
        sed -n 's/^products /keep products /p' "$state/record" | tail -n 1
        for s in recovery transfer kernel install trial accept lenovo commit; do
            grep "^$s done " "$state/record" | tail -n 1 | sed 's/^/keep /'
        done
    elif one_image && done_ lenovo; then
        sed -n 's/^products /keep products /p' "$state/record" | tail -n 1
        for s in trial accept lenovo; do
            grep "^$s done " "$state/record" | tail -n 1 | sed 's/^/keep /'
        done
    else
        grep '^keep ' "$state/record"
    fi
    return 0
}

# previous MACHINE: print the record's last `again MACHINE` line, if any.
previous()
{
    grep "^again $1 " "$state/record" | tail -n 1
}

# newer MACHINE ID: succeed when -a started MACHINE's run ID at a commit of
# which SHA is an earlier commit, so that -r at SHA does not keep that run.
newer()
{
    # Fields, not a sed pattern: a Lenovo run's ID may hold a slash.
    at=$(awk -v m="$1" -v id="$2" \
        '$1 == "failure" && $2 == "newer" && $3 == m && $4 == id { a = $5 }
        END { print a }' "$state/record")
    [ -n "$at" ] && [ "$at" != "$sha" ] &&
        git -C "$repo" merge-base --is-ancestor "$sha" "$at" 2> /dev/null
}

# adopt MACHINE ID: print the lines that carry into the new record of -r the
# run ID of MACHINE, which ended neither as a pass nor as a failure in the last
# record: a pass or the failed suites of a Mac run that has since ended, or
# the run itself while it runs, which the new release then waits for. A run
# that no longer runs and left no status runs again what its machine's
# earlier run did, and the Lenovo's, which the release ran itself, is always
# such a run.
adopt()
{
    newer "$1" "$2" && { previous "$1"; return 0; }
    case $1 in
        mac)
            rc=$(sed -n 's/^rc=//p' "$runs/$2.times" 2> /dev/null)
            case $rc in
                0) echo "mac done $(date -u '+%FT%TZ') run $2" ;;
                '')
                    previous mac
                    ! mac_alive "$2" || echo "mac started $2" ;;
                *)
                    words=$(failed_in "$runs/$2.console")
                    # shellcheck disable=SC2086 # the suites are words
                    if [ -n "$words" ] && suites $words; then
                        echo "again mac $words"
                        # shellcheck disable=SC2086 # the suites are words
                        cases_line mac "$2" $words
                    else
                        previous mac
                    fi ;;
            esac ;;
        windows)
            previous windows
            ! windows_detached || echo "windows started $2" ;;
        lenovo) previous lenovo ;;
    esac
}

# full_failed ID: record the failures of the full run ID, as its artifact
# `failures` gives them.
full_failed()
{
    rm -rf "$state/full-$1"
    words=
    if net gh run download "$1" --repo "$REPO" --name failures --dir "$state/full-$1" > /dev/null 2>&1; then
        words=$(grep . "$state/full-$1/failures" 2> /dev/null | tr '\n' ' ' | sed 's/ $//')
    fi
    # shellcheck disable=SC2086 # the failures are words
    failure full "$1" ${words:-runner}
}

# full: find or start the full run of SHA, or of the suites of the record's
# `again full` line, and wait for it to end, first applying a result the
# record has and has not acted on. With -f the step is done by the run that
# -f names, and where the machines file has `release full wsl` no run is
# started without it. GitHub cuts a run's title past 509 characters and ends
# it with `...`, so a long title matches by that prefix.
full()
{
    listed=$(sed -n 's/^again full //p' "$state/record")
    # shellcheck disable=SC2046 # the result is two words
    set -- $(grep -E '^run [0-9]+ (success|failure)$' "$state/record" | tail -n 1)
    case ${3-} in
        success) mark full "run $2${listed:+, of $listed only}"; return 0 ;;
        failure) full_failed "$2"; return 0 ;;
    esac
    if [ -n "$byhand" ]; then
        mark full "${untested:+not run: }$byhand${listed:+, of $listed only}"
        return 0
    fi
    [ "$(setting release full)" != wsl ] ||
        later "GitHub runs no suites: run them on Ubuntu in WSL and start again with -f DETAIL"
    title="Release tests of $(echo "$sha" | cut -c 1-8) for milestone $milestone"
    # shellcheck disable=SC2086 # the suites are words
    [ -z "$listed" ] || title="$title: again only $(plain $listed)"
    while :; do
        run=$(net gh run list --repo "$REPO" --workflow full.yml --limit 50 \
            --json databaseId,displayTitle,status,conclusion,createdAt \
            --jq "\"$title\" as \$t | [.[] | select(.displayTitle as \$d |
                (\$d == \$t or ((\$d | endswith(\"...\")) and
                 (\$t | startswith(\$d[:-3])))) and
                .createdAt >= \"$chosen\")][0] |
                select(. != null) | \"\(.databaseId) \(.status) \(.conclusion)\"") ||
            later "the full runs cannot be listed"
        # shellcheck disable=SC2086 # the run is three words
        set -- $run
        if [ -n "$run" ] && ! grep -q "^run $1 " "$state/record"; then
            if [ "$2" != completed ]; then
                say "full: run $1 is $2"
                mac_told
                sleep 60
                continue
            fi
            note "run $1 $3"
            case $3 in
                success) mark full "run $1${listed:+, of $listed only}"; return 0 ;;
                failure) full_failed "$1"; return 0 ;;
            esac
            say "full: run $1 ended $3"
            continue
        fi
        last=$(sed -n 's/^dispatched //p' "$state/record" | tail -n 1)
        if [ -n "$last" ] && [ $(($(date +%s) - last)) -lt 600 ]; then
            sleep 30
            continue
        fi
        if [ "$(grep -c '^dispatched ' "$state/record")" -ge 3 ]; then
            failure full none runner
            return 0
        fi
        note "dispatched $(date +%s)"
        set -- -f sha="$sha" -f title="$title"
        [ -z "$listed" ] || set -- "$@" -f suites="$listed"
        fl_cases=$(sed -n 's/^cases full //p' "$state/record")
        [ -z "$fl_cases" ] || set -- "$@" -f cases="$fl_cases"
        net gh workflow run full.yml --repo "$REPO" --ref "$branch" "$@" ||
            later "the full run could not be started"
        say "full: started a run of $sha${listed:+ for $listed only}"
        sleep 30
    done
}

# built_whole: succeed when the worktree holds each file the build fetches,
# with the digest the build's list gives it, and the native cases' payload
# unpacked with its digest file.
built_whole()
{
    [ -f "$files/release.sha256" ] || return 1
    for f in rach2/kernel rach2-recovery/kernel utils/sbin/bootctl "$RECOVERY_IMAGE" $payload $nixfiles; do
        [ -n "$(digest "$f")" ] &&
            [ "$(shasum -a 256 "$files/../$f" 2> /dev/null | cut -d ' ' -f 1)" = "$(digest "$f")" ] || return 1
    done
    if [ -z "$beside" ] || on_gnu; then
        [ "$(gzip -dc "$files/os-real-gnu.ext2.gz" 2> /dev/null | shasum -a 256 | cut -d ' ' -f 1)" = \
            "$(digest images/os-real-gnu.ext2)" ] || return 1
    fi
    [ -z "$payload" ] || {
        [ "$(cat "$files/../$payload.sha256" 2> /dev/null)" = "$(digest "$payload")" ] &&
            grep -q "\"archive_sha256\":\"$(digest "$payload")\"" \
                "$files/../tests/native/prepared/prepared.json" 2> /dev/null
    }
}

# build: build SHA for the Lenovo on the testing host and fetch the results,
# the GNU root's image only when the release installs or starts it.
build()
{
    net git -C "$repo" fetch -q origin || later "the fetch failed"
    [ -n "$installonly" ] ||
        git -C "$repo" merge-base --is-ancestor refs/remotes/origin/master "$sha" ||
        fail build "$sha does not contain origin/master, so master cannot move to it"
    native='' payload=''
    if has lenovo; then
        native="ARCH=x86_64 make -j16 native-assets &&"
        payload=tests/native/prepared.tar.gz
    fi
    nixfiles=''
    if new_system; then
        nixfiles='images/nixos.system images/nixos.closure images/nixos.registration images/nixos.image images/nixos-root.ext2.gz'
        [ -z "$(setting lenovo system-tools)" ] || nixfiles="$nixfiles images/nixos.checks"
    fi
    rootgz='' pack=''
    if [ -z "$beside" ] || on_gnu; then
        rootgz=images/os-real-gnu.ext2.gz
        pack="gzip -1 -c images/os-real-gnu.ext2 > $rootgz &&
            "
    fi
    # A rerun of the same commit whose worktree already holds the build's
    # files, each with the digest the build listed, takes them as they are.
    if [ "$(git -C "$state/wt" rev-parse HEAD 2> /dev/null)" = "$sha" ] && built_whole; then
        cd "$state/wt" || fail build "no worktree"
        say "build: the worktree holds the whole build of $sha; no new build or fetch"
        mark build "kernel $(digest rach2/kernel) root $(digest images/os-real-gnu.ext2)"
        ! new_system || keep_steps
        return 0
    fi
    wt_new "$state/wt" "$sha" || later "no new worktree of $sha in $state/wt"
    cd "$state/wt" || fail build "no worktree"
    nixos=''
    ! new_system || nixos=$(nix_release)
    # The manifest stages the WAD as an optional file, so a root built
    # without it has no game; the root is read to be sure.
    staged="{ ( . tools/setup/e2fsprogs_path.sh &&
            debugfs -R 'cat /demo/doom1.wad' $ARCH_DIR/images/os-real-gnu.ext2 2> /dev/null |
                cmp -s - ports/doom/doom1.wad ) ||
            { echo 'release: wad: the root has no /demo/doom1.wad equal to ports/doom/doom1.wad' >&2; false; }; }"
    # The build runs as a job that hold.pl holds, so that a stop of the
    # release stops it here and, through testing.sh, on the host.
    bd_job=$(job_dir build) || later "no directory for a job under ${RACH2_HOLD_DIR:-no run}/jobs"
    (
        RACH2_TESTING_COPY=$COPY
        export RACH2_TESTING_COPY
        held "$bd_job" sh tools/dev/testing.sh run \
            "$WAD && $(owner_list krffs/machine_authorized_keys) &&
            $(owner_list krffs/recovery_authorized_keys) &&
            ARCH=x86_64 make -j16 machine GNU_AGENTS=all GNU_APPS=all && $staged &&
            $native $nixos cd $ARCH_DIR &&
            ${pack}sha256sum rach2/kernel rach2-recovery/kernel utils/sbin/bootctl $RECOVERY_IMAGE images/os-real-gnu.ext2 $payload $nixfiles \
                > images/release.sha256"
    ) > "$state/build.log" 2>&1 &
    if ! job_wait "$! $bd_job"; then
        if grep -q 'testing: the copy at .* is in use\|testing: the host did not answer' "$state/build.log"; then
            later "the build copy is busy or the host does not answer"
        fi
        if grep -q '^preflight: result: refused: .* GiB the build needs' "$state/build.log"; then
            later "the testing host is short of space"
        fi
        if grep -q '^release: wad: ' "$state/build.log"; then
            fail build "$(sed -n 's/^release: wad: //p' "$state/build.log" | head -n 1)"
        fi
        fail build "the build failed: $(tail -n 3 "$state/build.log" | tr '\n' ' ')"
    fi
    # shellcheck disable=SC2046 # the files are words
    RACH2_TESTING_COPY=$COPY sh tools/dev/testing.sh get "$ARCH_DIR/rach2/kernel" \
        "$ARCH_DIR/rach2-recovery/kernel" "$ARCH_DIR/utils/sbin/bootctl" "$ARCH_DIR/$RECOVERY_IMAGE" \
        ${rootgz:+"$ARCH_DIR/$rootgz"} "$ARCH_DIR/images/release.sha256" \
        ${payload:+"$ARCH_DIR/$payload"} $(for f in $nixfiles; do echo "$ARCH_DIR/$f"; done) \
        >> "$state/build.log" 2>&1 ||
        later "the build's results could not be fetched"
    for f in rach2/kernel rach2-recovery/kernel utils/sbin/bootctl "$RECOVERY_IMAGE" $payload $nixfiles; do
        [ "$(shasum -a 256 "$files/../$f" 2> /dev/null | cut -d ' ' -f 1)" = "$(digest "$f")" ] ||
            fail build "$f did not arrive whole"
    done
    if [ -n "$rootgz" ]; then
        [ "$(gzip -dc "$files/../$rootgz" | shasum -a 256 | cut -d ' ' -f 1)" = \
            "$(digest images/os-real-gnu.ext2)" ] || fail build "the root did not arrive whole"
    fi
    if [ -n "$payload" ]; then
        rm -rf "$files/../tests/native/prepared"
        if ! mkdir -p "$files/../tests/native/prepared" ||
            ! tar -xzf "$files/../$payload" -C "$files/../tests/native/prepared"; then
            fail build "the native cases' payload could not be unpacked"
        fi
        # The archive's own prepared.json lacks the archive's digest, which
        # the preparation adds after it makes the archive; native-deploy
        # needs both it and the digest file.
        RACH2_TESTING_COPY=$COPY sh tools/dev/testing.sh get "$ARCH_DIR/$payload.sha256" \
            "$ARCH_DIR/tests/native/prepared/prepared.json" >> "$state/build.log" 2>&1 ||
            later "the build's results could not be fetched"
        if [ "$(cat "$files/../$payload.sha256")" != "$(digest "$payload")" ] ||
            ! grep -q "\"archive_sha256\":\"$(digest "$payload")\"" \
                "$files/../tests/native/prepared/prepared.json"; then
            fail build "the native cases' payload has no matching digest"
        fi
    fi
    mark build "kernel $(digest rach2/kernel) root $(digest images/os-real-gnu.ext2)"
    ! new_system || keep_steps
}

# keep_steps: note the digest of what the build gives the GNU root's steps on
# the machine, its kernels, bootctl, recovery image and root, and, when the
# last release of -r put the same there, take over its steps: the record's
# `keep` lines, which `again` wrote. The native cases' payload, which names
# its commit, is left out, as -r keeps any other pass at a later commit.
keep_steps()
{
    products=$(grep -v -e ' tests/native/' -e ' images/nixos' "$files/release.sha256" | shasum -a 256 | cut -d ' ' -f 1)
    note "products $products"
    grep -qx "keep products $products" "$state/record" || return 0
    sed -n 's/^keep \([a-z]* done .*\)/\1/p' "$state/record" > "$state/keep.$$"
    while IFS= read -r l; do
        note "$l" < /dev/null
    done < "$state/keep.$$"
    rm -f "$state/keep.$$"
    note "kept $(date -u '+%FT%TZ')"
    say "system: the build is what the last release installed and proved on the GNU root; its steps are kept"
}

# send FILE DEST [CHECK]: copy FILE to DEST on the machine and check its
# SHA-256. CHECK is shell text that the machine runs first, and that ends the
# copy before it writes.
send()
{
    lenovo "${3:-}cat > $2" < "$1" 2> "$state/send.err" ||
        fail "$step" "the copy of $1 did not finish: $(tail -n 1 "$state/send.err")"
    rm -f "$state/send.err"
    [ "$(lenovo "sha256sum $2" | cut -d ' ' -f 1)" = "$(shasum -a 256 "$1" | cut -d ' ' -f 1)" ] ||
        fail "$step" "$2 does not hash as $1 does"
}

# recovery: put the build's recovery system on the recovery partition and
# boot it, the machine running recovery when this is called.
recovery()
{
    step=recovery
    k=$(digest rach2-recovery/kernel) i=$(digest "$RECOVERY_IMAGE")
    p2=/dev/disk${disk}p2
    have=$(lenovo "mkdir -p /mnt/p2 && mount -t vfat -o ro $p2 /mnt/p2 &&
        sha256sum /mnt/p2/boot/recovery /mnt/p2/boot/recovery.krffs; umount /mnt/p2") ||
        fail recovery "the recovery partition $p2 could not be read"
    if [ "$(printf '%s\n' "$have" | awk '{ printf "%s ", $1 }')" != "$k $i " ]; then
        say "recovery: writing the recovery kernel and image to $p2"
        lenovo "mount -t vfat $p2 /mnt/p2" || fail recovery "$p2 would not mount"
        send "$files/../rach2-recovery/kernel" /mnt/p2/boot/recovery.new
        send "$files/../$RECOVERY_IMAGE" /mnt/p2/boot/recovery.krffs.new
        lenovo 'cd /mnt/p2/boot && mv recovery.new recovery && mv recovery.krffs.new recovery.krffs &&
            sync && cd / && umount /mnt/p2' || fail recovery "the new recovery files could not be put in place"
    fi
    lenovo "bootctl --target /dev/disk${disk}p1 trial recovery" > /dev/null ||
        fail recovery "a trial of recovery could not be armed"
    reboot_into recovery
    [ "$(lenovo 'sha256sum /bin/rach2-install' | cut -d ' ' -f 1)" = \
        "$(shasum -a 256 "$state/wt/utils/rach2-install" | cut -d ' ' -f 1)" ] ||
        fail recovery "the recovery system that runs is not the build's: its rach2-install differs"
    mark recovery "kernel $k image $i"
}

# install: send the kernel and the root to the machine in recovery, install
# the kernel, and run the root's installer once; or wait for the run that a
# release before this one started.
install()
{
    step=install
    started=$(lenovo 'cat /dev/shm/install.status 2> /dev/null
        test -e /dev/shm/install.log && echo running; echo answered') &&
        [ "$(printf '%s\n' "$started" | tail -n 1)" = answered ] ||
        later "the machine does not answer"
    started=$(printf '%s\n' "$started" | sed '$d')
    if grep -q '^install started ' "$state/record" && [ -z "$started" ]; then
        fail install "the installer was started and its log is gone, so a reboot interrupted it; run rach2-install --console term --update by hand from recovery"
    fi
    # The root goes compressed, since the GNU root is larger than the
    # recovery system's RAM disk; rach2-install --update reads it through
    # gzip -dc and checks it against root.ext2.sha256, the build's digest.
    root=$(digest images/os-real-gnu.ext2)
    packed=$(shasum -a 256 "$files/os-real-gnu.ext2.gz" | cut -d ' ' -f 1)
    if [ -z "$started" ] && { ! done_ transfer ||
        [ "$(lenovo 'sha256sum /tmp/root.ext2.gz /dev/shm/kernel 2> /dev/null' |
            awk '{ printf "%s ", $1 }')" != "$packed $(digest rach2/kernel) " ]; }; then
        step=transfer
        lenovo 'rm -f /dev/shm/kernel /dev/shm/root.ext2 /dev/shm/root.ext2.gz /dev/shm/root.ext2.sha256 \
            /tmp/root.ext2.gz /tmp/root.ext2.sha256' ||
            later "the machine does not answer"
        free=$(lenovo "df -k /tmp | awk 'NR == 2 { print \$4 }'")
        need=$(($(wc -c < "$files/os-real-gnu.ext2.gz") / 1024 + 262144))
        [ "${free:-0}" -gt "$need" ] ||
            fail transfer "/tmp has $free KiB free and the compressed root needs $need"
        send "$files/../rach2/kernel" /dev/shm/kernel
        lenovo 'cat > /tmp/root.ext2.gz' < "$files/os-real-gnu.ext2.gz" ||
            fail transfer "the root did not arrive"
        [ "$(lenovo 'sha256sum /tmp/root.ext2.gz' | cut -d ' ' -f 1)" = "$packed" ] ||
            fail transfer "the compressed root on the machine does not hash as the build's"
        lenovo "echo $root > /tmp/root.ext2.sha256" || fail transfer "no digest file"
        mark transfer "kernel in /dev/shm and compressed root in /tmp"
    fi
    if [ -z "$started" ]; then
        if ! done_ kernel; then
            step=kernel
            if lenovo 'grep -q -e "--slots DISK" /bin/rach2-install'; then
                lenovo "rach2-install --slots /dev/disk$disk" > "$state/slots.log" 2>&1 ||
                    fail kernel "rach2-install --slots: $(tr '\n' ' ' < "$state/slots.log")"
                cat "$state/slots.log" >> "$state/log"
            fi
            lenovo 'bootctl kernel /dev/shm/kernel' > "$state/kernel.log" 2>&1
            grep -q '^bootctl: installed:' "$state/kernel.log" ||
                fail kernel "$(tr '\n' ' ' < "$state/kernel.log")"
            mark kernel "candidate slot"
        fi
        step=install
        note "install started $(date -u '+%FT%TZ')"
        install_words='--console term'
        if i915; then
            install_words="$install_words --i915"
        fi
        zone=$(host_zone)
        if [ -n "$zone" ] && zone_option; then
            install_words="$install_words --zone $zone"
        fi
        if root_key_option; then
            echo "$owner" | lenovo 'cat > /dev/shm/owner.pub' ||
                fail install "the machine's key could not be sent"
            install_words="$install_words --root-key /dev/shm/owner.pub"
        fi
        lenovo "setsid sh -c 'rach2-install $install_words --update /tmp/root.ext2.gz /dev/disk$disk \
            > /dev/shm/install.log 2>&1; echo \$? > /dev/shm/install.status' \
            > /dev/null 2>&1 < /dev/null &" || fail install "the installer could not be started"
        say "install: rach2-install $install_words --update runs on the machine"
    fi
    # Wait for as long as the installer's log exists, as a suite judges by
    # what the machine reports and not by the clock: the 16 GiB root is read
    # three times through gzip, and a reboot that removed the log ends it.
    while :; do
        status=$(lenovo 'cat /dev/shm/install.status 2> /dev/null ||
            { test -e /dev/shm/install.log && echo running; } || echo gone') || status=
        case $status in
            0) break ;;
            [0-9]*) fail install "rach2-install ended $status: $(lenovo 'tail -n 5 /dev/shm/install.log' | tr '\n' ' ')" ;;
            gone) fail install "the installer's log is gone, so a reboot interrupted it; run rach2-install --console term --update by hand from recovery" ;;
            running) ;;
            *) say "install: the machine did not answer; waiting" ;;
        esac
        sleep 15
    done
    lenovo 'cat /dev/shm/install.log' >> "$state/log" 2>&1
    boot_words
    lenovo "sh -s /dev/disk${disk}p1 '$bwords rach2.desktop=console'" < "$state/wt/tools/flow/bootwords.sh" \
        > "$state/bootwords.log" 2>&1 ||
        fail install "the root's lines could not be given their words: $(tr '\n' ' ' < "$state/bootwords.log")"
    cat "$state/bootwords.log" >> "$state/log"
    if i915; then
        p1=/dev/disk${disk}p1
        menu=$(lenovo "mkdir -p /mnt/p1 && mount -t vfat -o ro $p1 /mnt/p1 || exit 1
            cat /mnt/p1/boot/grub/grub.cfg; s=\$?; umount /mnt/p1; exit \$s") ||
            fail install "the menu on $p1 could not be read"
        # The root's lines, by slot, are those the installer gives the token.
        bare=$(printf '%s\n' "$menu" | awk '
            /^[ \t]*(multiboot|multiboot2)[ \t]/ &&
            /[ \t]rach2\.slot=(candidate|fallback)([ \t]|$)/ {
                roots++
                if (!/[ \t]rach2\.i915([ \t]|$)/ && bare == "") bare = $0
            }
            END {
                if (roots == 0) print "no line boots the root"
                else if (bare != "") print bare
                exit (roots == 0 || bare != "")
            }') || fail install "the installed menu on $p1 lacks rach2.i915: $bare"
    fi
    mark install "root $(digest images/os-real-gnu.ext2)"
}

# boot_words: set `bwords` to the words that the installed root's lines get:
# those of the `lenovo boot` setting and the netconsole from the machine's
# UDP port 6665 to this computer's port of `lenovo netconsole`, with the
# station address that route_station gives, since most of the broadcast
# datagrams that a netconsole sends without one never arrive. Fail the step
# under way, install or commit, when either address cannot be read.
boot_words()
{
    bpeer=$(peer_address)
    case $bpeer in
        *[!0-9.]* | '') fail "$step" "this computer has no IPv4 address on the way to $address: ${bpeer:-none}" ;;
    esac
    bstation=$(route_station "$bpeer") || later "the machine does not answer"
    case $bstation in
        00:00:00:00:00:00) fail "$step" "the machine's /proc/net/arp has no complete entry for $bpeer" ;;
        [0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]:[0-9a-f][0-9a-f]) ;;
        *) fail "$step" "the machine's /proc/net/arp has no one station address for $bpeer on the interface of its route there: $(printf '%s' "${bstation:-none}" | tr '\n' ' ')" ;;
    esac
    bwords="$(setting lenovo boot | tr '\n' ' ')$(netconsole_word)$bpeer/$bstation"
}

# route_station PEER: print the station address that the machine's
# /proc/net/arp holds for the IPv4 address PEER on the interface of the
# machine's route to PEER, since a machine on the cable and the Wi-Fi may hold
# one on each. Equal ones are printed once, and nothing when there is none.
# The route is the kernel's choice from /proc/net/route: the longest prefix,
# then the lowest metric, then the first listed; the recovery system has no
# ip(8) to ask.
route_station()
{
    lenovo "sh -s $1" << 'EOF'
awk -v peer="$1" '
    # octet WORD N: octet N, from 0, of an address that the table gives as
    # the hexadecimal of a little-endian word.
    function octet(word, n) {
        return 16 * (index(hex, substr(word, 7 - 2 * n, 1)) - 1) + index(hex, substr(word, 8 - 2 * n, 1)) - 1
    }
    BEGIN { hex = "0123456789ABCDEF"; split(peer, to, ".") }
    FILENAME == ARGV[1] {
        if (FNR == 1) next
        size = 0
        for (n = 0; n < 4; n++) {
            mask = octet($8, n)
            if (octet($2, n) != to[n + 1] - to[n + 1] % (256 - mask)) next
            size += mask
        }
        if (dev == "" || size > best || (size == best && $7 + 0 < metric)) {
            dev = $1
            best = size
            metric = $7 + 0
        }
        next
    }
    $1 == peer && $6 == dev && !seen[$4]++ { print $4 }
' /proc/net/route /proc/net/arp
EOF
}

# netconsole_word: print the netconsole word of the root's lines up to this
# computer's address, which the trial checks.
netconsole_word()
{
    echo "netconsole=6665@$address/,$(setting lenovo netconsole)@"
}

# i915: succeed when the build's installer takes --i915, which puts rach2.i915
# on the installed root's lines; recovery checks that the machine's recovery
# system runs this installer.
i915()
{
    grep -q -e '\[--i915\]' "$state/wt/utils/rach2-install" 2> /dev/null
}

# zone_option: succeed when the build's installer takes --zone, which gives the
# installed root a time zone, so that the desktops' clocks show local time.
zone_option()
{
    grep -q -e '\[--zone ZONE\]' "$state/wt/utils/rach2-install" 2> /dev/null
}

# root_key_option: succeed when the build's installer takes --root-key, which
# gives root the machine's key beside those it has.
root_key_option()
{
    grep -q -e '\[--root-key FILE\]' "$state/wt/utils/rach2-install" 2> /dev/null
}

# host_zone: print this computer's time zone, the path below zoneinfo/ that its
# /etc/localtime leads to on macOS and on Linux, which the install gives the
# Lenovo, the two being in one room; nothing when it names no zone that
# rach2-install takes.
host_zone()
{
    z=$(readlink /etc/localtime 2> /dev/null) || return 0
    case $z in
        */zoneinfo/?*) z=${z##*/zoneinfo/} ;;
        *) return 0 ;;
    esac
    case $z in
        *[!A-Za-z0-9_+/-]* | */ | *//*) return 0 ;;
    esac
    echo "$z"
}

# setting MACHINE NAME: print each value that the machines file gives NAME for
# MACHINE, one a line.
setting()
{
    awk -v m="$1" -v n="$2" '$1 == m && $2 == n { sub(/^[^ ]+ +[^ ]+ +/, ""); print }' \
        "$repo/tools/flow/machines"
}

# has MACHINE: succeed when the machines file has a setting for MACHINE and
# neither -o nor -x leaves it out.
has()
{
    case $1 in
        mac|windows) [ -z "$only" ] || return 1 ;;
    esac
    case " $skip " in
        *" $1 "*) return 1 ;;
    esac
    awk -v m="$1" '$1 == m { found = 1 } END { exit !found }' "$repo/tools/flow/machines"
}

# environment MACHINE: print the shell commands that give a run on MACHINE the
# variables and the PATH that the machines file gives it.
environment()
{
    setting "$1" env | sed "s/^\([A-Za-z_][A-Za-z0-9_]*\)=\(.*\)$/export \1='\2'/"
    p=$(setting "$1" path | tr '\n' :)
    [ -z "$p" ] || echo "export PATH='$p'\"\$PATH\""
}

# selection MACHINE: print the ARCH:SUITE words of MACHINE's run, those of the
# record's `again MACHINE` line, which -p does not read, or every suite of both
# architectures that SHA's tests/registry has, less the style suite, which the
# full run checks once for the release, and less a suite none of whose cases
# runs on MACHINE's host system, which etude would refuse; say on stderr which
# those are.
selection()
{
    words=
    [ -n "$prepare" ] || words=$(sed -n "s/^again $1 //p" "$state/record")
    [ -n "$words" ] || words=$(git -C "$repo" show "$sha:tests/registry" | awk -F'|' '
        /^[a-z]/ { for (i = 0; i < 2; i++) { a = i ? "x86_64" : "i686"
            if ($6 == "" || index("," $6 ",", "," a ",")) print a ":" $1 } }')
    case $1 in
        mac) host=macos ;;
        windows) host=windows ;;
        *) host=linux ;;
    esac
    # Without the manifests etude refuses the suite itself, and says why.
    unhosted=$(unhosted "$host" | tr '\n' ' ' | sed 's/ $//')
    [ -z "$unhosted" ] ||
        say "$1: leaving out $unhosted, whose cases do not run on $host" >&2
    # shellcheck disable=SC2086 # the suites are words
    printf '%s\n' $words | grep -v ':style$' |
        awk -v out=" $unhosted " '{ s = $0; sub(/^[^:]*:/, "", s) }
            index(out, " " s " ") == 0' | tr '\n' ' '
}

# unhosted HOST: print the suites of SHA's tests/cases none of whose cases runs
# on the host system HOST, as etude reads a case's `requirements.hosts`: a
# suite NAME's manifest is the first file in tests/cases whose name ends in
# `.NAME.json`.
unhosted()
{
    git -C "$repo" ls-tree --name-only "$sha" tests/cases/ |
        perl -MJSON::PP -e '
            my ($repo, $sha, $host) = @ARGV;
            my %seen;
            while (my $path = <STDIN>) {
                chomp $path;
                my ($suite) = $path =~ m{^tests/cases/.+\.([^./]+)\.json$} or next;
                next if $seen{$suite}++;
                my $text = `git -C "$repo" show "$sha:$path"`;
                $? == 0 or exit 1;
                my $doc = decode_json($text);
                my $runs = 0;
                for my $case (@{$doc->{cases} || []}) {
                    my $hosts = $case->{requirements}{hosts};
                    $runs = 1 if !defined $hosts || grep { $_ eq $host } @$hosts;
                }
                print "$suite\n" unless $runs;
            }' "$repo" "$sha" "$1"
}

# mac_run ID: make the run ID of the release tests on the Mac, of the words
# that `selection mac` prints, in the copy TREE with the admission site SITE,
# with its output in RUNS/ID.console and its status appended to RUNS/ID.times
# as `rc=N`; with -p make only its preparation, with `routine-prepare`. Its
# scratch and the evidence of a failed preparation go to its run directory,
# TREE/build/tmp/ID, not to the TMPDIR that macOS gives under /var/folders: a
# failure marks it kept first, and a pass removes it unless etude kept
# evidence there.
mac_run()
{
    id=$1
    rdir=$tree/build/tmp/$id
    routine='routine-sequence'
    [ -z "$prepare" ] || routine='routine-prepare'
    words=$(selection mac)
    accel=$(setting mac accel)
    date '+start %FT%T%z' > "$runs/$id.times"
    # shellcheck disable=SC2086 # the suites are words
    (
        eval "$(environment mac)"
        unset ETUDE_SITE ETUDE_ADMITTED ETUDE_PREPARATION_CLEAN
        # The Mac's disk works down to 5 GiB, as AGENTS.md says; 40 is WSL's.
        export RACH2_MIN_FREE_GIB="${RACH2_MIN_FREE_GIB:-10}"
        export ETUDE_RUN_DIR="$rdir" TMPDIR="$rdir/tmp"
        RACH2_CASES=
        [ -n "$prepare" ] || RACH2_CASES=$(sed -n 's/^cases mac //p' "$state/record")
        export RACH2_CASES
        cd "$tree" && git checkout -q -f --detach "$sha" && mkdir -p "$TMPDIR" &&
            make build/tools/etude/etude build/tools/etude/etude-volume &&
            cp build/tools/etude/etude build/tools/etude/etude-volume "$site/bin/" &&
            ETUDE_SITE=$site/etude-site "$site/bin/etude" run -N -t "$tree" -a both -A "$accel" \
                -J "$runs/$id.selection.json" $words &&
            ETUDE_PHASE_SELECTION_EXPORT=$runs/$id.selection.json \
                "$site/bin/etude" run "$routine" phase_first_run "$tree" "$runs/$id" both \
                "$id" "$site/etude-site" "$site/bin/etude" "$accel" $words
    ) > "$runs/$id.console" 2>&1
    rc=$?
    [ "$rc" = 0 ] || { mkdir -p "$rdir" &&
        echo "failed: the run exited $rc; evidence: $runs/$id $runs/$id.console" >> "$rdir/KEPT"; }
    [ "$rc" != 0 ] || mac_clean "$id"
    echo "rc=$rc" >> "$runs/$id.times"
    date '+end %FT%T%z' >> "$runs/$id.times"
}

# mac_clean ID: remove the run directory of the Mac's run ID, which has
# stopped, unless it holds KEPT.
mac_clean()
{
    [ -n "$1" ] && [ ! -e "$tree/build/tmp/$1/KEPT" ] || return 0
    rm -rf "${tree:?}/build/tmp/$1"
}

# mac_stop: stop the Mac's run that still runs, which belongs to an earlier
# record, with its process group, through the hold.pl that leads the group
# in the run's directory that build/machines/mac/run names, and check that
# the ledger has none of its claims. A run that does not end in five
# minutes, or whose holder was killed, ends the release for a person.
mac_stop()
{
    [ -f "$macdir/run" ] || return 0
    read -r ms_dir last < "$macdir/run"
    if mac_live "$ms_dir"; then
        ms_state=$(perl "$repo/tools/flow/hold.pl" stop "$ms_dir" 300) ||
            fail mac "the earlier run on the Mac, $last, did not stop: $ms_state"
        say "mac: stopped the earlier run $last"
        mac_clean "$last"
    fi
    held_gone "$ms_dir" ||
        fail mac "the holder of the earlier run on the Mac, $last, ended without its status, so what it held may still run; stop.sh lists it"
    rm -f "$macdir/run"
    [ -z "$last" ] || ! grep -qF "$last" "$site/ledger/claims" 2> /dev/null ||
        fail mac "the stopped run $last keeps a claim in $site/ledger/claims; a person checks it and removes it"
}

# mac_live DIR: succeed while the Mac's run whose directory is DIR runs: its
# hold.pl holds DIR/live, which it does until nothing else is in the group
# it leads, or is about to take it.
mac_live()
{
    case $(perl "$repo/tools/flow/hold.pl" state "${1:-/nonexistent}") in
        running | starting) return 0 ;;
    esac
    return 1
}

# held_gone DIR: remove DIR, a run's directory, once its hold.pl's lock says
# that the run ended; succeed then, or when there is no DIR, and fail while
# the run may still run.
held_gone()
{
    case $(perl "$repo/tools/flow/hold.pl" state "${1:-/nonexistent}") in
        "ended "*) rm -rf "$1" ;;
        absent) ;;
        *) return 1 ;;
    esac
}

# mac_forget: remove the Mac's run file once the run directory it names, if
# any, is gone, as held_gone says; fail, and keep it, while that run may
# still run.
mac_forget()
{
    mf_dir=$(cut -d ' ' -f 1 "$macdir/run" 2> /dev/null)
    [ -z "$mf_dir" ] || held_gone "$mf_dir" || return 1
    rm -f "$macdir/run"
}

# held_clear [DIR...]: remove the run directories whose runs have ended
# under STATE/held, the Mac's held and STATE/jobs, the flat directory of the
# jobs of releases before jobs nested under their runs, as `hold.pl clear`
# decides, and print a line `DIR STATE` for each that stays and refuses a
# start, or a worktree's change, beside it: one that is lost or unknown, its
# own or a job's under it, which may still run; and one that runs but is
# neither a DIR given, this invocation's own, nor the run that
# STATE/windows.run or the Mac's run file names. Fail when it prints one.
held_clear()
{
    hc_out=$(perl "$repo/tools/flow/hold.pl" clear "$state/held" "$macdir/held" "$state/jobs")
    hc_rc=$?
    hc_ok=" $* $(cat "$state/windows.run" 2> /dev/null) $(cut -d ' ' -f 1 "$macdir/run" 2> /dev/null) "
    hc_bad=$(printf '%s\n' "$hc_out" | while read -r hc_dir hc_state; do
        [ -n "$hc_dir" ] || continue
        case $hc_state in
            (running | starting)
                case $hc_ok in (*" $hc_dir "*) continue ;; esac ;;
        esac
        echo "$hc_dir $hc_state"
    done)
    [ "$hc_rc" -le 2 ] || hc_bad="${hc_bad:+$hc_bad
}hold.pl clear failed with status $hc_rc"
    [ -n "$hc_bad" ] || return 0
    printf '%s\n' "$hc_bad"
    return 1
}

# mac_start: start the run of the release tests on the Mac, detached, as
# `release.sh -m ID M SHA`, after stopping a run of an earlier record.
mac_start()
{
    [ -d "$tree" ] && [ -f "$site/etude-site" ] ||
        fail mac "the Mac has no copy at $tree or no admission site at $site"
    mac_stop
    if [ -z "$(selection mac)" ]; then
        mark mac "only style failed, which the full run checks"
        return 0
    fi
    net git -C "$repo" fetch -q origin || later "the fetch failed"
    mac_launch "milestone$milestone-$(echo "$sha" | cut -c 1-12)-mac-$(stamp)" "$sha"
}

# mac_launch ID AT: record that the Mac's run ID started, and start it at the
# commit AT, detached, as `release.sh -m ID M AT`, under a hold.pl -g -D that
# leads a process group of its own and outlives the release, whose own
# holder's drain leaves it alone on Linux, in the run's own directory,
# build/machines/mac/held/ID, made new, which the Mac's `run` file names with
# ID before the start; the hold.pl sends the group TERM once that
# directory's stop exists, and KILL half an hour later. No run starts while
# an earlier one's directory stays under build/machines/mac/held, as hold.pl
# clear finds it.
mac_launch()
{
    mkdir -p "$runs/$1"
    note "mac started $1"
    ml_dir=$macdir/held/$1
    ml_left=$(perl "$repo/tools/flow/hold.pl" clear "$macdir/held") ||
        fail mac "a run on the Mac has not ended: $(printf '%s\n' "$ml_left" | tr '\n' ' ')"
    { mkdir -p "$macdir/held" && mkdir "$ml_dir"; } || fail mac "$ml_dir cannot be made"
    { echo "$ml_dir $1" > "$macdir/run.new" && mv "$macdir/run.new" "$macdir/run"; } ||
        fail mac "$macdir/run cannot be written"
    nohup perl "$repo/tools/flow/hold.pl" run -g -D -k 1800 "$ml_dir" sh "$repo/tools/flow/release.sh" \
        -s "$state" -m "$1" "$milestone" "$2" > /dev/null 2>&1 < /dev/null 8>&- 9>&- &
    say "mac: started the run $1"
}

# mac_alive ID: succeed when the Mac's run ID still runs.
mac_alive()
{
    ma_dir=$(awk -v id="$1" '$2 == id { print $1 }' "$macdir/run" 2> /dev/null)
    [ -n "$ma_dir" ] && mac_live "$ma_dir"
}

# mac_told: say once, while the release waits for another machine, that the
# Mac's run of the record has failed, before mac_wait records it.
mac_told()
{
    id=$(sed -n 's/^mac started //p' "$state/record" | tail -n 1)
    [ -n "$id" ] && [ ! -e "$runs/$id.told" ] || return 0
    rc=$(sed -n 's/^rc=//p' "$runs/$id.times" 2> /dev/null)
    [ -n "$rc" ] && [ "$rc" != 0 ] || return 0
    say "mac: the run $id failed: $(grep '^run: result: failed: ' "$runs/$id.console" |
        tail -n 1 | sed 's/^run: result: failed: //')"
    : > "$runs/$id.told"
}

# mac_wait: wait for the Mac's run of the record to end, start it again when
# it ended without a status, three runs in all, and mark it done or record its
# failure.
mac_wait()
{
    step=mac
    while :; do
        id=$(sed -n 's/^mac started //p' "$state/record" | tail -n 1)
        # The status is read once the run's holder has ended, so that
        # nothing of the run is left when the release goes on.
        mw_dir=$(awk -v id="$id" '$2 == id { print $1 }' "$macdir/run" 2> /dev/null)
        if [ -n "$mw_dir" ] && mac_live "$mw_dir"; then
            say "mac: the run $id runs"
            sleep 60
            continue
        fi
        rc=$(sed -n 's/^rc=//p' "$runs/$id.times" 2> /dev/null)
        if [ -n "$mw_dir" ] && ! held_gone "$mw_dir"; then
            say "mac: the holder of the run $id ended without its status, so what it held may still run; stop.sh lists it"
            failure mac "$id" runner
            return 0
        fi
        [ -z "$rc" ] || break
        if ! mac_forget; then
            say "mac: the run that $macdir/run names may still run; stop.sh lists it"
            failure mac "$id" runner
            return 0
        fi
        if [ "$(starts mac)" -ge 3 ]; then
            failure mac "$id" runner
            return 0
        fi
        say "mac: the run $id ended without a status; starting another"
        mac_start
        # mac_start marks the Mac done, and starts nothing, when its
        # selection is empty.
        [ "$(sed -n 's/^mac started //p' "$state/record" | tail -n 1)" != "$id" ] || return 0
    done
    if ! mac_forget; then
        say "mac: the run that $macdir/run names may still run; stop.sh lists it"
        failure mac "$id" runner
        return 0
    fi
    if [ "$rc" = 0 ]; then
        mark mac "run $id"
        return 0
    fi
    # shellcheck disable=SC2046 # the suites are words
    failure mac "$id" $(failed_in "$runs/$id.console" | grep . || echo runner)
}

# job_dir NAME: make a directory of its own for a job named NAME under
# RACH2_HOLD_DIR/jobs, the jobs of the run whose hold.pl holds this shell,
# as hold.pl, or held for a job, sets it, and print it; fail when no run
# holds this shell. A job's own jobs nest under its directory the same way,
# so that the run's state covers every job it started, as hold.pl's state
# says.
job_dir()
{
    [ -n "${RACH2_HOLD_DIR-}" ] && mkdir -p "$RACH2_HOLD_DIR/jobs" &&
        mktemp -d "$RACH2_HOLD_DIR/jobs/$1.XXXXXX"
}

# held DIR COMMAND...: run COMMAND, a function of this script or a program,
# as a job that hold.pl holds in its run directory DIR, from job_dir; run as
# `held DIR COMMAND... &`, and keep `$! DIR` as the job. The subshell that
# `&` makes opens the FIFO DIR/go for reading and writing on descriptor 6 and
# forks the job, which opens DIR/go for reading on descriptor 5, closes its
# 6 and runs COMMAND only once it reads `go` there; the subshell then execs
# hold.pl in its own place with descriptor 6, so that the job is hold.pl's
# unreaped child and only hold.pl signals it: the job cannot end before
# hold.pl holds it, as it could if a shell that reaps in its SIGCHLD handler,
# as bash does, reaped it before the exec. The job's open cannot block, since
# its own descriptor 6 writes to the FIFO, and the FIFO, with what hold.pl
# writes to it, lasts while either end is open, so that a `go` written before
# the job opens its reader is not lost. hold.pl reads DIR/stop before it
# writes `go`, and a stop, or an exec of hold.pl that fails, ends the FIFO,
# and the job exits 143 having run nothing. hold.pl stops the job once
# DIR/stop exists or this shell has gone, TERM and KILL HOLD_KILL seconds
# later. A program runs in the job's place, a function in the job, with
# RACH2_HOLD_DIR set to DIR, so that its own jobs nest under DIR/jobs.
held()
{
    hd_dir=$1
    shift
    mkfifo "$hd_dir/go" || exit 127
    exec 6<> "$hd_dir/go"
    {
        {
            exec 5< "$hd_dir/go" 6<&-
            IFS= read -r hd_go <&5 && [ "$hd_go" = go ] || exit 143
            exec 5<&-
            export "RACH2_HOLD_DIR=$hd_dir"
            case $(command -v "$1") in
                /*) exec "$@" ;;
                *) "$@" ;;
            esac
        } <&4 4<&- &
    } 4<&0
    exec perl "$repo/tools/flow/hold.pl" run -P -k "${HOLD_KILL:-3600}" "$hd_dir" -p "$!" < /dev/null
}

# job_ask JOB: ask hold.pl to stop the job JOB, `PID DIR` as held gives it,
# by its tombstone DIR/stop.
job_ask()
{
    perl "$repo/tools/flow/hold.pl" stop "${1#* }" 0 > /dev/null
}

# job_wait JOB: wait until the job JOB, `PID DIR`, has ended and return its
# status, which hold.pl writes to DIR/end; remove DIR once hold.pl's state,
# which covers the jobs that the job started, says that it ended. The wait
# goes on while that state is `running`, whether a signal that the shell
# traps ended the wait for PID, or the job's holder has ended while one of
# its jobs' holders, which then stops it, still runs; hold.pl's KILL bounds
# it, and a holder that has not taken its lock in half a minute ends it. For
# anything but `ended` it returns 127, and DIR stays: what the job, or one
# of its jobs, held may still run, and DIR keeps every caller from treating
# it as ended, in this invocation and in each later one, as hold.pl clear
# reads it.
job_wait()
{
    jw_pid=${1%% *} jw_dir=${1#* }
    wait "$jw_pid"
    jw_rc=$?
    jw_turns=0
    while :; do
        jw_state=$(perl "$repo/tools/flow/hold.pl" state "$jw_dir")
        case $jw_state in
            running) ;;
            starting) [ "$jw_turns" -lt 30 ] || break ;;
            *) break ;;
        esac
        jw_turns=$((jw_turns + 1))
        sleep 1
    done
    case $jw_state in
        "ended "*)
            # A wait that a trapped signal ended left the holder unreaped.
            [ "$jw_rc" -le 128 ] || wait "$jw_pid" 2> /dev/null
            rm -rf "$jw_dir"
            return "${jw_state#ended }" ;;
    esac
    say "the holder of the job in $jw_dir, or of a job it started, ended without its end, so what it held may still run: $jw_state"
    return 127
}

# job_stop JOB: stop the job JOB, `PID DIR`, through hold.pl, and wait for
# it to end, as job_ask and job_wait do.
job_stop()
{
    job_ask "$1"
    job_wait "$1"
}

# jobs_lost: print a line `DIR STATE` for each job of this run, under
# RACH2_HOLD_DIR/jobs, or a job under one, whose holder ended without its
# end, or whose state cannot be read, as `hold.pl clear -n` reads them, and
# succeed when there is one: what it held may still run, so nothing of its
# part is cleaned up.
jobs_lost()
{
    jl_out=$(perl "$repo/tools/flow/hold.pl" clear -n "${RACH2_HOLD_DIR:-/nonexistent}/jobs")
    [ $? -ge 2 ] || return 1
    printf '%s\n' "$jl_out" | grep -v -e ' running$' -e ' starting$'
    return 0
}

# discard FILE...: remove FILEs, a part's status, claim, poll or output
# files, only while every job of this run has ended, as `hold.pl clear -n`
# finds RACH2_HOLD_DIR/jobs; otherwise say which has not, keep them and fail,
# since a job that may still run may still write them, and a caller that
# reads them then reads a part's result that is not yet final.
discard()
{
    dc_out=$(perl "$repo/tools/flow/hold.pl" clear -n "${RACH2_HOLD_DIR:-/nonexistent}/jobs") && {
        rm -f "$@"
        return 0
    }
    say "kept $*, since a job has not ended: $(printf '%s\n' "$dc_out" | tr '\n' ' ')"
    return 1
}

# wt_new DIR SHA: make DIR a new worktree of this clone at SHA, detached,
# removing whatever worktree or directory was there, unless held_clear,
# given this run's own directory, refuses: a run that may still run may
# still work in DIR, as a lost job of -p's WSL part works in its worktree.
# Fail then, saying why, with DIR as it was, and when git cannot make it.
wt_new()
{
    wt_drop "$1" && git -C "$repo" worktree add -q --detach "$1" "$2"
}

# wt_drop DIR: remove the worktree or directory DIR, unless held_clear
# refuses, as for wt_new; fail then, saying why, with DIR as it was.
wt_drop()
{
    if ! wt_left=$(held_clear "${RACH2_HOLD_DIR-}"); then
        say "$1 stays, since a run may still run: $(printf '%s\n' "$wt_left" | tr '\n' ' ')"
        return 1
    fi
    git -C "$repo" worktree remove --force "$1" 2> /dev/null
    rm -rf "$1"
    git -C "$repo" worktree prune
}

# tssh ARG...: ssh to the testing host with ARGs. The keepalives end a session
# whose link has dropped within a minute, with ssh's status 255, where TCP
# alone would leave it waiting for hours.
tssh()
{
    ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15 -o ServerAliveCountMax=4 testing "$@"
}

# wsl COMMAND: run COMMAND in Ubuntu in WSL on the testing host, for five
# minutes at most, as bound.pl bounds it, since a stop waits for it.
wsl()
{
    echo "$1" | perl "$repo/tools/flow/bound.pl" 300 ssh -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=4 testing "$WSL"
}

# lost FILE: print why the Windows part whose output FILE holds ended without
# a status, from the line `lost: WHY` that windows_detach wrote, and how many
# times its link was lost.
lost()
{
    why=$(tr -d '\r' < "$1" 2> /dev/null | sed -n 's/^lost: //p' | tail -n 1)
    n=$(grep -c '^release: .*: link lost: ' "$1" 2> /dev/null)
    printf '%s' "${why:-its output has no status line}"
    [ "${n:-0}" -eq 0 ] || printf '; the link was lost %s times' "$n"
    echo
}

# windows_detach ID PART FILE CONSOLE: run standard input, a script for the
# testing host's MSYS2 bash, on Windows apart from any ssh session, and write
# what it printed to FILE once it has ended. OpenSSH for Windows ends every
# process of a session when the session ends, by the session's Job Object, so
# a run fed to a session's bash ends with a dropped link. The script goes to
# OUT/ID.PART.sh. The start first writes a fresh nonce to OUT/ID.PART.token,
# failing when that file exists, as a stop's token leaves it, and then reads
# OUT/windows.current, which windows_gate wrote, starting nothing unless it
# names ID; only then does WMI's Win32_Process.Create start winjob.exe, in
# no Job Object, which makes the job Global\rach2-ID.PART, joins it, reads
# the token and, while it still holds the nonce, starts the script in bash,
# so that everything the part starts is born in the job and ends with it, as
# winclean.sh says. The bash writes its output to OUT/ID.PART.out, appends a
# byte to OUT/ID.alive each minute while it runs, which keeps WSL's claims
# for ID,
# and once the script has ended with a line `status N`, writes N to
# OUT/ID.PART.rc, so that no line of the output that begins `status ` reads
# as the part's end. A TERM while the start runs ends the start's ssh before
# this ends. A poll each minute reads the job's state and the output: a part
# whose job is absent is done when its status file exists, and otherwise
# ended, or did not start when it wrote no output; a part whose status file
# exists runs while its job is not absent, since its helper may not yet have
# ended the job, and so the caller's next step, which ends the claim in WSL,
# comes only after the job's end. A poll that ssh ends with any
# status but 0, or where Windows cannot say, is never read, since its reply
# may lack its end: FILE notes it, as a lost link when the status is 255,
# with ssh's own lines, and the next poll connects again; after sixty polls
# in a row without a whole answer, an hour or more, the run is given up, as
# FILE says, and windows_clean stops it
# once the host answers. FILE gets the output, with each of its lines that
# begins `status ` marked `output: `, and ends with `status N` from
# OUT/ID.PART.rc, or, when the process ended without one, did not start or
# was given up, with a line `lost: WHY` and, when the host answers, the last
# 40 lines of CONSOLE, the run's console under OUT.
windows_detach()
{
    wd_base=$wout/$1.$2 wd_file=$3 wd_console=$wout/$4
    wd_poll=$state/$1.$2.poll wd_err=$state/$1.$2.err wd_start=''
    wd_nonce=$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')
    wd_job=$(job_dir start) || { echo "lost: no directory for its start" > "$wd_file"; return; }
    : > "$wd_file"
    exec 3<&0
    trap '[ -z "$wd_start" ] || job_stop "$wd_start"; exit 143' TERM
    {
        echo "b=$wd_base"
        echo "n=$wd_nonce id=$1 o=$wout"
        cat << 'END'
if ! (set -C && echo "$n" > "$b.token") 2> /dev/null; then
    echo 'start: cancelled'
    exit 0
fi
if [ "$(cat "$o/windows.current" 2> /dev/null)" != "$id" ]; then
    echo stop > "$b.token"
    : > "$b.stopped"
    echo 'start: cancelled'
    exit 0
fi
rm -f "$b.out" "$b.rc"
END
        echo "cat > $wd_base.sh << 'END_OF_RUN'"
        echo "exec > $wd_base.out 2>&1 < /dev/null"
        echo "while kill -0 \$\$ 2> /dev/null; do printf . >> $wout/$1.alive; sleep 60; done &"
        echo "("
        cat <&3
        echo ")"
        echo "b=$wd_base"
        cat << 'END'
s=$(tail -n 1 "$b.out" | sed -n 's/^status //p')
case $s in '' | *[!0-9]*) ;; *) echo "$s" > "$b.rc.part" && mv "$b.rc.part" "$b.rc" ;; esac
END
        echo "END_OF_RUN"
        sh "$repo/tools/flow/winjob.sh" "$wout"
        # shellcheck disable=SC2016 # the remote shells expand these
        cat << 'END'
if [ ! -x "$winjob" ]; then
    echo stop > "$b.token"
    : > "$b.stopped"
    echo 'start: no winjob program'
    exit 0
fi
j="Global\\rach2-${b##*/}"
l=$(MSYS_NO_PATHCONV=1 powershell.exe -NoProfile -NonInteractive -Command "
    \$r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{CommandLine='$winjob run $j $b.token $n C:/msys64/usr/bin/bash.exe -l $b.sh'}
    'created {0}' -f \$r.ReturnValue" < /dev/null | tr -d '[:cntrl:]')
case $l in
'created 0')
    # The job, or the output of a part that already ended.
    i=0
    while [ ! -e "$b.out" ] && [ "$("$winjob" state "$j")" = absent ] && [ "$i" -lt 30 ]; do
        i=$((i + 1))
        sleep 1
    done
    echo 'start: status 0' ;;
'created '*) echo "start: status ${l#created }" ;;
*) echo "start: no status from Win32_Process.Create: $l" ;;
esac
END
    } | held "$wd_job" tssh 'C:/msys64/usr/bin/bash.exe -l -s' > "$wd_err.start" 2>&1 &
    wd_start="$! $wd_job"
    job_wait "$wd_start"
    wd_start=
    trap - TERM
    exec 3<&-
    if grep -q '^start: cancelled' "$wd_err.start"; then
        echo "lost: it did not start, since winclean.sh had stopped the run or another run had started" >> "$wd_file"
        discard "$wd_err.start"
        return
    fi
    # Polls in a row without a whole answer, each a minute's sleep apart.
    wd_lost=0
    while :; do
        wd_job=$(job_dir nap) || { echo "lost: no directory for its wait" >> "$wd_file"; break; }
        # A job that hold.pl holds, which its -P stops once this shell is
        # gone, so that no sleep outlives a stop of the part.
        held "$wd_job" sleep 60 9>&- &
        job_wait "$! $wd_job"
        {
            echo "b=$wd_base c=$wd_console"
            sh "$repo/tools/flow/winjob.sh" "$wout"
            # shellcheck disable=SC2016 # the remote shell expands these
            cat << 'END'
s=$("$winjob" state "Global\\rach2-${b##*/}" 2> /dev/null)
a=unknown
# The bash writes the status file before it exits, and the helper ends the
# job only after that, so a part is done once its job is absent too.
case $s in
'active '*) a=running ;;
absent)
    if [ -e "$b.rc" ]; then a=done; elif [ -e "$b.out" ]; then a=ended; else a=unstarted; fi ;;
esac
[ "$a" != unknown ] || { echo "winjob: Windows cannot say whether ${b##*/} runs: ${s:-no answer}" >&2; exit 3; }
echo "poll $a"
case $a in done | ended) sed 's/^status /output: status /' "$b.out" ;; esac
[ "$a" != done ] || echo "status $(cat "$b.rc")"
[ "$a" != ended ] || { echo 'poll console'; tail -n 40 "$c"; }
exit 0
END
        } | tssh 'C:/msys64/usr/bin/bash.exe -l -s' > "$wd_poll" 2> "$wd_err"
        wd_rc=$?
        wd_state=$(tr -d '\r' < "$wd_poll" | sed -n '1s/^poll //p')
        if [ "$wd_rc" != 0 ] || [ -z "$wd_state" ]; then
            if [ "$wd_rc" = 255 ]; then
                echo "release: $(date -u '+%FT%TZ'): link lost: $(tr -d '\r' < "$wd_err" | tr '\n' ' ')" >> "$wd_file"
            else
                echo "release: $(date -u '+%FT%TZ'): the poll ended with status $wd_rc: $(tr -d '\r' < "$wd_err" | tr '\n' ' ')" >> "$wd_file"
            fi
            wd_lost=$((wd_lost + 1))
            if [ "$wd_lost" -ge 60 ]; then
                echo "lost: the testing host has not answered sixty polls in a row, an hour or more; the run may still run there" >> "$wd_file"
                break
            fi
            continue
        fi
        wd_lost=0
        case $wd_state in
            done)
                tr -d '\r' < "$wd_poll" | sed 1d >> "$wd_file"
                break ;;
            ended)
                tr -d '\r' < "$wd_poll" | sed -e 1d -e '/^poll console$/,$d' >> "$wd_file"
                echo "lost: its process ended without a status; the last lines of $wd_console:" >> "$wd_file"
                tr -d '\r' < "$wd_poll" | sed '1,/^poll console$/d' >> "$wd_file"
                break ;;
            unstarted)
                echo "lost: it did not start: $(tr -d '\r' < "$wd_err.start" | tr '\n' ' ')" >> "$wd_file"
                break ;;
        esac
    done
    discard "$wd_poll" "$wd_err" "$wd_err.start"
}

# windows_settings: read Windows' settings from the machines file: its copy,
# output directory, admission site and accelerator, its job count, and the
# output directory as WSL sees it, and the directory of WSL's claims' locks.
windows_settings()
{
    wtree=$(setting windows tree) wout=$(setting windows out) wsite=$(setting windows site)
    waccel=$(setting windows accel)
    wjobs=$(setting windows env | sed -n 's/^JOBS=//p')
    wjobs=${wjobs:-4}
    wheld=/mnt/$(echo "$wout" | cut -c 1 | tr '[:upper:]' '[:lower:]')$(echo "$wout" | cut -c 3-)
    wlock=$OWNER/build/flow/claims
}

# windows_stop: stop Windows' preparation that runs in the background, the
# observer of its cases and the beat, and then end the claims of WSL that
# cover them, so that a release that exits or is stopped leaves none of them
# behind; nothing of Windows' run is left running between its preparation and
# its cases. When it stopped a part, it first stops what of the run still
# runs on Windows and removes its scratch there, so that the whole host's
# claim lasts until the cases have stopped; when windows_clean cannot confirm
# that, the claim stays until ID.alive, which the cases append to while they
# run, has not grown for ten minutes. While a job of this run, or one under
# it, is lost, as jobs_lost finds it, its part may still run, and nothing is
# cleaned up, on Windows or here, and the claim stays the same way.
windows_stop()
{
    wstopped='' wleft=''
    for wx_job in "$wprep" "$wobs" "$wbeat"; do
        [ -z "$wx_job" ] || job_ask "$wx_job"
    done
    if [ -n "$wprep" ]; then
        job_wait "$wprep"
        wprep='' wstopped=1
    fi
    if [ -n "$wobs" ]; then
        job_wait "$wobs"
        wobs='' wstopped=1
    fi
    if [ -n "$wbeat" ]; then
        job_wait "$wbeat"
        wbeat=
    fi
    [ -z "$wholding" ] || wstopped=1
    # A run that a stop ended counts as none of the three.
    [ -z "$wstopped" ] || [ -z "$wid" ] || note "windows stopped $wid"
    if ws_lost=$(jobs_lost); then
        wholding=
        say "windows: a job of the run ${wid:-} may still run: $(printf '%s\n' "$ws_lost" | tr '\n' ' ')nothing of it is cleaned up, and its claim and files stay"
        return
    fi
    if [ -n "$wstopped" ] && [ -n "$wid" ] && ! windows_clean "$wid"; then
        wleft=1
        say "windows: $(unstopped "$wid")"
    fi
    if [ -n "$wholding" ]; then
        wholding=
        if [ -z "$wleft" ]; then
            wsl "touch $wheld/$wid.end" > /dev/null 2>&1
            claim_stop "$wid" hold | while read -r line; do say "windows: $line"; done
        fi
    fi
    [ -z "$wid" ] || discard "$state/$wid".*.poll "$state/$wid".*.err "$state/$wid".*.err.start
}

# windows_runner: print the run directory that STATE/windows.run names while
# the hold.pl of the Windows run of -a holds it, or is about to (G12).
windows_runner()
{
    wr_dir=$(cat "$state/windows.run" 2> /dev/null)
    [ -n "$wr_dir" ] || return 0
    case $(perl "$repo/tools/flow/hold.pl" state "$wr_dir") in
        running | starting) echo "$wr_dir" ;;
    esac
}

# windows_clean ID...: stop what is left of each of Windows' runs ID on
# Windows and remove the scratch it made outside its own files, as
# winclean.sh does. Succeed once winclean.sh has confirmed that nothing of
# them runs there or can start; fail when something may, when the host does
# not answer, or when it has not answered within twenty minutes, so that a
# trap that waits for it ends.
windows_clean()
{
    winclean "$@" > /dev/null 2>&1
}

# winclean [-s | -l | -g] ID...: run winclean.sh on Windows with Windows'
# copy and output directory, after the lines that build its winjob program,
# for twenty minutes at most.
winclean()
{
    wc_mode=
    case $1 in -s | -l | -g) wc_mode=$1; shift ;; esac
    {
        sh "$repo/tools/flow/winjob.sh" "$wout"
        cat "$repo/tools/flow/winclean.sh"
    } | perl "$repo/tools/flow/bound.pl" 1200 ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15 \
        -o ServerAliveCountMax=4 testing "C:/msys64/usr/bin/bash.exe -l -s -- $wc_mode $wtree $wout $*"
}

# claim_pl ARG...: print the lines of a WSL script that run tools/flow/claim.pl
# with ARG..., the program read from the script itself.
claim_pl()
{
    echo "perl - $* << 'END_OF_CLAIM'"
    cat "$repo/tools/flow/claim.pl"
    echo "END_OF_CLAIM"
}

# claim_ssh SECONDS: run standard input as a script in WSL on the testing
# host, as bound.pl bounds it, so that a trap that waits for a claim's ssh
# waits no longer than SECONDS, though a live sshd's wsl.exe hangs.
claim_ssh()
{
    perl "$repo/tools/flow/bound.pl" "$1" ssh -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=4 testing "$WSL"
}

# claim_start ID KIND N LAUNCH DONE: start attempt N of a claim of WSL's
# admission for Windows' run ID apart from any ssh session, in one ssh that
# lasts two minutes at most. The claim's files are LOCKS/ID.KIND.N.* and its
# tombstones LOCKS/ID.KIND.stop and LOCKS/ID.KIND.N.stop, LOCKS being
# build/flow/claims of the owner's clone in WSL, which is ext4, where flock
# holds; claim.pl's header says what each is. The ssh creates
# LOCKS/ID.KIND.N.pl, a copy of claim.pl, failing when it exists, and runs
# it as the runner in a session of its own, since WSL ends what a session
# started when wsl.exe ends, with its output in LOCKS/ID.KIND.N.out. The
# runner starts the launcher LAUNCH unless a tombstone exists or
# OUT/windows.current names another run; once admitted, the launcher runs
# claim.pl's holder, which holds the claim while OUT/DONE is missing, no
# tombstone exists and OUT/ID.alive grew in the last ten minutes, which the
# part's script on Windows and beat make it do. The caller has stopped every
# earlier attempt. Return once the runner has started the launcher or decided
# to start nothing, or after half a minute; fail when the copy could not be
# made.
claim_start()
{
    c=$wlock/$1.$2.$3
    {
        echo "mkdir -p $wlock && (set -C && cat > $c.pl) << 'END_OF_CLAIM' || exit 1"
        cat "$repo/tools/flow/claim.pl"
        echo "END_OF_CLAIM"
        echo "cd /tmp && setsid nohup perl $c.pl run $wlock $wheld $1 $2 $3 env $4 \\"
        echo "    perl $c.pl hold $wlock $wheld $1 $2 $3 $5 > $c.out 2>&1 < /dev/null &"
        echo "i=0; until [ -e $c.go ] || [ -e $c.none ] || [ \$i -ge 30 ]; do i=\$((i + 1)); sleep 1; done"
    } | claim_ssh 120
}

# claim_state ID KIND N: print the state of attempt N of the claim ID.KIND
# as claim.pl's state gives it: `granted`, `refused`, `unstarted`, `dead`, or
# nothing while it waits, while its runner cleans up after its launcher, when
# a lock cannot be probed or the host does not answer within two minutes. On
# `unstarted` or `dead` the caller retires the attempt with claim_stop and
# starts another, three in all.
claim_state()
{
    claim_pl state "$wlock" "$1" "$2" "$3" | claim_ssh 120 2> /dev/null | tr -d '\r'
}

# claim_stop ID KIND [N]: end the claim ID.KIND, every attempt that
# claim_start began, granted, waiting for admission or not yet started, or
# with N its attempt N alone, and confirm that each has left WSL's ledger, as
# claim.pl's stop does: it creates the tombstone, on which each runner sends
# its launcher TERM, each holder ends and a late runner or holder starts
# nothing, waits two and a half minutes at most for each attempt's liveness
# and grant locks to be free, and then has etude status recover the ledger
# and looks up each attempt's launcher there. A free lock does not prove the
# ledger clean, since a restart of WSL leaves no lock and etude's keeper and
# bridge close the descriptor that carries it. Print a line for what stays,
# and fail when an attempt keeps a lock, recovery fails, a launcher stays in
# the ledger, or the host does not answer within five minutes. A stop
# removes nothing, so a confirmed stop is final.
claim_stop()
{
    # shellcheck disable=SC2086 # N is a word or none
    claim_pl stop "$wlock" "$1" "$2" ${3-} | claim_ssh 300 > "$state/$1.$2.stop" 2>&1
    cs_rc=$?
    tr -d '\r' < "$state/$1.$2.stop"
    rm -f "$state/$1.$2.stop"
    case $cs_rc in
        0 | 1) ;;
        *) echo "the testing host did not answer within five minutes, so the end of the claim $1.$2 is not confirmed" ;;
    esac
    return "$cs_rc"
}

# beat ID: append a byte to ID.alive in WSL once a minute, the minute passing
# in WSL. A claim's holder in WSL's admission ends once that file has not
# grown in ten minutes of its looks, so that it lasts as long as the step it
# holds for and ends soon after a release that is gone. Run it as a job that
# held starts, whose hold.pl stops it when the step ends or once the shell
# that started it has gone.
beat()
{
    while :; do
        wsl "printf . >> $wheld/$1.alive; sleep 60" > /dev/null 2>&1 || sleep 60
    done
}

# downloads: print the Windows shell's lines that copy into the tree, from
# the owner's clone in WSL, each pinned tarball of the GNU layer that the tree
# lacks, kept only when it hashes as pinned. The tooling machine takes the
# tree's tarballs with its source, so it downloads none of them.
downloads()
{
    cat << END
mkdir -p vendor/gnu/downloads
awk '\$1 !~ /^#/ && NF >= 4 { n = \$3; sub(/.*\//, "", n); print n, \$4 }' \
    vendor/gnu/sources.txt vendor/gnu/sources-extra.txt |
    while read -r n s; do
        f=vendor/gnu/downloads/\$n
        [ "\$(sha256sum "\$f" 2> /dev/null | cut -c 1-64)" != "\$s" ] || continue
        MSYS_NO_PATHCONV=1 wsl.exe -- cat "$OWNER/vendor/gnu/downloads/\$n" < /dev/null > "\$f.part" 2> /dev/null
        if [ "\$(sha256sum "\$f.part" | cut -c 1-64)" = "\$s" ]; then mv "\$f.part" "\$f"; else rm -f "\$f.part"; fi
    done
END
}

# windows_run ID: print the Windows shell's lines that give a session of the
# run ID its run directory, TREE/build/tmp/ID, as ETUDE_RUN_DIR with its
# TMPDIR inside, make it and OUT/ID, and define `kept REASON PATH...`, which
# marks the directory kept with a line of the reason and the evidence.
windows_run()
{
    echo "run=$wtree/build/tmp/$1"
    # shellcheck disable=SC2016 # the remote shell expands these
    echo 'export ETUDE_RUN_DIR=$run TMPDIR=$run/tmp'
    echo "mkdir -p $wout/$1 \$TMPDIR"
    # shellcheck disable=SC2016 # the remote shell expands these
    echo 'kept() { r=$1; shift; echo "failed: $r; evidence: $*" >> "$run/KEPT"; }'
}

# windows_ended ID CONSOLE: print the Windows shell's lines that, once etude's
# status is in rc, mark the run directory kept first when it failed, with the
# run's output OUT/ID and its OUT/ID.CONSOLE as evidence, and remove the
# directory when it passed and etude kept nothing there.
windows_ended()
{
    echo "[ \"\$rc\" = 0 ] || kept \"etude exited \$rc\" $wout/$1 $wout/$1.$2"
    # shellcheck disable=SC2016 # the remote shell expands these
    echo '[ "$rc" != 0 ] || [ -e "$run/KEPT" ] || rm -rf "$run"'
}

# wp_halt: stop windows_prepare's jobs, and, once windows_clean has
# confirmed that its preparation on Windows has stopped or when it never
# started, end its claim; otherwise say in STATE/ID.claim what stays.
wp_halt()
{
    for wh_job in "$beater" "$wd_sleep" "$wd_obs"; do
        [ -z "$wh_job" ] || job_ask "$wh_job"
    done
    for wh_job in "$beater" "$wd_sleep" "$wd_obs"; do
        [ -z "$wh_job" ] || job_wait "$wh_job"
    done
    beater='' wd_sleep='' wd_obs=''
    if [ -z "$wstarted" ] || windows_clean "$id"; then
        wsl "touch $wheld/$id.prepared" > /dev/null 2>&1
        claim_stop "$id" claim >> "$state/$id.claim" 2>&1
    else
        echo "release: $(unstopped "$id")" >> "$state/$id.claim"
    fi
}

# windows_prepare ID: build the preparation of Windows' run ID with `etude run
# routine-prepare`, its output in STATE/ID.prepare, while a claim in WSL's
# admission, `etude-launch build` with Windows' JOBS, holds the memory that the
# preparation's own claim on Windows takes, JOBS GiB and one more, and the
# block of ports that WSL's launcher gives each claim, so that WSL's tests
# leave both to Windows; the tooling machine forwards no port. The claim,
# ID.claim, runs as claim_start says and the preparation as windows_detach
# says, so that a dropped link ends neither, and its observer runs in the
# background, so that the wait builtin, which a signal interrupts, takes the
# TERM of a stop at once. The claim ends with the preparation, which touches
# OUT/ID.prepared once the preparation has ended or, when it ended without a
# status, windows_clean has stopped it, or as beat says once both the release
# and the preparation are gone. A stop stops its jobs, stops the
# preparation on Windows with windows_clean once it has started, and then
# ends the claim with claim_stop, whether it was granted or still waits, so
# that WSL admits other work only once Windows has stopped. When windows_clean
# cannot confirm that, OUT/ID.prepared stays missing and the claim lasts
# until OUT/ID.alive, which the preparation appends to, has not grown for ten
# minutes. A job directory that cannot be made ends the preparation as a
# stop does, without a status.
# STATE/ID.claim gets the claim's output. Run in the background, as a job,
# whose status is then the preparation's from STATE/ID.prepare, or 1 when it
# has none, so that its caller reads the result from job_wait, which gives
# 127 while the job may still run.
windows_prepare()
{
    id=$1 beater='' wd_sleep='' wd_obs='' wstarted='' wp_job=''
    trap 'wp_halt; exit 143' TERM
    tries=1
    claim_start "$id" claim "$tries" "JOBS=$wjobs /usr/local/libexec/rach2/etude-launch build env" \
        "$id.prepared" > "$state/$id.claim" 2>&1
    while :; do
        case $(claim_state "$id" claim "$tries") in
            granted) break ;;
            refused)
                wsl "cat $wlock/$id.claim.$tries.out" >> "$state/$id.claim" 2>&1
                echo "claim refused: $(tail -n 3 "$state/$id.claim" | tr '\n' ' ')" > "$state/$id.prepare"
                return 1 ;;
            unstarted | dead)
                # The attempt's tombstone exists and its locks are free
                # before another attempt starts.
                if ! claim_stop "$id" claim "$tries" >> "$state/$id.claim" 2>&1 || [ "$tries" -ge 3 ]; then
                    echo "claim refused: its script did not start or hold in WSL in $tries tries" > "$state/$id.prepare"
                    return 1
                fi
                tries=$((tries + 1))
                claim_start "$id" claim "$tries" "JOBS=$wjobs /usr/local/libexec/rach2/etude-launch build env" \
                    "$id.prepared" >> "$state/$id.claim" 2>&1
                continue ;;
        esac
        wp_job=$(job_dir sleep) || { wp_halt; return 1; }
        held "$wp_job" sleep 30 &
        wd_sleep="$! $wp_job"
        job_wait "$wd_sleep"
        wd_sleep=
    done
    wp_job=$(job_dir beat) || { wp_halt; return 1; }
    held "$wp_job" beat "$id" &
    beater="$! $wp_job"
    wstarted=1
    wp_obs=$(job_dir observer) || { wp_halt; return 1; }
    # shellcheck disable=SC2086 # the suites are words
    {
        echo "cd $wtree || { echo 'status 1'; exit; }"
        echo "git fetch -q $wout/release.bundle 'refs/remotes/origin/$branch' && git checkout -q -f --detach $sha || { echo 'status 1'; exit; }"
        downloads
        environment windows
        windows_run "$id"
        echo "ETUDE_SITE=$wsite make build/tools/etude/etude > $wout/$id.make.log 2>&1 || { kept 'etude did not build' $wout/$id.make.log; tail -n 20 $wout/$id.make.log; echo 'status 1'; exit; }"
        echo "e=$wout/etude-$id.exe"
        echo "cp build/tools/etude/etude \"\$e\" || { kept 'etude could not be copied'; echo 'status 1'; exit; }"
        echo "unset ETUDE_SITE ETUDE_ADMITTED ETUDE_PREPARATION_CLEAN"
        echo "ETUDE_SITE=$wsite \"\$e\" run -N -t $wtree -a $warch -A $waccel -J $wout/$id.selection.json $wwords > $wout/$id.selection.log 2>&1 || { kept 'the selection failed' $wout/$id.selection.log; tail -n 20 $wout/$id.selection.log; echo 'status 1'; exit; }"
        echo "ETUDE_PHASE_SELECTION_EXPORT=$wout/$id.selection.json \"\$e\" run routine-prepare phase_first_run $wtree $wout/$id $warch $id $wsite \"\$e\" $waccel $wwords > $wout/$id.prepare.console 2>&1"
        # shellcheck disable=SC2016 # the remote shell expands these
        echo 'rc=$?'
        windows_ended "$id" prepare.console
        echo "tail -n 40 $wout/$id.prepare.console"
        # shellcheck disable=SC2016 # the remote shell expands these
        echo 'echo "status $rc"'
    } | held "$wp_obs" windows_detach "$id" prepare "$state/$id.prepare" "$id.prepare.console" &
    wd_obs="$! $wp_obs"
    job_wait "$wd_obs"
    wd_obs=
    job_stop "$beater"
    beater=
    if ! grep -q '^status ' "$state/$id.prepare" 2> /dev/null && ! windows_clean "$id"; then
        echo "release: $(unstopped "$id")" >> "$state/$id.claim"
        return 1
    fi
    wsl "touch $wheld/$id.prepared" > /dev/null 2>&1
    i=0
    until wsl "test -e $wlock/$id.claim.$tries.rc" 2> /dev/null || [ "$i" -ge 12 ]; do
        i=$((i + 1))
        sleep 5
    done
    wsl "cat $wlock/$id.claim.$tries.out" >> "$state/$id.claim" 2>&1
    [ "$i" -lt 12 ] ||
        echo "release: the claim had not ended a minute after the preparation" >> "$state/$id.claim"
    claim_stop "$id" claim >> "$state/$id.claim" 2>&1
    wp_rc=$(tr -d '\r' < "$state/$id.prepare" 2> /dev/null | sed -n 's/^status //p' | tail -n 1)
    case $wp_rc in
        '' | *[!0-9]*) return 1 ;;
    esac
    return "$wp_rc"
}

# unstopped ID: say that Windows' run ID is not confirmed stopped, so that
# its claims in WSL stay until they end by themselves.
unstopped()
{
    echo "the run $1 is not confirmed stopped on Windows; its claims in WSL stay until its $1.alive has not grown for ten minutes"
}

# windows_gate ID: let Windows' run ID alone start in Windows' copy, and say
# why the release cannot go on now when that is not confirmed. With
# `winclean.sh -g` it writes ID to OUT/windows.current and stops each other
# run of OUT that may still run, as winclean.sh says. A part's start writes
# its token before it reads OUT/windows.current, so a start of an earlier run
# that the gate does not list, as one still on its way leaves it, reads ID
# and starts nothing; the gate needs no list of the runs that were started.
windows_gate()
{
    wg_out=$(winclean -g "$1" 2> /dev/null)
    wg_rc=$?
    wg_ids=$(printf '%s\n' "$wg_out" | tr -d '\r' | sed -n 's/^left //p' | sort -u | tr '\n' ' ' |
        sed 's/ $//')
    if [ -n "$wg_ids" ]; then
        later "the Windows runs $wg_ids are not confirmed stopped there, so no other starts in Windows' copy"
    fi
    [ "$wg_rc" = 0 ] ||
        later "the testing host did not confirm that no other Windows run runs in Windows' copy"
}

# windows_words: set wwords to the words of Windows' run, as `selection
# windows` prints them, and warch to the architectures they name, so that a
# rerun of one architecture's suites does not prepare the other's collection.
windows_words()
{
    wwords=$(selection windows)
    warch=both
    case " $wwords" in *" x86_64:"*) ;; *) warch=i686 ;; esac
    case " $wwords" in *" i686:"*) ;; *) warch=x86_64 ;; esac
}

# windows_bundle: put a bundle of M's branch on the testing host, where
# Windows' copy fetches SHA from it.
windows_bundle()
{
    if ! net git -C "$repo" fetch -q origin ||
        ! git -C "$repo" bundle create "$state/windows.bundle" "refs/remotes/origin/$branch" > /dev/null 2>&1; then
        later "the bundle for Windows could not be made"
    fi
    scp -q -o BatchMode=yes "$state/windows.bundle" "testing:$wout/release.bundle" ||
        later "the bundle could not be copied to the testing host"
}

# windows_start: start Windows' run of the words that `selection windows`
# prints, its preparation in the background, which windows_stop stops when the
# release exits first, once windows_gate has confirmed that no earlier run
# still runs in Windows' copy. Mark the run done when only style failed, and
# record its failure when three runs have started; return 1 in both cases.
windows_start()
{
    windows_settings
    windows_words
    if [ -z "$wwords" ]; then
        mark windows "only style failed, which the full run checks"
        return 1
    fi
    # The first run of a process that -a started is its own, which -a has
    # recorded.
    if [ -n "$wgiven" ]; then
        wid=$wgiven
    else
        if [ "$(starts windows)" -ge 3 ]; then
            failure windows "$(sed -n 's/^windows started //p' "$state/record" | tail -n 1)" runner
            return 1
        fi
        wid=milestone$milestone-$(echo "$sha" | cut -c 1-12)-windows-$(stamp)
    fi
    windows_gate "$wid"
    windows_bundle
    [ -n "$wgiven" ] || note "windows started $wid"
    wgiven=
    trap windows_stop EXIT
    trap 'windows_stop; trap - EXIT TERM; kill -TERM $$' TERM
    trap 'windows_stop; trap - EXIT INT; kill -INT $$' INT
    trap 'windows_stop; trap - EXIT HUP; kill -HUP $$' HUP
    ws_job=$(job_dir prepare) || later "no directory for a job under ${RACH2_HOLD_DIR:-no run}/jobs"
    held "$ws_job" windows_prepare "$wid" > /dev/null 2>&1 9>&- &
    wprep="$! $ws_job"
    say "windows: preparing the run $wid"
}

# windows: finish Windows' run on the testing host, which windows_start began:
# once its preparation has passed, run its cases with `etude run
# routine-collect` while a claim of the whole host in WSL's admission keeps
# WSL's tests from starting, and mark it done or record its failure. A run
# whose preparation or cases end without a status runs again, three runs in
# all, once windows_gate has confirmed that it stopped.
windows()
{
    step=windows
    windows_settings
    while :; do
        if [ -z "$wprep" ]; then
            windows_start || return 0
        fi
        say "windows: waiting for the preparation of $wid"
        job_wait "$wprep"
        wprep='' id=$wid
        ! wx_lost=$(jobs_lost) ||
            fail windows "the holder of the preparation of $id, or of a job of it, ended without its end, so it may still run; a person checks it: $(printf '%s\n' "$wx_lost" | tr '\n' ' ')"
        grep -q '^claim refused: ' "$state/$id.prepare" 2> /dev/null &&
            fail windows "WSL's admission did not give the preparation's claim: $(sed -n 's/^claim refused: //p' "$state/$id.prepare")"
        rc=$(tr -d '\r' < "$state/$id.prepare" 2> /dev/null | sed -n 's/^status //p' | tail -n 1)
        if [ -z "$rc" ]; then
            say "windows: the preparation of $id ended without a status: $(lost "$state/$id.prepare")"
            continue
        fi
        if [ "$rc" != 0 ]; then
            failure windows "$id" runner
            return 0
        fi
        wholding=1
        tries=1
        claim_start "$id" hold "$tries" "/usr/local/libexec/rach2/etude-launch alone" "$id.end" \
            > "$state/$id.hold" 2>&1
        while :; do
            case $(claim_state "$id" hold "$tries") in
                granted) break ;;
                refused)
                    wsl "cat $wlock/$id.hold.$tries.out" >> "$state/$id.hold" 2>&1
                    fail windows "WSL's admission did not give the whole host: $(tail -n 3 "$state/$id.hold" | tr '\n' ' ')" ;;
                unstarted | dead)
                    # As windows_prepare's.
                    claim_stop "$id" hold "$tries" >> "$state/$id.hold" 2>&1 ||
                        fail windows "the whole host's claim did not start or hold in WSL, and its end is not confirmed"
                    [ "$tries" -lt 3 ] ||
                        fail windows "the whole host's claim did not start or hold in WSL in three tries"
                    tries=$((tries + 1))
                    claim_start "$id" hold "$tries" "/usr/local/libexec/rach2/etude-launch alone" \
                        "$id.end" >> "$state/$id.hold" 2>&1
                    continue ;;
            esac
            say "windows: prepared; waiting for WSL's tests to end"
            sleep 30
        done
        say "windows: the cases of the run $id start"
        ws_job=$(job_dir beat) || later "no directory for a job under ${RACH2_HOLD_DIR:-no run}/jobs"
        held "$ws_job" beat "$id" 9>&- &
        wbeat="$! $ws_job"
        ws_job=$(job_dir observer) || later "no directory for a job under ${RACH2_HOLD_DIR:-no run}/jobs"
        # shellcheck disable=SC2086 # the suites are words
        {
            echo "cd $wtree || { echo 'status 1'; exit; }"
            environment windows
            windows_run "$id"
            echo "MSYS_NO_PATHCONV=1 wsl.exe -u root -e sh -c 'sync; echo 3 > /proc/sys/vm/drop_caches' < /dev/null"
            echo "e=$wout/etude-$id.exe"
            echo "unset ETUDE_SITE ETUDE_ADMITTED ETUDE_PREPARATION_CLEAN"
            echo "ETUDE_PHASE_SELECTION_EXPORT=$wout/$id.selection.json \"\$e\" run routine-collect phase_first_run $wtree $wout/$id $warch $id $wsite \"\$e\" $waccel $wwords > $wout/$id.console 2>&1"
            # shellcheck disable=SC2016 # the remote shell expands these
            echo 'rc=$?'
            windows_ended "$id" console
            echo "tail -n 40 $wout/$id.console"
            # The lines that failed_in reads, wherever they are in the console.
            echo "grep -aE '^run: (result: failed: |(i686|x86_64):[a-z0-9-]+: ([^:]+: (failure|incomplete): |FAIL in |INCOMPLETE in ))' $wout/$id.console"
            # shellcheck disable=SC2016 # the remote shell expands these
            echo 'echo "status $rc"'
        } | held "$ws_job" windows_detach "$id" cases "$state/$id.log" "$id.console" 9>&- &
        wobs="$! $ws_job"
        job_wait "$wobs"
        wobs=
        job_stop "$wbeat"
        wbeat=
        ! wx_lost=$(jobs_lost) ||
            fail windows "the holder of a job of the run $id ended without its end, so it may still run; a person checks it: $(printf '%s\n' "$wx_lost" | tr '\n' ' ')"
        rc=$(tr -d '\r' < "$state/$id.log" | sed -n 's/^status //p' | tail -n 1)
        if [ -z "$rc" ] && ! windows_clean "$id"; then
            wholding=
            say "windows: $(unstopped "$id")"
        else
            windows_unhold "$id" "$tries"
        fi
        [ -z "$rc" ] || break
        say "windows: the run $id ended without a status: $(lost "$state/$id.log")"
    done
    if [ "$rc" = 0 ]; then
        mark windows "run $id"
        return 0
    fi
    # shellcheck disable=SC2046 # the suites are words
    failure windows "$id" $(failed_in "$state/$id.log" | grep . || echo runner)
}

# windows_unhold ID N: end the whole host's claim ID.hold, granted to attempt
# N, once Windows' cases have stopped, appending its output to STATE/ID.hold,
# and then end it with claim_stop, which confirms its end and removes its
# lock, and stops it when it has not ended a minute later.
windows_unhold()
{
    wsl "touch $wheld/$1.end" > /dev/null 2>&1
    i=0
    until wsl "test -e $wlock/$1.hold.$2.rc" 2> /dev/null || [ "$i" -ge 12 ]; do
        i=$((i + 1))
        sleep 5
    done
    wsl "cat $wlock/$1.hold.$2.out" >> "$state/$1.hold" 2>&1
    [ "$i" -lt 12 ] || say "windows: the whole host's claim had not ended a minute after the cases"
    claim_stop "$1" hold | while read -r line; do say "windows: $line"; done
    wholding=
}

# windows_detached: succeed when the record's last Windows run is one that -a
# started and its hold.pl, in the run directory that STATE/windows.run names,
# still holds it.
windows_detached()
{
    case $(latest windows) in
        "windows started "*) ;;
        *) return 1 ;;
    esac
    [ -n "$(windows_runner)" ]
}

# windows_wait: wait for the Windows run that -a started to end, as the lock
# of its hold.pl, not the record, says, since the run records its result
# before its traps have run, and start Windows' run here when its process
# ended without recording a result. A holder that ended without its end
# fails the release, since what it held may still run.
windows_wait()
{
    while [ -n "$(windows_runner)" ]; do
        say "windows: the run $(sed -n 's/^windows started //p' "$state/record" | tail -n 1) of -a runs"
        sleep 60
    done
    windows_forget ||
        fail windows "the holder of the run of -a in $wf_dir ended without its end, so what it held may still run; a person checks what stop.sh lists"
    if ! done_ windows && ! failed_ windows; then
        say "windows: the run of -a ended without a result; starting another"
        windows
    fi
}

# windows_halt: stop the Windows run that -a started, with its process group,
# when the record no longer waits for it, through the hold.pl that leads the
# group, which sends it TERM once the stop of its run directory, which
# STATE/windows.run names, exists, and KILL an hour later.
windows_halt()
{
    [ -f "$state/windows.run" ] && ! windows_detached || return 0
    wh_dir=$(windows_runner)
    if [ -n "$wh_dir" ]; then
        wh_state=$(perl "$repo/tools/flow/hold.pl" stop "$wh_dir" 300) ||
            later "the Windows run of -a in $wh_dir did not stop: $wh_state"
        say "windows: stopped the run of -a in $wh_dir"
    fi
    windows_forget || later "the Windows run of -a in $wf_dir is not confirmed ended"
}

# windows_forget: remove the run directory that STATE/windows.run names, and
# then STATE/windows.run, once that run's hold.pl has ended. While it runs,
# or when the holder ended without its end, since what it held may then
# still run, as stop.sh lists it, both stay, and it says so and fails.
windows_forget()
{
    wf_dir=$(cat "$state/windows.run" 2> /dev/null)
    if [ -n "$wf_dir" ] && ! held_gone "$wf_dir"; then
        say "windows: the run of -a in $wf_dir has not ended, or its holder ended without its end; $state/windows.run stays"
        return 1
    fi
    rm -f "$state/windows.run"
}

# screen_session free | back BOOT: on the Lenovo, make init replace term
# with the kernel console's login, or put term back in BOOT. Identify the
# current session by its controlling terminal, since the login seen before
# the run may have exited. A process number is not reused within a boot
# before pid_next wraps (rach2/sys/proc/Readme.md). Print the boot ID on a
# successful free, and a diagnostic on failure.
screen_session()
{
    lenovo "sh -s -- $*" <<'SCREEN'
console_session()
{
    for file in /proc/[0-9]*/stat; do
        IFS= read -r line 2> /dev/null < "$file" || continue
        pid=${line%% *}
        comm=${line%\)*}
        # Split the fields after comm: state, ppid, pgrp, sid, tty_nr.
        # shellcheck disable=SC2086 # /proc's fields are separate words
        set -- ${line##*\) }
        [ "$#" -ge 5 ] && [ "$1" != Z ] && [ "$2" = 1 ] &&
            [ "$4" = "$pid" ] && [ "$5" = "$tty" ] || continue
        printf '%s %s\n' "$pid" "${comm#*\(}"
        return
    done
}

read -r boot < /proc/sys/kernel/random/boot_id || exit 1
if [ "$1" = back ] && [ "$boot" != "$2" ]; then
    echo 'the machine booted again'
    exit 1
fi
# /dev/console is device 5:1 in Rach2's /proc/<pid>/stat.
tty=$(( (5 << 8) | 1 ))
n=0 sent=no
while [ "$n" -lt 20 ]; do
    current=$(console_session)
    if [ -n "$current" ]; then
        case $1:${current#* } in
            free:term) signal=TERM ;;
            free:*) printf '%s\n' "$boot"; exit 0 ;;
            back:term) exit 0 ;;
            back:*) signal=HUP ;;
        esac
        if [ "$sent" = no ] && kill -s "$signal" "${current%% *}" 2> /dev/null; then
            sent=yes
        fi
    fi
    sleep 1
    n=$((n + 1))
done
echo 'init did not change the console session in 20 tries'
exit 1
SCREEN
}

# screen_free: take term off the framebuffer for the native cases.
screen_free()
{
    screen_boot=$(screen_session free) ||
        fail lenovo "the console's term would not give up the screen${screen_boot:+: $screen_boot}"
    say "lenovo: the kernel console's login stands in for term during the run"
}

# screen_back: put term back on the boot where it gave up the framebuffer,
# or on the current trial boot if the release resumed after the run.
screen_back()
{
    if [ -z "$screen_boot" ]; then
        where && [ "$now" = "system $(gnu_slot)" ] || return 1
        screen_boot=$(lenovo 'cat /proc/sys/kernel/random/boot_id') || return 1
    fi
    case $screen_boot in ''|*[!0-9a-f-]*) return 1 ;; esac
    if ! screen_result=$(screen_session back "$screen_boot"); then
        say "lenovo: could not restore the console's term${screen_result:+: $screen_result}"
        return 1
    fi
    screen_boot=''
}

# route_address HOST: print this computer's address on the interface that
# reaches HOST, which DHCP may change between releases, or nothing.
route_address()
{
    route -n get "$1" 2> /dev/null | awk '$1 == "interface:" { print $2 }' |
        while read -r interface; do ipconfig getifaddr "$interface"; done
}

# peer_address: print this computer's address on the way to the machine, the
# `lenovo peer` setting or, for `route`, the one route_address reads, or
# nothing.
peer_address()
{
    pa=$(setting lenovo peer)
    [ "$pa" != route ] || pa=$(route_address "$address")
    printf '%s\n' "$pa"
}

# listen: keep each UDP datagram that reaches this computer's port of
# `lenovo netconsole` in STATE/netconsole.log, the log of each boot of the
# machine that the release makes and of any reset, from a process that ends
# within five seconds of this script. A port that another program holds is
# said, and the release goes on, since ramoops keeps the log too.
listen()
{
    [ -z "$listening" ] || return 0
    listening=1
    # shellcheck disable=SC2016 # the dollars are perl's
    if lmsg=$(perl -MIO::Socket::INET -MPOSIX=setsid -e '
        my ($port, $pid, $file) = @ARGV;
        my $s = IO::Socket::INET->new(Proto => "udp", LocalPort => $port)
            or die "cannot listen on UDP port $port: $!\n";
        open(my $out, ">>", $file) or die "cannot open $file: $!\n";
        $out->autoflush(1);
        defined(my $child = fork) or die "cannot fork: $!\n";
        exit 0 if $child;
        open(STDIN, "<", "/dev/null");
        open(STDOUT, ">", "/dev/null");
        open(STDERR, ">", "/dev/null");
        # A lock that the script holds on an inherited descriptor is let go.
        for my $fd (3 .. 1023) {
            POSIX::close($fd) unless $fd == fileno($s) || $fd == fileno($out);
        }
        setsid();
        my $in = "";
        vec($in, fileno($s), 1) = 1;
        my ($ready, $d);
        while (kill(0, $pid)) {
            next unless select($ready = $in, undef, undef, 5) > 0;
            print $out $d if defined($s->recv($d, 65536));
        }' "$(setting lenovo netconsole)" "$$" "$state/netconsole.log" 2>&1 < /dev/null); then
        say "lenovo: the machine's netconsole log goes to $state/netconsole.log"
    else
        say "lenovo: no netconsole log is kept: $lmsg"
    fi
}

# bed_disks: put the disks of the test bed's virtual machines on the machine's
# data partition, unless the tree has no script for it, as one from before
# milestone 92 has none, or `words` names cases and none of the bed's.
bed_disks()
{
    [ -f tests/native/bedcopy.sh ] || return 0
    case " $words " in
        '  '|*' bed/'*) ;;
        *) return 0 ;;
    esac
    beds=$(setting lenovo bed)
    [ -n "$beds" ] || fail lenovo "tools/flow/machines has no lenovo bed, the directory of the bed's disks"
    say "lenovo: copying the test bed's disks from $beds"
    sh tests/native/bedcopy.sh "$beds" "$address" "$key" \
        > "$state/bedcopy.log" 2>&1 ||
        fail lenovo "the test bed's disks are not on the machine: $(tail -n 1 "$state/bedcopy.log")"
    say "lenovo: the test bed's disks are in place: $(tr '\n' ' ' < "$state/bedcopy.log")"
}

# kept_files: put back the native cases' files before a GNU root's update, so
# that the native case display/kept can tell what the update preserved.
kept_files()
{
    if [ ! -f tests/native/keptcopy.sh ]; then
        say "keptcopy: the tested tree has no tests/native/keptcopy.sh; leaving out the copy"
        return 0
    fi
    kept_dir=$(setting lenovo kept)
    if [ -z "$kept_dir" ]; then
        say "keptcopy: tools/flow/machines has no lenovo kept; leaving out the copy"
        return 0
    fi
    where || fail keptcopy "the machine answered as another machine"
    [ -n "$now" ] || later "the machine does not answer"
    [ "$disk" = 0 ] || fail keptcopy "the Lenovo's data partition is not on disk0"
    sh tests/native/keptcopy.sh "$kept_dir" "$address" "$key" \
        > "$state/keptcopy.log" 2>&1 ||
        fail keptcopy "the native cases' files are not in place: $(tail -n 1 "$state/keptcopy.log")"
    mark keptcopy "the native cases' files are in place"
}

# drop_accounts: remove the accounts of `lenovo drop-accounts` from the root
# that the machine runs, the trial boot's, with their homes under /home or the
# native cases' directory and their groups, as the header's commit says; fail
# the commit otherwise. shadow's userdel takes the account out of every group's
# members too, and BusyBox's deluser stands in for it on a root without it.
drop_accounts()
{
    names=$(setting lenovo drop-accounts | tr '\n' ' ')
    [ -n "$names" ] || return 0
    lenovo "sh -s $names" > "$state/drop.log" 2>&1 << 'EOF' ||
for name; do
    grep -q "^$name:" /etc/passwd || continue
    home=$(awk -F : -v u="$name" '$1 == u { print $6 }' /etc/passwd)
    pkill -KILL -u "$name" 2> /dev/null
    if command -v userdel > /dev/null; then
        userdel -f "$name"
    else
        /bin/busybox deluser "$name"
    fi || exit 1
    case $home in
        /home/?* | /var/native/?*) rm -rf "$home" ;;
    esac
    if grep -q "^$name:" /etc/group; then
        if command -v groupdel > /dev/null; then
            groupdel "$name"
        else
            /bin/busybox delgroup "$name"
        fi || exit 1
    fi
    echo "drop: removed the account $name and its home $home"
done
EOF
        fail commit "the accounts $names could not leave the trial boot's root: $(tail -n 1 "$state/drop.log")"
    cat "$state/drop.log" >> "$state/log"
}

# native_stage: build native-deploy, put the native cases' payload in the
# directory `target` of the machine, which runs the build's kernel as the slot
# `nslot`, unless it is there, and set `peer` to this computer's address on the
# way to it; fail the step under way otherwise.
native_stage()
{
    make build/tools/dev/native-deploy build/tools/dev/native-hostpeer > "$state/native.log" 2>&1 ||
        fail "$step" "native-deploy did not build: $(tail -n 3 "$state/native.log" | tr '\n' ' ')"
    staged=$target/p-$(digest tests/native/prepared.tar.gz | cut -c 1-16)
    if ! lenovo "test -f $staged/archive.sha256" > /dev/null 2>&1; then
        # native-deploy refuses a run's name past 48 characters.
        id=milestone$milestone-$(echo "$sha" | cut -c 1-12)-stage-$(date -u '+%m%d-%H%M%S')
        build/tools/dev/native-deploy stage "$files/../tests/native/prepared" "$address" "$nslot" \
            "$files/../rach2/kernel" "$key" "$target" "$id" \
            "$state/$id" > "$state/$id.out" 2>&1 ||
            fail "$step" "the native cases' payload could not be staged: $(tail -n 3 "$state/$id.out" | tr '\n' ' ')"
        say "$step: staged $staged"
    fi
    peer=$(peer_address)
    [ -n "$peer" ] || fail "$step" "this computer has no address on the way to $address"
}

# native_run: run the cases `words`, or every case when it is empty, on the
# machine from its directory `target` as the run `id`, with its logs in
# STATE/ID and STATE/ID.out, and end as native-deploy does.
native_run()
{
    # shellcheck disable=SC2086 # the cases are words
    build/tools/dev/native-deploy run "$files/../tests/native/prepared" "$address" "$nslot" \
        "$files/../rach2/kernel" "$key" "$target" "$id" \
        "$state/$id" --hostpeer build/tools/dev/native-hostpeer --peer "$peer" \
        --echo-port "$(setting lenovo echo-port)" --network "$(setting lenovo network)" \
        --interface "$(setting lenovo interface)" --gateway "$(setting lenovo gateway)" \
        --far "$(setting lenovo far)" --empty "$(setting lenovo empty)" \
        --silent "$(setting lenovo silent)" --purpose phase_first_run -- $words \
        > "$state/$id.out" 2>&1
}

# lenovo_run: run the native cases on the trial boot, every case or those of
# the record's `again lenovo` line, with native-deploy from this computer, and
# mark it done or end the release on its failure.
lenovo_run()
{
    step=lenovo
    words=$(sed -n 's/^again lenovo //p' "$state/record")
    [ "$(grep -c '^lenovo started ' "$state/record")" -lt 3 ] ||
        fail lenovo "three runs of the native cases ended without a status"
    target=$(setting lenovo target)
    nslot=$(gnu_slot)
    native_stage
    [ -n "$words" ] || ! one_image || without_save
    bed_disks
    screen_free
    id=milestone$milestone-$(echo "$sha" | cut -c 1-12)-lenovo-$(date -u '+%m%d-%H%M%S')
    note "lenovo started $id"
    if native_run; then
        mark lenovo "run $id"
        return 0
    fi
    screen_back
    collection=''
    for f in "$state/$id"/collection-*.out; do
        [ ! -f "$f" ] || collection=$f
    done
    # shellcheck disable=SC2046,SC2086 # the cases are words
    failure lenovo "$id" $(lenovo_failed "$collection" $words)
}

# without_save: on a machine of one image, when the tested tree's kept.sha256
# names no save for games/crysis.load, set `words` to every other case, and say
# and note that this one is left out.
without_save()
{
    [ -n "$(crysis_save)" ] || return 0
    words=$(cd "$files/../tests/native/prepared/tree/tests/native" &&
        cat probes.cases musl.cases rows.cases gpu.cases |
        sed -n 's/^case \([^ ]*\).*/\1/p' | grep -vxF games/crysis.load | tr '\n' ' ')
    [ -n "$words" ] || fail lenovo "the native cases' payload names no case"
    grep -q '^left out games/crysis.load' "$state/record" ||
        note "left out games/crysis.load: tests/native/kept.sha256 names no $(crysis_save)"
    say "lenovo: games/crysis.load is left out, since its save has not been made; tests/native/Readme.md says how"
}

# left_case: print what a release that passes on a machine of one image says of
# the case that without_save left out, or nothing.
left_case()
{
    ! one_image || ! on_gnu || [ -z "$(crysis_save)" ] ||
        echo "; games/crysis.load was left out, since its save has not been made"
}

# crysis_save: print the save of the data partition that SHA's case
# games/crysis.load loads and that its kept.sha256 does not name, or nothing.
crysis_save()
{
    cs_save=$(git -C "$repo" show "$sha:tests/native/gpu.cases" 2> /dev/null |
        sed -n 's|.* native/crysis\.sh load \([^ ]*\) .*|native/crysis/\1|p')
    [ -z "$cs_save" ] || git -C "$repo" show "$sha:tests/native/kept.sha256" 2> /dev/null |
        sed -n 's/^[0-9a-f]\{64\}  //p' | grep -qxF "$cs_save" || echo "$cs_save"
}

# lenovo_failed COLLECTION [CASE...]: print the cases the native run whose
# output is COLLECTION did not pass: each whose result is not a pass, then
# each of CASE, or of every case the payload's inventory declares, with no
# result at all, as when the machine is lost mid-run and the case under way
# and those after it never report; `runner` when there is no collection or
# it names none of these.
lenovo_failed()
{
    lf_out=$1
    shift
    lf_inv=$files/../tests/native/prepared/tree/tests/native
    { [ -z "$lf_out" ] ||
        sed -n 's/^native: \([^:]*\): \([a-z]*\).*/got \1 \2/p' "$lf_out"
      [ -z "$lf_out" ] ||
        if [ "$#" -gt 0 ]; then
            printf 'want %s\n' "$@"
        else
            cat "$lf_inv/probes.cases" "$lf_inv/musl.cases" "$lf_inv/rows.cases" \
                "$lf_inv/gpu.cases" | sed -n 's/^case \([^ ]*\).*/want \1/p'
        fi; } |
        awk '$1 == "got" && $2 != "result" { seen[$2] = 1; if ($3 != "pass") print $2; next }
            $1 == "want" && !($2 in seen) && !named[$2]++ { print $2 }' | grep . || echo runner
}

# failing FILE: print, indented, the lines of FILE that say what failed, or
# its last twenty lines when none does.
failing()
{
    # A parallel make prints other jobs' configure noise after the error, so
    # the twelve lines before the first make error come first.
    { tr -d '\r' < "$1" | awk '
        { line[NR] = $0 }
        !first && /make(\[[0-9]+\])?: \*\*\* \[/ { first = NR }
        END {
            if (first)
                for (i = (first > 12 ? first - 12 : 1); i <= first; i++)
                    print line[i]
        }'
        tr -d '\r' < "$1" |
            grep -E 'error:|Error [0-9]|FAIL|result: fail|step: .*failed|refused|No such' |
            tail -n 8 | grep . || tr -d '\r' < "$1" | tail -n 20; } 2> /dev/null | sed 's/^/    /'
}

# prepare_wsl: build SHA for both architectures, as the full run does, and run
# the style suite and the host tests of both, in the copy on the testing host
# that -p keeps between runs. testing.sh syncs the worktree STATE/prepare/wt,
# at SHA, over the copy's tracked files and its .git and leaves its build/
# in place, so the copy is checked out at SHA where it stands and make
# rebuilds only what SHA changed, with -j16, since a make without -j runs one
# job on that host. RACH2_PREPARE_TESTS names another command in place of the
# two suites, for a release whose changes reach few of the host tests. Run in
# the background; it ends as testing.sh, whose status is the command's.
prepare_wsl()
{
    cd "$pdir/wt" || exit 1
    RACH2_TESTING_COPY=$PREPARE_COPY
    export RACH2_TESTING_COPY
    nixos=''
    ! new_system || nixos=$(nix_release)
    exec sh tools/dev/testing.sh run "$WAD && $(owner_list krffs/machine_authorized_keys) &&
        ARCH=i686 make -j16 && ARCH=x86_64 make -j16 && $nixos
        ARCH='i686 x86_64' ${RACH2_PREPARE_TESTS:-tests/run style host}"
}

# prepare_host: stop what of prepare_wsl still runs in its copy on the testing
# host, and confirm that nothing works there, as root in WSL, which reads every
# process's directory. The copy itself stays, with its build, for the next -p,
# as the release's copy stays for the next release. Its build and suites run
# under the copy's hold.pl in a run directory under the copy's build/held, as
# testing.sh says, which holds everything they started: each such run is stopped
# through its directory's stop, five minutes at most. Then procs.pl, whose scan
# fails rather than read part of /proc, lists and stops through a pidfd each
# other process whose directory is in the copy, as the sync lock's shell of a
# lost connection may be, and waits a minute for them to end. A run whose holder
# was killed, which lost what it held to init, is taken as ended only by that
# scan finding nothing left in the copy and the ledger's check below, which is
# as far as Linux shows without a cgroup. Then etude status recovers the
# admission ledger, a minute at most, which drops a dead owner, and the ledger
# is read: each `owner PID START KNOWN` there must name a process that runs,
# with that start when KNOWN is 1, and none that procs.pl stopped. It succeeds
# only when every run there has ended or is so confirmed, the scan succeeded,
# nothing is left in the copy, the recovery succeeded and the ledger was read
# and holds no such owner; otherwise a line says what may still run, and no
# later -p builds there. The whole is bounded at fifteen minutes.
prepare_host()
{
    {
        echo "copy=$PREPARE_COPY"
        echo "hold() { perl - \"\$@\" << 'END_OF_HOLD'"
        cat "$repo/tools/flow/hold.pl"
        echo 'END_OF_HOLD'
        echo '}'
        echo "procs() { perl - \"\$@\" << 'END_OF_PROCS'"
        cat "$repo/tools/flow/procs.pl"
        echo 'END_OF_PROCS'
        echo '}'
        cat << 'END'
ledger=/var/lib/rach2-etude/ledger
[ -d "$copy" ] || exit 0
left='' lost=''
for h in "$copy"/build/held/*; do
    [ -d "$h" ] || continue
    case $(hold state "$h") in "ended "*) continue ;; esac
    s=$(hold stop "$h" 300) && continue
    case $s in
        lost) lost="$lost ${h##*/}" ;;
        *) echo "the run in $h is not confirmed stopped: $s"; left=1 ;;
    esac
done
if ! out=$(procs -k -d "$copy"); then
    echo "the processes in $copy could not be read"
    left=1
elif [ -n "$out" ]; then
    i=0
    while now=$(procs -d "$copy") && [ -n "$now" ] && [ "$i" -lt 30 ]; do i=$((i + 1)); sleep 2; done
    if ! now=$(procs -d "$copy") || [ -n "$now" ]; then
        echo "processes in $copy did not end: $(printf '%s\n' "$now" | cut -d ' ' -f 1 | tr '\n' ' ')"
        left=1
    fi
fi
etude=/usr/local/libexec/rach2/etude
[ -x "$etude" ] || etude=$(sed -n 's/^etude //p' /etc/rach2/etude-site 2> /dev/null)
if ! timeout 60 "${etude:-/usr/local/libexec/rach2/etude}" status "$ledger" > /dev/null 2>&1; then
    echo "etude status did not recover $ledger/claims"
    left=1
elif [ -e "$ledger/claims" ] && ! owners=$(grep '^owner ' "$ledger/claims"; [ $? -le 1 ]); then
    echo "$ledger/claims cannot be read"
    left=1
else
    while read -r _ p st known _; do
        [ -n "$p" ] || continue
        now=$(sed 's/.*) //' "/proc/$p/stat" 2> /dev/null | cut -d ' ' -f 20)
        if [ -z "$now" ] || { [ "$known" = 1 ] && [ "$now" != "$st" ]; }; then
            echo "$ledger/claims names the owner $p, which is gone; a person checks it and removes it"
            left=1
        elif printf '%s\n' "$out" | grep -q "^$p $([ "$known" = 1 ] && echo "$st ")"; then
            echo "the stopped process $p keeps a claim in $ledger/claims; a person checks it and removes it"
            left=1
        fi
    done << OWNERS
${owners:-}
OWNERS
fi
[ -z "$lost" ] || [ -n "$left" ] ||
    echo "the runs$lost, whose holders were killed, are taken as ended: nothing is left in $copy"
if [ -n "$left" ]; then
    echo "what runs in $copy is not confirmed stopped"
    exit 1
fi
END
    } | perl "$repo/tools/flow/bound.pl" 900 ssh -o BatchMode=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=4 testing 'MSYS_NO_PATHCONV=1 wsl.exe -u root -- sh -s'
}

# prepare_windows_clean: stop Windows' preparation pwid where it still runs on
# Windows, which a stopped ssh leaves running, and once windows_clean has
# confirmed that it has stopped, end its claim in WSL, and remove its files
# there once claim_stop has confirmed that the claim and any request of it
# have left WSL's ledger; otherwise say what stays and keep them. The tokens
# OUT/ID.PART.token, which say `stop`, and the stopped files stay, so that a
# start still on its way starts nothing and no gate lists the run, until
# sweep.sh removes them with the milestone's other files there.
prepare_windows_clean()
{
    if ! windows_clean "$pwid"; then
        say "prepare: windows: $(unstopped "$pwid"), and its files in $wout stay"
        return
    fi
    if pw_left=$(claim_stop "$pwid" claim); then
        echo "cd $wout && rm -rf $pwid etude-$pwid.exe \$(ls -d $pwid.* | grep -v -e '[.]token\$' -e '[.]stopped\$')" |
            tssh 'C:/msys64/usr/bin/bash.exe -l -s' > /dev/null 2>&1
    else
        printf '%s\n' "$pw_left" | while read -r line; do say "prepare: windows: $line"; done
        say "prepare: windows: the files of $pwid in $wout stay"
    fi
}

# prepare_stop: stop each part of -p that still runs, check that none keeps a
# claim, and remove what the parts made. The EXIT trap of -p, which a signal
# reaches too. While a job of this run, or one under it, is lost, as
# jobs_lost finds it, its part may still run: nothing of the WSL or Windows
# part is cleaned up then, and their copy, worktree, claims and files stay,
# as wt_drop and discard would refuse anyway.
prepare_stop()
{
    for px_job in "$pwsl" "$pwin"; do
        [ -z "$px_job" ] || job_ask "$px_job"
    done
    if [ -n "$pwsl" ]; then
        job_wait "$pwsl"
        pwsl=
    fi
    if [ -n "$pwin" ]; then
        job_wait "$pwin"
        pwin=
    fi
    if { [ -n "$pwid" ] || [ -n "$pclean" ]; } && px_lost=$(jobs_lost); then
        say "prepare: a job may still run: $(printf '%s\n' "$px_lost" | tr '\n' ' ')$pdir/wt and Windows' ${pwid:-run} stay"
        pwid='' pclean=''
    fi
    if [ -n "$pmid" ]; then
        # The hold.pl that leads the group sends it TERM, KILL half an hour
        # later, and ends once nothing else is in it.
        if ! pm_state=$(perl "$repo/tools/flow/hold.pl" stop "$pmdir" 300) || ! held_gone "$pmdir" ||
            ! mac_forget; then
            say "prepare: mac: the preparation $pmid is not confirmed stopped: $pm_state; its output stays, and a person stops what stop.sh lists"
        else
            mac_clean "$pmid"
            rm -rf "${runs:?}/$pmid" "$runs/$pmid".*
        fi
        ! grep -qF "$pmid" "$site/ledger/claims" 2> /dev/null ||
            say "prepare: mac: $pmid keeps a claim in $site/ledger/claims; a person checks it and removes it"
        pmac='' pmid=''
    fi
    if [ -n "$pwid" ]; then
        prepare_windows_clean
        discard "$state/$pwid".*
        pwid=
    fi
    if [ -n "$pclean" ]; then
        prepare_host 2>&1 | while read -r line; do say "prepare: wsl: $line"; done
        wt_drop "$pdir/wt"
        pclean=
    fi
}

# prepare_report MACHINE STATUS LOG: report the part MACHINE of -p, which
# ended with STATUS and whose whole output LOG keeps.
prepare_report()
{
    if [ "$2" = 0 ]; then
        say "prepare: $1: passed"
        return 0
    fi
    say "prepare: $1: failed; $3 has its output:"
    failing "$3" | tee -a "$log"
    pfailed="$pfailed $1"
}

# prepare_all: make the release's preparation of SHA on each machine, and the
# end checks of the milestone in a clean copy, as the header's -p says.
prepare_all()
{
    pdir=$state/prepare log=$pdir/log
    pwsl='' pwin='' pmac='' pwid='' pmid='' pmdir='' pclean='' pfailed=''
    mkdir -p "$pdir"
    : > "$log"
    check
    if [ -f "$macdir/run" ] && mac_live "$(cut -d ' ' -f 1 "$macdir/run")"; then
        later "a release's run on the Mac, $(cut -d ' ' -f 2 "$macdir/run"), still runs"
    fi
    pa_left=$(held_clear "${RACH2_HOLD_DIR-}") ||
        later "a run may still run, as stop.sh lists it: $(printf '%s\n' "$pa_left" | tr '\n' ' ')"
    # -a starts runs on the machines that -p prepares, in the same copies.
    exec 8>> "$state/again.lock"
    perl -MFcntl=:flock -e 'open(L, ">&=8") && flock(L, LOCK_EX | LOCK_NB) or exit 1' ||
        later "release.sh -a is starting a run"
    pw_dir=$(windows_runner)
    [ -z "$pw_dir" ] || later "a Windows run of release.sh -a, in $pw_dir, still runs"
    trap prepare_stop EXIT
    trap 'prepare_stop; trap - EXIT TERM; kill -TERM $$' TERM
    trap 'prepare_stop; trap - EXIT INT; kill -INT $$' INT
    trap 'prepare_stop; trap - EXIT HUP; kill -HUP $$' HUP
    short=$(echo "$sha" | cut -c 1-12)
    say "prepare: milestone $milestone: preparing $sha on each machine"
    if has windows; then
        windows_settings
        windows_words
        pwid=milestone$milestone-$short-windows-prepare-$(stamp)
        windows_gate "$pwid"
        windows_bundle
        ps_job=$(job_dir prepare) || later "no directory for a job under ${RACH2_HOLD_DIR:-no run}/jobs"
        held "$ps_job" windows_prepare "$pwid" > /dev/null 2>&1 9>&- &
        pwin="$! $ps_job"
        say "prepare: windows: preparing $pwid"
    fi
    if has mac; then
        [ -d "$tree" ] && [ -f "$site/etude-site" ] ||
            later "the Mac has no copy at $tree or no admission site at $site"
        pmid=milestone$milestone-$short-mac-prepare-$(stamp)
        mkdir -p "$runs/$pmid"
        pmdir=$macdir/held/$pmid
        { mkdir -p "$macdir/held" && mkdir "$pmdir"; } || later "$pmdir cannot be made"
        { echo "$pmdir $pmid" > "$macdir/run.new" && mv "$macdir/run.new" "$macdir/run"; } ||
            later "$macdir/run cannot be written"
        perl "$repo/tools/flow/hold.pl" run -g -k 1800 "$pmdir" sh "$repo/tools/flow/release.sh" -s "$state" \
            -p -m "$pmid" "$milestone" "$sha" > /dev/null 2>&1 < /dev/null 8>&- 9>&- &
        pmac=$!
        say "prepare: mac: preparing $pmid"
    fi
    pclean=1
    # A copy that stays may still hold a run of an earlier preparation, so
    # nothing of the part starts beside it.
    if ! prepare_host > "$pdir/wsl.log" 2>&1; then
        rc=1
    elif wt_new "$pdir/wt" "$sha" >> "$pdir/wsl.log" 2>&1; then
        ps_job=$(job_dir wsl) || later "no directory for a job under ${RACH2_HOLD_DIR:-no run}/jobs"
        held "$ps_job" prepare_wsl >> "$pdir/wsl.log" 2>&1 9>&- &
        pwsl="$! $ps_job"
        say "prepare: wsl: building in $PREPARE_COPY"
        job_wait "$pwsl"
        rc=$?
        pwsl=
    else
        rc=1
    fi
    prepare_report wsl "$rc" "$pdir/wsl.log"
    if [ -n "$pwin" ]; then
        # The part's result is its job's status, which is final only once
        # the job and every job under it have ended; its files feed only
        # the log.
        job_wait "$pwin"
        rc=$?
        pw_dir=${pwin#* } pwin=
        {
            cat "$state/$pwid.claim" "$state/$pwid.prepare"
            echo "cd $wout && cat $pwid.make.log $pwid.selection.log $pwid.prepare.console" |
                tssh 'C:/msys64/usr/bin/bash.exe -l -s'
        } 2> /dev/null | tr -d '\r' > "$pdir/windows.log"
        if [ -d "$pw_dir" ]; then
            rc=127
            say "prepare: windows: its job may still run, so its result is not final"
        elif ! tr -d '\r' < "$state/$pwid.prepare" 2> /dev/null | grep -q '^status '; then
            say "prepare: windows: ended without a status: $(lost "$state/$pwid.prepare")"
        fi
        discard "$state/$pwid.prepare" "$state/$pwid.claim"
        prepare_report windows "$rc" "$pdir/windows.log"
    fi
    if [ -n "$pmac" ]; then
        # The run writes its status to its times file once its holder's
        # job has ended; it is read once job_wait has seen the whole group
        # end.
        job_wait "$pmac $pmdir"
        pmac=
        cp "$runs/$pmid.console" "$pdir/mac.log" 2> /dev/null || : > "$pdir/mac.log"
        rc=
        [ -d "$pmdir" ] || rc=$(sed -n 's/^rc=//p' "$runs/$pmid.times" 2> /dev/null)
        prepare_report mac "${rc:-1}" "$pdir/mac.log"
    fi
    prepare_stop
    trap - EXIT TERM INT HUP
    if [ -n "$pfailed" ]; then
        finish "prepare: failed:$pfailed"
        exit 1
    fi
    finish "prepare: passed $sha"
    exit 0
}

# check: fetch, and refuse SHA unless milestone M is open, its description
# names its branch, and SHA is on that branch and, but with -p, contains
# origin/master; set `branch`.
check()
{
    net git -C "$repo" fetch -q origin || later "the fetch failed"
    branch=$(net sh "$repo/tools/flow/board.sh" milestone "$milestone")
    case $? in
        0) ;;
        3) refuse "milestone $milestone is not open or names no branch" ;;
        *) later "milestone $milestone cannot be read" ;;
    esac
    git -C "$repo" merge-base --is-ancestor "$sha" "refs/remotes/origin/$branch" 2> /dev/null ||
        refuse "$sha is not on $branch"
    [ -n "$prepare$installonly" ] ||
        git -C "$repo" merge-base --is-ancestor refs/remotes/origin/master "$sha" 2> /dev/null ||
        refuse "$sha does not contain origin/master"
    for n in $also; do
        b=$(net sh "$repo/tools/flow/board.sh" milestone "$n")
        case $? in
            0) ;;
            3) refuse "-c: milestone $n is not open or names no branch" ;;
            *) later "milestone $n cannot be read" ;;
        esac
        [ "$b" = "$branch" ] ||
            git -C "$repo" merge-base --is-ancestor "refs/remotes/origin/$b" "$sha" 2> /dev/null ||
            refuse "-c: $sha does not contain $b"
    done
}

# take_lenovo: take the Lenovo's lock for `release M`, or keep it when this
# release already holds it; exit 75 while another holder has it or it cannot
# be read.
take_lenovo()
{
    lock_rc=0
    lock_err=$(sh "$repo/tools/flow/lenovo_lock.sh" take "release $milestone" 2>&1) || lock_rc=$?
    case $lock_rc in
        0) ;;
        1) later "the Lenovo's lock is ${lock_err#lenovo-lock: }" ;;
        *) later "the Lenovo's lock cannot be read: $(printf '%s\n' "$lock_err" | tail -n 1)" ;;
    esac
    lenovo_mine=1
}

# free_lenovo: remove the Lenovo's lock when this run of the release took it
# or found it its own, so that a second run of M that stops on STATE/lock
# leaves the first one's alone; lenovo_lock.sh removes it only while it is
# this release's.
free_lenovo()
{
    [ -n "$lenovo_mine" ] || return 0
    sh "$repo/tools/flow/lenovo_lock.sh" free "release $milestone" > /dev/null 2>&1 ||
        say "lenovo: its lock could not be removed; the manager removes it"
    lenovo_mine=
}

# enter_lenovo: before the release first touches the Lenovo, exit 75 while
# STATE/hold exists; then take the Lenovo's lock or find it this release's.
enter_lenovo()
{
    grep -q '^touched ' "$state/record" || [ ! -e "$state/hold" ] ||
        later "the Lenovo is held: $(sed -n 1p "$state/hold")"
    take_lenovo
}

# unfailed MACHINE: print why MACHINE's last run in the record cannot start
# again with -a, or nothing when it failed: a failure that the record has, or a
# Mac run that ended with a status other than 0, which the release records
# only once the full run and the build are over.
unfailed()
{
    last=$(latest "$1")
    case $last in
        "failure $1 "*) return 0 ;;
        "$1 done "*) echo "its run passed"; return 0 ;;
        '') echo "it has no run in this release"; return 0 ;;
    esac
    id=${last##* }
    free=
    perl -MFcntl=:flock -e 'open(L, ">>", $ARGV[0]) && flock(L, LOCK_EX | LOCK_NB) or exit 1' \
        "$state/lock" && free=1
    case $1 in
        mac)
            rc=$(sed -n 's/^rc=//p' "$runs/$id.times" 2> /dev/null)
            if mac_alive "$id"; then
                echo "its run $id still runs"
            elif [ "$rc" = 0 ]; then
                echo "its run $id passed"
            elif [ -z "$rc" ] && [ -z "$free" ]; then
                echo "its run $id ended without a status, and the release starts it again"
            fi ;;
        windows)
            if windows_detached; then
                echo "its run $id still runs"
            elif [ -z "$free" ]; then
                echo "its run $id has not ended"
            fi ;;
    esac
}

# restart MACHINE: start MACHINE's run again at SHA, a commit of the
# release's branch that contains the release's own, as the record's run of the
# release under way, as -a does in the header.
restart()
{
    m=$1 at=$sha
    case $m in
        mac|windows) ;;
        *) refuse "-a takes mac or windows, not '$m'" ;;
    esac
    has "$m" || refuse "the machines file has no $m"
    exec 8>> "$state/again.lock"
    perl -MFcntl=:flock -e 'open(L, ">&=8") && flock(L, LOCK_EX | LOCK_NB) or exit 1' ||
        later "another -a starts a run, or -p prepares"
    [ -f "$state/record" ] || refuse "no release is under way in $state"
    grep -qx "milestone $milestone" "$state/record" ||
        refuse "the release under way is not of milestone $milestone"
    ! grep -q '^closing \|^closed ' "$state/record" || refuse "the release under way closes"
    # Master may have moved since the release began; -r at SHA checks it.
    net git -C "$repo" fetch -q origin || later "the fetch failed"
    branch=$(sed -n 's/^branch //p' "$state/record")
    git -C "$repo" merge-base --is-ancestor "$at" "refs/remotes/origin/$branch" 2> /dev/null ||
        refuse "$at is not on $branch"
    sha=$(sed -n 's/^sha //p' "$state/record")
    git -C "$repo" merge-base --is-ancestor "$sha" "$at" 2> /dev/null ||
        refuse "$at does not contain $sha, the release's commit"
    why=$(unfailed "$m")
    [ -z "$why" ] || refuse "$m: $why"
    # The release under way runs, in the directory STATE/run names.
    rs_left=$(held_clear "$(cat "$state/run" 2> /dev/null)") ||
        refuse "a run may still run; a person checks what stop.sh lists: $(printf '%s\n' "$rs_left" | tr '\n' ' ')"
    if [ "$m" = windows ]; then
        windows_forget > /dev/null || refuse "the Windows run of -a in $wf_dir still runs, or may"
    fi
    if [ "$m" = mac ]; then
        [ -d "$tree" ] && [ -f "$site/etude-site" ] ||
            refuse "the Mac has no copy at $tree or no admission site at $site"
        [ ! -f "$macdir/run" ] || {
            read -r rs_dir last < "$macdir/run"
            ! mac_live "$rs_dir" || refuse "the run $last still runs on the Mac"
            held_gone "$rs_dir" ||
                refuse "the holder of the run $last on the Mac ended without its status, so what it held may still run; a person checks what stop.sh lists"
            [ -z "$last" ] || ! grep -qF "$last" "$site/ledger/claims" 2> /dev/null ||
                refuse "the run $last keeps a claim in $site/ledger/claims; a person checks it and removes it"
        }
    fi
    id=milestone$milestone-$(echo "$at" | cut -c 1-12)-$m-$(stamp)
    # The line comes first, so that a release that waits on the run never
    # takes it for one of its own commit.
    [ "$at" = "$sha" ] || note "failure newer $m $id $at"
    case $m in
        mac) mac_launch "$id" "$at" ;;
        windows)
            note "windows started $id"
            rs_dir=$state/held/$id
            { mkdir -p "$state/held" && mkdir "$rs_dir"; } || later "$rs_dir cannot be made"
            { echo "$rs_dir" > "$state/windows.run.new" && mv "$state/windows.run.new" "$state/windows.run"; } ||
                later "$state/windows.run cannot be written"
            nohup perl "$repo/tools/flow/hold.pl" run -g -D -k 3600 "$rs_dir" sh "$repo/tools/flow/release.sh" \
                -s "$state" -w "$id" "$milestone" "$at" > /dev/null 2>&1 < /dev/null 8>&- 9>&- &
            say "windows: started the run $id" ;;
    esac
    finish "again: $m: started the run $id at $at"
}

# config_slot STEP: fail STEP unless the slot that `bootctl config` writes, the
# file boot/boot.cfg of the first partition, was read and holds no boot entry.
# It writes nothing on the disk.
config_slot()
{
    # shellcheck disable=SC2016 # the machine's shell expands it
    cs_got=$(lenovo "d=/dev/disk${disk}p1"'
        m=$(awk -v d="$d" '"'"'$1 == d { print $2; exit }'"'"' /proc/mounts) mounted=
        if [ -z "$m" ]; then
            m=/tmp/config-slot mounted=1
            mkdir -p "$m" && mount -t vfat -o ro "$d" "$m" ||
                { rmdir "$m"; echo "$d could not be read"; exit 0; }
        fi
        if [ ! -e "$m/boot/boot.cfg" ]; then
            echo empty
        elif cp "$m/boot/boot.cfg" /dev/shm/config-slot; then
            grep -q multiboot /dev/shm/config-slot && echo "a boot entry" || echo empty
            rm -f /dev/shm/config-slot
        else
            echo "boot.cfg could not be read"
        fi
        [ -z "$mounted" ] || { umount "$m"; rmdir "$m"; }') || later "the machine does not answer"
    [ "$cs_got" = empty ] ||
        fail "$1" "the slot bootctl config writes: $cs_got; an entry left there starts in place of the trial; bootctl config with the slot's text less that entry removes it"
}

# kept_preflight: check, before the build, that the local directory has each
# file that keptcopy.sh of the commit to be released copies, with its digest:
# those of kept.sha256 and the clips of data.sha256. When the native cases run
# on the GNU root and games/crysis.load is among them, kept.sha256 must also
# name the save that the case loads, since without it the case fails on the
# trial boot, hours later. On a machine of one image the case is left out
# instead, by without_save, and is said here.
kept_preflight()
{
    git -C "$repo" cat-file -e "$sha:tests/native/keptcopy.sh" 2> /dev/null || return 0
    kept_dir=$(setting lenovo kept)
    [ -n "$kept_dir" ] || return 0
    [ -d "$kept_dir" ] || fail preflight "the lenovo kept directory $kept_dir is absent"
    kp_kept=$(git -C "$repo" show "$sha:tests/native/kept.sha256") ||
        fail preflight "the tested tree has no tests/native/kept.sha256"
    kp_clips=$(git -C "$repo" show "$sha:tests/graphics/ref/lenovo-video/data.sha256") ||
        fail preflight "the tested tree has no tests/graphics/ref/lenovo-video/data.sha256"
    kp_kept=$(printf '%s\n' "$kp_kept" | sed -n 's/^\([0-9a-f]\{64\}\)  \(.*\)$/\1 \2/p')
    [ -n "$kp_kept" ] || fail preflight "tests/native/kept.sha256 names no file"
    kp_clips=$(printf '%s\n' "$kp_clips" | sed -n 's|^\([0-9a-f]\{64\}\)  \(.*\)$|\1 native/video/clips/\2|p')
    [ -n "$kp_clips" ] || fail preflight "tests/graphics/ref/lenovo-video/data.sha256 names no file"
    while read -r kp_want kp_name; do
        [ -f "$kept_dir/$kp_name" ] || fail preflight "the kept file $kp_name is absent from $kept_dir"
        kp_got=$(shasum -a 256 "$kept_dir/$kp_name") ||
            fail preflight "the kept file $kp_name could not be read"
        [ "${kp_got%% *}" = "$kp_want" ] || fail preflight "the kept file $kp_name has the wrong SHA-256"
    done <<EOF
$kp_kept
$kp_clips
EOF
    if ! on_gnu || done_ lenovo; then
        return 0
    fi
    case " $(sed -n 's/^again lenovo //p' "$state/record") " in
        '  '|*' games/crysis.load '*) ;;
        *) return 0 ;;
    esac
    kp_save=$(crysis_save)
    [ -n "$kp_save" ] || return 0
    ! one_image || { say "preflight: tests/native/kept.sha256 names no $kp_save, so games/crysis.load will be left out"; return 0; }
    fail preflight "tests/native/kept.sha256 names no $kp_save, the save that games/crysis.load loads; tests/native/Readme.md says how to make it"
}

# preflight: refuse a machine that answers as another machine, wait for one
# that does not answer, refuse, on a release beside the demo, a fallback slot
# without the demo's kernel, refuse, until the trial has passed, a boot entry
# left in the slot of `bootctl config`, which GRUB reads before the trial's,
# but for the one of the release's own start of the GNU root's image,
# and, before the release has touched the machine, refuse one
# that does not run its system, or recovery beside the demo, or has a trial
# armed, and a release that runs all the native cases and needs a disk of the
# test bed that this computer does not keep, or any with a kept file absent or
# of the wrong digest.
preflight()
{
    where || fail preflight "the machine at $address is not the Lenovo"
    [ -n "$now" ] || later "the machine at $address does not answer"
    if [ -n "$beside" ]; then
        new_system || fail preflight "tools/flow/machines has lenovo beside without lenovo system nixos"
        [ -z "$(setting lenovo system-first)" ] ||
            fail preflight "lenovo system-first runs on the GNU root, which lenovo beside leaves out"
        beside_slot preflight
    fi
    done_ trial || old_left || config_slot preflight
    grep -q '^touched ' "$state/record" && return 0
    case $now in
        "system candidate"|"system fallback") ;;
        recovery) [ -n "$beside" ] || fail preflight "the machine runs $now before the release has touched it" ;;
        *) fail preflight "the machine runs $now before the release has touched it" ;;
    esac
    lenovo "$BOOTCTL status" | grep -Eq '^bootctl: next_entry: (empty|absent)' ||
        fail preflight "a trial is armed on the machine"
    if new_system; then
        for pf_n in modules programs units cases target; do
            [ -n "$(setting lenovo "system-$pf_n")" ] ||
                fail preflight "tools/flow/machines selects the new system and names no lenovo system-$pf_n"
        done
        for pf_n in $(setting lenovo system-modules); do
            git -C "$repo" cat-file -e "$sha:$pf_n" 2> /dev/null ||
                fail preflight "$sha has no $pf_n, which lenovo system-modules names"
        done
    fi
    kept_preflight
    on_gnu || return 0
    git -C "$repo" show "$sha:tests/native/bedcopy.sh" > /dev/null 2>&1 || return 0
    beds=$(setting lenovo bed)
    for f in $(git -C "$repo" show "$sha:tests/kvm/ref/lenovo-bed.sha256" | sed -n 's/^[0-9a-f]\{64\}  //p'); do
        [ -f "$beds/$f" ] || fail preflight "the test bed's disk $f is not in ${beds:-a directory that lenovo bed names}"
    done
}

# new_system: succeed when the machines file selects the new system, `lenovo
# system nixos`, which the release then installs beside the GNU root.
new_system()
{
    has lenovo && [ "$(setting lenovo system)" = nixos ]
}

# owner_list FILE: print the command that makes FILE, in a copy on the testing
# host, the list of the machine's key alone, and leaves a FILE that is it as
# old as it was, so that nothing is built again for it.
owner_list()
{
    echo "{ echo '$owner' | cmp -s - $1 || echo '$owner' > $1; }"
}

# nix_release: print the command, with the `&&` after it, that builds in a copy
# on the testing host what the release installs of the new system, with the
# modules that `lenovo system-modules` names.
nix_release()
{
    nr_list=
    for nr_m in $(setting lenovo system-modules); do
        nr_list="$nr_list \$PWD/$nr_m"
    done
    nr_tools=$(setting lenovo system-tools)
    echo "ARCH=x86_64 make -j16 nix-release NIX_MODULES=\"[$nr_list ]\"${nr_tools:+ NIX_CHECKS=$nr_tools} &&"
}

# write_release [LINE]: write /etc/rach2/release of the system the machine
# runs, with SHA, the milestone, the full run, the GNU root's digest, or beside
# the demo why the GNU root was left out, and LINE, flush it with the
# directories that hold it, and read it back; fail the step under way
# otherwise.
write_release()
{
    run=$(sed -n 's/^run \([0-9]*\) success$/\1/p' "$state/record" | tail -n 1)
    wr_root="root $(digest images/os-real-gnu.ext2)"
    [ -z "$beside" ] || wr_root="gnu left out: $left"
    want=$(printf 'commit %s\nmilestone %s\nfull %s\n%s%s' "$sha" "$milestone" "$run" \
        "$wr_root" "${1:+
$1}")
    wrote=$(printf '%s\n' "$want" | lenovo '{ mkdir -p /etc/rach2 && cat > /etc/rach2/release.new &&
        sync /etc/rach2/release.new && mv /etc/rach2/release.new /etc/rach2/release &&
        sync /etc/rach2/release /etc/rach2 /etc; } 2>&1; echo "status $?"') ||
        later "the machine does not answer"
    case $(printf '%s\n' "$wrote" | tail -n 1) in
        'status 0') ;;
        status*) fail "$step" "writing /etc/rach2/release failed: $(printf '%s' "$wrote" | tr '\n' ' ')" ;;
        *) later "the machine does not answer" ;;
    esac
    have=$(lenovo 'cat /etc/rach2/release 2> /dev/null; echo answered') &&
        [ "$(printf '%s\n' "$have" | tail -n 1)" = answered ] ||
        later "the machine does not answer"
    [ "$(printf '%s\n' "$have" | sed '$d')" = "$want" ] ||
        fail "$step" "/etc/rach2/release on the machine does not name $sha: $(printf '%s\n' "$have" | sed '$d' | tr '\n' ' ')"
}

# on_image: succeed when the boot line that `where` read is the new system's.
on_image()
{
    case " $cmdline " in
        *' rach2.rootimage='*) return 0 ;;
    esac
    return 1
}

# stage_sh VERB [ARG]: run tools/flow/nixstage.sh on the machine, which holds
# each verb to the data partition `spec` once install_system has chosen it.
# Beside the demo it gives a new image this computer's time zone, as the
# install gives the GNU root, since recovery has none.
stage_sh()
{
    ss_env=
    [ -z "$beside" ] || ss_env="root_zone='$(host_zone)' "
    lenovo "${ss_env}data_spec='$spec' sh -s $*" < "$repo/tools/flow/nixstage.sh"
}

# check_sh VERB [ARG]: run tools/flow/nixcheck.sh on the machine.
check_sh()
{
    lenovo "sh -s $*" < "$repo/tools/flow/nixcheck.sh"
}

# gnu_root: leave the machine on the GNU root, with the fallback slot as its
# saved default, no root image for the candidate and no trial armed, so that
# every later boot starts that root. A machine on the new system first gets
# the fallback as its default, hands over its journal in STATE/system.journal
# and is rebooted, twice at most. One between two boots is waited for, a
# quarter of an hour in all, since a committed system that does not come up
# takes the kernel's restart, and recovery's check of the data partition, to
# reach the fallback. What an unfinished install had selected is then undone,
# which nixstage.sh does only with the data partition mounted. Set `stands` to
# a sentence on how the machine stands, and `stands_gnu` when all of that has
# succeeded. It calls neither fail nor later.
gnu_root()
{
    stands='' stands_gnu='' gr_asked='' gr_tries=0
    gr_end=$(($(date +%s) + 900))
    while [ "$(date +%s)" -lt "$gr_end" ]; do
        where || { stands="the machine at $address answers as another machine"; return 0; }
        case $now in
            system*)
                if ! on_image; then
                    gr_out=$(lenovo '{ bootctl env saved_entry fallback && bootctl image none && bootctl cancel; } > /dev/null &&
                        bootctl status' 2>&1)
                    if printf '%s\n' "$gr_out" | grep -qx 'bootctl: saved_entry: fallback' &&
                        ! printf '%s\n' "$gr_out" | grep -q '^bootctl: root image: '; then
                        stands="the machine runs the GNU root, which every boot now starts"
                        if gr_out=$(stage_sh restore 2>&1); then
                            stands_gnu=1
                        else
                            stands="$stands, but what the new system had selected before could not be put back: $gr_out"
                        fi
                        return 0
                    fi
                    stands="the machine runs the GNU root, but its boot partition could not be set: $(printf '%s' "$gr_out" | tr '\n' ' ')"
                elif [ -z "$gr_asked" ] || [ "$up" -lt $(($(date +%s) - gr_asked)) ]; then
                    [ "$gr_tries" -lt 2 ] || { stands="the machine still boots the new system"; return 0; }
                    gr_tries=$((gr_tries + 1)) gr_asked=$(date +%s)
                    lenovo 'journalctl -b --no-pager 2> /dev/null' > "$state/system.journal" 2> /dev/null
                    # shellcheck disable=SC2016 # the machine's shell expands it
                    lenovo "b=$BOOTCTL"'; $b env saved_entry fallback; $b generation none; $b cancel; sync
                        setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &' > /dev/null 2>&1
                    sleep 20
                fi ;;
        esac
        sleep 5
    done
    [ -n "$stands" ] ||
        stands="the machine has not answered from the GNU root for a quarter of an hour and needs a person to power-cycle it"
}

# slot_holds: succeed when the machine's fallback slot starts with the build's
# kernel.
slot_holds()
{
    [ "$(stage_sh slot "$(($(wc -c < "$files/../rach2/kernel")))")" = "$(digest rach2/kernel)" ]
}

# one_image: succeed when `lenovo beside` is `previous`: the machine has no GNU
# root, and both of its slots start the root image.
one_image()
{
    [ "$beside" = previous ]
}

# on_gnu: succeed when the release runs the acceptance and the native cases of
# the GNU root, on the trial boot of the one it installs or, on a machine of one
# image, on the one it starts once from an image on the data partition.
on_gnu()
{
    [ -z "$installonly$untested" ] && { [ -z "$beside" ] || one_image; }
}

# gnu_slot: print the slot that the line of the GNU root's trial boot names.
gnu_slot()
{
    if one_image; then echo trialroot; else echo candidate; fi
}

# old_sh VERB [ARG...]: run tools/flow/oldroot.sh on the machine, whose verbs
# put, start and remove the image of the GNU root on its data partition. An
# argument of several words is quoted for the machine's shell by the caller.
old_sh()
{
    lenovo "sh -s $*" < "$repo/tools/flow/oldroot.sh" 2>&1
}

# old_left: succeed while the record's last word on the GNU root's image is
# that it was put, so that it, or its entry in the menu, may be on the machine.
old_left()
{
    [ "$(sed -n 's/^oldroot \([a-z]*\) .*/\1/p' "$state/record" 2> /dev/null | tail -n 1)" = put ]
}

# old_drop: on recovery with the data partition mounted, or on the machine's
# own system, remove what old_left tells of, with its output in
# STATE/oldroot.log, and note it. It calls neither fail nor later.
old_drop()
{
    old_sh remove > "$state/oldroot.log" || return 1
    note "oldroot removed $(date -u '+%FT%TZ')"
    say "lenovo: the GNU root's image and its entry in the menu are removed"
}

# old_put: have the image of the build's GNU root on the machine's data
# partition, ready for its one start, as root's key and this computer's time
# zone make it the machine's; one that an interrupted start of this release
# left ready stays. It goes there from the machine's own system, since
# recovery has no tool that leaves an image's holes unwritten.
old_put()
{
    where || fail "$step" "the machine answered as another machine"
    [ -n "$now" ] || later "the machine does not answer"
    op_sum=$(digest images/os-real-gnu.ext2)
    ! old_left || ! old_sh ready "$op_sum" > /dev/null || return 0
    case $now in
        "system candidate"|"system fallback") ;;
        *) fail "$step" "the GNU root's image is not ready on the data partition, and the machine runs $now, which cannot put it there; a rerun with -r begins from the machine's own system" ;;
    esac
    # The MiB that hold a byte, with the file system's indirect blocks.
    op_need=$(gzip -dc "$files/os-real-gnu.ext2.gz" | perl -e '
        binmode STDIN;
        while (read(STDIN, my $b, 1048576)) { $n++ if $b =~ tr/\0//c }
        print $n * 1032') || fail "$step" "the GNU root's image could not be read"
    words=$(sed -n 's/^again lenovo //p' "$state/record")
    op_beds=$(setting lenovo bed)
    case " $words " in
        '  '|*' bed/'*)
            [ -z "$op_beds" ] || op_need=$((op_need + $(du -k "$op_beds" | tail -n 1 | cut -f 1))) ;;
    esac
    say "$step: copying the GNU root's image to the machine's data partition"
    note "oldroot put $(date -u '+%FT%TZ')"
    send "$repo/tools/flow/oldroot.sh" /dev/shm/oldroot.sh
    lenovo "sh /dev/shm/oldroot.sh put $op_sum $op_need '$owner' '$(host_zone)'" \
        < "$files/os-real-gnu.ext2.gz" > "$state/oldroot.log" 2>&1 ||
        fail "$step" "$(tail -n 1 "$state/oldroot.log")"
    say "$step: $(tail -n 1 "$state/oldroot.log")"
}

# old_start: from recovery, write the build's kernel to the candidate slot,
# start the GNU root's image with it once, and wait for it to answer. Every
# other start is the previous kernel's with the machine's own system, which is
# made the saved default first. The line gets the words that the installer
# gives an installed root's trial.
old_start()
{
    step=trial
    beside_slot trial
    lenovo 'bootctl env saved_entry fallback' > /dev/null ||
        fail trial "the fallback could not be made the saved default"
    os_got=$(stage_sh mount 2>&1) || fail trial "$os_got"
    os_got=$(stage_sh spec 2>&1) || fail trial "$os_got"
    boot_words
    os_words="rach2.disk=ahci rach2.ip=none rach2.console=term rach2.desktop=console"
    ! i915 || os_words="$os_words rach2.i915"
    send "$files/../rach2/kernel" /dev/shm/kernel
    old_sh arm "$os_got" "'$os_words $bwords'" > "$state/oldroot.log" ||
        fail trial "$(tail -n 1 "$state/oldroot.log")"
    say "trial: $(tail -n 1 "$state/oldroot.log")"
    reboot_into "system trialroot"
}

# beside_slot STEP: fail STEP unless the kernel in the machine's fallback slot
# is the demo's, of the digest that `lenovo beside` names, or, on a machine of
# one image, the one of the record's `before fallback`, whichever of its
# systems the machine runs. Before the record has that line any kernel passes.
# Set `bs_got` to the size and the digest of the slot's kernel.
beside_slot()
{
    bs_want=$beside
    ! one_image || bs_want=$(sed -n 's/^before fallback //p' "$state/record" 2> /dev/null | tail -n 1)
    bs_got=$(stage_sh fallback 2>&1) || {
        [ -n "$bs_got" ] || later "the machine does not answer"
        fail "$1" "the fallback slot could not be read: $(printf '%s' "$bs_got" | tail -n 1)"
    }
    [ -n "$bs_want" ] && [ "${bs_got#* }" != "$bs_want" ] || return 0
    ! one_image ||
        fail "$1" "the fallback slot holds the kernel ${bs_got#* } of ${bs_got%% *} bytes, not $before $bs_want, which the release found there"
    fail "$1" "the fallback slot holds the kernel ${bs_got#* } of ${bs_got%% *} bytes, not the demo's $beside that lenovo beside names"
}

# beside_ready STEP: read, before any restart, what the steps beside the demo
# need of the disk, and fail STEP with what is wrong: recovery's key file on
# the second partition holds the machine's key, the slot `bootctl config`
# writes holds no trial left from another boot, the menu boots root images,
# with its fallback entry too on a machine of one image, and the native cases'
# directory, when there, has the mode native-deploy requires. It writes
# nothing.
beside_ready()
{
    br_pub=$(ssh-keygen -y -f "$key" 2> /dev/null | cut -d ' ' -f 2)
    [ -n "$br_pub" ] || fail "$1" "the public half of $key could not be read"
    # shellcheck disable=SC2016 # the machine's shell expands it
    br_got=$(lenovo "d=$disk pub='$br_pub' native='$(setting lenovo system-target)' beside='$beside'"'
        at() { awk -v d="$1" '"'"'$1 == d { print $2; exit }'"'"' /proc/mounts; }
        look() {
            m=$(at "$1")
            if [ -z "$m" ]; then
                m=/tmp/beside-ready-${1##*/}
                mkdir -p "$m" && mount -t vfat -o ro "$1" "$m" || { echo "$1 could not be read"; return; }
                mounted=$m
            fi
            "$2" "$m"
            [ -z "$mounted" ] || { umount "$mounted"; rmdir "$mounted"; mounted=; }
        }
        p2() { grep -q " $pub\( \|$\)" "$1/boot/recovery_authorized_keys" 2> /dev/null ||
            echo "recovery'"'"'s key file on the second partition does not hold the machine'"'"'s key"; }
        p1() { ! grep -q multiboot "$1/boot/boot.cfg" 2> /dev/null ||
                echo "the slot bootctl config writes holds a boot entry left from another boot: $(grep -o '"'"'rach2.slot=[^ ]*'"'"' "$1/boot/boot.cfg" | head -n 1)"
            grep -qF '"'"'${rach2_rootimage}'"'"' "$1/boot/grub/grub.cfg" 2> /dev/null ||
                echo "the menu was made before root images"
            [ "$beside" != previous ] ||
                grep -qE '"'"'/boot/fallback .*rach2\.rootimage=\$\{rach2_rootimage\}'"'"' "$1/boot/grub/grub.cfg" 2> /dev/null ||
                echo "the menu does not start the root image with the previous kernel"; }
        mounted=
        look /dev/disk${d}p2 p2
        look /dev/disk${d}p1 p1
        if [ -n "$native" ] && [ -e "$native" ] && [ "$(stat -c %u:%a "$native")" != 0:711 ]; then
            echo "$native is $(stat -c %u:%a "$native"), and native-deploy requires 0:711"
        fi
        echo ready') || later "the machine does not answer"
    [ "$(printf '%s\n' "$br_got" | tail -n 1)" = ready ] && [ "$(printf '%s\n' "$br_got" | wc -l)" -eq 1 ] ||
        fail "$1" "before the restart: $(printf '%s\n' "$br_got" | grep -vx ready | tr '\n' ';' | sed 's/;$//')"
    say "$1: the disk is ready for the steps beside ${before:-the demo}"
}

# beside_recovery STEP: bring the machine to its recovery system, from either
# of its systems, by a trial of recovery; with the build's bootctl when the
# machine's cannot arm one.
beside_recovery()
{
    where || fail "$1" "the machine answered as another machine"
    case $now in
        recovery) return 0 ;;
        system*) ;;
        *) later "the machine does not answer" ;;
    esac
    # The menu holds the start of the GNU root's image until it is taken out.
    if old_left; then
        br_out=$(old_sh unmenu) || fail "$1" "$br_out"
    fi
    beside_ready "$1"
    if ! lenovo "$BOOTCTL trial recovery" > /dev/null; then
        send "$files/../utils/sbin/bootctl" /dev/shm/bootctl
        lenovo 'chmod 755 /dev/shm/bootctl && /dev/shm/bootctl trial recovery' > /dev/null ||
            fail "$1" "a trial of recovery could not be armed"
    fi
    reboot_into recovery
}

# keep_kernel: on a machine of one image, before the release writes the
# candidate slot, put the kernel that the machine runs in the fallback slot,
# so that a release that fails returns to it and not to the one before it. The
# slot keeps its own kernel unless the machine runs the committed candidate and
# that boot's checks have passed, since only then is the candidate proved.
keep_kernel()
{
    kk_st=$(lenovo "$BOOTCTL status") || later "the machine does not answer"
    if [ "$now" != "system candidate" ] ||
        ! printf '%s\n' "$kk_st" | grep -qx 'bootctl: saved_entry: candidate' ||
        ! printf '%s\n' "$kk_st" | grep -qx 'bootctl: recordfail: absent'; then
        say "recovery: the machine runs $now and no proved candidate, so the fallback slot keeps its kernel"
        return 0
    fi
    if ! lenovo "$BOOTCTL fallback" > "$state/fallback.log" 2>&1 ||
        ! grep -q '^bootctl: fallback: [0-9]* bytes written .* and read back$' "$state/fallback.log"; then
        fail recovery "bootctl fallback: $(tr '\n' ' ' < "$state/fallback.log")"
    fi
    say "recovery: the fallback slot has the kernel that the machine runs"
}

# beside_start: on a release beside the demo, note what the release leaves
# out and, before its first write, the root image that the machine's candidate
# names, and on a machine of one image the kernel in its fallback slot, once
# keep_kernel has put it there; then put the GNU root's image on the data
# partition, when the release is to start it, and bring the machine to recovery
# and the build's recovery system, from which the step system stages the new
# system.
beside_start()
{
    step=recovery
    grep -q '^left out gnu' "$state/record" || note "left out gnu: $left"
    if ! grep -q '^touched ' "$state/record"; then
        where || fail recovery "the machine answered as another machine"
        [ -n "$now" ] || later "the machine does not answer"
        if one_image; then
            beside_ready recovery
            keep_kernel
        fi
        beside_slot recovery
        ! one_image || note "before fallback ${bs_got#* }"
        bs_st=$(lenovo "$BOOTCTL status") || later "the machine does not answer"
        bs_img=$(printf '%s\n' "$bs_st" | sed -n 's/^bootctl: root image: //p' | tail -n 1)
        note "before image ${bs_img:-none}"
        note "touched $(date -u '+%FT%TZ')"
    fi
    ! on_gnu || done_ lenovo || old_put
    beside_recovery recovery
    done_ recovery || recovery
}

# previous_start: restart a machine of one image from recovery into the
# previous kernel, which demo_next has made its next start, and wait up to ten
# minutes for it to answer. Set `stands` to a sentence on how the machine
# stands. It calls neither fail nor later.
previous_start()
{
    ps_asked=$(date +%s)
    lenovo 'setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &' > /dev/null 2>&1
    sleep 30
    while [ $(($(date +%s) - ps_asked)) -lt 600 ]; do
        where || { stands="the machine at $address answers as another machine"; return 0; }
        if [ -n "$now" ] && [ "$up" -lt $(($(date +%s) - ps_asked)) ]; then
            stands="the machine runs the system from before the release, with $before"
            [ "$now" = "system fallback" ] ||
                stands="the machine was restarted for $before and runs $now"
            return 0
        fi
        sleep 10
    done
    stands="the machine was restarted for $before and has not answered for ten minutes; it needs a person to power-cycle it"
}

# demo_next: on a release beside the demo, leave the machine with the demo as
# its next start: the fallback the saved default, no trial armed, the root
# image of the record's `before image` named, no record of it for one boot, and
# what the new system had selected before the release put back. The last is
# nixstage.sh's on recovery, with the data partition mounted, so the machine
# is brought there first, from the new system or from the demo, twice at most,
# and stays there, since a start of the demo would write partition 3. A machine
# of one image is left the same way with the previous kernel as its next start,
# and once all of it is put back, and the GNU root's image removed, it is
# started. Set `stands` to a sentence on how the machine stands. It calls
# neither fail nor later.
demo_next()
{
    stands='' dn_asked='' dn_tries=0
    dn_end=$(($(date +%s) + 900))
    dn_img=$(sed -n 's/^before image //p' "$state/record" | tail -n 1)
    while [ "$(date +%s)" -lt "$dn_end" ]; do
        where || { stands="the machine at $address answers as another machine"; return 0; }
        case $now in
            recovery)
                dn_out=$(lenovo 'bootctl status' 2>&1) || {
                    stands="the machine runs recovery, but its boot partition could not be read: $(printf '%s' "$dn_out" | tail -n 1)"
                    return 0
                }
                dn_cur=$(printf '%s\n' "$dn_out" | sed -n 's/^bootctl: root image: //p' | tail -n 1)
                dn_set="bootctl env saved_entry fallback && bootctl cancel"
                if [ "${dn_cur:-none}" != "${dn_img:-none}" ]; then
                    dn_set="$dn_set && bootctl image ${dn_img:-none}"
                elif [ "${dn_img:-none}" != none ]; then
                    dn_set="$dn_set && bootctl generation none"
                fi
                dn_out=$(lenovo "{ $dn_set; } > /dev/null && bootctl status" 2>&1)
                if ! printf '%s\n' "$dn_out" | grep -qx 'bootctl: saved_entry: fallback' ||
                    ! printf '%s\n' "$dn_out" | grep -Eq '^bootctl: next_entry: (empty|absent)'; then
                    stands="the machine runs recovery, but its boot partition could not be set: $(printf '%s' "$dn_out" | tr '\n' ' ')"
                    return 0
                fi
                stands="the machine runs recovery, and its next start is ${before:-the demo}"
                if ! dn_out=$({ stage_sh mount && stage_sh restore; } 2>&1); then
                    stands="$stands, but what the new system had selected before could not be put back: $(printf '%s' "$dn_out" | tail -n 1)"
                elif one_image; then
                    dn_old=''
                    ! old_left || old_drop ||
                        dn_old="; the GNU root's image could not be removed: $(tail -n 1 "$state/oldroot.log")"
                    previous_start
                    stands="$stands$dn_old"
                fi
                return 0 ;;
            system*)
                if [ -z "$dn_asked" ] || [ "$up" -lt $(($(date +%s) - dn_asked)) ]; then
                    [ "$dn_tries" -lt 2 ] || { stands="the machine does not start recovery"; return 0; }
                    dn_tries=$((dn_tries + 1)) dn_asked=$(date +%s)
                    # The previous kernel's own journal is not the trial's.
                    ! on_image || { one_image && [ "$now" = "system fallback" ]; } ||
                        lenovo 'journalctl -b --no-pager 2> /dev/null' > "$state/system.journal" 2> /dev/null
                    # shellcheck disable=SC2016 # the machine's shell expands it
                    lenovo "b=$BOOTCTL"'; $b env saved_entry fallback; $b cancel; $b trial recovery; sync
                        setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &' > /dev/null 2>&1
                    sleep 20
                fi ;;
        esac
        sleep 5
    done
    [ -n "$stands" ] ||
        stands="the machine has not answered from recovery for a quarter of an hour and needs a person to power-cycle it"
}

# ON_DATA: what each command that writes to the machine's data partition runs
# first, once install_system has set `data_spec` in it to the partition it
# chose, as nixstage.sh's `spec` prints it, IDENTITY,N. It fails unless /data
# is partition N of a disk, and that disk is the one IDENTITY names: on the GNU
# root, the disk of the root, which the boot line's rach2.root= names by the
# same identity, on the new system the partition that its boot line's
# rach2.rootimage= names, which the kernel mounted there, and on the recovery
# system, whose root is in memory, the disk whose first partition is the boot
# partition that rach2.boot= names and /dev/bootpart reads. A partition that
# did not mount leaves /data a directory of the root, so nothing goes to the
# root in its place, and none goes to another partition that was mounted after
# the choice.
# shellcheck disable=SC2016 # the machine's shell expands it
ON_DATA=$(cat << 'EOF'
on=$(awk -v want="$data_spec" '
    FILENAME == "/proc/cmdline" {
        for (i = 1; i <= NF; i++)
            if ($i ~ /^rach2\.rootimage=/) { img = substr($i, 17); sub(/:.*/, "", img) }
            else if ($i ~ /^rach2\.root=/) root = substr($i, 12)
            else if ($i ~ /^rach2\.boot=/) boot = substr($i, 12)
            else if ($i == "rach2.slot=recovery") recovery = 1
        next
    }
    $2 == "/data" { d = $1 }
    $2 == "/" { r = $1 }
    END {
        id = want; sub(/,[0-9]+$/, "", id); n = substr(want, length(id) + 2)
        dd = d; sub(/p[0-9]+$/, "", dd); rd = r; sub(/p[0-9]+$/, "", rd)
        ok = want != "" && d ~ /^\/dev\/disk[0-9]+p[0-9]+$/ && d != r && substr(d, length(dd) + 2) == n
        if (img != "")
            ok = ok && img == want
        else if (recovery) {
            ok = ok && boot == id ",1"
            print dd
        } else
            ok = ok && dd == rd && substr(root, 1, length(id) + 1) == id "," &&
                substr(root, length(id) + 2) == substr(r, length(rd) + 2)
        exit !ok
    }' /proc/cmdline /proc/mounts) && { [ -z "$on" ] || cmp -s -n 65536 "${on}p1" /dev/bootpart; } ||
    { echo "release: /data is not the data partition $data_spec that the release chose" >&2; exit 1; }
EOF
)'
'
spec=''

# send_closure: copy the store paths of the new system that the machine lacks
# from the testing host's store to the machine's, through this computer, 64 at
# a time. A batch is unpacked beside the store and its paths are then renamed
# into it, so that a path in the store is whole and a copy that stops goes on
# where it was. A path that is there and is copied all the same is one that
# nixstage.sh found damaged: its copy waits in /data/nix/replace for `stage` to
# check it and put it in place. Nothing is copied when the partition cannot
# take the whole install and keep a twentieth of its blocks and inodes.
# GNU tar unpacks with -P, which makes each link at once: without it every
# link to an absolute path, as most in the store are, is first a placeholder
# file and replaced at the end, 11 minutes for 16,438 links where -P takes 37
# seconds. The names in the archive are this script's own and relative.
# BusyBox's tar has no -P, and makes such links at the end with no placeholder.
send_closure()
{
    stage_sh have > "$state/closure.have" 2> "$state/closure.err" ||
        fail system "the machine's store could not be read: $(tail -n 1 "$state/closure.err")"
    awk 'FILENAME == ARGV[1] { if ($1 == "path") have["/nix/store/" $2] = 1; next }
        !($3 in have) { print }' "$state/closure.have" "$files/nixos.closure" > "$state/closure.need"
    room_for
    total=$(grep -c . "$state/closure.need")
    say "system: copying $total store paths"
    from=1
    while [ "$from" -le "$total" ]; do
        batch=$(sed -n "${from},$((from + 63))p" "$state/closure.need" | sed 's|.* /nix/store/||')
        { echo "exec tar -C /nix/store --owner=0 --group=0 --numeric-owner -cf - -T - << 'PATHS'"
          printf '%s\nPATHS\n' "$batch"; } | tssh "$WSL" 2> "$state/closure.err" |
            lenovo "$ON_DATA
                all=\$(tar --version < /dev/null 2>&1 | sed -n 's/.*(GNU tar).*/-P/p')
                rm -rf /data/nix/incoming && mkdir /data/nix/incoming && cd /data/nix/incoming && tar \$all -xf - &&
                sync && for p in $(printf '%s' "$batch" | tr '\n' ' '); do
                    { [ -e \"\$p\" ] || [ -L \"\$p\" ]; } || { echo \"no \$p arrived\" >&2; exit 1; }
                    to=../store
                    if [ -e \"../store/\$p\" ] || [ -L \"../store/\$p\" ]; then
                        to=../replace
                        rm -rf \"../replace/\${p:?}\"
                    fi
                    mv \"\$p\" \"\$to/\" || exit 1
                done && sync && rm -rf /data/nix/incoming" 2>> "$state/closure.err" ||
            fail system "the new system's store paths did not arrive: $(
                [ -s "$state/closure.err" ] || echo "the link to the machine ended"
                tail -n 2 "$state/closure.err" | tr '\n' ' ')"
        from=$((from + 64))
    done
    rm -f "$state/closure.have" "$state/closure.need" "$state/closure.err"
}

# room_for: fail unless the data partition can take all that the install will
# write there at once: the store paths of STATE/closure.need, the files that go
# with them, Nix's database of them with its write-ahead log, a new root image
# when the machine gets one, every block of it, and the native cases' payload,
# its archive beside the tree.
room_for()
{
    # shellcheck disable=SC2046 # the words are the numbers of the line
    set -- $(sed -n 's/^room //p' "$state/closure.have")
    [ $# -eq 2 ] || fail system "the machine did not say what its data partition can take"
    room=$1 roomi=$2
    size=$(wc -c < "$files/nixos.registration")
    need=$(($(wc -c < "$files/nixos-root.ext2.gz") / 1024 + 5 * size / 1024 + 16384))
    ! grep -qx 'image new' "$state/closure.have" || need=$((need + $(cat "$files/nixos.image")))
    payload=$files/../tests/native/prepared
    need=$((need + $(du -sk "$payload" | cut -f 1) + $(wc -c < "$payload.tar.gz") / 1024))
    needi=$(($(find "$payload" | wc -l) + 1000))
    # shellcheck disable=SC2046
    set -- $(awk '{ k += $1; i += $2 } END { printf "%d %d", k, i }' "$state/closure.need")
    need=$((need + $1)) needi=$((needi + $2))
    { [ "$room" -gt "$need" ] && [ "$roomi" -gt "$needi" ]; } ||
        fail system "the data partition can take $room KiB and $roomi inodes, and the new system needs $need and $needi"
    say "system: the install takes $((need / 1024)) MiB and $needi inodes of the $((room / 1024)) MiB and $roomi that the data partition can give"
}

# health_words: print on one line what a boot's checks said, from its journal on
# stdin, without those that passed.
health_words()
{
    sed -n 's/^\(.*\]: \)\{0,1\}\(rach2-health: \)/\2/p' | grep -v ': ok$' | tail -n 4 | tr '\n' ' '
}

# image_journal: print, on the machine that the previous kernel has started,
# the journal of the boot before it, of a boot since nixstage.sh's `stage`:
# both boots are the same image's. Fail when the machine runs anything else.
image_journal()
{
    [ "$now" = "system fallback" ] || return 1
    # shellcheck disable=SC2016 # the machine's shell expands it
    lenovo 'journalctl -b -1 --since "@$(stat -c %Y /data/nixos/stage/paths)" --no-pager'
}

# system_up: wait until the boot of the new system that is under way has passed
# its own checks (nix/activation), which the machine shows by clearing the mark
# that its menu's entry set before it loaded the kernel, and is the generation
# `top` by its record and by what runs, with the store and the homes of the
# data partition (nixcheck.sh running). Fail once the checks have failed, the
# machine runs anything else, or ten minutes have passed. A system that fails
# its checks with nobody signed in restarts the machine, so the reason is then
# read from its root image's journal, kept in STATE/system.journal.
system_up()
{
    su_end=$(($(date +%s) + 600))
    while :; do
        where || fail system "the machine answered as another machine"
        if [ -n "$now" ]; then
            if [ "$now" != "system candidate" ] || ! on_image; then
                # The demo's journal read would write partition 3.
                { if one_image; then image_journal; else [ -z "$beside" ] && stage_sh journal "$top"; fi; } \
                    > "$state/system.journal" 2> /dev/null || rm -f "$state/system.journal"
                why='' su_on="the GNU root"
                if one_image; then
                    su_on=$before
                    [ "$now" = "system fallback" ] || su_on=$now
                fi
                ! grep -q 'rach2-health: .*stays marked as failed' "$state/system.journal" 2> /dev/null ||
                    why=$(health_words < "$state/system.journal")
                fail system "$1: the machine came up on $su_on, not the new system${why:+, whose checks failed: $why}"
            fi
            # shellcheck disable=SC2016 # the machine's shell expands it
            said=$(lenovo "$BOOTCTL"' status | sed -n "s/^bootctl: recordfail: /mark /p"
                rach2-generation status | sed -n "s/^running: /running /p"
                echo "unit $(systemctl is-failed rach2-health.service 2> /dev/null)"') || said=
            if printf '%s\n' "$said" | grep -qx 'mark absent'; then
                printf '%s\n' "$said" | grep -qxF "running $top" ||
                    fail system "$1: the machine runs another generation than $top: $(printf '%s' "$said" | tr '\n' ' ')"
                said=$(check_sh running "$top" 2>&1) ||
                    fail system "$1: $(printf '%s' "$said" | tail -n 1)"
                system_has "$1"
                return 0
            fi
            if printf '%s\n' "$said" | grep -qx 'unit failed'; then
                fail system "$1: the system's checks failed: $(lenovo 'journalctl -b -o cat -u rach2-health.service' 2> /dev/null |
                    health_words)"
            fi
        fi
        [ "$(date +%s)" -lt "$su_end" ] ||
            fail system "$1: the system's checks have not passed in ten minutes"
        sleep 5
    done
}

# system_has BOOT: fail unless the running system has each command of `lenovo
# system-programs` and each unit of `lenovo system-units` is active, for which
# it waits two minutes, since the boot's own checks wait for few of them.
# BOOT names the boot in a failure.
system_has()
{
    sh_end=$(($(date +%s) + 120))
    while :; do
        # shellcheck disable=SC2016 # the machine's shell expands it
        said=$(lenovo "for p in $(setting lenovo system-programs | tr '\n' ' '); do"'
                [ -x "/run/current-system/sw/bin/$p" ] || echo "no $p"
            done
            for u in '"$(setting lenovo system-units | tr '\n' ' ')"'; do
                systemctl is-active --quiet "$u" || echo "$u is $(systemctl is-active "$u")"
            done
            echo answered') || said=
        [ "$said" != answered ] || return 0
        [ "$(date +%s)" -lt "$sh_end" ] ||
            fail system "$1: the system lacks what the release selects: $(printf '%s' "${said:-no answer}" |
                grep -vx answered | tr '\n' ' ')"
        sleep 5
    done
}

# collect_system: on the machine, which runs the system that the release has
# just proved, expire the generations that nothing selects and collect what
# only they needed, and keep what nixstage.sh said of it, with the blocks and
# inodes it recovered, in STATE/nixcollect.log. Nothing of the release depends
# on it, so a failure is only said.
collect_system()
{
    [ -n "$spec" ] ||
        spec=$(sed -n 's|^system done .* runs from \([^:]*\):/nixos/root\.ext2, native run .*|\1|p' "$state/record" |
            tail -n 1)
    if stage_sh collect > "$state/nixcollect.log" 2>&1; then
        cat "$state/nixcollect.log" >> "$state/log"
        mark collect "$(tail -n 1 "$state/nixcollect.log" | sed 's/^nixstage: //')"
    else
        say "system: the old generations were not collected: $(tail -n 1 "$state/nixcollect.log")"
    fi
}

# install_system: put the new system on the machine's data partition beside
# the GNU root, which has been proved and committed, or from recovery beside
# the demo, boot it once as a trial, run the native cases that `lenovo
# system-cases` names there, have it commit itself and prove it by an ordinary
# reboot, as the header says.
install_system()
{
    step=system
    top=$(cat "$files/nixos.system")
    words=$(setting lenovo system-cases | tr '\n' ' ')
    target=$(setting lenovo system-target)
    nslot=candidate
    { [ -n "$words" ] && [ -n "$target" ]; } ||
        fail system "tools/flow/machines names no lenovo system-cases or no lenovo system-target"
    first=''
    if [ -n "$beside" ]; then
        beside_recovery system
        beside_slot system
        # Before the stage, so that a cut during it starts the demo, or the
        # previous kernel.
        lenovo 'bootctl env saved_entry fallback' > /dev/null ||
            fail system "the fallback could not be made the saved default"
        found=$(stage_sh mount 2>&1) || fail system "$found"
        ! old_left || old_drop || fail system "$(tail -n 1 "$state/oldroot.log")"
        in_slot="the demo's kernel"
        ! one_image || in_slot=$before
        say "system: the machine runs recovery, $in_slot in the fallback slot; installing $top"
    else
        gnu_root
        [ -n "$stands_gnu" ] || fail system "before the install"
        slot_holds || fail system "the fallback slot does not hold the build's kernel"
        say "system: the fallback slot holds the kernel and is the default; installing $top"
        first=$(setting lenovo system-first)
    fi
    if [ -n "$first" ]; then
        say "system: running first: $first"
        ( cd "$state/wt" && RACH2_MACHINE_ADDRESS=$address exec sh -c "$first" ) \
            > "$state/first.log" 2>&1 < /dev/null ||
            fail system "the command of lenovo system-first failed: $(tail -n 1 "$state/first.log")"
        gnu_root
        [ -n "$stands_gnu" ] || fail system "after the command of lenovo system-first"
        say "system: the command of lenovo system-first passed"
    fi

    found=$(stage_sh spec 2>&1) || fail system "$found"
    spec=$found
    ON_DATA="data_spec='$spec'
$ON_DATA"
    send_closure
    for f in nixos.closure nixos.registration nixos-root.ext2.gz; do
        send "$files/$f" "/data/nixos/stage/$(echo "$f" | sed 's/^nixos[.-]//')" "$ON_DATA"
    done
    stage_sh stage "$top" > "$state/nixstage.log" 2>&1 ||
        fail system "$(grep '^nixstage: ' "$state/nixstage.log" | tail -n 1)"
    cat "$state/nixstage.log" >> "$state/log"
    armed="bootctl image $spec:/nixos/root.ext2"
    ! grep -qx 'nixstage: candidate' "$state/nixstage.log" || armed="$armed && bootctl generation candidate"
    if [ -n "$beside" ]; then
        # The image is named before the kernel arms its trial, so that the new
        # kernel never starts the demo's root.
        send "$files/../rach2/kernel" /dev/shm/kernel
        armed="bootctl env saved_entry fallback && $armed && bootctl kernel /dev/shm/kernel"
    fi
    lenovo "$armed && bootctl trial candidate" > "$state/nixarm.log" 2>&1 ||
        fail system "the trial could not be armed: $(tr '\n' ' ' < "$state/nixarm.log")"

    reboot_into system
    system_up "the trial boot"
    lenovo "$ON_DATA" 2> "$state/nixstage.log" ||
        fail system "the trial boot: $(tail -n 1 "$state/nixstage.log")"
    say "system: the trial boot passed its checks"
    if [ -n "$(setting lenovo system-tools)" ]; then
        tools=$(cat "$files/nixos.checks")
        lenovo "nix-store --add-root /run/rach2-checks --realise '$tools'" > /dev/null 2> "$state/nixstage.log" ||
            fail system "the trial boot: the checks' programs could not be linked at /run/rach2-checks: $(tail -n 1 "$state/nixstage.log")"
        say "system: the checks' programs $tools are at /run/rach2-checks"
    fi
    if [ -n "$untested" ]; then
        say "system: the native cases and the workloads are not run"
    else
        native_stage
        id=milestone$milestone-$(echo "$sha" | cut -c 1-12)-system-$(date -u '+%m%d-%H%M%S')
        native_run || fail system "the native cases' run $id failed: $(
            c=''
            for f in "$state/$id"/collection-*.out; do [ ! -f "$f" ] || c=$f; done
            # shellcheck disable=SC2086 # the cases are words
            lenovo_failed "$c" $words | tr '\n' ' ')"
        say "system: the native cases passed in the run $id"
        workloads=$(setting lenovo system-checks)
        for c in $workloads; do
            check_sh "$c" > "$state/nixcheck.log" 2>&1 ||
                fail system "the workload $c failed: $(tail -n 1 "$state/nixcheck.log")"
            cat "$state/nixcheck.log" >> "$state/log"
        done
        [ -z "$workloads" ] || say "system: the workloads passed: $workloads"
    fi

    # From the commit on, somebody may work on the system, whatever becomes of
    # this release, so its image is no longer one that a release may replace.
    stage_sh keep > "$state/nixstage.log" 2>&1 ||
        fail system "$(tail -n 1 "$state/nixstage.log")"
    # shellcheck disable=SC2016 # the machine's shell expands it
    lenovo "b=$BOOTCTL"'; $b booted && $b commit' > "$state/nixcommit.log" 2>&1
    grep -q '^bootctl: committed:' "$state/nixcommit.log" ||
        fail system "the new system could not commit itself: $(tr '\n' ' ' < "$state/nixcommit.log")"
    write_release "system $top"
    say "system: the new system is committed"

    reboot_into system
    system_up "the reboot after the commit"
    [ "$(lenovo 'cat /etc/rach2/release')" = "$want" ] ||
        fail system "the new system lost its /etc/rach2/release over a reboot"
    stage_sh accept > "$state/nixstage.log" 2>&1 ||
        fail system "$(tail -n 1 "$state/nixstage.log")"
    [ -z "$beside" ] || beside_slot system
    mark system "$top runs from $spec:/nixos/root.ext2, native run $id${beside:+, ${before:-the kernel of the demo} still in the fallback slot}"
}

# open_query N: write the numbers of milestone N's open issues, not pull
# requests, to $state/open, afresh at each try, since net keeps no output of
# a failed one.
open_query()
{
    gh api --paginate "repos/$REPO/issues?milestone=$1&state=open&per_page=100" \
        --jq '.[] | select(.pull_request == null) | .number' > "$state/open"
}

# open_issues N: print the open issues of milestone N, as `#A #B`, but for
# the release's own cards, which the close passes after it; fail when they
# cannot be read, or when what came back is not a list of numbers.
open_issues()
{
    net open_query "$1" || return 1
    o=$(cat "$state/open") && rm -f "$state/open" || return 1
    ! printf '%s\n' "$o" | grep -qv '^[0-9]*$' || return 1
    for i in $o; do
        grep -q "^card [a-z]* $i\$" "$state/record" || echo "$i"
    done | sort -n | sed 's/^/#/' | tr '\n' ' ' | sed 's/ $//'
}

# close: move master to SHA, close milestone M and each milestone of the
# record's `also` lines that has no open issue, and archive their cards. A
# milestone with an open issue stays open, and `kept` names it with its open
# issues for the last line; the task that closes its last issue closes it.
close()
{
    net git -C "$repo" fetch -q origin || later "the fetch failed"
    if [ "$(git -C "$repo" rev-parse refs/remotes/origin/master)" != "$sha" ]; then
        net git -C "$repo" push origin "$sha:refs/heads/master" ||
            later "the push of $sha to master failed"
    fi
    names='' kept=''
    for n in $milestone $(sed -n 's/^also //p' "$state/record"); do
        open=$(open_issues "$n") || later "the open issues of milestone $n could not be read"
        if [ -n "$open" ]; then
            kept="$kept${kept:+; }milestone $n stays open for $open"
            continue
        fi
        net gh api -X PATCH "repos/$REPO/milestones/$n" -f state=closed > /dev/null ||
            later "milestone $n could not be closed"
        names="$names${names:+ and }$n"
    done
    case $names in
        '') closed="no milestone is closed" ;;
        *' and '*) closed="milestones $names are closed" ;;
        *) closed="milestone $names is closed" ;;
    esac
    report close pass "Master is at $sha, and $closed${kept:+; $kept}."
    report release pass "Released $sha on every machine${untested:+, without its tests, which were not run}${beside:+, $(if one_image; then echo "with the new system alone on the Lenovo, which has no GNU root$(left_case)"; else echo "but the GNU root, its install and its native cases on the Lenovo were left out beside the demo"; fi)}."
    for n in $milestone $(sed -n 's/^also //p' "$state/record"); do
        net sh "$repo/tools/flow/board.sh" archive "$n" > /dev/null ||
            later "board.sh archive $n failed"
    done
}

main()
{
    state=
    lenovo_mine=
    listening=
    stands='' stands_gnu=''
    beside='' left='' before=''
    macrun=
    rerun=
    prepare=
    restart=
    detached=
    also=
    only=
    skip=
    byhand=
    installonly=
    untested=
    while getopts a:c:f:im:noprs:w:x: o; do
        case $o in
            a) restart=$OPTARG ;;
            c)
                case $OPTARG in
                    ''|*[!0-9]*) echo "$USAGE" >&2; exit 2 ;;
                esac
                also="$also $OPTARG" ;;
            f)
                case $OPTARG in
                    ''|*'
'*) echo "release.sh: -f takes one line that names the run" >&2; exit 2 ;;
                esac
                byhand=$OPTARG ;;
            i) installonly=1 ;;
            m) macrun=$OPTARG ;;
            n) untested=1 ;;
            o) only=1 ;;
            p) prepare=1 ;;
            r) rerun=1 ;;
            s) state=$OPTARG ;;
            w) detached=$OPTARG ;;
            x)
                case $OPTARG in
                    mac|windows) skip="$skip $OPTARG" ;;
                    *) echo "release.sh: -x takes mac or windows, not '$OPTARG'" >&2; exit 2 ;;
                esac ;;
            *) echo "$USAGE" >&2; exit 2 ;;
        esac
    done
    shift $((OPTIND - 1))
    if [ $# -ne 2 ] || { [ -n "$prepare" ] && [ -n "$rerun$also$byhand" ]; } ||
        { [ -n "$installonly" ] && { [ -n "$prepare$restart$also" ] || [ -z "$byhand" ]; }; } ||
        { [ -n "$untested" ] && { [ -n "$prepare$restart$installonly" ] || [ -z "$byhand" ]; }; } ||
        { [ -n "$restart" ] && [ -n "$prepare$rerun$macrun$detached$also$only$skip$byhand" ]; }; then
        echo "$USAGE" >&2
        exit 2
    fi
    milestone=$1 sha=$2
    case $milestone in
        ''|*[!0-9]*) echo "$USAGE" >&2; exit 2 ;;
    esac
    case $sha in
        *[!0-9a-f]*) refuse "'$sha' is not a commit's whole hash" ;;
    esac
    [ "${#sha}" -eq 40 ] || refuse "'$sha' is not a commit's whole hash"
    repo=$(cd "$(dirname "$0")/../.." && pwd)
    [ -n "$state" ] ||
        state=$(cd "$repo" && cd "$(git rev-parse --git-common-dir)/.." && pwd)/build/flow/release ||
        exit 1
    address=${RACH2_MACHINE_ADDRESS:-192.168.0.106}
    mac=${RACH2_MACHINE_MAC:-28:d2:44:7e:e0:af}
    serial=${RACH2_MACHINE_SERIAL:-S6P2NX0T381638Z}
    mkdir -p "$state"
    state=$(cd "$state" && pwd)
    log=$state/log
    [ -z "$prepare" ] || { mkdir -p "$state/prepare"; log=$state/prepare/log; }
    files=$state/wt/$ARCH_DIR/images
    macdir=$repo/build/machines/mac
    tree=$macdir/tree site=$macdir/site runs=$macdir/runs
    if [ -n "$macrun" ]; then
        mac_run "$macrun"
        exit 0
    fi
    [ -f "$repo/tools/flow/machines" ] || refuse "$repo/tools/flow/machines is missing"
    if [ -n "$restart" ]; then
        restart "$restart"
        exit 0
    fi
    [ "$(setting release full)" != wsl ] || only=1
    if has lenovo; then
        beside=$(setting lenovo beside)
        case $beside in
            '') ;;
            previous) before="the previous kernel" ;;
            *[!0-9a-f]*) refuse "lenovo beside in tools/flow/machines names no SHA-256: '$beside'" ;;
            *) [ "${#beside}" -eq 64 ] || refuse "lenovo beside in tools/flow/machines names no SHA-256: '$beside'" ;;
        esac
        left="the release leaves partition 3 and the fallback slot to the demo, whose kernel is $beside, as lenovo beside in tools/flow/machines says"
        ! one_image ||
            left="the machine has no GNU root, and both of its kernel slots start the new system, as lenovo beside in tools/flow/machines says"
    fi
    wprep='' wobs='' wholding='' wbeat='' wgiven=''
    if [ -n "$detached" ]; then
        branch=$(sed -n 's/^branch //p' "$state/record")
        wgiven=$detached wid=$detached
        trap windows_stop EXIT
        trap 'windows_stop; trap - EXIT TERM; kill -TERM $$' TERM
        windows
        exit 0
    fi
    if [ -z "${RACH2_RELEASE_HELD-}" ]; then
        exec 9>> "$state/lock"
        perl -MFcntl=:flock -e 'open(L, ">&=9") && flock(L, LOCK_EX | LOCK_NB) or exit 1' ||
            later "another release runs"
        # The release goes on as the child of a hold.pl in a run directory
        # of its own, made new, which STATE/run names before the start; the
        # hold.pl sends it TERM once that directory's stop exists, as stop.sh
        # -r asks, and KILL an hour later. Both keep the lock on descriptor 9.
        # The run directories of runs and jobs that have ended go first; one
        # that is lost, or runs and is neither the Windows run of -a nor the
        # Mac's run, keeps the release from starting. The flat STATE/jobs of
        # releases before jobs nested under their runs goes once it is empty.
        rl_left=$(held_clear) ||
            later "a run may still run; a person checks what stop.sh lists: $(printf '%s\n' "$rl_left" | tr '\n' ' ')"
        rmdir "$state/jobs" 2> /dev/null
        rl_dir=$state/held/release-$(stamp)
        { mkdir -p "$state/held" && mkdir "$rl_dir"; } || later "$rl_dir cannot be made"
        { echo "$rl_dir" > "$state/run.new" && mv "$state/run.new" "$state/run"; } ||
            later "$state/run cannot be written"
        RACH2_RELEASE_HELD=1
        export RACH2_RELEASE_HELD
        rl_also=
        for n in $also; do
            rl_also="$rl_also -c $n"
        done
        for m in $skip; do
            rl_also="$rl_also -x $m"
        done
        # shellcheck disable=SC2086 # the flags are a word each
        exec perl "$repo/tools/flow/hold.pl" run -k 3600 "$rl_dir" sh "$repo/tools/flow/release.sh" \
            ${rerun:+-r} ${only:+-o} ${prepare:+-p} ${installonly:+-i} ${untested:+-n} $rl_also ${byhand:+-f "$byhand"} \
            -s "$state" "$milestone" "$sha"
    fi
    unset RACH2_RELEASE_HELD
    key=$(sh "$repo/tools/flow/machine_key.sh" 2>&1) || refuse "$key"
    owner=$(sh "$repo/tools/flow/machine_key.sh" -p 2>&1) || refuse "$owner"
    [ -z "$prepare" ] || prepare_all

    if [ -f "$state/record" ] && grep -q '^closing ' "$state/record" &&
        ! grep -q '^closed \|^failed ' "$state/record"; then
        milestone=$(sed -n 's/^milestone //p' "$state/record")
        sha=$(sed -n 's/^sha //p' "$state/record")
        rerun=
        say "milestone $milestone: its release of $sha began to close and has not finished; finishing it"
    fi
    old=
    if [ -f "$state/record" ] && { ! grep -qx "milestone $milestone" "$state/record" ||
        ! grep -qx "sha $sha" "$state/record" || grep -q '^failed \|^closed ' "$state/record"; }; then
        if grep -q '^install started ' "$state/record" &&
            ! grep -q '^install done ' "$state/record"; then
            say "the record has an installer that was started and whose success no release saw; check the machine's root by hand, then delete the record's \`install started\` line"
            exit 1
        fi
        old=$(sed -n 's/^milestone //p' "$state/record")-$(sed -n 's/^sha //p' "$state/record" | cut -c 1-8)
    fi
    if [ -n "$old" ] || [ ! -f "$state/record" ]; then
        if [ -n "$rerun" ] && { [ -z "$old" ] || ! grep -qx "milestone $milestone" "$state/record"; }; then
            refuse "-r: the record has no earlier release of milestone $milestone"
        fi
        check
        kept=''
        record_lock
        [ -z "$rerun" ] || kept=$(again)
        {
            printf 'milestone %s\nsha %s\nbranch %s\nchosen %s\n' "$milestone" "$sha" "$branch" \
                "$(date -u '+%FT%TZ')"
            for n in $also; do printf 'also %s\n' "$n"; done
            [ -z "$only" ] || echo 'only wsl lenovo'
            for m in $skip; do printf 'skip %s\n' "$m"; done
            [ -z "$kept" ] || printf '%s\n' "$kept"
            [ -z "$old" ] || ! grep -qx "milestone $milestone" "$state/record" ||
                grep -q '^closed ' "$state/record" || grep '^card ' "$state/record"
            [ -z "$old" ] || grep -q '^closed ' "$state/record" ||
                grep '^touched ' "$state/record" | tail -n 1
            [ -z "$old" ] || grep -q '^closed ' "$state/record" ||
                grep '^before image ' "$state/record" | tail -n 1
            [ -z "$old" ] || grep -q '^closed ' "$state/record" ||
                grep '^before fallback ' "$state/record" | tail -n 1
            [ -z "$old" ] || ! old_left || grep '^oldroot put ' "$state/record" | tail -n 1
        } > "$state/record.new"
        [ -z "$old" ] || cp "$state/record" "$state/$old-$(date -u '+%m%d-%H%M%S')" ||
            later "the old record could not be kept"
        mv "$state/record.new" "$state/record"
        record_unlock
        windows_halt
        cards
        again=$(sed -n 's/^again //p' "$state/record" | awk '{ printf "%s%s", (NR > 1 ? "; " : ""), $0 }')
        say "milestone $milestone: releasing $sha${again:+, running again only $again}"
    fi
    sha=$(sed -n 's/^sha //p' "$state/record")
    branch=$(sed -n 's/^branch //p' "$state/record")
    chosen=$(sed -n 's/^chosen //p' "$state/record")

    if has mac && ! done_ mac && ! failed_ mac && [ -z "$(latest mac)" ]; then
        mac_start
    fi
    if has windows && ! done_ windows && ! failed_ windows && ! windows_detached; then
        windows_start
    fi
    done_ full || failed_ full || full
    if has windows && ! done_ windows && ! failed_ windows && ! windows_detached; then
        windows
    fi
    if ! runs_failed && ! done_ accept; then
        enter_lenovo
        preflight
    fi
    if ! runs_failed && ! done_ build; then
        ssh -o BatchMode=yes -o ConnectTimeout=10 testing true 2> /dev/null ||
            later "the testing host does not answer"
        build
    fi
    if has mac && ! done_ mac && ! failed_ mac; then
        mac_wait
    fi
    if has windows && windows_detached; then
        windows_wait
    fi
    ! runs_failed || tests_failed
    enter_lenovo
    cd "$state/wt" || fail build "no worktree"
    if ! done_ keptcopy && ! done_ install && ! done_ system &&
        ! grep -q '^install started ' "$state/record"; then
        kept_files
    fi
    listen

    if [ -n "$beside" ] && on_gnu && ! done_ lenovo; then
        # A release started again may find the image's one start answering.
        done_ trial || { done_ recovery && where && [ "$now" = "system trialroot" ]; } ||
            { beside_start; old_start; }
    elif [ -n "$beside" ]; then
        done_ system || beside_start
    elif ! done_ install; then
        step=recovery
        where || fail recovery "the machine answered as another machine"
        case $now in
            recovery) ;;
            system*)
                ! grep -q '^install started ' "$state/record" ||
                    fail install "the machine runs $now after the installer was started, so a reboot came before the release saw its result; check the root by hand"
                note "touched $(date -u '+%FT%TZ')"
                # A reset just after the slots were moved leaves the old root,
                # whose bootctl cannot walk the larger slots; the build's can.
                if ! lenovo "$BOOTCTL trial recovery" > /dev/null; then
                    send "$files/../utils/sbin/bootctl" /dev/shm/bootctl
                    lenovo 'chmod 755 /dev/shm/bootctl && /dev/shm/bootctl trial recovery' > /dev/null ||
                        fail recovery "a trial of recovery could not be armed"
                fi
                reboot_into recovery ;;
            *) later "the machine does not answer" ;;
        esac
        done_ recovery || recovery
        install
    fi

    if { [ -z "$beside" ] || { on_gnu && ! done_ lenovo; }; } && ! done_ trial; then
        step=trial
        gslot=$(gnu_slot)
        where || fail trial "the machine answered as another machine"
        case $now in
            recovery) reboot_into system ;;
            "system $gslot") ;;
            *) fail trial "the machine runs ${now:-nothing that answers} after the install" ;;
        esac
        where || fail trial "the machine answered as another machine"
        if ! printf '%s\n' "$cmdline" | tr ' ' '\n' | grep -qx "rach2\\.slot=$gslot" ||
            ! printf '%s\n' "$cmdline" | tr ' ' '\n' | grep -qx 'rach2\.console=term'; then
            fail trial "the trial boot's command line lacks rach2.slot=$gslot or rach2.console=term: ${cmdline:-none read}"
        fi
        if i915 && ! printf '%s\n' "$cmdline" | tr ' ' '\n' | grep -qx 'rach2\.i915'; then
            fail trial "the trial boot's command line lacks rach2.i915: ${cmdline:-none read}"
        fi
        for w in $(setting lenovo boot) rach2.desktop=console "$(netconsole_word)*"; do
            # shellcheck disable=SC2254 # the netconsole word is a pattern
            case " $cmdline " in
                *\ $w\ *) ;;
                *) fail trial "the trial boot's command line lacks $w: ${cmdline:-none read}" ;;
            esac
        done
        RACH2_MEASURE_SLOT=$gslot RACH2_MEASURE_KERNEL=$files/../rach2/kernel \
            sh tools/dev/machine_identity.sh "$state/identity" ssh -i "$key" \
            -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
            -o StrictHostKeyChecking=no "root@$address" > /dev/null 2>&1 ||
            fail trial "the machine does not run the new kernel from the candidate slot: $(tail -n 3 "$state/identity" | tr '\n' ' ')"
        # The boot must leave the panel to term's login, lit and with the
        # keyboard, and start no desktop session.
        lenovo 'sh -s' < tests/graphics/bootscreen.sh > "$state/bootscreen.log" 2>&1 || :
        grep -qx 'bootscreen: result: pass' "$state/bootscreen.log" ||
            fail trial "the trial boot's screen is not term's lit login: $(grep '^bootscreen: ' "$state/bootscreen.log" | awk '{ printf "%s%s", (NR > 1 ? "; " : ""), $0 }')"
        mark trial "the new kernel runs from the candidate slot with term's lit login as its console"
    fi

    # Acceptance reads the boot's own records out of /dev/bootlog, a ring
    # that the native cases' messages overwrite, so it runs before them.
    if on_gnu && ! done_ accept && ! { one_image && done_ lenovo; }; then
        step=accept
        if one_image; then
            where || fail accept "the machine answered as another machine"
            [ -n "$now" ] || later "the machine does not answer"
            [ "$now" = "system trialroot" ] || fail accept "the machine runs $now, not the GNU root's image"
        fi
        mkdir -p build/images
        make krffs > "$state/krffs.log" 2>&1 || later "the host KRFFS tools did not build"
        RACH2_ACCEPT_KEY=$key sh tests/system/accept/metal_accept.sh "$address" > "$state/accept.log" 2>&1 ||
            fail accept "metal_accept.sh failed: $(grep -i 'fail' "$state/accept.log" | tail -n 3 | tr '\n' ' ')"
        mark accept "metal-accept: PASS"
    fi

    if on_gnu && has lenovo && ! done_ lenovo; then
        where || fail lenovo "the machine answered as another machine"
        [ -n "$now" ] || later "the machine does not answer"
        [ "$now" = "system $(gnu_slot)" ] || fail lenovo "the machine runs $now, not the trial boot"
        failed_ lenovo || lenovo_run
        ! failed_ lenovo || tests_failed
    fi

    if [ -z "$beside" ] && ! done_ commit; then
        step=commit
        screen_back || fail commit "the console's term could not be restored"
        if ! lenovo 'sh -s -- -l' < tests/graphics/bootscreen.sh > "$state/finalscreen.log" 2>&1; then
            fail commit "the console's login did not return: $(tail -n 1 "$state/finalscreen.log")"
        fi
        drop_accounts
        lenovo 'bootctl commit' > "$state/commit.log" 2>&1
        grep -q '^bootctl: committed:' "$state/commit.log" ||
            fail commit "bootctl commit: $(tr '\n' ' ' < "$state/commit.log")"
        lenovo 'bootctl fallback' > "$state/fallback.log" 2>&1
        grep -q '^bootctl: fallback: .* read back' "$state/fallback.log" ||
            fail commit "bootctl fallback: $(tr '\n' ' ' < "$state/fallback.log")"
        where || fail commit "the machine answered as another machine"
        [ -n "$now" ] || later "the machine does not answer"
        boot_words
        lenovo "sh -s /dev/disk${disk}p1 '$bwords'" < "$state/wt/tools/flow/bootwords.sh" \
            > "$state/desktopwords.log" 2>&1 ||
            fail commit "the root's lines kept rach2.desktop=console: $(tr '\n' ' ' < "$state/desktopwords.log")"
        cat "$state/desktopwords.log" >> "$state/log"
        mark commit "committed and copied to the fallback slot"
    fi

    if [ -z "$beside" ] && ! done_ record; then
        step=record
        # A machine whose steps were kept may run either slot's GNU root, or
        # the new system when the last release could not bring it back.
        if grep -q '^kept ' "$state/record"; then
            gnu_root
            [ -n "$stands_gnu" ] || fail record "$stands"
        fi
        where || fail record "the machine answered as another machine"
        [ -n "$now" ] || later "the machine does not answer"
        [ "$now" = "system candidate" ] || grep -q '^kept ' "$state/record" ||
            fail record "the machine runs $now, not the committed candidate"
        write_release
        mark record "/etc/rach2/release names $sha"
    fi

    ! new_system || done_ system || install_system
    ! new_system || done_ collect || collect_system

    free_lenovo
    if [ -n "$installonly" ]; then
        grep -q '^installed ' "$state/record" || note "installed $(date -u '+%FT%TZ')"
        finish "installed $sha; master and milestone $milestone are unchanged"
        return 0
    fi
    grep -q '^closing ' "$state/record" || note "closing $(date -u '+%FT%TZ')"
    close
    note "closed $(date -u '+%FT%TZ')"
    old=$milestone-$(echo "$sha" | cut -c 1-8)-$(date -u '+%m%d-%H%M%S')
    mv "$state/record" "$state/$old"
    [ ! -f "$state/netconsole.log" ] || mv "$state/netconsole.log" "$state/$old.netconsole"
    if ! cp "$files/release.sha256" "$state/$old.sha256"; then
        say "the digests could not be copied, so the worktree $state/wt stays"
    else
        cd "$repo" && wt_drop "$state/wt"
    fi
    [ ! -f "$state/nixcollect.log" ] || sed 's/^/lenovo: /' "$state/nixcollect.log" > "$state/$old.sweep"
    rm -f "$state/nixcollect.log"
    (cd "$repo" && sh tools/flow/sweep.sh) >> "$state/$old.sweep" 2>&1 ||
        say "the sweep failed; $state/$old.sweep has its output"
    finish "passed $sha${kept:+; $kept}${beside:+; $(if one_image; then echo "the Lenovo has no GNU root$(left_case)"; else echo "the GNU root was left out beside the demo"; fi)}"
}

main "$@"
