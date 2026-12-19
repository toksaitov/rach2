# Java

This module installs Eclipse Temurin's Linux x64 JDK 8u514-b01 and 25.0.5.1+2. The archives and their notices stay whole. The JDKs are free software under GPL version 2 with the Classpath Exception, as the distributions' notices describe. [Temurin releases](https://adoptium.net/temurin/releases/)

## Use

Run `with-java8 javac Main.java` and `with-java8 java Main` in one project, and `with-java25 javac Main.java` and `with-java25 java Main` in another. Run either wrapper without arguments for a shell with that JDK, or run a project's build script through it. Each invocation sets `JAVA_HOME` and puts its `bin` first in `PATH` for its child processes. Leaving the shell restores the invoking shell's selection. There are no graphical menus.

## Tests

With Python 3 installed, run `with-java8 python3 prove.py 1.8` and `with-java25 python3 prove.py 25`. The script compiles one source with line and variable information, runs it and uses `jdb` to stop at a source line and read a local variable. It then compiles and runs `RdWire.java`, which reads framed packages over a loopback TCP connection as JetBrains rd's socket wire does, through a `BufferedInputStream` that asks `available()`, that is `FIONREAD`, after a short read, and checks every message; Rider's frontend reads its backend through that path. Run the commands as two normal users, then switch the first user to the other release and repeat the second user's command in their original project shell.

Both builds compiled and ran the program in the Linux guest. Each debugger stopped on the print statement and read the local variable as 42. Switching the reference desktop account from 8 to 25 kept Temurin 25 selected for the other account.

Rach2's installed desktop in QEMU gave the same results for both releases, both users and the switch.

On the Lenovo, on 2026-12-17, the script passed for both releases and both users.
