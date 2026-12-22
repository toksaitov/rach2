#!/bin/sh
# home.sh: run in task 6778's guest as root: make the made-up home of `owner`,
# all of it dated 2026-12-01, with the stand-ins for the four programs from
# /root/standin.py, and a file in the machine's /tmp.
set -eu
PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
h=/home/owner
touch /tmp/machine-file
cd "$h"
mkdir -p .ssh .java .cache .config .local/share/Steam/config Ball/ProjectSettings Ball/Assets \
    Unity/Hub/Editor/6000.0.1f1/Editor
cp /root/.ssh/authorized_keys .ssh/ 2> /dev/null || cp -L /etc/ssh/authorized_keys.d/root .ssh/authorized_keys
mkdir -p .nix-profile/bin
cp /root/standin.py .nix-profile/
# The stand-ins' window program: a disk made before guest.nix named it has it
# in the store alone.
x=$(command -v xterm || ls -d /nix/store/*xterm*/bin/xterm | head -n 1)
[ -x "$x" ] || { echo "home: no xterm" >&2; exit 1; }
ln -sf "$x" .nix-profile/bin/xterm
for p in rider clion steam unity-standin; do
    printf '#!/bin/sh\nexec python3 %s/.nix-profile/standin.py %s "$@"\n' "$h" "$p" > ".nix-profile/bin/$p"
    chmod 755 ".nix-profile/bin/$p"
done
echo 'made up' > licence.txt
printf '"users"\n{\n\t"1"\n\t{\n\t\t"WantsOfflineMode"\t\t"0"\n\t\t"SkipOfflineModeWarning"\t\t"0"\n\t}\n}\n' \
    > .local/share/Steam/config/loginusers.vdf
echo 'm_EditorVersion: 6000.0.1f1' > Ball/ProjectSettings/ProjectVersion.txt
printf '#!/bin/sh\nexec /home/owner/.nix-profile/bin/unity-standin "$@"\n' > Unity/Hub/Editor/6000.0.1f1/Editor/Unity
chmod 755 Unity/Hub/Editor/6000.0.1f1/Editor/Unity
for p in rider clion steam unity-standin; do
    mkdir -p "Projects/$p/src"
    for f in old a mode times; do echo "$p $f" > "Projects/$p/$f.txt"; done
    head -c 300000 /dev/urandom > "Projects/$p/index.bin"
    i=0
    while [ $i -lt 500 ]; do
        i=$((i + 1))
        echo "$p $i" > "Projects/$p/src/$i.c"
    done
done
chown -R owner: "$h"
chmod 700 .ssh
find "$h" -depth -exec touch -h -d '2026-12-01 12:00' {} +
sync
echo "home: $(find "$h" | wc -l) files"
