/* Deployment-only SSH commands. Case control and verdicts stay in etude. */
#define _POSIX_C_SOURCE 200809L
#include "deploy.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Check the installed machine_identity.sh contract in the same remote
 * process immediately before its write or signal. A trial root runs the
 * candidate slot's kernel, so `trialroot` checks that slot's bytes. On a
 * NixOS root `bootctl` is systemd's and Rach2's is `rach2-bootctl`. Every
 * substituted remote value is restricted to one shell word by nd_options. */
int nd_identity(struct nd_deploy *d, char *prefix, size_t size)
{
    const struct nd_config *c = &d->c;
    return nd_format(
        prefix, size,
        "set -eu; test \"$(cat /sys/class/net/eth0/address)\" = '%s'; "
        "slot=$(sed -n 's/.*rach2\\.slot=\\([a-z]*\\).*/\\1/p' /proc/cmdline); "
        "test \"$slot\" = '%s'; "
        "status=$($(command -v rach2-bootctl || echo bootctl) status); "
        "printf '%%s\\n' \"$status\" | grep -Eq '^bootctl: next_entry: (empty|absent)'; "
        "kslot=$slot; test \"$kslot\" != trialroot || kslot=candidate; "
        "runs=$(printf '%%s\\n' \"$status\" | awk -v s=\"$kslot:\" "
        "'$2 == s && $3 == \"runs:\" { for (i = 4; i <= NF; i++) print $i }'); "
        "if test -z \"$runs\"; then runs=$(printf '%%s\\n' \"$status\" | awk -v s=\"$kslot:\" "
        "'$2 == s && $3 == \"first\" { sub(\",\", \"\", $5); print $5 \"+\" $6 }'); fi; "
        "test -n \"$runs\"; "
        "sum=$(for r in $runs; do dd if=/dev/bootpart bs=512 skip=\"${r%%+*}\" "
        "count=\"${r#*+}\" 2>/dev/null; done | head -c %llu | sha256sum); "
        "test \"${sum%%%% *}\" = '%s'; "
        "printf 'native-deploy: verified %s mac %s slot %%s kernel %%s\\n' \"$slot\" '%s' >&2; ",
        c->mac, c->slot, (unsigned long long)c->kernel_size, c->kernel_sha, c->host, c->mac,
        c->kernel_sha);
}

/**
 * Upload the payload's archive to TARGET over SSH, check and unpack it; 1 when
 * the remote command passed. The test account of maps is the run's, below.
 */
int nd_stage(struct nd_deploy *d)
{
    struct nd_process *process = NULL;
    char guard[4096], command[16384];
    const struct nd_config *c = &d->c;
    if (!nd_identity(d, guard, sizeof(guard)) ||
        !nd_format(
            command, sizeof(command),
            "%s test ! -L '%s'; umask 077; if test ! -e '%s'; then mkdir -m 711 '%s'; fi; "
            "test \"$(stat -c '%%u:%%a' '%s')\" = '0:711'; "
            "transfer='%s/transfer-%s'; dest='%s/p-%.16s'; "
            "test ! -e \"$dest\"; test ! -L \"$dest\"; mkdir -m 700 \"$transfer\"; "
            "upload=\"$transfer/archive.tar.gz\"; made=; "
            "cleanup() { status=$?; rm -rf \"$transfer\"; "
            "if test -n \"$made\"; then rm -rf \"$dest\"; fi; exit \"$status\"; }; "
            "trap cleanup EXIT; trap 'exit 143' TERM; trap 'exit 130' INT; trap 'exit 129' HUP; "
            "cat > \"$upload\"; sum=$(sha256sum \"$upload\"); "
            "test \"${sum%%%% *}\" = '%s'; "
            "printf 'native-deploy: upload verified\\n' >&2; "
            "mkdir -m 700 \"$dest\"; made=yes; "
            "tar -xzf \"$upload\" -C \"$dest\"; "
            "printf 'native-deploy: extraction complete\\n' >&2; "
            "(cd \"$dest/tree\"; sha256sum -c assets.sha256); "
            "printf 'native-deploy: assets verified\\n' >&2; "
            "printf '%%s\\n' '%s' > \"$dest/archive.sha256\"; "
            "made=; printf 'native-deploy: staged %%s\\n' \"$dest\"; ",
            guard, c->target, c->target, c->target, c->target, c->target, c->run, c->target,
            c->archive_sha, c->archive_sha, c->archive_sha))
        return 0;
    return nd_ssh(d, "stage", command, c->archive, &process) == 0;
}

