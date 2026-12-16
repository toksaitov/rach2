#!/bin/sh
# Exercise desktop and browser dispatch without using an account.
set -eu
# Telegram's menu entry is named by the id of its window.
case ${1:-} in
    slack) scheme=slack link=slack://open entry=slack.desktop ;;
    telegram-desktop) scheme=tg link='tg://setlanguage?lang=ru' entry=org.telegram.desktop.desktop ;;
    *) printf 'usage: %s slack|telegram-desktop\n' "$0" >&2; exit 2 ;;
esac
LC_ALL=C gio mime "x-scheme-handler/$scheme" |
    grep -F "Default application for" | grep -F ": $entry"
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-messenger.XXXXXX")
printf '<!doctype html><title>Messenger proof</title><a href="%s">Open the desktop app</a>\n' "$link" > "$work/link.html"

printf 'Open %s from the Internet menu and confirm its sign-in window.\n' "$1"
if [ "$1" = slack ]; then
    printf 'Click Sign In to Slack. Check that the browser opens Slack sign-in. Stop there.\n'
else
    printf 'Choose Start Messaging and check that the app offers sign-in. Stop there.\n'
fi
printf 'Quit the app, open this file in the browser and follow its link.\n%s\n' "$work/link.html"
if [ "$1" = telegram-desktop ]; then
    printf 'Apply the Russian pack. Open https://t.me/setlanguage/kyrgyzstan and apply the Kyrgyz pack.\n'
    printf 'Check the translated welcome screen before and after a restart.\n'
fi
printf 'Confirm the browser hands the link to the desktop app. Quit and reopen it from the menu.\n'
printf 'Confirm the sign-in window is visible again. Quit it and type yes here.\n'
read -r answer
[ "$answer" = yes ]
printf 'messenger-proof: %s: menu launch, scheme dispatch and restart observed\n' "$1"
