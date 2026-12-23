# The package cache

A Nix binary cache on the Mac's 1 TB disk, which gives the machines on its network their packages: those of NixOS, with NixOS's own signatures, Rach2's, signed with a key of its own, and, in a private part for listed clients, the programs whose vendors let nobody pass them on. This directory has what the cache is made from, and [tools/nix](../../tools/nix) the programs that fill, check and serve it. The Mac has no Nix and needs none.

## Use

The programs run on the Mac from the repository's root, with Homebrew's `python3`, 3.14 or later, and `openssl`. The cache is `/Volumes/rach2-nix-and-backups/nix-cache`. A run that stops, or that Ctrl-C stops, goes on where it was when the same command is given again.

| To | Command |
|---|---|
| Fetch what `roots` names from NixOS's cache | `python3 tools/nix/cache.py fill` |
| Fetch another package of NixOS's with all it needs | `python3 tools/nix/cache.py fill /nix/store/HASH-NAME` |
| Publish a package built on the testing host | `python3 tools/nix/cache.py pull /nix/store/HASH-NAME` |
| Add one with a vendor's program in it to the private part | `python3 tools/nix/cache.py pull -p /nix/store/HASH-NAME` |
| Take a path out | `python3 tools/nix/cache.py remove /nix/store/HASH-NAME` |
| Check every record, signature and archive | `python3 tools/nix/cache.py check` |
| See what the packages take | `python3 tools/nix/cache.py report` |
| Start, stop or ask after the server | `python3 tools/nix/cache.py serve start`, `stop` or `status` |

The server does not start by itself when the Mac does.

### Setting up a client

`python3 tools/nix/cache.py conf http://MAC:8093`, with the Mac's address for MAC, prints the lines for the client's `/etc/nix/nix.conf`. A NixOS machine imports [client.nix](client.nix), which has the keys, and takes from those lines only `substituters`, and `netrc-file` if it is there, into `/etc/nix/cache.conf`. The client asks the Mac first and NixOS's cache for the rest, so it goes on working while the Mac is off.

For the private part, `python3 tools/nix/cache.py client add NAME` prints one line, once. With the Mac's address in place of MAC it goes into the client's `/etc/nix/netrc`, mode 0600, and `conf -p` prints the configuration that names both parts. `client remove NAME` ends that client's access at its next request.

### Installing within the space

[space.sh](../../tools/nix/space.sh) runs on the client and refuses an installation that its volume cannot hold, before anything is downloaded. It says which volume, what is needed and what is free:

    sh tools/nix/space.sh -u http://MAC:8093 PATH -- nix profile install PATH

Its own comment lists the options: the reserve, a store under another root, the private part, and a second volume that must have the space too, which under WSL is the Windows drive with the distribution's disk.

### Publishing a package

`pull` asks NixOS's cache for every path the package needs, and takes from the testing host only what NixOS does not have. Each such path must fit a line of [public](public), and must not be in the private part; otherwise `pull` names it and the path that needs it, and publishes nothing. Add a line only after reading the licence of the package and of what it was built from. A system that contains a vendor's program goes to the private part whole: what of it NixOS has is still kept once, in the public part.

### Changing the key

1. `python3 tools/nix/cache.py key new` makes the next key, adds its public half to [keys](keys) and signs every path of the project's with it, beside the keys before it.
2. Commit `keys`, and give every client the new configuration.
3. `python3 tools/nix/cache.py key withdraw rach2-cache-N` deletes the old secret and its signatures. A client that still trusts the old key alone then refuses the project's packages.

When a secret may have been read by someone else, do all three at once. What that person signed stays acceptable to a client until the client's own configuration drops the key.

## Results

On 16 December 2026 the 312 paths of `roots` needed 1,199, and NixOS's cache had every one: 4,183 MiB packed, 13,163 unpacked. The fill took a minute and a half, with 87 of the paths already there. Rach2 had published no package of its own yet. In a trial, `pull -p` brought the first build of the reference system from the testing host in 59 s: 560 paths, of which 27 were not NixOS's. `check` read the cache in 12 s, and the server gave a 460 MiB archive at 354 MB/s to the Mac itself, by its address on the network.

`space.sh` asked for 569 MiB and 15,602 files for git. The installation took 427 MiB and those files; the rest of the figure is mostly Python, the largest path, counted a second time. For TeX Live whole, 5,170 paths whose archives unpack to 5,990 MiB, it asked for 7,354 MiB and 269,304 files, in a minute on the testing host from NixOS's cache alone.

