# The package manager

The installed system's packages come from Nix's daemon, which keeps one store under `/nix` for every account and installs into it from the package cache on the Mac and from NixOS's. Each account installs, updates, returns and removes its own programs in its own profile, without root's password, and never sees another account's profile change. Root collects what nobody uses. This directory has the daemon's settings, [../space](../space/default.nix) the command that refuses an installation or an update which would not fit, and [tests/system/nix](../../tests/system/nix/check.py) the cases that run them on Rach2.

## Use

[packages(7)](../../man/man7/packages.7) has the steps for a user and for root: installing from the catalogue the system was built from or from another, updating, going back, removing, installing within the space with [rach2-profile(1)](../../man/man1/rach2-profile.1), collecting, building, and what to do after an install was cut short. In short:

```sh
nix profile add nixpkgs#geany      # install, into this account's profile
nix profile upgrade geany          # to the version the catalogue has now
nix profile rollback               # back to the profile before
nix profile remove geany
rach2-profile add nixpkgs#sage     # install only if it fits
rach2-profile upgrade --all        # update only if it fits
nix-collect-garbage                # as root: what no profile and no program uses
```

The cache's own steps, filling and publishing, are in [../cache](../cache/Readme.md).

## Results

On 16 December 2026, in QEMU under KVM on the testing host, every case of `tests/system/nix` passed: two accounts installing one package at once, which was fetched once; an update, a restart of the machine, a rollback and a removal in one account that left the other's program alone; a restart of the daemon while both fetched the same package, which went on; an install stopped in the middle of an archive by the end of the daemon's process and by Ctrl-C; collections by an account and by root that kept what five running programs used in five ways and the running system; a collection while an install fetched; the sandbox with one ID and with a range; a C program built by the standard environment; refusals of a system account, of an unsigned path and of settings only root may change; and an install refused for space with nothing downloaded.

## Interfaces

The settings are `nix.settings` of [default.nix](default.nix), which [../system/module.nix](../system/module.nix) imports, so that the reference has them too:

