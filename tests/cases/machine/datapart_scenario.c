/*
 * datapart_scenario.c: the scenario of machine.datapart.keep: the data
 * partition a new install makes, a file on it kept across an update of the
 * root, trial roots booted from it, the room `rach2-install --data` makes for
 * it on a disk installed without one, and its files kept by a second install.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lib_installer_repair.h"

/* The disks the installs write, and the root's size each one asks for. The
 * spare one's data partition is of more than 128 MiB, so that its volume has a
 * second group and a backup superblock there, in sector DATA_BACKUP of it. */
#define DATA_DISK   (256 * REPAIR_MIB)
#define DATA_SPARE  (384 * REPAIR_MIB)
#define DATA_ROOT   "96M"
#define DATA_BACKUP "262144"
#define DATA_USER   "alice"
#define DATA_PASS   "alices-own-password"

/* The data partition of a disk installed from the test stick, by the disk
 * GUID its image has (tools/image/mkdisk_grub.sh), and the trial roots on
 * it. */
#define DATA_SPEC  "GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001,6"
#define TRIAL_GOOD "/trial/root.img"
#define TRIAL_BAD  "/trial/bad.img"

/* A file that both the trial root and the data partition have, each with
 * its own text, in a directory both have too. */
#define DATA_BOTH "/home/both"

/** Report assertion `id` of a boot `d` that ran: held when it completed. */
static void judge_boot(struct etude_case *c, const char *id, const struct drive *d)
{
    repair_assert(c, id, !d->failed, d->why);
}

/**
 * Answer the installer's questions from the stick's volume on /m, onto
 * /dev/disk0, with `size` for the root, up to the one that starts the writing.
 */
static void install_answers(struct drive *d, const char *size)
{
    drive_send(d, "rach2-install --source /m");
    drive_expect(d, "disk shall Rach2 be written to");
    drive_send(d, "%s", "/dev/disk0");
    drive_expect(d, "the password for root");
    drive_send(d, "%s", REPAIR_NEWPASS);
    drive_expect(d, "again");
    drive_send(d, "%s", REPAIR_NEWPASS);
    drive_expect(d, "The name of the first account");
    drive_send(d, "%s", DATA_USER);
    drive_expect(d, "the password for " DATA_USER);
    drive_send(d, "%s", DATA_PASS);
    drive_expect(d, "again");
    drive_send(d, "%s", DATA_PASS);
    drive_expect(d, "uthorized keys");
    drive_send(d, "%s", "");
    drive_expect(d, "key for the recovery system");
    drive_send(d, "%s", "");
    drive_expect(d, "row the root");
    drive_send(d, "%s", size);
    drive_expect(d, "Time zone?");
    drive_send(d, "%s", "");
}

/** Answer every question of an install onto a disk with nothing to keep. */
static void install(struct drive *d, const char *size)
{
    install_answers(d, size);
    drive_expect(d, "Everything on /dev/disk0 is erased");
    drive_expect(d, "to go on, or stop to stop");
    drive_send(d, "%s", "/dev/disk0");
}

/**
 * Install with a data partition, put a file, the trial roots and the
 * partition's DATA_BOTH on it, update the root from the stick and read the
 * file back. The entry's line in /proc/disk is printed before and after the
 * update, as DATA= and AFTER=.
 */
static void install_keep(struct drive *d, struct etude_case *c)
{
    repair_recovery(d, c, "recovery");
    install(d, DATA_ROOT);
    drive_expect(d, "Rach2 data, is sectors");
    drive_expect(d, "making the data partition's file system on /dev/disk0p6");
    drive_expect(d, "growing the root to " DATA_ROOT ", up to the data partition");
    drive_expect(d, "installed:");
    drive_send(d, "%s", "grep '^part 0 6 ' /proc/disk | sed s/^/DATA=/; echo LISTED\"\"DATA");
    drive_expect(d, "LISTEDDATA");
    drive_send(d,
               "mkdir -p /d && mount -t ext4 /dev/disk0p6 /d && mkdir -p /d/trial && "
               "echo kept-across-the-update > /d/kept && cp /m/%s /d%s && "
               "dd if=/dev/zero of=/d%s bs=1048576 count=4 2>/dev/null && mkdir -p /d/home && "
               "echo partition > /d%s && umount /d && echo DATA\"\"WRITTEN",
               REPAIR_ROOT_NAME, TRIAL_GOOD, TRIAL_BAD, DATA_BOTH);
    drive_expect(d, "DATAWRITTEN");
    drive_send(d, "rach2-install --update /m/%s /dev/disk0", REPAIR_ROOT_NAME);
    drive_expect(d, "updated:");
    drive_send(d, "%s",
               "grep '^part 0 6 ' /proc/disk | sed s/^/AFTER=/; mount -t ext4 -o ro /dev/disk0p6 "
               "/d && cat /d/kept && umount /d && /sbin/e2fsck -fn /dev/disk0p6 > /dev/null && "
               "echo DATA\"\"CLEAN");
    drive_expect(d, "kept-across-the-update");
    drive_expect(d, "DATACLEAN");
    drive_send(d, "%s", "umount /m; echo INSTALL\"\"DONE");
    drive_expect(d, "INSTALLDONE");
}

