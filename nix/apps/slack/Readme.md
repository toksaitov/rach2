# Slack

The module installs Slack Desktop 4.53.304 from Slack's amd64 Debian package. The download page lists 4.53.292, but the 4.53.304 package named in the Linux release notes is available and its Debian control record identifies version 4.53.304. The package retains the notices and uses Electron's default sandbox. Use the [private cache](../../cache/Readme.md) for this package and systems that contain it. [Linux downloads](https://slack.com/downloads/linux) [Linux release notes](https://slack.com/release-notes/linux)

## Use

Open Slack from Internet. Sign In to Slack opens the browser, and the `slack:` link returns it to the app. Slack retired its Russian translation. It has no Kyrgyz menus. Both languages can be entered as text. [Slack language preferences](https://slack.com/help/articles/215058658-Manage-your-language-preferences-Manage-your-language-preferences) [Retired translations](https://slack.com/intl/en-gb/help/articles/4426294050451-Slack-feature-and-subscription-retirements)

## Results

On the Linux reference Slack opened its English sign-in window from Internet, opened Slack's email sign-in in Firefox and accepted a local `slack:` link from Firefox.

On Rach2, on the installed system's desktop in QEMU, the script passed: the English sign-in window, Slack's email sign-in in Firefox, the `slack:` link back to the app, and the app opened again from the menu.

On the Lenovo, on 2026-12-17, the script passed with the same windows. The sign-in window came 6 seconds after the click in the menu.

## Tests

In a disposable desktop session, run `sh nix/apps/slack/prove.sh slack`. Start the app from the menu, open the browser sign-in, and follow a local `slack:` link back to the app. Quit from File and reopen it. The authenticated callback, attachment chooser, sending a private message and reading it after reopening wait for the owner's sign-in.
