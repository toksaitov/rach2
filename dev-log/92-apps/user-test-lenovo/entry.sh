#!/bin/sh
# entry.sh FILE [ARG...]: run the menu entry FILE.desktop as the menu finds it,
# in XDG_DATA_HOME and then XDG_DATA_DIRS, with its Exec line's field codes
# left out and ARGs after it.
name=$1
shift
entry=''
IFS=:
for d in "${XDG_DATA_HOME:-$HOME/.local/share}" $XDG_DATA_DIRS; do
    if [ -f "$d/applications/$name.desktop" ]; then
        entry=$d/applications/$name.desktop
        break
    fi
done
unset IFS
[ -n "$entry" ] || { echo "entry: no $name.desktop" >&2; exit 1; }
cmd=$(sed -n '/^\[Desktop Entry\]/,/^\[/s/^Exec=//p' "$entry" | head -n 1 | sed 's/ %[A-Za-z]//g')
echo "entry: $entry: $cmd" >&2
# shellcheck disable=SC2086 # the entry's command, split as the menu splits it
exec $cmd "$@"