/**
 * Judge that the data partition's entry is the same before and after the
 * update, from the DATA= and AFTER= lines of the console of boot `d`.
 */
static void judge_entry(struct etude_case *c, const struct drive *d)
{
    char before[200] = "", after[200] = "", detail[440];
    char *text = drive_console(d);
    int held = 0;

    if (text != NULL) {
        held = text_field(text, "DATA=part 0 6 ", 1, before, sizeof(before)) == 0 &&
               text_field(text, "AFTER=part 0 6 ", 1, after, sizeof(after)) == 0 &&
               strstr(before, "Rach2 data") != NULL && strcmp(before, after) == 0;
        free(text);
    }
    snprintf(detail, sizeof(detail), "before the update '%s', after it '%s'", before, after);
    repair_assert(c, "entry-kept", held, detail);
}

/**
 * Log in to the installed root as the install left it and arm trial root
 * `path`, after committing the boot when `commit` is set, then power off.
 */
static void arm(struct drive *d, struct etude_case *c, const char *path, int commit)
{
    repair_login(d, c, "installed", REPAIR_NEWPASS);
    if (commit) {
        drive_send(d, "%s", "bootctl commit");
        drive_expect(d, "committed: the candidate is the saved default");
    }
    drive_send(d, "bootctl rootimage %s:%s", DATA_SPEC, path);
    drive_expect(d, "bootctl: armed: the next boot starts the candidate's kernel");
    drive_send(d, "%s", "poweroff");
    drive_wait_end(d);
}

/** Boot the broken trial root: the kernel refuses it and restarts. */
static void boot_bad(struct drive *d, struct etude_case *c)
{
    drive_boot(d, c, "installed", NULL);
    drive_expect(d, "root: image: " TRIAL_BAD " on ");
    drive_expect(d, "refused: the root image did not come up; restarting into the saved default");
    drive_expect(d, "shutdown: Stopping the system");
    drive_wait_end(d);
}

/**
 * Boot the installed root, see that the candidate's line started it, and
 * power off. A boot cut here would leave the files of /var/run that init has
 * just removed for e2fsck, and the restart after the next boot would be
 * recovery's check in place of the installed root (bootctl(8), `booted`).
 */
static void boot_installed(struct drive *d, struct etude_case *c)
{
    repair_login(d, c, "installed", REPAIR_NEWPASS);
    drive_send(d, "%s", "grep -q rach2.slot=candidate /proc/cmdline && echo CANDI\"\"DATE");
    drive_expect(d, "CANDIDATE");
    drive_send(d, "%s", "poweroff");
    drive_wait_end(d);
}

/**
 * Check in the trial root that a path from the root names the image's file
 * and never the data partition's of the same name. Each step looks at the
 * partition's name through /data first, so that a walk by the name cache
 * alone finds it there if it starts at the partition: the root the kernel
 * mounted first and put the image over. The image's file is made, read,
 * written again and removed by its path from the root, and the partition's
 * keeps its text; a file that the partition alone has is not there.
 */
