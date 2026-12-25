# Set up a recovery login and print its repair commands.

export PATH=/bin:/usr/bin:/sbin
export HOME="${HOME:-/root}"
cd "$HOME"

(
    # Print the installed root's device, or fail if it cannot be identified.
    recovery_root() {
        boot=$(awk '
            {
                for (i = 1; i <= NF; i++) {
                    if ($i == "rach2.slot=recovery") recovery = 1
                    if ($i ~ /^rach2[.]boot=/) {
                        boot = $i
                        sub(/^rach2[.]boot=/, "", boot)
                        count++
                    }
                }
            }
            END {
                if (recovery && count == 1 && boot ~ /^(GPTID|MBRID)=[0-9A-Fa-f-]+,1$/)
                    print boot
            }' /proc/cmdline)
        case "$boot" in
            GPTID=*) table=gpt ;;
            MBRID=*) table=mbr ;;
            *) return 1 ;;
        esac
        id=$(printf '%s\n' "${boot#*=}" | tr 'A-F' 'a-f')
        id=${id%,1}
        disk=
        for n in $(awk -v table="$table" '$1 == "disk" && $6 == table {print $2}' /proc/disk); do
            actual=$(diskctl id "/dev/disk$n" 2>/dev/null) || continue
            [ "$actual" = "$id" ] || continue
            [ -z "$disk" ] || return 1
            disk=$n
        done
        [ -n "$disk" ] || return 1

        entry=$(awk -v disk="$disk" -v table="$table" '
            $1 == "part" && $2 == disk &&
                ((table == "gpt" && $3 == 3) ||
                 (table == "mbr" && $6 == "mbr:83")) {entry = $3; count++}
            END {if (count == 1) print entry}' /proc/disk)
        [ -n "$entry" ] && [ -e "/dev/disk${disk}p$entry" ] || return 1
        printf '/dev/disk%sp%s\n' "$disk" "$entry"
    }

    # Print the data partition of the disk that the root $1 is on, which is
    # known by the label its volume has, or nothing.
    recovery_data() {
        blkid "${1%p*}"p* | sed -n 's/^\([^:]*\):.* LABEL="Rach2 data" .*/\1/p' | head -n 1
    }

    data=
    if root=$(recovery_root); then
        check="/sbin/e2fsck $root"
        data=$(recovery_data "$root")
    else
        check=rach2-recover
    fi
    if [ -n "$data" ]; then
        sed "s|@CHECK@|$check|; s|@DATA@|$data|" /etc/motd
    else
        sed "s|@CHECK@|$check|; /@DATA@/d" /etc/motd
    fi
)
