#!/bin/sh
# obs.sh: the parts of task 6689's OBS step that run in desk.sh's session, as
# its account, with its environment, through `desk.sh -x` or `desk.sh -b`.
#
#   sh obs.sh prepare REC   the session's PipeWire without devices, and an
#                           OBS profile and scene collection of the step's own
#   sh obs.sh unit UNIT     run the command of the system's user unit UNIT
#   sh obs.sh start ARG...  run the command of OBS's menu entry with ARGs
#
# prepare writes, in the copy of the home that desk.sh made: a WirePlumber
# setting that turns off its monitors of sound cards, Bluetooth and cameras,
# which the namespace hides anyway; and in ~/.config/obs-studio, which must
# be there, the profile and the scene collection `rach2-proof`, whose one
# scene holds one source, "Screen Capture (PipeWire)", and which records
# Matroska into REC, a directory of the account's. It removes the copy's
# mark of a run that has not ended, which the owner's own OBS keeps while it
# runs, so that OBS asks nothing at its start.
#
# unit prints, on stderr, the files of /etc/systemd/user that give UNIT's
# ExecStart, and the command, and runs it as systemd would, with no drop-in
# of the account's: ~/.config/systemd/user is the copy's, which has none.
#
# start finds OBS's menu entry, com.obsproject.Studio.desktop, as the menu
# does, in XDG_DATA_HOME and then XDG_DATA_DIRS, prints its path and runs its
# Exec line, without the field codes, with ARGs after it.

set -u

fail()
{
    echo "obs: $*" >&2
    exit 1
}

case ${1:-} in
    prepare)
        [ $# -eq 2 ] || fail "usage: obs.sh prepare REC"
        rec=$2
        config=${XDG_CONFIG_HOME:-$HOME/.config}
        obs=$config/obs-studio
        [ -d "$obs" ] || fail "no $obs: copy .config/obs-studio"
        mkdir -p "$rec" "$config/wireplumber/wireplumber.conf.d" "$obs/basic/profiles/rach2-proof" \
            "$obs/basic/scenes" || exit 1
        cat > "$config/wireplumber/wireplumber.conf.d/90-rach2-proof.conf" << 'EOF'
wireplumber.profiles = {
  main = {
    monitor.alsa = disabled
    monitor.alsa-midi = disabled
    monitor.bluez = disabled
    monitor.bluez-midi = disabled
    monitor.v4l2 = disabled
    monitor.libcamera = disabled
  }
}
EOF
        cat > "$obs/basic/profiles/rach2-proof/basic.ini" << EOF
[General]
Name=rach2-proof

[Video]
BaseCX=1920
BaseCY=1080
OutputCX=1280
OutputCY=720
FPSType=0
FPSCommon=30

[Output]
Mode=Simple

[SimpleOutput]
FilePath=$rec
RecFormat2=mkv
RecQuality=Stream
StreamEncoder=x264
VBitrate=2500
EOF
        cat > "$obs/basic/scenes/rach2-proof.json" << 'EOF'
{
    "name": "rach2-proof",
    "current_scene": "Scene",
    "current_program_scene": "Scene",
    "scene_order": [{"name": "Scene"}],
    "sources": [
        {
            "name": "Scene",
            "id": "scene",
            "versioned_id": "scene",
            "settings": {
                "id_counter": 1,
                "custom_size": false,
                "items": [
                    {
                        "name": "Screen",
                        "id": 1,
                        "visible": true,
                        "pos": {"x": 0.0, "y": 0.0},
                        "scale": {"x": 1.0, "y": 1.0},
                        "bounds_type": 2,
                        "bounds_align": 0,
                        "bounds": {"x": 1920.0, "y": 1080.0},
                        "align": 5
                    }
                ]
            }
        },
        {
            "name": "Screen",
            "id": "pipewire-screen-capture-source",
            "versioned_id": "pipewire-screen-capture-source",
            "settings": {"ShowCursor": true}
        }
    ]
}
EOF
        rm -f "$obs/safe_mode"
        echo "obs: prepared the profile and collection rach2-proof, recording into $rec"
        ;;
    unit)
        [ $# -eq 2 ] || fail "usage: obs.sh unit UNIT"
        files=''
        for f in "/etc/systemd/user/$2" "/etc/systemd/user/$2.d"/*.conf; do
            [ -f "$f" ] && files="$files $f"
        done
        [ -n "$files" ] || fail "no unit $2 in /etc/systemd/user"
        # shellcheck disable=SC2086 # files is a list of paths without spaces
        cmd=$(awk '
            /^\[/ { section = $0 }
            section == "[Service]" && /^ExecStart=/ {
                value = substr($0, 11)
                sub(/^[-@:+!]+/, "", value)
                cmd = value
            }
            END { print cmd }' $files)
        [ -n "$cmd" ] || fail "$2 has no ExecStart"
        echo "obs: $2 from$files: $cmd" >&2
        # shellcheck disable=SC2086 # the unit's command, split as systemd splits it
        exec $cmd
        ;;
    start)
        shift
        entry=''
        IFS=:
        for d in "${XDG_DATA_HOME:-$HOME/.local/share}" $XDG_DATA_DIRS; do
            if [ -f "$d/applications/com.obsproject.Studio.desktop" ]; then
                entry=$d/applications/com.obsproject.Studio.desktop
                break
            fi
        done
        unset IFS
        [ -n "$entry" ] || fail "no menu entry com.obsproject.Studio.desktop"
        cmd=$(sed -n '/^\[Desktop Entry\]/,/^\[/s/^Exec=//p' "$entry" | head -n 1 | sed 's/ %[A-Za-z]//g')
        echo "obs: entry $entry: $cmd" >&2
        # shellcheck disable=SC2086 # the entry's command, split as the menu splits it
        exec $cmd "$@"
        ;;
    *)
        fail "usage: obs.sh prepare REC | unit UNIT | start ARG..."
        ;;
esac