static void both_sides(struct drive *d)
{
    drive_send(d, "%s",
               "cat /data" DATA_BOTH "; mkdir -p /home; echo image > " DATA_BOTH
               "; echo MADE=$(cat " DATA_BOTH "),$(cat /data" DATA_BOTH ")");
    drive_expect(d, "MADE=image,partition");
    drive_send(d, "%s",
               "cat /data" DATA_BOTH "; echo again >> " DATA_BOTH "; echo WROTE=$(cat " DATA_BOTH
               "),$(cat /data" DATA_BOTH ")");
    drive_expect(d, "WROTE=image again,partition");
    drive_send(d, "%s",
               "cat /data" DATA_BOTH "; rm " DATA_BOTH "; test -e " DATA_BOTH
               " || echo GONE=$(cat /data" DATA_BOTH ")");
    drive_expect(d, "GONE=partition");
    drive_send(d, "%s",
               "ls -l /data" TRIAL_GOOD "; test -e " TRIAL_GOOD " || echo ONLY\"\"PARTITION");
    drive_expect(d, "ONLYPARTITION");
}

/**
 * Check in the trial root that a mount has one number: the one that the
 * descriptor of its root directory gives, which statx gives too, is that of
 * the mount's line in /proc/self/mountinfo, for the root and for the data
 * partition, whose records the kernel exchanged when it put the image over.
 */
static void mount_numbers(struct drive *d)
{
    drive_send(d, "%s",
               "for p in / /data; do exec 7< $p; "
               "n=$(sed -n 's,^mnt_id:[^0-9]*,,p' /proc/self/fdinfo/7); exec 7<&-; "
               "grep -q \"^$n [0-9]* [0-9:]* / $p \" /proc/self/mountinfo && "
               "echo \"NUMBER of $p agrees\"; done");
    drive_expect(d, "NUMBER of / agrees");
    drive_expect(d, "NUMBER of /data agrees");
}

/**
 * Boot the good trial root, which has the image's own password, and read
 * its line, its mounts and their numbers, the files both sides have and what
 * bootctl says of the boot.
 */
static void boot_good(struct drive *d, struct etude_case *c, const char *password)
{
    repair_login(d, c, "installed", password);
    drive_send(d, "%s", "grep -q rach2.slot=trialroot /proc/cmdline && echo TRIAL\"\"LINE");
    drive_expect(d, "TRIALLINE");
    drive_send(d, "%s",
               "echo MOUNTS=$(grep -c -e '^/dev/loop0 / ext2' -e '^/dev/disk0p6 /data ext4' "
               "/proc/mounts)");
    drive_expect(d, "MOUNTS=2");
    mount_numbers(d);
    both_sides(d);
    drive_send(d, "%s", "test -f /data/kept && bootctl status | grep booted:");
    drive_expect(d, "bootctl: booted: trialroot");
    drive_send(d, "%s", "poweroff");
    drive_wait_end(d);
}

/**
 * Put a file with the line `text` on the data partition and give its
 * superblock a mount count that its checksum does not cover, as a power cut
 * between the two sectors of its write leaves one.
 */
static void tear_volume(struct drive *d, const char *text)
{
    drive_send(d,
               "mkdir -p /d && mount -t ext4 /dev/disk0p6 /d && echo %s > /d/kept && "
               "umount /d && dd if=/dev/disk0p6 of=/tmp/sb bs=512 skip=2 count=1 && "
               "printf '\\007' | dd of=/tmp/sb bs=1 seek=52 conv=notrunc && "
               "dd if=/tmp/sb of=/dev/disk0p6 bs=512 seek=2 conv=notrunc && sync && "
               "{ /sbin/e2fsck -fn /dev/disk0p6 > /dev/null 2>&1 || echo SUPER\"\"TORN; }",
               text);
    drive_expect(d, "SUPERTORN");
}

/**
 * Leave a file on a data partition that waits for a check, and run
 * `rach2-install --data` again: it mends the volume and makes none over it, and
 * the file is there.
 */
static void room_kept(struct drive *d)
{
    tear_volume(d, "kept-by-the-run");
    drive_send(d, "rach2-install --data /dev/disk0 %s; echo THIRD=$?", DATA_ROOT);
    drive_expect(d, "checking the file system that /dev/disk0p6 has");
    drive_expect(d, "has its file system already");
    drive_expect(d, "THIRD=0");
    drive_send(d, "%s", "mount -t ext4 -o ro /dev/disk0p6 /d && cat /d/kept && umount /d");
    drive_expect(d, "kept-by-the-run");
}

/**
 * Take the first superblock of the data partition's volume away, as a stray
 * write does, and run `rach2-install --data` again: it finds the backup, makes
 * nothing and names the command that mends the volume, after which the file
 * that `room_kept` wrote is there.
 */
