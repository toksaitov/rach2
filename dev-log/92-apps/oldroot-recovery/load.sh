#!/bin/sh
# load.sh: write as a desktop does, for oldcut.py's power cuts. Each line
# a file holds names the file, its version and its line, so that a reader can
# tell its own bytes from another file's. Before a change to a file that was
# synced, and after each sync, it says so on the console and waits for the
# host's answer, so that the host knows how far the disk's log had come.
D=/home/test/desk
R=${1:-8}

# Print N lines of file NAME at version V.
pat() {
    awk -v n="$1" -v v="$2" -v c="$3" 'BEGIN { for (i = 0; i < c; i++) printf "%s v%s line %d .................................\n", n, v, i }'
}
# Say that PATH, which has its name in TAG, is synced, and wait.
synced() {
    set -- "$1" "$2" "$(sha256sum "$1" | cut -d' ' -f1)" "$(stat -c '%s %a %u %g' "$1")"
    echo "SYNCED $1 $2 $3 $4"
    read -r go
}
# Say that PATH is about to change or go, and wait.
change() {
    echo "CHANGE $1"
    read -r go
}

mkdir -p $D/small $D/keep $D/tree && cd $D || exit 1
sync
echo "LOAD start"
read -r go
r=1
while [ $r -le $R ]; do
    # Many small files, a few made another account's or private.
    i=1
    while [ $i -le 30 ]; do
        pat small.$r.$i $r 20 > small/$r.$i
        i=$((i + 1))
    done
    chown 1000:1000 small/$r.1 small/$r.2
    chmod 600 small/$r.3
    # A file that grows.
    [ $r -eq 1 ] || change grow.log
    pat grow $r 50 >> grow.log
    # A rename over a file, with no sync.
    [ $r -eq 1 ] || change doc.txt
    pat doc $r 60 > doc.txt.tmp
    mv doc.txt.tmp doc.txt
    # Deletions.
    if [ $r -gt 2 ]; then
        for f in small/$((r - 2)).*; do change "$f"; done
        rm -f small/$((r - 2)).*
    fi
    # Directories made and removed.
    mkdir -p tree/$r/a/b/c
    pat leaf.$r $r 10 > tree/$r/a/b/c/leaf
    if [ $r -gt 1 ]; then
        change tree/$((r - 1))/a/b/c/leaf
        rm -rf tree/$((r - 1))
    fi
    # A synced save, as an editor saves: the new bytes to a second name,
    # synced, renamed over the file, and the directory synced.
    pat save $r 80 > save.txt.new
    sync save.txt.new
    [ $r -eq 1 ] || change save.txt
    mv save.txt.new save.txt
    sync .
    synced save.txt save
    # A new file kept from now on, synced with its directory.
    pat keep.$r $r 40 > keep/$r
    chmod 640 keep/$r
    chown 1000:1000 keep/$r
    sync keep/$r
    sync keep
    synced keep/$r keep.$r
    # Every other round, a sync of everything, and each file named.
    if [ $((r % 2)) -eq 0 ]; then
        sync
        for f in small/* keep/* grow.log doc.txt save.txt tree/*/a/b/c/leaf; do
            case $f in
            small/*) t=small.${f#small/} ;;
            keep/*) t=keep.${f#keep/} ;;
            grow.log) t=grow ;;
            doc.txt) t=doc ;;
            save.txt) t=save ;;
            tree/*) t=leaf.${f#tree/}; t=${t%%/*} ;;
            esac
            synced "$f" "$t"
        done
    fi
    r=$((r + 1))
done
echo "LOAD end"
