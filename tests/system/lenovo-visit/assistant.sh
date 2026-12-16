#!/bin/sh
# Run the existing first-start proof in test's disposable desktop session.
# Usage: assistant.sh chatgpt|claude-desktop KEYBOARD NEW-LOG-DIRECTORY

set -eu
[ "$#" -eq 3 ] || exit 2
app=$1 keyboard=$2 out=$3
case $app in
    chatgpt) title=ChatGPT ;;
    claude-desktop) title=Claude ;;
    *) exit 2 ;;
esac
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
probe=$tree/tests/native/deskprobe.py
panel=$(pgrep -ou test xfce4-panel)
mkdir "$out"
out=$(cd "$out" && pwd)
cd /tmp

# window: save the list and require the program's window before answering.
window()
{
    python3 "$probe" run "$panel" python3 "$probe" toplevels > "$out/window-$1"
    grep -i "^toplevel .*$(printf '\t')$title" "$out/window-$1" >&2
}

# quit: send the desktop's quit keys to the current assistant window.
quit()
{
    python3 "$probe" keys "$keyboard" hold:ctrl+q wait:10
}

# These are the waits in the prepared hardware step on #6202.
status=0
{
    sleep 45
    window 1 || exit 1
    echo
    sleep 20
    window 2 || exit 1
    quit
    echo
    sleep 45
    window 3 || exit 1
    quit
    echo
} | python3 "$probe" run "$panel" sh "$tree/nix/apps/prove-assistant.sh" "$app" \
    > "$out/proof" 2> "$out/errors" || status=1
for num in 1 2 3; do
    grep -qi "^toplevel .*$(printf '\t')$title" "$out/window-$num" || status=1
done
grep -qx "assistant-proof: $app: launch, scheme dispatch and restart observed" "$out/proof" || status=1
cat "$out/proof"
echo "$status" > "$out/status"
exit "$status"