static void room_lost(struct drive *d)
{
    drive_send(d, "%s",
               "dd if=/dev/zero of=/dev/disk0p6 bs=512 seek=2 count=2 conv=notrunc && sync && "
               "echo SUPER\"\"LOST");
    drive_expect(d, "SUPERLOST");
    drive_send(d, "rach2-install --data /dev/disk0 %s; echo FOURTH=$?", DATA_ROOT);
    drive_expect(d, "run e2fsck -f -b 32768 -B 4096 /dev/disk0p6 first");
    drive_expect(d, "FOURTH=1");
    drive_send(d, "%s",
               "/sbin/e2fsck -fy -b 32768 -B 4096 /dev/disk0p6 > /dev/null; "
               "mount -t ext4 -o ro /dev/disk0p6 /d && cat /d/kept && umount /d");
    drive_expect(d, "kept-by-the-run");
}

/**
 * Give the backup superblock the number of another group, as a block that the
 * shrunk root left there has, and put a FAT volume at the partition's start:
 * `rach2-install --data` makes nothing over the FAT volume, and with that gone
 * takes the partition for one that a stopped run left without a file system and
 * makes it.
 */
static void room_other(struct drive *d)
{
    drive_send(d, "%s",
               "dd if=/dev/disk0p6 of=/tmp/sb bs=512 skip=" DATA_BACKUP " count=1 && "
               "printf '\\003' | dd of=/tmp/sb bs=1 seek=90 conv=notrunc && "
               "dd if=/tmp/sb of=/dev/disk0p6 bs=512 seek=" DATA_BACKUP " conv=notrunc && "
               "mkfs.vfat /dev/disk0p6 && sync && echo FAT\"\"MADE");
    drive_expect(d, "FATMADE");
    drive_send(d, "rach2-install --data /dev/disk0 %s; echo FIFTH=$?", DATA_ROOT);
    drive_expect(d, "has something else on it, and nothing was made over it");
    drive_expect(d, "vfat");
    drive_expect(d, "FIFTH=1");
    drive_send(d, "%s",
               "dd if=/dev/zero of=/dev/disk0p6 bs=65536 count=1 conv=notrunc && sync && "
               "echo FAT\"\"GONE");
    drive_expect(d, "FATGONE");
    drive_send(d, "rach2-install --data /dev/disk0 %s; echo SIXTH=$?", DATA_ROOT);
    drive_expect(d, "making the data partition's file system on /dev/disk0p6");
    drive_expect(d, "SIXTH=0");
}

/**
 * Leave another file on a data partition that waits for a check, and install
 * again with a root of the size it has: the last screen names the partition,
 * the installer mends its volume, and the file is there.
 */
static void room_again(struct drive *d)
{
    tear_volume(d, "kept-by-the-install");
    install_answers(d, DATA_ROOT);
    drive_expect(d, "Data partition: /dev/disk0p6 has files from before");
    drive_expect(d, "Everything else on /dev/disk0 is erased");
    drive_expect(d, "to go on, or stop to stop");
    drive_send(d, "%s", "/dev/disk0");
    drive_expect(d, "checking the file system that /dev/disk0p6 has");
    drive_expect(d, "has its file system already, which is kept with its files");
    drive_expect(d, "installed:");
    drive_send(d, "%s", "mount -t ext4 -o ro /dev/disk0p6 /d && cat /d/kept && umount /d");
    drive_expect(d, "kept-by-the-install");
}

/**
 * Install onto the spare disk with the root grown whole, then make room for
 * the data partition with `rach2-install --data`, twice, the second run
 * finding each step done, once more over a volume that waits for a check
 * (`room_kept`), and over one that lost its superblock (`room_lost`) and a FAT
 * one (`room_other`), and install again (`room_again`).
 */