/* The receipt records a random owner token plus the PID, the kernel start
 * identity across exec and the kernel's boot_id, which every boot has and no
 * program writes. Cleanup cannot signal another deployment's process, or one
 * that reused the recorded PID. A controller or a collection of an older
 * deployment recorded instead the etude boot token of
 * /dev/shm/etude-guest-boot, which lives as long as the boot, so a recorded
 * boot is this boot's when it is the boot_id or that token. A controller claim
 * or a collection lock of another boot belongs to a process that no longer
 * exists, and is cleared with a line that names it, unless it is of the etude
 * token's form and its recorded PID still runs with the recorded start; a
 * collection lock of this boot, or one with no owner record, is refused by
 * name. The etude boot token is read only from a regular file of the caller's,
 * 64 bytes long and writable by no one else, as tools/etude/boot_identity.c
 * reads it; when it cannot be, a recorded boot of hexadecimal digits alone, as
 * the token is, may be this boot's and is kept. Every change of the collection
 * lock, the setup's clearing of a stale one and the collection's making and
 * release of its own, writes STATE/collection.journal first, with the owner
 * record of the lock it changes, and removes it once the change is whole, so
 * that a journal seen under the flock below was left by a process stopped
 * midway: the setup then removes the lock when its owner record is absent, the
 * one the journal names or the start of it, as a stopped write leaves, keeps a
 * lock of any other owner, refuses while a process whose arguments begin with
 * etude, run and native runs on the machine, as a collection staged before the
 * flock may without taking it, removes with a lock that has no owner record
 * only an empty owner file, so that its rmdir(1) fails should an owner appear
 * meanwhile, and removes the journal, with a line that names what it removed.
 * KRFFS, the root of the installed machine, refuses a directory's rename, so
 * the lock cannot move aside before its removal. The look at the claims and the
 * lock, their removal and the making of this run's claim hold flock(1) on
 * STATE/collection.serial, which the collection holds while it takes or
 * releases its lock and the cleanup while it looks at or removes its claim, so
 * that no setup removes a claim or a lock made after its reading. A claim
 * already gone counts as cleared, and the record of an account that a cleared
 * claim's run made passes to this run, whose cleanup removes the account. The
 * etude boot token is still published for the measurement contexts that read
 * it. */
