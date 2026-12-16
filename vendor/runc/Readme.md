# runc

runc is the reference runtime of the Open Container Initiative: given a bundle, a root file system and a `config.json`, it makes the namespaces, the cgroup, the mounts, the capabilities and the seccomp filter the configuration names and starts the container's process in them. containerd and Docker start every container through it. Rach2 stages the project's own static release of `runc`, unmodified, for i686 and x86-64, for [the check of the runtime](../../tests/system/containers/runtime/Readme.md), which runs containers with it on the kernel alone. The installed system's Docker has the runc of its Nix pin ([nix/containers](../../nix/containers/Readme.md)).

## Use

```
make ARCH=x86_64 runc
```

stages `runc`, `LICENSE` and `NOTICE` in `build/x86_64/vendor/runc/`, or `build/vendor/runc/` for i686. An image adds the program with a manifest line such as `file 0755 /usr/bin/runc build/x86_64/vendor/runc/runc` and makes its rule depend on `$(RUNC_STAMP)`.

## Sources and license

`build_runc.sh` downloads `runc.386` or `runc.amd64` of version 1.6.0 from <https://github.com/opencontainers/runc/releases/tag/v1.6.0> and checks it against its pinned SHA-256, which is the one the signed `runc.sha256sum` of the release gives:

* 386: `fc5c34d45cfd2a4c99a32df97fa92372daa8e1f27d92b00f8d701f782fe1ed08`
* amd64: `84da88622bbfa6dcccf52262ef52e81847ff5831190be71fdc7db1358bd199a4`

runc is under the Apache License 2.0 in `LICENSE`, with the notice in `NOTICE`, both from the source of the same version. The program is linked statically with libseccomp 2.6.1, under the LGPL 2.1, and libpathrs 0.2.6, under the MPL 2.0 or the LGPL 3.0; the release publishes the sources of both beside the programs.

## Local changes

There are none.

## Building

`make runc` downloads the program into `vendor/gnu/downloads/`, which git ignores, the first time, checks it each time and stages it. It is a step of the build store, so a copy whose store has the step takes its output from there.

## Updating

Change `VERSION` and both digests in `build_runc.sh`, take `LICENSE` and `NOTICE` from the source at the version's tag, and run `tests/run containers` on both architectures.

## Tests

`tests/run containers` runs containers with this program on both architectures, as [tests/system/containers/runtime](../../tests/system/containers/runtime/Readme.md) says.
