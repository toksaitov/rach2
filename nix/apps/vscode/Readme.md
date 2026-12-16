# Visual Studio Code

The module installs Microsoft's Visual Studio Code Stable 1.150.0 for Linux amd64 with its notices and normal Electron sandbox. Use the [private cache](../../cache/Readme.md) for it and for systems that contain it. [Release](https://code.visualstudio.com/updates/v1_150) [License](https://code.visualstudio.com/license)

## Use

Open Visual Studio Code from Development, or run `code [FILE | FOLDER]`. The browser opens `vscode:` URLs with the installed URL handler. Update the application by updating the system's pin. The editor's user settings and extensions are kept in the account's home directory across system generations.

For Russian menus, run `code --install-extension /etc/rach2/vscode-language-pack-ru.vsix`, select Russian with Configure Display Language and restart Code. Microsoft publishes no Kyrgyz language pack. [Russian Language Pack](https://marketplace.visualstudio.com/items?itemName=MS-CEINTL.vscode-language-pack-ru)

The launcher drops capabilities inherited from the desktop session before starting Code. This allows the file chooser service to inspect the process's root directory and leaves Electron's sandbox in its default mode.

## Results

On the Linux reference Code built the edited Git project with GNU make in the integrated terminal and printed 48. Source Control showed the changed line, and the edit survived reopening the folder. The Russian menus and file chooser drew, and the editor kept a saved font size across restart. Firefox's local `vscode:` link opened the requested file after Code's confirmation. The update check offered a download and the installed launcher still reported 1.150.0.

## Tests

Run `sh nix/apps/vscode/prove.sh` in a disposable desktop session with Git, a C compiler and GNU make. The menu, folder chooser, editor, integrated terminal and source control work on one small Git tree. Use the script's folder, confirm the edit after opening it again, and check the app's Russian menu and a setting after a restart. Use the browser's local `vscode:` link dispatch without signing in.
