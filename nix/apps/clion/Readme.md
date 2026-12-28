# CLion

This module installs JetBrains CLion 2026.3.2.1 for Linux x64 with its bundled JetBrains Runtime and notices. GCC, GNU make, CMake, Ninja and GDB are available from the system. Publish the package and systems that contain it through the private cache.

## Use

Open CLion from Development or run `clion [PROJECT]`. The owner activates it with their JetBrains Account or license. The non-commercial license also requires the owner's account. In Settings, Build, Execution, Deployment, Toolchains, select the system CMake, GCC and GDB if asked. The bundled languages are English, Chinese, Japanese and Korean. Russian and Kyrgyz are absent from the vendor's bundles. [CLion language settings](https://www.jetbrains.com/help/clion/language-and-region.html) [JetBrains activation](https://sales.jetbrains.com/hc/en-gb/articles/18950890312210-The-free-non-commercial-licensing-FAQ)

## Tests

Run `sh nix/apps/jetbrains/prove.sh clion BUILD/clion-project` from the desktop, with a new writable destination. After activation, load its CMake project with the Debug profile and wait for indexing. Build and run `proof` and read 42. Put a breakpoint on the print line of `main.c`, debug `proof` and inspect `value`. Resume, change 7 to 8, save and run for 48. Close and reopen the project, and run again for 48. The command-line build is `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug && cmake --build build` from the copied project.

In the Linux reference, the Nova backend started with ICU available and CLion opened its English User Agreement. The in-IDE case follows the owner's acceptance and activation. `sh nix/apps/jetbrains/prove-toolchains.sh clion` built and ran both revisions, and GDB stopped in the Debug build and read `value = 42`.

On Rach2 in QEMU, with 8 GiB, CLion opened the same English User Agreement within 45 seconds, with its Nova backend started beside it, 1.1 GiB and 0.7 GiB resident, and both ended on Exit. `prove-toolchains.sh clion` built and ran both revisions, and GDB stopped in the Debug build at the print line and read `value = 42`.

`sh nix/apps/clion/prove-debugger.sh` needs no activation: it builds a C++ program with CMake's Debug type inside CLion's sandbox, loads CLion's pretty printers and GDB/MI commands into the bundled GDB, as the IDE does, and runs the program on a pseudo-terminal of its own, as the IDE's console does. The program reads two numbers there, which the check types once it has started, and stops at a breakpoint after the read; the check reads an `int`, a `std::string`, a `std::vector` and the two numbers through `-cidr-stack-list-frame-variables` and `-cidr-var-create`, the commands that fill the Variables view, and what the program printed. On Rach2 in QEMU, on 2026-12-19, its first form, without the input, passed with QEMU's processor as the host's and as a Haswell's, and the bundled GDB and LLDB also read the locals of a second thread and of a C program, inside the sandbox and outside it. On the Lenovo, on 2026-12-19, both forms passed as the account `test`.

On the Lenovo, on 2026-12-17, `prove-toolchains.sh clion` passed, and CLion opened the User Agreement, holding 1.0 GiB resident a minute after its start, with 0.6 GiB more in its backend.