static int run_setup(struct nd_deploy *d, char *setup, size_t size)
{
    const struct nd_config *c = &d->c;
    return nd_format(
        setup, size,
        "dest='%s/p-%.16s'; test \"$(cat \"$dest/archive.sha256\")\" = '%s'; "
        "claim='%s/controller-%s'; test ! -e '%s/results-%s'; umask 077; "
        "bootfile=/dev/shm/etude-guest-boot; if test ! -e \"$bootfile\"; then "
        "(scratch=/dev/shm/etude-boot-%s; mkdir -m 700 \"$scratch\"; "
        "trap 'rm -rf \"$scratch\"' EXIT; trap 'exit 143' TERM; "
        "trap 'exit 130' INT; trap 'exit 129' HUP; umask 022; "
        "printf '%%s' '%s' > \"$scratch/value\"; "
        "ln \"$scratch/value\" \"$bootfile\" || test -f \"$bootfile\"); fi; "
        "boot=$(cat /proc/sys/kernel/random/boot_id); "
        "case $boot in *[!0-9a-f-]*|'') exit 1;; esac; "
        "token=; if test -f \"$bootfile\" && test ! -L \"$bootfile\"; then "
        "me=$(id -u); case $(stat -c '%%u:%%a:%%s' \"$bootfile\" 2>/dev/null) in "
        "\"$me\":644:64|\"$me\":600:64|\"$me\":444:64|\"$me\":400:64) "
        "token=$(head -c 64 \"$bootfile\") || token=;; esac; fi; "
        "case $token in *[!0-9a-f]*) token=;; esac; test ${#token} -eq 64 || token=; "
        "thisboot() { test \"$1\" = \"$boot\" && return 0; "
        "if test -n \"$token\"; then test \"$1\" = \"$token\"; return; fi; "
        "case $1 in *[!0-9a-f]*) return 1;; esac; }; "
        "alive() { case $3 in *[!0-9a-f]*|'') return 1;; esac; "
        "case $1:$2 in *[!0-9:]*|:*|*:) return 1;; esac; w=$2; "
        "st=$(cat \"/proc/$1/stat\" 2>/dev/null) || return 1; st=${st##*) }; set -- $st; "
        "test \"${20:-}\" = \"$w\"; }; "
        "nul=; if (printf 'a\\000' | { IFS= read -r -d '' x && test \"$x\" = a; }) 2>/dev/null; "
        "then nul=yes; fi; "
        "etudeargs() { test \"$a1\" = run && test \"$a2\" = native && "
        "case $a0 in etude|*/etude) true;; *) false;; esac; }; "
        "running() { for p in /proc/[0-9]*; do test -r \"$p/cmdline\" || continue; "
        "if test -n \"$nul\"; then { IFS= read -r -d '' a0 && IFS= read -r -d '' a1 && "
        "IFS= read -r -d '' a2; } < \"$p/cmdline\" 2>/dev/null && etudeargs || continue; "
        "elif ! tr '\\0' '\\n' < \"$p/cmdline\" 2>/dev/null | { IFS= read -r a0 && "
        "IFS= read -r a1 && IFS= read -r a2 && etudeargs; }; then continue; fi; "
        "echo \"${p#/proc/}\"; return 0; done; return 1; }; "
        "refuse() { printf 'native-deploy: refused: %%s: cannot clear it\\n' \"$1\" >&2; "
        "exit 1; }; "
        "adopt=; state='%s/state'; test ! -L \"$state\"; "
        "mkdir -m 700 \"$state\" 2>/dev/null || test -d \"$state\"; "
        "exec 9> \"$state/collection.serial\"; flock 9; "
        "for old in '%s'/controller-*; do test -f \"$old/identity\" || continue; "
        "oboot=; read opid oborn oboot < \"$old/identity\" || true; "
        "test -n \"$oboot\" && ! thisboot \"$oboot\" || continue; "
        "! alive \"$opid\" \"$oborn\" \"$oboot\" || continue; "
        "rm -f \"$old/identity\" \"$old/owner\"; "
        "if test -f \"$old/account\"; then rm -f \"$old/account\"; adopt=yes; fi; "
        "rmdir \"$old\" || test ! -e \"$old\" || "
        "refuse \"$old\"; "
        "printf 'native-deploy: cleared: %%s: pid %%s of boot %%s\\n' "
        "\"$old\" \"$opid\" \"$oboot\" >&2; done; "
        "lock=\"$state/collection.lock\"; journal=\"$state/collection.journal\"; "
        "if test -f \"$journal\"; then jop=; jrec=; read jop jrec < \"$journal\" || true; "
        "if test -d \"$lock\"; then jown=; "
        "test ! -f \"$lock/owner\" || read jown < \"$lock/owner\" || true; "
        "case $jrec in \"$jown\"*) if rpid=$(running); then "
        "printf 'native-deploy: refused: %%s: a collection runs: pid %%s\\n' \"$lock\" \"$rpid\" "
        ">&2; "
        "exit 1; fi; if test -n \"$jown\" || test ! -s \"$lock/owner\"; then "
        "rm -f \"$lock/owner\"; fi; rmdir \"$lock\" || "
        "refuse \"$lock\"; "
        "printf 'native-deploy: cleared: %%s: left by a stopped change: %%s %%s\\n' \"$lock\" "
        "\"$jop\" \"$jrec\" >&2;; esac; fi; rm -f \"$journal\"; fi; "
        "held='held with no owner record'; "
        "if test -d \"$lock\" && test -f \"$lock/owner\"; then "
        "lpid=; lboot=; read lpid lborn lboot < \"$lock/owner\" || true; "
        "held=\"held by pid $lpid of boot $lboot\"; "
        "if test -n \"$lboot\" && test \"$lboot\" != - && ! thisboot \"$lboot\" && "
        "! alive \"$lpid\" \"$lborn\" \"$lboot\"; then "
        "printf 'clear %%s %%s %%s\\n' \"$lpid\" \"$lborn\" \"$lboot\" > \"$journal\"; "
        "rm -f \"$lock/owner\"; rmdir \"$lock\" || refuse \"$lock\"; rm -f \"$journal\"; "
        "printf 'native-deploy: cleared: %%s: %%s\\n' \"$lock\" \"$held\" >&2; fi; fi; "
        "if test -d \"$lock\"; then "
        "printf 'native-deploy: refused: %%s: %%s\\n' \"$lock\" \"$held\" >&2; "
        "exit 1; fi; "
        "mkdir -m 700 \"$claim\"; printf '%%s\\n' '%s' > \"$claim/owner\"; "
        "start=$(awk '{print $22}' /proc/$$/stat); "
        "printf '%%s %%s %%s\\n' \"$$\" \"$start\" \"$boot\" > \"$claim/identity\"; "
        "exec 9>&-; ",
        c->target, c->archive_sha, c->archive_sha, c->target, c->run, c->target, c->run, c->nonce,
        c->nonce, c->target, c->target, c->nonce);
}
/* The test account of maps for the run, which goes on the collection's
 * command line, after the setup has made the claim. A machine without it gets
 * it with the uid maps gives, its home TARGET/account, and the claim records
 * that the run made it, before it exists, so that the remote cleanup removes
 * one made in part too. A root with BusyBox makes it with BusyBox's adduser,
 * and NixOS with shadow's useradd. An account of the name and the uid maps
 * gives is one a deployment made, and so is one that a cleared claim recorded;
 * the run takes it over. Any other keeps its uid, as a trial root keeps the GNU
 * image's, unless that uid is root's or a mapped native id, which a case's own
 * ids may take. */
