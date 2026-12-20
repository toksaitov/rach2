#!/bin/sh
# go.sh: start one run of the user test's Lenovo half by its name, as a
# transient unit, so that it outlives the SSH command that starts it.
#
#   sh go.sh NAME
#
# Run as root on the installed Lenovo, beside run.sh, session.sh, desk.sh and
# their helpers. NAME is one of:
#
#   obs, code   the remote desktop's own Xfce session (desk.sh), with no
#               network, on copies of OBS's or VS Code's settings
#   zoom        the same with the network, on a copy of zoomus.conf alone, so
#               that Zoom has none of the owner's sign-ins
#   rider, clion, idea
#               the IDE on its own desktop (run.sh), on copies of its
#               settings, licence and caches, Rider with a copy of
#               ~/RiderProjects bound over it, CLion and IDEA opening the
#               test's C++ and Java 25 projects in the copy
#   unity       Unity's editor on Vulkan with a copy of ~/Ball bound over it
#
# Each program is the one the owner's menu starts: the owner's profile's,
# when it has one, or else the system's. A session's output is in
# /var/tmp/rach2-6690/NAME, a run.sh run's in NAME beside this script, and
# what the unit printed in NAME.log beside it.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
dir=$(cd "$(dirname "$0")" && pwd)
owner=toksaitov
home=/home/$owner
jb='.local/share/JetBrains .java'

# prog NAME: the program NAME of the owner's profile, or else the system's.
prog()
{
    for d in "$home/.local/state/nix/profiles/profile/bin" "$home/.nix-profile/bin" /run/current-system/sw/bin; do
        [ -x "$d/$1" ] && echo "$d/$1" && return
    done
    echo "go: no program $1" >&2
    exit 1
}

[ $# -eq 1 ] || {
    echo "usage: go.sh NAME" >&2
    exit 2
}
name=$1
case $name in
    obs | code | zoom)
        sessions=/var/tmp/rach2-6690
        mkdir -p "$sessions" && chmod 0755 "$sessions"
        case $name in
            obs) set -- -c .config/obs-studio ;;
            code) set -- -c .config/Code -c .vscode ;;
            zoom) set -- -n -c .config/zoomus.conf ;;
        esac
        set -- sh "$dir/desk.sh" "$@" "$owner" "$sessions/$name" 2400
        ;;
    rider)
        set -- sh "$dir/run.sh" start rider 1800 ".config/JetBrains/Rider2026.3 $jb .dotnet .nuget .templateengine" \
            RiderProjects "$(prog rider)"
        ;;
    clion)
        set -- sh "$dir/run.sh" start clion 1500 ".config/JetBrains/CLion2026.3 $jb" '' \
            sh -c 'exec "$1" "$HOME/user-test/cmake"' sh "$(prog clion)"
        ;;
    idea)
        set -- sh "$dir/run.sh" start idea 1500 ".config/JetBrains/IntelliJIdea2026.3 $jb" '' \
            sh -c 'exec "$1" "$HOME/user-test/java-25"' sh "$(prog idea)"
        ;;
    unity)
        version=$(sed -n 's/^m_EditorVersion: //p' "$home/Ball/ProjectSettings/ProjectVersion.txt")
        editor=$home/Unity/Hub/Editor/$version/Editor/Unity
        [ -x "$editor" ] || {
            echo "go: no editor $version at $editor" >&2
            exit 1
        }
        set -- sh "$dir/run.sh" start unity 1500 '.config/unityhub .config/unity3d .local/share/unity3d' Ball \
            "$editor" -projectPath "$home/Ball" -logFile "$dir/unity/Editor.log" -force-vulkan
        ;;
    *)
        echo "go: no run $name" >&2
        exit 2
        ;;
esac
echo "go: $*"
exec systemd-run --unit="rach2-6690-$name" --collect --quiet -p StandardOutput="append:$dir/$name.log" \
    -p StandardError="append:$dir/$name.log" "$@"