| Setting | Value | What it gives |
|---|---|---|
| `allowed-users` | `root @users @wheel` | the accounts whose connections the daemon takes |
| `trusted-users` | `root` | the one account that may change the daemon's settings, name other caches or add unsigned paths |
| `sandbox`, `sandbox-fallback` | `true`, `false` | a build runs in its sandbox or fails |
| `auto-allocate-uids`, `use-cgroups` | `true` | IDs and a control group of its own for each build |
| `extra-system-features` | `uid-range` | builds that ask for 65,536 IDs |
| `experimental-features` | `nix-command flakes auto-allocate-uids cgroups` | the `nix` command and flakes, and the two above |
| `auto-optimise-store` | `false` | [Deduplication](#deduplication) |

`nixpkgs.flake.source` is the nixpkgs the system was built from, in the store: the registry's `nixpkgs` and `NIX_PATH`'s `<nixpkgs>` name it, so that `nixpkgs#geany` is evaluated without a download and gives the system's own versions. [../cache/client.nix](../cache/client.nix) gives the caches' keys and timeouts, and `/etc/nix/cache.conf` the Mac's address where the machine has one.

`nix-daemon.service` has `Delegate=yes`, so that the daemon makes a control group for each build in its own part of the tree.

## Design

### Who may ask

The daemon reads the uid of each connection from its socket, as the kernel gives it with `SO_PEERCRED`, and refuses an account that `allowed-users` does not name: the system accounts, such as the login window's or a service's, cannot reach it. A person's account is not trusted: the daemon ignores a setting it passes that only root may change, such as `sandbox`, `substituters` or `require-sigs`, and says so. It installs only paths that a key of `trusted-public-keys` signed, NixOS's or the project's, or that it builds itself.

### Builds

A build runs in a sandbox or not at all. `sandbox-fallback = false` makes a kernel that refused the sandbox fail the build, where Nix would otherwise build without one, and a derivation that asks for none, by `__noChroot`, is refused. Nix's `max-jobs = 0` would not have been enough: a derivation with `preferLocalBuild` is built on the machine whatever `max-jobs` says, and such derivations are common, such as each file that `writeText` makes. Local builds were left off until the sandbox passed on Rach2, and are on now, as NixOS has them.

The daemon builds as a child of its own, in new namespaces of every kind but the cgroup's, which `use-cgroups` adds. Its trace on Linux is in [traces.md](../../dev-log/92-apps/traces.md#the-nix-daemons-sandbox). On Rach2 a build:

* is process 1 of its namespace, as uid 1000 and gid 100 mapped to one ID of the daemon's range from 872,415,232, with `setgroups` denied; or, asking for `uid-range`, root with 65,536 IDs mapped and `setgroups` allowed, and a sysfs of its own;
* sees its inputs, its build directory at `/build`, a new proc, a tmpfs at `/dev/shm`, a few devices and `/bin/sh`, and none of `/home`, `/run`, `/var` or the daemon's socket;
* has `lo` alone, and reaches no other machine;
* writes its output to a terminal of the daemon's and opens terminals of its own in a devpts of its own;
* runs in a control group of its own, which is `/` in its view, and leaves nothing: the daemon ends its processes, removes its mounts and its directory, and the group goes with them.

The IDs are no account's, and no two builds share one, so a build cannot signal or read another, or a person's processes.

### The catalogue

A user's `nix profile add nixpkgs#geany` takes nixpkgs from the system's registry, which names the store path the system was built from. The system's closure holds that path, so a user installs from the same versions as the system without fetching the catalogue, and a new generation brings a new catalogue with it. A registry an account adds for itself, such as an older revision from GitHub, comes first for that account.

### Collection

Nix's collector keeps every path that a root reaches: the profiles' generations, the system's, the records of [the installed system's generations](../Readme.md#generations) and the links `nix-build` leaves. Root's collector also reads, for every process, the links `/proc/PID/exe` and `/proc/PID/cwd`, the targets of `/proc/PID/fd`, and the store paths named in `/proc/PID/maps` and `/proc/PID/environ`, and keeps those as roots for the time of the collection. So a program that runs, the libraries it mapped, the files it holds open, the paths in its environment and its directory stay, though no profile names them any more, and go at a collection after it has ended. A path being fetched or built is a temporary root of the client that asked, and the collector neither takes it nor waits for it.

A collection by an account other than root goes through the daemon, which reads `/proc` itself, so it keeps the same.

### Space

[rach2-profile(1)](../../man/man1/rach2-profile.1) has Nix name the store paths of what it is to install, without fetching them, and runs [space.sh](../../tools/nix/space.sh) on them with the caches the system names. That script adds up what the paths not yet installed take unpacked, from each cache's listing of their files, and refuses an installation that would leave the volume less than its reserve, before anything is downloaded. The paths that were counted are then fetched by name, under a lock, so that two installs do not count the same space, and `nix profile` changes the profile with no cache and no builder to ask. Nix evaluates the installable again at that point, so a file or a registry that changed in between would otherwise bring in a package nobody counted; now the change fails, and what it wants is counted in its turn. An update takes the same way, with the installables that the profile's elements came from.

`rach2-profile system`, for root, evaluates `/etc/nixos/system.nix` once, counts what Nix says it would fetch for it, builds it, checks the reserve again, since what is built here has no size beforehand, and gives the result to `nixos-rebuild`.

### Timeouts

[client.nix](../cache/client.nix) gives up on a connection after 5 s and on a transfer after 30 s of silence, and Nix then asks the next cache. NixOS's own five minutes left a user's `nix profile upgrade` waiting with nothing on the screen.

### Deduplication

`auto-optimise-store` stays off. It keeps a link to each file of the store in one directory, over 100,000 entries, and ext2 reads a directory from its start.

### A stop of the machine

Nix syncs each path it adds, every file and then every directory, before its database records the path valid (`fsync-store-paths`). ext2 has no journal, blocks of different files that no sync has written reach the disk in no promised order ([ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md#the-order-of-writing-back)), and the database commits to its write-ahead log without a sync (`synchronous = normal`). Without the setting, a power cut during a fetch left `system-path` recorded valid with 134 entries of its last directories missing, and `nix-store --verify-path` called it modified. Nix can sync no symbolic link, and needs to sync none: a directory's fsync on ext2 writes the directory with every inode it names, a link's target too, and the new directories above it, and flushes the disk.

## Limits

* `rach2-profile` knows the size of a package that a cache has. One that would be built on the machine is refused with the path that no cache has; install it with `nix profile add`, after `df -h /nix`.
* `nix profile` and `nixos-rebuild` run by themselves check no space, and neither do pip, `docker pull` and `docker build`.
* The first evaluation of `nixpkgs` writes into the store the derivations of the package and of the whole bootstrap of the standard environment, some 780 files, each with a lock file made and removed beside it in `/nix/store`. The first `nix eval nixpkgs#hello.outPath` took 33 s under KVM, the second 5 s, and a second account's first 7 s.
* The private part of the Mac's cache needs `/etc/nix/netrc`, which only root reads, so `rach2-profile` run by an account cannot count a vendor's program; the system's configuration installs those.
* `auto-allocate-uids` and `cgroups` are experimental features of Nix 2.35.
* The GNU root has no Nix of its own.

## Tests

`ARCH=x86_64 tests/run nix-packages` runs every case of [tests/system/nix/check.py](../../tests/system/nix/check.py), the cases of [`host.nix-packages.json`](../../tests/cases/host.nix-packages.json); `make ARCH=x86_64 nix-packages-check` runs them by hand, and `NIX_CASES=sandbox` one. Its preparation builds the system of [default.nix](../../tests/system/nix/default.nix), the console's with these settings, the account `second` beside `test`, two catalogues of one program at two versions, and the sandbox's probes; and a cache of the packages the cases install, signed with a key made for it, and another with an unsigned path, all in `build/nix/packages`. `check.py --list` names the cases; `outer` boots nothing and judges the testing host's own disk, `/mnt/d` or the volume `RACH2_OUTER` names. Under KVM on the testing host the eleven took 21 minutes together.