static int run_account(struct nd_deploy *d, char *out, size_t size)
{
    const struct nd_config *c = &d->c;
    return nd_format(
        out, size,
        "if id '%s' >/dev/null 2>&1; then "
        "if test -n \"$adopt\" || test \"$(id -u '%s')\" = %u; then : > \"$claim/account\"; fi; "
        "else : > \"$claim/account\"; if test -x /bin/busybox; then "
        "grep -q '^%s:' /etc/group || /bin/busybox addgroup -g %u '%s'; "
        "/bin/busybox adduser -D -u %u -G '%s' -h '%s/account' '%s'; "
        "else grep -q '^%s:' /etc/group || groupadd -g %u '%s'; "
        "useradd -M -u %u -g '%s' -d '%s/account' -s /bin/sh '%s'; fi; fi; "
        "uid=$(id -u '%s'); gid=$(id -g '%s'); "
        "case ' 0 %s ' in *\" $uid \"*) printf 'native-deploy: account %s: uid %%s "
        "is root or a mapped id\\n' \"$uid\" >&2; exit 1;; esac; "
        "home=$(awk -F: -v u='%s' '$1 == u { print $6 }' /etc/passwd); test -n \"$home\"; "
        "if test ! -d \"$home\"; then mkdir -p \"$home\"; chown \"$uid:$gid\" \"$home\"; fi; "
        "printf 'native-deploy: account %s has uid %%s\\n' \"$uid\" >&2; "
        "test ! -f \"$claim/account\" || "
        "printf 'native-deploy: account %s is the run\\047s, which its cleanup removes\\n' >&2; ",
        c->account, c->account, c->uid, c->account, c->uid, c->account, c->uid, c->account,
        c->target, c->account, c->account, c->uid, c->account, c->uid, c->account, c->target,
        c->account, c->account, c->account, c->ids, c->account, c->account, c->account, c->account);
}

/**
 * Write the names of the run's cases, one a line, to LOGS/cases, the standard
 * input of the run's command, and its path to `path` of `size` bytes; 1, or 0
 * with a line on stderr that says why not.
 */
