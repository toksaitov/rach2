/*
 * auth.h: the RDP credentials of local users, and the NTLMv2 check that
 * rdpd makes with them so that no connection's process ever holds one.
 */

#ifndef RDP_AUTH_H
#define RDP_AUTH_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* The file of credentials when none is named. */
#define RDP_CRED_FILE "/var/lib/rdp/credentials"

/* The shortest password an enrolment takes. */
#define RDP_CRED_MIN_PASSWORD 8

/**
 * A user's RDP credential: the NT hash of the password, MD4 of its UTF-16LE
 * form, which NTLM needs and crypt(3)'s hashes cannot give. It is worth the
 * password to anyone who speaks NTLM, so it never leaves rdpd.
 */
struct rdp_cred {
    char user[64];
    uid_t uid; /* the account's at enrolment; a new account of the name has none */
    uint8_t nthash[16];
    uint32_t perms; /* RDP_PERM_* of proto.h, which rdp-cred allow grants */
};

/** The permissions by name, as the file and rdp-cred write them, with a
 * NULL name after the last. */
struct rdp_perm_name {
    const char *name;
    uint32_t bit;
};
extern const struct rdp_perm_name rdp_perm_names[];

/** The bit of permission `name`, or 0 when there is none of that name. */
uint32_t rdp_perm_bit(const char *name);

/** The credentials of a file, read whole. */
struct rdp_creds {
    struct rdp_cred *cred;
    size_t n;
};

/** MD4 of `len` bytes (RFC 1320). */
void rdp_md4(const void *data, size_t len, uint8_t out[16]);

/**
 * The NT hash of a UTF-8 password. Returns 0, or -EINVAL when it is not
 * UTF-8.
 */
int rdp_nt_hash(const char *password, uint8_t out[16]);

/**
 * Check an NTLMv2 response ([MS-NLMP] 3.3.2): NTProofStr must be HMAC-MD5,
 * under NTOWFv2 of the user and domain the client named, of `proof`, the
 * server's challenge and the client's blob. On success writes the
 * SessionBaseKey, HMAC-MD5 of NTProofStr under the same key, and returns 1;
 * returns 0 when the response is wrong and -errno when it cannot be checked.
 * The user's name is upper-cased in ASCII alone, as local names are.
 */
int rdp_ntlmv2_check(const uint8_t nthash[16], const char *user, const char *domain,
                     const uint8_t *proof, size_t proof_len, const uint8_t ntproofstr[16],
                     uint8_t basekey[16]);

/**
 * Read the credentials of `path`. A missing file has none. Returns 0, or
 * -errno, with a message on stderr for a malformed line.
 */
int rdp_creds_load(const char *path, struct rdp_creds *creds);

/** Free what rdp_creds_load() read. */
void rdp_creds_free(struct rdp_creds *creds);

/** The credential of `user`, or NULL. */
const struct rdp_cred *rdp_creds_find(const struct rdp_creds *creds, const char *user);

/**
 * Write `creds` to `path` through a new file renamed over it, mode 0600, so
 * that a reader sees the old file or the new one whole. Returns 0 or -errno.
 */
int rdp_creds_save(const char *path, const struct rdp_creds *creds);

/**
 * Whether the local account `user` may log in now: it exists with the uid
 * its credential was enrolled for, its password is not locked, it has not
 * expired, and its shell is not one that refuses logins. Returns 0, or a
 * negative errno with `why` set to a short reason for the log.
 */
int rdp_account_usable(const struct rdp_cred *cred, const char **why);

#endif
