# A guest's own store

`mkstore.sh` writes an ext2 volume that holds a local Nix store of its own: the closure of some store paths, with the database that registers them, as `/nix` has them on a machine. A test guest mounts it on `/nix` when it changes its store, adding or collecting paths, or when its host cannot share the store through virtiofs, which [tools/etude/virtiofs](../../tools/etude/virtiofs/Readme.md) does for the guests that only read it.

## Use

```
sh nix/guest-store/mkstore.sh build/tmp/store.ext2 /nix/store/...-hello-2.12.3
qemu-system-x86_64 ... -drive file=build/tmp/store.ext2,format=raw,if=virtio
```

The guest mounts the volume, its first disk here, with `mount -t ext2 /dev/disk0 /nix`, read-only to read it or writable to change it. A volume holds one guest's changes, so each guest that writes takes a copy of its own.

## Interfaces

* `mkstore.sh VOLUME PATH...` writes VOLUME anew and says `mkstore: VOLUME: N store paths` on standard output. Each PATH is a store path of the host; the volume holds their closure.
* The volume's root is a `/nix`: `store`, with mode 1775 as an installed system's, and `var/nix` with `db`, `gcroots`, `profiles` and `temproots`, as `nix copy` writes a local store. `store/.links` is the local store's own directory. Every file is root's.
* It is ext2 with the features Rach2's driver writes, the ext2 profile of `tools/image/extprofile.sh`, labelled `Rach2 store`, as large as the closure and a quarter more, and at least 32 MiB, for what the guest adds.
* The exit status is 0 when the volume is written, 2 for a wrong usage or a path outside `/nix/store`, and the failing command's otherwise.

## Design

`nix copy --no-check-sigs --to local?root=DIR` copies the closure from the host's store into a local store under DIR, with its registration, as `tests/system/systemd/mkdisk.sh` does for a NixOS disk; the paths are the host's own, so no signature is asked of them. mke2fs then writes the volume from `DIR/nix` in a user namespace that maps the caller's account to root, so that the volume's files are root's although the script runs without root. The script works in a directory beside VOLUME, which takes the closure's size again while it runs, and removes it on every exit.

## Limits

* The volume is a copy: each guest's takes the closure's size on the host's disk, where a share takes none. [The share's Readme](../../tools/etude/virtiofs/Readme.md#results) gives the figures.
* The database names no root, so a guest's collector deletes every path that nothing of its own holds.

## Tests

The store case of `tests/run virtiofs` (`tests/system/virtiofs/store.sh`) boots a guest on a volume of GNU hello's closure, which mounts it read-only on `/nix`, finds the closure's five paths in `/nix/store`, runs hello from it and is refused every write.