static int run_cases(struct nd_deploy *d, char *path, size_t size)
{
    const struct nd_config *c = &d->c;
    FILE *file;
    int n, ok = 1;
    if (!nd_format(path, size, "%s/cases", c->logs))
        return 0;
    file = fopen(path, "w");
    if (file != NULL) {
        for (n = 0; n < c->ncases; n++)
            ok &= fprintf(file, "%s\n", c->cases[n]) >= 0;
        ok &= fclose(file) == 0;
    }
    if (file == NULL || !ok) {
        fprintf(stderr, "native-deploy: refused: cannot write %s: %s\n", path, strerror(errno));
        return 0;
    }
    return 1;
}

/* The collection's command line. The names of its cases come on standard input
 * and not in the command, since Dropbear refuses a command past 9000
 * characters and the setup takes most of them. They are counted, since a list
 * cut short would leave cases out and an empty one stands for every case;
 * nd_options has checked that no name has a character that the shell reads.
 * Under systemd the root's mounts are shared, and a case's mount, of a volume
 * or of its own /proc, would appear in every namespace of the machine and stay
 * there; so on such a root the collection runs in a mount namespace whose
 * mounts are private. */
static int run_arguments(struct nd_deploy *d, char *command, size_t size)
{
    const struct nd_config *c = &d->c;
    const char *build = !strcmp(c->architecture, "i686") ? "build" : "build/x86_64";
    char account[4096];
    if (!run_account(d, account, sizeof(account)))
        return 0;
    return nd_format(
        command, size,
        "private=; names=$(cat); set -- $names; test $# -eq %d || { "
        "printf 'native-deploy: refused: %%s of the names of %d cases came\\n' $# >&2; "
        "exit 1; }; "
        "%sif awk '$5 == \"/\" && / shared:/ { s = 1 } END { exit !s }' "
        "/proc/self/mountinfo; then private='unshare -m --propagation private'; fi; "
        "exec $private \"$dest/tree/%s/tests/native/etude\" run native %s "
        "--tree \"$dest/tree\" --arch '%s' "
        "--guest \"$dest/tree/%s/tools/etude/guest/etude-guest\" "
        "--state '%s/state' --stage \"$dest/stage\" --results '%s/results-%s' "
        "--run '%s' --purpose '%s' --machine-id '%s' --kernel-sha256 '%s' --peer "
        "'%s:%u' --outside-peer '%s' --interface '%s' "
        "--address '%s' --gateway '%s' --far '%s' --empty '%s' --silent '%s' "
        "-- \"$@\"",
        c->ncases, c->ncases, account, build, !strcmp(c->mode, "proof") ? "proof" : "",
        c->architecture, build, c->target, c->target, c->run, c->run, c->purpose, c->mac,
        c->kernel_sha, c->peer, c->echo_port, c->peer, c->interface, c->network, c->gateway, c->far,
        c->empty, c->silent);
}
int nd_run(struct nd_deploy *d)
{
    struct nd_process *process = NULL;
    char guard[4096], setup[8192], arguments[8192], command[24576], cases[4096];
    if (!nd_identity(d, guard, sizeof(guard)) || !run_setup(d, setup, sizeof(setup)) ||
        !run_arguments(d, arguments, sizeof(arguments)) ||
        !nd_format(command, sizeof(command), "%s%s%s", guard, setup, arguments) ||
        !run_cases(d, cases, sizeof(cases)))
        return -1;
    d->remote_started = 1;
    return nd_ssh(d, "collection", command, cases, &process);
}
/* Stop this deployment's controller and remove its claim. Every look at the
 * claim holds flock(1) on STATE/collection.serial, as the setup does, which
 * makes STATE if it is absent; the setup writes a claim whole under that lock,
 * so a claim seen under it is complete or was left by a writer that died. The
 * first look reads the receipt; the wait for the recorded process to end then
 * runs outside the lock, since the collection takes it to release its own;
 * the second look checks the collection lock and the claim again and removes
 * the claim. A claim absent at the second look counts as removed, and one with
 * no owner record, which only a dead writer leaves, is removed, with a line
 * that says so once its rmdir has succeeded. A claim whose recorded process
 * still runs in this boot fails the cleanup, and so does a claim of another
 * deployment. Before the claim goes, the test account that the run made, by
 * the claim's record, goes with its group and its home under TARGET, so that
 * nothing of the run's is left at the machine's login. */
