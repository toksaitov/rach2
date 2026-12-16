# The user test's files

What the testers of a release's user test carry to the machine, as the test's plan under `dev-log/` says: one small project for each development tool, a container that counts visits, four changes of the system, a note to attach to a message, two lines to type, and a video that `make.sh` makes. Each project adds up the same bill, 5, 12 and 25, and prints 42, so that a tester who changes 25 to 26 and sees 43 has seen the edit, the build and the run.

## Use

    nix shell nixpkgs#git nixpkgs#ffmpeg-headless -c sh tests/fixtures/user-test/make.sh OUT

makes OUT in about five seconds. Copy it whole to the user's home on the machine.

| In OUT | For | What it shows |
|---|---|---|
| `c/` | VS Code | a git tree with one commit, built by `make run` |
| `cmake/` | CLion | the same in C++, built by CMake |
| `java-8/`, `java-25/` | Java, IDEA | each compiles with its own Java and not with the other |
| `dotnet/` | Rider | the same in C#, for .NET 10, with no package to download |
| `container/` | Docker | a two-stage image whose page counts its visits in the volume `/visits` |
| `system/accounts.nix` | the installed system | a second ordinary account, `second` |
| `system/mines.nix` | a new system | GNOME Mines in every user's menu |
| `system/memory.nix` | a system that forgets | the root in memory, with the passwords' hashes taken from `/root/user-test/`, where the plan has the tester put them |
| `system/broken.nix` | a system that fails | an SSH server that ends at once, so that the health check cannot pass |
| `clip.mp4`, `clip.ru.srt`, `clip.ky.srt` | VLC | two minutes whose picture shows the second, with a beep and a subtitle at each tenth |
| `note.txt` | Telegram, Slack, ChatGPT, Claude | a harmless file to attach |
| `text.utf8` | the keyboards, LibreOffice | a line of Kyrgyz, with its three letters that Russian lacks, and one of Russian, to type |

## Tests

On 2026-12-16, on the testing host, with the programs of `nix/lock`: the C, C++ and C# projects built and printed 42; the Java 8 one printed it with Temurin 8.0.504 and did not compile with 25.0.5.1, and the other the reverse; `nix/system` evaluated with each of the four changes; and a rootless builder made the image, took every step of a second build from its cache, and BusyBox's `httpd` counted three visits from its files. Docker 29.10.1 then built it and ran it in the NixOS reference guest with the configuration of `nix/containers/`: the page counted its visits in Firefox and from the host, through a restart of the daemon and into a new container on the same volume. In the same guest `desktop` logged in with its own password after a switch to a configuration that reads the hashes as `system/memory.nix` does; the root in memory itself is mounted by Rach2's nix-init alone.
