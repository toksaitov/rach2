# IntelliJ IDEA

This module installs JetBrains' unified IntelliJ IDEA 2026.3.1 for Linux x64 with the bundled JetBrains Runtime and notices. Temurin 25 is the JDK for projects. Core Java development is available without an activated Ultimate subscription. The owner reviews the JetBrains User Agreement and enters any account or license. Publish the package and systems that contain it through the private cache. [IntelliJ IDEA editions](https://www.jetbrains.com/help/idea/intellij-idea-single-distribution.html)

## Use

Open IntelliJ IDEA from Development or run `idea [PROJECT]`. In Project Structure, select the JDK from the directory that `with-java25 printenv JAVA_HOME` prints. In Settings, Appearance & Behavior, System Settings, Language and Region, the bundled application offers English, Chinese, Japanese and Korean. Russian and Kyrgyz are absent from the vendor's bundles. [IDE language settings](https://www.jetbrains.com/help/idea/language-and-region.html)

## Tests

Run `sh nix/apps/jetbrains/prove.sh idea BUILD/idea-project` from the desktop, with a new writable destination. Open `src/Main.java`, set the project SDK to Temurin 25 and wait for indexing. Build and run `Main` from its gutter and read 42. Put a breakpoint on the print line, debug `Main` and inspect `value` at the stop. Resume, change the multiplier from 7 to 8, save and run again for 48. Close the project, reopen the same directory and run again for 48.

In the Linux reference, the unified distribution opened its English User Agreement under the desktop account. The agreement gates the in-IDE case. `sh nix/apps/jetbrains/prove-toolchains.sh idea` built and ran both revisions, and Temurin's `jdb` stopped in `Main` and read `value = 42`.

On Rach2 in QEMU, with 8 GiB, the IDE opened the same English User Agreement within 45 seconds, holding 1.2 GiB resident, and ended on Exit. `prove-toolchains.sh idea` built and ran both revisions, and `jdb` stopped in `Main` at line 5 and read `value = 42`.

On the Lenovo, on 2026-12-17, `prove-toolchains.sh idea` passed, and the IDE opened the User Agreement, holding 1.1 GiB resident a minute after its start.
