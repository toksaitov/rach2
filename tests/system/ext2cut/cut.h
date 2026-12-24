/*
 * cut.h: what the loads of the ext2cut guest share: the kernel's
 * arguments, the console the host reads, and the digest of a file by which
 * the host knows a synced file after a cut.
 */

#ifndef EXT2CUT_CUT_H
#define EXT2CUT_CUT_H

#define VOLUME "/v"
/* The unit of a file's digest, whatever the volume's block. */
#define CHUNK  4096

extern char cmdline[4096];

void require(int ok, const char *what);
void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
const char *word(const char *key);
long opt(const char *key, long dflt);
const char *text(const char *key, const char *dflt, char *buf, size_t room);
int mount_volume(const char *dev, unsigned long flags);
void remount(unsigned long flags);
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void change(const char *path);
void move(const char *from, const char *to);
void dir_move(const char *from, const char *to);
void removing(const char *path);
void move_end(unsigned i, long size);
void sysctl(const char *p, const char *value);
unsigned long digest(int fd, long long size, const long long *chunks, int n);
unsigned long crc32(unsigned long crc, const void *buf, unsigned long len);
void ops_load(void);
void truncs_load(void);
void renames_load(void);
void mapped_load(void);

#endif
