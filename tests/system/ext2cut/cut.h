/*
 * cut.h: what the loads of the ext2cut guest share: the kernel's
 * arguments, the console the host reads, and the digest of a file by which
 * the host knows a synced file after a cut.
 */

#ifndef EXT2CUT_CUT_H
#define EXT2CUT_CUT_H

#include <sys/types.h>

#define VOLUME "/v"
/* The unit of a file's digest, whatever the volume's block. */
#define CHUNK  4096
/* A file's bytes are records of RECORD bytes, each naming the file, the
 * generation of its write and its own offset, as replay.py reads them. */
#define RECORD 32

extern char cmdline[4096];

void require(int ok, const char *what);
void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
const char *word(const char *key);
long opt(const char *key, long dflt);
const char *argument(const char *key, const char *dflt, char *buf, size_t room);
int mount_volume(const char *dev, unsigned long flags);
void remount(unsigned long flags);
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void change(const char *path);
void move(const char *from, const char *to);
void dir_move(const char *from, const char *to);
void removing(const char *path);
void move_end(unsigned i, long size);
void sysctl(const char *p, const char *value);
void press(long leave) __attribute__((noreturn));
void was_short(void);
unsigned long digest(int fd, long long size, const long long *chunks, int n);
unsigned long crc32(unsigned long crc, const void *buf, unsigned long len);
long chance(long n);
void enter(long seed, long p);
void records(char *buf, unsigned id, unsigned gen, long long at, long len);
int put_records(int fd, unsigned id, unsigned gen, long long at, long len);
long block_bytes(void);
long fits(long len);
void target_of(char *buf, unsigned id, long len);
void value_of(char *buf, unsigned id, long len);
void sync_path(const char *p);
void fill_to(long long room);
int forced_load(const char *name);
void end_process(pid_t pid, const char *what);
int question(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void first_load(void);
void broken_load(void);
void mounts_load(void);
void last_load(void);
void upon_load(void);
void tight_load(void);
void writing_load(void);
void growing_load(void);
void naming_load(void);
void runs_load(void);
void stranger_load(void);
void trees_load(void);
void damage_load(void);
void claim_low(void);
void free_low(void);
void swaps(void);
void ops_load(void);
void truncs_load(void);
void renames_load(void);
void mapped_load(void);

#endif
