# Telegram Desktop

The module installs the Telegram Desktop project's Linux x64 build, version 7.5.2, with its launcher, icon and license. Its executables come from the vendor's tarball. [Release](https://github.com/telegramdesktop/tdesktop/releases/tag/v7.5.2)

## Use

Open Telegram Desktop from Internet or run `telegram-desktop`. A browser opens its `tg:` links with the same launcher. The launcher uses Telegram's switch for an externally installed desktop entry so that a first start does not replace the handler with a path into a particular generation. Update the application by updating its pin and switching to a new generation.

Telegram offers Russian and a partial Kyrgyz translation through its translation platform. The link opens the language confirmation even before sign-in. [Russian pack](https://t.me/setlanguage/ru) [Kyrgyz pack](https://t.me/setlanguage/kyrgyzstan)

## Results

On the Linux reference Firefox handed the language links to the installed Telegram handler. The welcome screen switched to Russian and Kyrgyz. Telegram reported the Kyrgyz pack as 28% complete and kept it after quitting and reopening from Internet.

## Tests

In a disposable desktop session, run `sh nix/apps/slack/prove.sh telegram-desktop`. Open the app, select Start Messaging and check that sign-in is offered. Follow the local `tg:` test link in the browser, quit and reopen the app. Sending text and a picture to Saved Messages, inspecting them from the phone and choosing a file to send wait for the owner's sign-in.