int nd_remote_cleanup(struct nd_deploy *d)
{
    struct nd_process *process = NULL;
    char guard[4096], command[8192];
    if (!nd_identity(d, guard, sizeof(guard)) ||
        !nd_format(command, sizeof(command),
                   "%s claim='%s/controller-%s'; receipt=\"$claim/identity\"; state='%s/state'; "
                   "valid() { case $pid:$born in *[!0-9:]*|:*|*:) return 1;; esac; "
                   "test \"$pid\" -gt 1 && test \"$born\" -gt 0; }; "
                   "alive() { test \"$boot\" = \"$(cat /proc/sys/kernel/random/boot_id)\" && "
                   "test -r /proc/$pid/stat && "
                   "test \"$(awk '{print $22}' /proc/$pid/stat 2>/dev/null)\" = \"$born\"; }; "
                   "serial() { exec 9> \"$state/collection.serial\"; flock 9; }; "
                   "umask 077; test ! -L \"$state\"; "
                   "mkdir -m 700 \"$state\" 2>/dev/null || test -d \"$state\"; "
                   "serial; waiting=; if test -d \"$claim\" && test -f \"$claim/owner\"; then "
                   "test \"$(cat \"$claim/owner\")\" = '%s'; "
                   "if read pid born boot 2>/dev/null < \"$receipt\"; then valid; waiting=yes; fi; "
                   "fi; exec 9>&-; "
                   "if test -n \"$waiting\"; then "
                   "while alive; do kill -TERM \"$pid\" || break; sleep 1; done; fi; "
                   "serial; test ! -d \"$state/collection.lock\"; "
                   "if test -d \"$claim\"; then orphan=; "
                   "if test -f \"$claim/owner\"; then test \"$(cat \"$claim/owner\")\" = '%s'; "
                   "if read pid born boot 2>/dev/null < \"$receipt\"; then valid; "
                   "if alive; then exit 1; fi; fi; else orphan=yes; fi; "
                   "if test -f \"$claim/account\"; then if id '%s' >/dev/null 2>&1; then "
                   "home=$(awk -F: -v u='%s' '$1 == u { print $6 }' /etc/passwd); "
                   "if test -x /bin/busybox; then /bin/busybox deluser '%s'; "
                   "else userdel -f '%s'; fi; "
                   "case $home in '%s'/?*) rm -rf \"$home\";; esac; fi; "
                   "if grep -q '^%s:' /etc/group; then if test -x /bin/busybox; then "
                   "/bin/busybox delgroup '%s'; else groupdel '%s'; fi; fi; "
                   "rm -f \"$claim/account\"; "
                   "printf 'native-deploy: removed the account %s that the run made\\n' >&2; fi; "
                   "rm -f \"$receipt\" \"$claim/owner\"; rmdir \"$claim\"; "
                   "if test -n \"$orphan\"; then "
                   "printf 'native-deploy: cleared: %%s: no owner record\\n' \"$claim\" >&2; fi; "
                   "fi; exec 9>&-; "
                   "printf 'native-deploy: remote controller ended\\n'",
                   guard, d->c.target, d->c.run, d->c.target, d->c.nonce, d->c.nonce, d->c.account,
                   d->c.account, d->c.account, d->c.account, d->c.target, d->c.account,
                   d->c.account, d->c.account, d->c.account))
        return 0;
    return nd_ssh(d, "remote-cleanup", command, NULL, &process) == 0;
}
int nd_fetch(struct nd_deploy *d)
{
    struct nd_process *process = NULL;
    char guard[4096], command[8192];
    if (!nd_identity(d, guard, sizeof(guard)) ||
        !nd_format(command, sizeof(command), "%s exec tar -czf - -C '%s' 'results-%s'", guard,
                   d->c.target, d->c.run))
        return 0;
    if (nd_ssh(d, "results-archive", command, NULL, &process) != 0)
        return 0;
    printf("native-deploy: remote results archive %s\n", process->out);
    return 1;
}
