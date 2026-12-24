# Visual Studio Code

The module installs Microsoft's Visual Studio Code Stable 1.150.0 for Linux amd64 with its notices and normal Electron sandbox. Use the [private cache](../../cache/Readme.md) for it and for systems that contain it. [Release](https://code.visualstudio.com/updates/v1_150) [License](https://code.visualstudio.com/license)

## Use

Open Visual Studio Code from Development, or run `code [FILE | FOLDER]`. The browser opens `vscode:` URLs with the installed URL handler. Update the application by updating the system's pin. The editor's user settings and extensions are kept in the account's home directory across system generations. `/usr/local/bin/code` starts the same launcher, for programs that look there, as [Unity's editor](../unity/Readme.md#external-script-editors) does.

For Russian menus, run `code --install-extension /etc/rach2/vscode-language-pack-ru.vsix`, select Russian with Configure Display Language and restart Code. Microsoft publishes no Kyrgyz language pack. [Russian Language Pack](https://marketplace.visualstudio.com/items?itemName=MS-CEINTL.vscode-language-pack-ru)

## Results

On the Linux reference Code built the edited Git project with GNU make in the integrated terminal and printed 48. Source Control showed the changed line, and the edit survived reopening the folder. The Russian menus and file chooser drew, and the editor kept a saved font size across restart. Firefox's local `vscode:` link opened the requested file after Code's confirmation. The update check offered a download and the installed launcher still reported 1.150.0.

On Rach2, on the installed system's desktop in QEMU, the script passed. Code opened from Development in about 20 seconds on its welcome page, which offers a sign-in and goes on without one. The edit, the build in the terminal, the Source Control diff and the reopened folder were as on Linux, as were the font size and the Russian menus after a restart and Firefox's `vscode:` link. The update check offered an update and opened Microsoft's download page in Firefox. Signing in to GitHub or Copilot waits for the owner.

On the Lenovo, on 2026-12-17, the script passed. The editor opened from Development in under 4 seconds. The build in the terminal printed 48, and the edit, the Russian menus and the font size came back after a restart.

## Local changes

Code's embedded fontconfig writes a different cache format from the system fontconfig. In a fresh home the former scanned the system fonts even though NixOS had already cached them. `font-cache.nix` starts a headless copy of the pinned Code in a build sandbox with a configuration of the immutable system fonts alone, and installs the resulting regular `-le64.cache-11` files as a read-only fontconfig cache directory. The temporary profile is discarded. Both the Code package and the list of font packages are inputs of the cache build. Another Code or another font therefore makes the cache anew. The build fails when a directory of the fonts has no cache under the name that Code looks up, as with a Code of another cache format; `font-cache.nix` is then updated to it.

## Tests

Run `sh nix/apps/vscode/prove.sh` in a disposable desktop session with Git, a C compiler and GNU make. The menu, folder chooser, editor, integrated terminal and source control work on one small Git tree. Use the script's folder, confirm the edit after opening it again, and check the app's Russian menu and a setting after a restart. Use the browser's local `vscode:` link dispatch without signing in.