On Rach2 in QEMU, `space.sh` added the five programs of [everyday.nix](../../tests/system/installed-desktop/everyday.nix) to an installed desktop that had none of them. It counted 96 paths and 40,128 files in 8 seconds and asked for 4,026 MiB, and the installation took about 3,100. With 3,828 MiB free, and again with a reserve of 6,000 MiB, it refused, and nothing was downloaded.

## Interfaces

* `roots.nix` names the packages, at the nixpkgs that [lock](../lock) pins. `sh tools/nix/roots.sh` has the testing host evaluate it and writes `roots`, a line `NAME PATH` for each store path.
* `public` is the list of patterns described above.
* `keys` has the public keys, as Nix writes them. A line that begins with `-` is a withdrawn key, kept so that its name is not used again.
* The secret keys, `rach2-cache-N.secret`, and `clients`, each client's name and the SHA-256 of its password, are in `~/.config/rach2/nix-cache` on the Mac, mode 0600. They are not on the 1 TB disk, whose volume ignores owners, and never in the repository.
* The server listens on port 8093.
* `RACH2_NIX_CACHE`, `RACH2_NIX_KEYS`, `RACH2_NIX_POLICY`, `RACH2_NIX_UPSTREAM` and `RACH2_NIX_PORT` replace the cache, the secrets' directory, this directory, NixOS's address and the port.

## Design

* The cache has the layout of Nix's own: `HASH.narinfo` describes a path, `nar/` has its archive, and `HASH.ls` lists its files with their sizes, which is how `space.sh` can count blocks and inodes. The record is written last and whole, so a path exists only once its archive has been read and its hash has matched. Work in progress is in `.partial`.
* A path of NixOS's enters only with a true signature of NixOS's over its name, hash, size and references, and keeps it. Every other path carries only the signatures of the project's keys in use.
* `fill` gives up on a connection that is silent for 20 s and asks for the rest of the file on a new one. It fails after eight tries in a row that bring nothing.
* A download is refused when it would leave the disk less than a tenth of its size or 40 GiB, whichever is more; `-r GIB` before the command sets another reserve.
* `pull` goes to the testing host and not the other way, since the host is on another network and cannot reach the Mac.
* The server answers only for the names that a cache has, so nothing else on the disk can be asked for, and only to private addresses, so that Tailscale's do not reach it. It logs refusals in `.server.log` in the cache.
* `space.sh` takes nothing off its figure for the system that an update replaces, since both stay until they are collected. Given a command, it holds a lock until the command ends, so that two installations do not count the same space. It runs none when Nix cannot say what the store has, or when the volume's free space or inodes cannot be read.
* NixOS's cache keeps listings compressed with Zstandard, and for those it stored in June 2026 its answer does not say so. `space.sh` knows them by their first bytes and reads them with `zstd`, which NixOS's base system has. A listing that is missing, cut short or unreadable, as every compressed one is without `zstd`, or that has an escape in a key other than a file's name or a file of no known type, counts as none: the path then counts for the most files and blocks that an archive of its size can hold, and the script says how many did. No path counts for less than its archive's size. A directory counts for the blocks that the names in it can take on ext2 or ext4, and a large file for the blocks that map it at each level.
* `space.sh` gives up on a connection that is silent for 20 s and asks for the rest on a new one, until four tries in a row bring nothing. A cache that never answers, such as the Mac's while it is off, is left out for the rest of the check.

## Limits

* A client's password crosses the local network unencrypted. The signatures protect what is installed, not who reads it.
* `pull` finds a private dependency by Nix's references. A vendor's file copied into a package under a listed name is not found; the person who adds the line to `public` looks for that.
* `space.sh` binds only those who install through it.
* Nothing leaves the cache but by `remove`.

## Tests

`sh tools/nix/prove.sh`, on a machine with Nix such as the testing host, makes a cache, keys and clients of its own, installs from them into stores of its own and removes them all. It covers a fill stopped in the middle of an archive, a good package, two new packages of the same contents, an unknown key, a corrupt archive, an altered record, an unlisted private dependency, an unlisted and a removed client, a new and a withdrawn key, the space check against what an installation takes, compressed and damaged listings, a store and a volume that do not answer, a request without an answer and a cache that is off. It takes about a minute.
