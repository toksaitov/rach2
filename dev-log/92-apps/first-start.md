# Work done at a program's first start

[Issue #6861](https://github.com/toksaitov/rach2/issues/6861#issuecomment-7972680716) lists the first-created files and their modification times for five programs in new homes, and the stages of Steam's first start from its earlier study. Each new pair ran separately in a disposable desktop on the testing host, QEMU under KVM, 4 processors, 16 GiB, the x86-64 kernel of 1c53bb7ba7, and the pinned NixOS packages, with the network restricted. The GNU root for Chromium was mounted read-only. Each pair had a new disk overlay and the account's first login. The program ran from the desktop's user manager in a service with `ExitType=cgroup`. A reader of the compositor's toplevels and the application's cgroup measured time to the first window, processor time, and the files created or changed in the home by then. The program was closed and run again on the same overlay. The table's file sizes are logical sizes, and the times bracket modifications, including writes of files with sparse data.

| Program | First window, s | Second window, s | First CPU, s | Second CPU, s | First-created work |
| --- | ---: | ---: | ---: | ---: | --- |
| Firefox | 6.844 | 2.267 | 6.29 | 3.56 | Profile and NSS databases, 1.19 MB; Mesa and two font caches |
| VS Code | 5.106 | 0.823 | 2.35 | 0.94 | 49 font caches, 2.08 MB; Electron and Mesa caches and profile databases |
| Chromium | 11.592 | 3.651 | 5.72 | 5.41 | BrowserMetrics, 4 MiB; font caches, 381 KB; 118 files in Default, 2.57 MB |
| IDEA | 10.105 | 4.079 | 21.42 | 12.50 | 229 MB of index and database files, 64 MB of daemon extraction, Java and Mesa caches; both windows were the User Agreement |
| Blender | 5.115 | 2.282 | 3.09 | 2.08 | Mesa shader cache with a 2 MiB index; no Blender profile files before the window |
| Steam | 540 | 20-23 | | | Two downloads of about 500 MB each and their unpacking and installation |

The Steam row comes from [the earlier study](../../nix/apps/steam/Readme.md), which includes the stages on Linux too. [The earlier fault study](start-faults.md) compares Firefox and Code on the same disk under Linux and Rach2. It shows that the first-to-second difference also includes program pages already in memory. The times here measure the total starts. The modification intervals do not apportion their time among individual file writes and computations.

## VS Code's font cache

Code contains its own fontconfig. A new home got cache files named `-le64.cache-11`, whereas the system's fontconfig wrote `-x86_64.cache-12`, with 48-byte files for earlier versions. Chromium's [fontconfig roll](https://chromium.googlesource.com/chromium/src/%2B/78b08b2f95578b9562f2b9412fd301dcd639506c%5E%21/) documents this cache format. A cache of different format cannot be made compatible by renaming it.

In a second controlled pair of fresh overlays, the first Code start without a shared cache took 5.472 s and made 49 font caches. Of these, 48 matched the directory hashes in the immutable system font cache. Copying only those 48 files to `/var/cache/fontconfig` of a fresh overlay gave a first window at 4.010 s and no new font cache files in the home. The second windows took 1.051 and 0.922 s respectively. The difference of 1.462 s is a whole-start measurement in this pair.

The same vendor binary started headlessly in an isolated Linux home, with a fontconfig file naming the system's store fonts alone, generated 44 of the 48 cache files of the guest, byte for byte. The four missing files together occupied less than 5 KiB. The installed module's Nix build produced the same 44 files, also byte for byte. Its derivation runs the pinned binary inside the build sandbox with a private profile and font configuration, and supplies the resulting files through a read-only fontconfig cache directory. It regenerates the cache when Code or the set of font packages changes. The build fails if the pinned cache format is no longer produced. The application launcher and its profile directories need no changes.

A desktop rebuilt with the module booted in QEMU. In its new test home Code reached the first window in 2.387 s, with 1.96 s of cgroup processor time and five new font cache files of 5192 bytes together. The second window came in 1.008 s, with 1.07 s of processor time. The two original control starts took 5.106 and 5.472 s, each with 49 new font cache files of 2,080,088 bytes. The new system saved 44 font cache files and 2,074,896 bytes before the first window. No suite, review or LENOVO trial ran.

The LENOVO's system keeps more of the work than that desktop. Unity's module links `/usr/share/fonts` to a tree of the same fonts, which Code scans too, and a cache is named by the path of its directory. A new home there got 89 cache files of 12,055,656 bytes before the change and 45 of 9,980,760 bytes after it. The 45 are left to the home: a cache for a fixed path, whose contents change with the system behind it, could be a stale one.

The system of the fix-up's second install has this module with a stricter check: the build fails when any directory of the fonts has no cache file under the name that Code looks up. Before, one file of the 44 was enough. Three builds forced it on 2026-12-23. Another path of Code and one more font made the caches anew, with 44 and 48 files, and a Code whose binary names `cache-12` failed the build with `vscode-font-cache: no cache of` the first directory. Two builds from the same inputs were the same byte for byte.

Its first starts were timed in QEMU on 2026-12-23, five from new homes on `32cf2zjg` and five on `ra9s49in` in turn, in two guests on the same kernel, of which one worked at a time. The host had a load of about 40, so only the difference counts: medians of 18.4 and 11.0 s to the window, and the new system faster in each of the five pairs, by 2.9 to 11.9 s. The disk read 393 to 398 MiB either way.

## Other work

Firefox and Chromium make user databases, including keys and certificates, and a default profile copied from another home would duplicate mutable state. VS Code's other caches also need the application's version and path compatibility. IDEA's WAL, index, caches and extracted daemon need a supported way to find an immutable package before they can be supplied by the system. The GNU root's font caches are smaller; its image builder normalizes inode times, which a valid cache must match. Mesa's cache depends on the GPU, driver and shader inputs; the guest's shader files cannot be assumed to serve the laptop. Blender's bytecode is already compiled by its package. Steam's downloads and unpacking are performed by the client and its own runtime; the installation of an update took much longer on Rach2 than Linux, as the Steam study shows.
