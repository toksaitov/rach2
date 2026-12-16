# Claude Desktop

The module starts Anthropic's Linux beta, build 19.28495.1 for Debian amd64, in an FHS environment. The app invokes utilities such as `secret-tool`, `busctl` and `ps` at their usual absolute paths. The package and its notices come from Anthropic's apt repository. Send it and any system closure that contains it through the [private cache](../../cache/Readme.md). [Anthropic's Linux beta page](https://claude.com/changelog/claude-desktop-linux-beta)

## Use

Open Claude from the Accessories menu. The `claude:` scheme returns the browser's sign-in to the desktop app. The bundled app translations include Russian. Kyrgyz is absent from the bundle.

Claude keeps the key of its stored cookies in the session's keyring. The login window unlocks the account's login keyring, or creates it at the first login ([the login](../../Readme.md#the-login)). A session that logged in without a password, such as the reference's automatic login, has none: Claude's first start makes gnome-keyring ask for a new keyring's password, and Claude's window stays white until the program is killed, even once the prompt is answered ([upstream](../../../dev-log/92-apps/upstream.md#claude-desktop-stays-blank-after-the-keyring-prompt-of-its-first-start)). Its next start finds the keyring and draws.

## Tests

Run `sh ../prove-assistant.sh claude-desktop` in a disposable graphical login from the login window. It launches the menu entry, checks the scheme registration, opens a local test link through it and starts the app again. Observe the window each time. The real callback, attaching a file with the chooser and reopening a conversation require the owner's sign-in. Use a scratch text file for the attachment.

In the Linux guest, logged in through the login window, Claude's first start drew its welcome page with no prompt, and Get started showed its Sign In window, with Google and email, from claude.ai. After a log out and a new login it read its key from the login keyring and drew the welcome page again. The `claude:` handler is registered. The sign-in itself and the cases after it wait for the owner's sign-in on the Lenovo.

On Rach2's installed desktop in QEMU, logged in through the login window, the script passed. The first start drew the welcome page with no prompt, Get started showed the Sign In window, the window took typing after the test link, Ctrl+Q quit it and the next start drew the welcome page again. Started with `LANG=ru_RU.UTF-8 LANGUAGE=ru` the welcome page is in Russian. The bundle's Chromium locales have no Kyrgyz.

On the Lenovo, on 2026-12-17, the script passed: the welcome page opened, took the test link and opened again after Ctrl+Q.