static void make_room(struct drive *d, struct etude_case *c)
{
    repair_recovery(d, c, "room");
    install(d, "whole");
    drive_expect(d, "growing the root into the rest of the disk");
    drive_expect(d, "installed:");
    drive_send(d, "%s", "grep -c '^part 0 6 ' /proc/disk | sed s/^/ENTRIES=/");
    drive_expect(d, "ENTRIES=0");
    drive_send(d, "rach2-install --data /dev/disk0 %s; echo ROOM=$?", DATA_ROOT);
    drive_expect(d, "shrinking the file system on /dev/disk0p3 to " DATA_ROOT);
    drive_expect(d, "Rach2 data, is sectors");
    drive_expect(d, "making the data partition's file system on /dev/disk0p6");
    drive_expect(d, "made room:");
    drive_expect(d, "ROOM=0");
    drive_send(d, "rach2-install --data /dev/disk0 %s; echo AGAIN=$?", DATA_ROOT);
    drive_expect(d, "entry 6 is the data partition already");
    drive_expect(d, "has its file system already");
    drive_expect(d, "AGAIN=0");
    room_kept(d);
    room_lost(d);
    room_other(d);
    room_again(d);
    drive_send(d, "%s",
               "/sbin/e2fsck -fn /dev/disk0p3 > /dev/null && /sbin/e2fsck -fn /dev/disk0p6 > "
               "/dev/null && echo BOTH\"\"CLEAN");
    drive_expect(d, "BOTHCLEAN");
    drive_send(d, "%s", "umount /m; echo ROOM\"\"DONE");
    drive_expect(d, "ROOMDONE");
}

/**
 * Boot the disk given room, log in, and write to its data partition, which
 * init has mounted at /data by the line /etc/fstab gives it.
 */
static void room_boots(struct drive *d, struct etude_case *c)
{
    repair_login(d, c, "room-installed", REPAIR_NEWPASS);
    drive_send(d, "%s",
               "grep -q '^/dev/disk0p6 /data ext4 rw' /proc/mounts && echo here > /data/f && "
               "echo ROOM\"\"MOUNTED");
    drive_expect(d, "ROOMMOUNTED");
}

/**
 * Run one boot of the scenario with `run` and judge it as `id`.
 * @return 0, or 1 when the executor has stopped the case.
 */
static int boot_step(struct etude_case *c, const char *step, const char *id,
                     void (*run)(struct drive *, struct etude_case *))
{
    struct drive d;

    if (etude_step(c, step) != ETUDE_OK)
        return 1;
    run(&d, c);
    drive_stop(&d);
    if (drive_halted())
        return 1;
    judge_boot(c, id, &d);
    return 0;
}

/** Arm the broken trial root, committing the updated root first. */
static void arm_bad(struct drive *d, struct etude_case *c)
{
    arm(d, c, TRIAL_BAD, 1);
}

/** Arm the good trial root. */
static void arm_good(struct drive *d, struct etude_case *c)
{
    arm(d, c, TRIAL_GOOD, 0);
}

/**
 * Fill both disks with the pattern, so that they have no table, and run the
 * boots in order. Every boot runs and is judged whatever the one before it
 * did; a boot after a failed one fails by itself.
 */
int etude_scenario(struct etude_case *c)
{
    char password[128] = "";
    const char *names[] = {"target", "spare"};
    struct drive d;
    int ready = repair_password(c, password, sizeof(password)) == 0, i;
    const char *p;

    if (etude_step(c, "fill") != ETUDE_OK)
        return 1;
    for (i = 0; i < 2; i++) {
        p = etude_private_copy(c, names[i]);
        ready = ready && p != NULL && fill_pattern(p, i == 0 ? DATA_DISK : DATA_SPARE) == 0;
    }
    repair_assert(c, "setup", ready, "a disk could not be filled, or the password read");

    if (etude_step(c, "install") != ETUDE_OK)
        return 1;
    install_keep(&d, c);
    drive_stop(&d);
    if (drive_halted())
        return 1;
    judge_boot(c, "data-kept", &d);
    judge_entry(c, &d);

    if (boot_step(c, "arm-bad", "armed-bad", arm_bad) ||
        boot_step(c, "bad", "bad-refused", boot_bad) ||
        boot_step(c, "fell-back", "fell-back", boot_installed) ||
        boot_step(c, "arm-good", "armed-good", arm_good))
        return 1;

    if (etude_step(c, "good") != ETUDE_OK)
        return 1;
    boot_good(&d, c, password);
    drive_stop(&d);
    if (drive_halted())
        return 1;
    judge_boot(c, "trial-boots", &d);

    if (boot_step(c, "once", "trial-once", boot_installed) ||
        boot_step(c, "room", "room-made", make_room) ||
        boot_step(c, "room-boots", "room-boots", room_boots))
        return 1;
    repair_finish(c);
    return 0;
}
