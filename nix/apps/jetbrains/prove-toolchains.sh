#!/bin/sh
# Build and run the three project fixtures without IDE activation.
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Build the chosen project, then print its result.
build_and_run()
{
    case $kind in
        idea)
            with-java25 javac -g -d classes src/Main.java || return
            with-java25 java -cp classes Main
            ;;
        rider)
            dotnet build --nologo Proof.csproj >&2 || return
            dotnet run --no-build --project Proof.csproj
            ;;
        clion)
            cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug >&2 || return
            cmake --build build >&2 || return
            ./build/proof
            ;;
    esac
}

[ "$#" -eq 1 ] || { echo "ide-proof: use idea, rider or clion" >&2; exit 2; }
kind=$1
case $kind in
    idea) source=src/Main.java ;;
    rider) source=Program.cs ;;
    clion) source=main.c ;;
    *) echo "ide-proof: use idea, rider or clion" >&2; exit 2 ;;
esac
here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-$kind.XXXXXX")
cp -R "$here/../$kind/project/." "$work/"
(
    cd "$work"
    [ "$(build_and_run)" = 42 ]
    sed 's/6 \* 7/6 * 8/' "$source" > "$source.new"
    mv "$source.new" "$source"
)
(
    cd "$work"
    [ "$(build_and_run)" = 48 ]
)
printf 'ide-proof: %s builds and runs both revisions\n' "$kind"
