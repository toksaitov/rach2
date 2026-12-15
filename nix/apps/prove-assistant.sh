#!/bin/sh
# Drive a desktop app as far as its sign-in, with the tester at the screen.
set -eu
case ${1:-} in
    chatgpt) app=chatgpt scheme=codex ;;
    claude-desktop) app=claude-desktop scheme=claude ;;
    *) printf 'usage: %s chatgpt|claude-desktop\n' "$0" >&2; exit 2 ;;
esac
entry=/run/current-system/sw/share/applications/$app.desktop
registered=$(LC_ALL=C gio mime "x-scheme-handler/$scheme")
printf '%s\n' "$registered" |
    grep -F "Default application for" |
    grep -F "$app.desktop" >/dev/null

gio launch "$entry"
printf 'Confirm the sign-in window is visible and press Return.\n'
read -r answer
gio open "$scheme://rach2-proof"
printf 'Confirm the callback leaves the app responsive. Quit the app and press Return.\n'
read -r answer
gio launch "$entry"
printf 'Confirm the sign-in window opens again. Quit the app and press Return.\n'
read -r answer
printf 'assistant-proof: %s: launch, scheme dispatch and restart observed\n' "$app"
