# Telegram Desktop

The module installs the Telegram Desktop project's Linux x64 build, version 7.5.2, with its launcher, icon and license. Its executables come from the vendor's tarball. [Release](https://github.com/telegramdesktop/tdesktop/releases/tag/v7.5.2)

## Use

Open Telegram Desktop from Internet or run `telegram-desktop`. A browser opens its `tg:`, `ton:` and `tonsite:` links with the same launcher. A file of the package's `externalupdater.d` names the program's path, which turns Telegram's own updater off, as a distribution's package does. Telegram then gives its window the id `org.telegram.desktop`, by which the panel's list of windows finds the menu entry of that name and its icon, and writes no menu entry of its own. At its first start it makes itself the handler of its links unless the handler's command is the one it would write, `telegram-desktop -- %u`, from the name it is started under; the launcher starts it under that name, and the menu entry runs that command, so that the menu entry stays the handler and no handler names a path into a particular generation. Update the application by updating its pin and switching to a new generation.

Telegram offers Russian and a partial Kyrgyz translation through its translation platform. The link opens the language confirmation even before sign-in. [Russian pack](https://t.me/setlanguage/ru) [Kyrgyz pack](https://t.me/setlanguage/kyrgyzstan)

## Results

On the Linux reference Firefox handed the language links to the installed Telegram handler. The welcome screen switched to Russian and Kyrgyz. Telegram reported the Kyrgyz pack as 28% complete and kept it after quitting and reopening from Internet.

On Rach2, on the installed system's desktop in QEMU, the script passed. Telegram opened on its welcome window, and Start Messaging offered to sign in by QR code, phone number or passkey. The language links offered the Russian pack, 99% complete, and the Kyrgyz one, 28%, and the Kyrgyz menus were still there after a restart. A language link that starts Telegram only opens its window, and a second click shows the offer. The Linux reference does the same.

On the Lenovo, on 2026-12-17, the script passed with the same offers, and Kyrgyz was kept after a restart. Telegram fetches a language pack once it is applied, so the window changes its language some seconds later.

Over the remote desktop Telegram draws with Vulkan on the Lenovo's GPU, which shows its window only when the private desktop's compositor draws on that GPU too ([rdp](../../../rdp/Readme.md)). On 2026-12-19, in the test account's private Xfce session on the Lenovo with its compositor on the HD 4400, the menu entry opened the welcome window, with its button in the panel and its icon in the tray, at the first start and again after a quit. The same session with its compositor on Pixman showed the icon in the tray alone.

On 2026-12-20, on the installed system in QEMU, Telegram's minimized window came back to the front from a click on its icon in the panel's tray and from Open Telegram in the icon's menu, at the machine and in a remote session. The panel gives its tray's programs the token of xdg-activation that this needs ([nix](../../Readme.md)).

## Tests

In a disposable desktop session, run `sh nix/apps/slack/prove.sh telegram-desktop`. Open the app, select Start Messaging and check that sign-in is offered. Follow the local `tg:` test link in the browser, quit and reopen the app. Sending text and a picture to Saved Messages, inspecting them from the phone and choosing a file to send wait for the owner's sign-in.
