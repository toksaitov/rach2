# Rider

This module installs JetBrains Rider 2026.3.1 for Linux x64 with its bundled JetBrains Runtime, backend and notices. The project SDK is .NET 10 from the system's nixpkgs pin. Publish the package and systems that contain it through the private cache.

## Use

Open JetBrains Rider from Development or run `rider [PROJECT]`. The owner activates it with their JetBrains Account or license. The non-commercial license also requires the owner's account. In Toolset and Build, choose the `.NET CLI executable path` reported by `command -v dotnet` if Rider asks for the SDK. The bundled languages are English, Chinese, Japanese and Korean. Russian and Kyrgyz are absent from the vendor's bundles. [Rider language settings](https://www.jetbrains.com/help/rider/Language-and-region.html) [JetBrains activation](https://sales.jetbrains.com/hc/en-gb/articles/18950890312210-The-free-non-commercial-licensing-FAQ)

## Tests

Run `sh nix/apps/jetbrains/prove.sh rider BUILD/rider-project` from the desktop, with a new writable destination. After activation, wait for indexing and restore. Build and run `Proof` and read 42. Put a breakpoint on the print line of `Program.cs`, debug `Proof` and inspect `value`. Resume, change 7 to 8, save and run for 48. Close the project, reopen `Proof.csproj` and run again for 48. The project's command-line build and run also work with `dotnet run --project Proof.csproj` from its directory.

In the Linux reference, the Rider backend started and its English User Agreement opened. The in-IDE case follows the owner's acceptance and activation. `sh nix/apps/jetbrains/prove-toolchains.sh rider` built and ran both revisions with SDK 10.0.404. NetCoreDbg stopped in the Debug build at the print line and read `value = 42`. [NetCoreDbg commands](https://github.com/Samsung/netcoredbg/blob/master/docs/cli.md)

On Rach2 in QEMU, with 8 GiB, Rider opened the same English User Agreement within 50 seconds, with its backend started, 1.0 GiB and 1.2 GiB resident, and both ended on Exit. `prove-toolchains.sh rider` built and ran both revisions with SDK 10.0.404. NetCoreDbg 3.1.3 from the same nixpkgs pin, given its commands on a pipe, stopped at the print line, read `value = 42`, and quit with status 0 after the program ended.

On the Lenovo, on 2026-12-17, `prove-toolchains.sh rider` passed, and Rider opened the User Agreement, holding 1.0 GiB resident a minute after its start, with 1.1 GiB more in its backend.
