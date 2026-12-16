#!/bin/sh
# Copy one IDE project to writable scratch and open it for the debugger case.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
case ${1-} in
    idea) target=. ;;
    rider) target=Proof.csproj ;;
    clion) target=. ;;
    *) echo "ide-proof: use idea, rider or clion" >&2; exit 2 ;;
esac
[ "$#" -eq 2 ] || { echo "ide-proof: name a new project directory" >&2; exit 2; }
mkdir "$2"
cp -R "$here/../$1/project/." "$2/"
cd "$2"
printf 'ide-proof: project copied to %s\n' "$PWD"
exec "$1" "$PWD/$target"
