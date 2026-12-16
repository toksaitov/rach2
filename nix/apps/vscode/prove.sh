#!/bin/sh
# Exercise the editor, integrated terminal and source control on a small tree.
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-code.XXXXXX")
cd "$work"

cat > main.c <<'C'
/* Print the result of a small calculation. */
#include <stdio.h>

/** Print the result and return success. */
int main(void)
{
    printf("%d\n", 6 * 7);
    return 0;
}
C
cat > Makefile <<'MAKE'
proof: main.c
	$(CC) $(CFLAGS) -o $@ main.c
MAKE
printf '/proof\n/code-link.html\n' > .gitignore
git init -q
git add Makefile main.c .gitignore
git -c user.name=Proof -c user.email=proof@example.invalid commit -qm 'Add sample project'
printf '<!doctype html><title>Code proof</title><a href="vscode://file/etc/os-release:1:1">Open Code</a>\n' > "$work/code-link.html"

printf 'Open Visual Studio Code from Development. Open this folder with File, Open Folder.\n%s\n' "$work"
printf 'Trust this generated folder when the editor asks.\n'
printf 'Open main.c and change 6 * 7 to 6 * 8. Save it.\n'
printf 'In the integrated terminal run make && ./proof. Expect 48.\n'
printf 'Open Source Control and inspect the change in main.c. Close and reopen the folder.\n'
printf 'Use Help, Check for Updates. Note the offer and leave the installed package in place.\n'
printf 'Switch to Russian and change the editor font size. Reopen and check both settings.\n'
printf 'Open %s in Firefox and follow its link. Confirm the prompt in Code and check that it opens /etc/os-release.\n' "$work/code-link.html"
printf 'Verify the edit is still there. Close the editor and type yes here.\n'
read -r answer
[ "$answer" = yes ]
[ -x proof ]
[ "$(./proof)" = 48 ]
[ "$(git diff --name-only)" = main.c ]
git diff | grep -F '+    printf("%d\n", 6 * 8);'
printf 'code-proof: saved edit, diff and project build passed\n'
