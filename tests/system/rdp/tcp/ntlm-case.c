/*
 * ntlm-case.c: FreeRDP's NTLM server, set up as rdp-connection sets it up,
 * against the NEGOTIATE_MESSAGE of each kind of client that signs in to it.
 *
 * Usage: ntlm-case
 *
 * The server checks each response through rdp/auth/ntlm.c, as rdpd does. The
 * clients are the case's own NTLMv2 client, which sends the negotiate flags it
 * is given, and FreeRDP's client through WinPR's SSPI. A client that signs in
 * must complete NTLMv2 and seal a message each way with the server under the
 * same keys, as CredSSP does next; the others must be refused. Each case
 * prints `ntlm-case: pass: NAME` or `ntlm-case: fail: NAME: DETAIL`, and the
 * exit status is 0 when every case passed and 1 otherwise.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <winpr/sspi.h>
#include <winpr/string.h>

#include "auth.h"

/* The negotiate flags of MS-NLMP 2.2.2.5 that the case sends or reads. */
#define NEG_UNICODE        0x00000001u
#define NEG_OEM            0x00000002u
#define NEG_REQUEST_TARGET 0x00000004u
#define NEG_NTLM           0x00000200u
#define NEG_ALWAYS_SIGN    0x00008000u
#define NEG_TARGET_INFO    0x00800000u
#define NEG_VERSION        0x02000000u
#define NEG_KEY_EXCH       0x40000000u

/* Jump Desktop's, from rdpd's log of 2026-12-19: UNICODE, SIGN, SEAL, NTLM,
 * extended session security, 128, KEY_EXCH and 56, and no REQUEST_TARGET. */
#define JUMP_FLAGS 0xe0080231u

/* The AV pairs of MS-NLMP 2.2.2.1 that the client reads or adds. */
#define AV_EOL       0
#define AV_FLAGS     6
#define AV_TIMESTAMP 7
#define AV_FLAG_MIC  0x00000002u

#define USER     "rdpcase"
#define DOMAIN   "RACH2"
#define PASSWORD "a-password"

/* The longest message either side writes here. */
#define TOKEN_MAX 4096

/* The messages sealed each way, as CredSSP's public key and its answer. */
#define SEALED_LEN 32
static const char client_text[SEALED_LEN] = "the client's public key, sealed";
static const char server_text[SEALED_LEN] = "the server's answer, sealed too";

/** RC4's state, which OpenSSL 3 keeps only in its legacy provider. */
struct rc4 {
    uint8_t s[256];
    uint8_t i, j;
};

/** The server's side: WinPR's NTLM with Rach2's session key callback. */
struct server {
    SecurityFunctionTable *t;
    SEC_WINPR_NTLM_SETTINGS_V2 *settings;
    SEC_WINNT_AUTH_IDENTITY_WINPR_V2 auth;
    CredHandle cred;
    CtxtHandle ctx;
    int have_cred, have_ctx;
    uint8_t nthash[16]; /* the enrolled password's, as rdpd keeps it */
    int asked;          /* calls of the callback */
    char user[64];      /* the name the callback was asked to check */
};

/** The case's own client, which sends the negotiate flags it is given. */
struct client {
    uint32_t flags; /* of its NEGOTIATE_MESSAGE */
    int mic;        /* whether AUTHENTICATE carries a MIC */
    const char *password;
    uint8_t negotiate[64];
    size_t negotiate_len;
    uint8_t challenge[TOKEN_MAX];
    size_t challenge_len;
    uint32_t challenge_flags;
    const uint8_t *avpairs; /* the challenge's target info, without its end */
    size_t avlen;
    const uint8_t *timestamp;  /* the target info's MsvAvTimestamp */
    uint8_t nt[TOKEN_MAX / 2]; /* NTProofStr and the blob after it */
    size_t nt_len;
    uint8_t enckey[16]; /* the exported key under RC4, with KEY_EXCH */
    uint8_t exported[16];
    uint8_t authenticate[TOKEN_MAX];
    size_t authenticate_len;
    uint8_t sign_send[16], sign_recv[16];
    struct rc4 seal_send, seal_recv;
};

/** FreeRDP's own client, through WinPR's SSPI as CredSSP drives it. */
struct sspi_client {
    SecurityFunctionTable *t;
    SEC_WINNT_AUTH_IDENTITY id;
    CredHandle cred;
    CtxtHandle ctx;
    int have_cred, have_ctx;
};

static char why[256];

/** Set the reason a case failed and return -1. */
__attribute__((format(printf, 1, 2))) static int fail(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    return -1;
}

/** Write a 16-bit little-endian number. */
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Write a 32-bit little-endian number. */
static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

/** Read a 16-bit little-endian number. */
static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

/** Read a 32-bit little-endian number. */
static uint32_t get32(const uint8_t *p)
{
    return get16(p) | (uint32_t)get16(p + 2) << 16;
}

/** Start RC4 with a 16-byte key. */
static void rc4_init(struct rc4 *r, const uint8_t key[16])
{
    unsigned i, j = 0;
    uint8_t t;

    for (i = 0; i < 256; i++)
        r->s[i] = (uint8_t)i;
    for (i = 0; i < 256; i++) {
        j = (j + r->s[i] + key[i % 16]) & 0xff;
        t = r->s[i];
        r->s[i] = r->s[j];
        r->s[j] = t;
    }
    r->i = r->j = 0;
}

/** RC4 `len` bytes in place, going on from where the stream stopped. */
static void rc4(struct rc4 *r, uint8_t *p, size_t len)
{
    uint8_t t;

    while (len--) {
        r->i++;
        r->j += r->s[r->i];
        t = r->s[r->i];
        r->s[r->i] = r->s[r->j];
        r->s[r->j] = t;
        *p++ ^= r->s[(uint8_t)(r->s[r->i] + r->s[r->j])];
    }
}

/** HMAC-MD5 of two pieces under a 16-byte key. Returns 0 or -1. */
static int hmac_md5(const uint8_t key[16], const uint8_t *a, size_t alen, const uint8_t *b,
                    size_t blen, uint8_t out[16])
{
    uint8_t *data = malloc(alen + blen + 1);
    unsigned int n = 16;
    int ok;

    if (!data)
        return -1;
    memcpy(data, a, alen);
    if (blen)
        memcpy(data + alen, b, blen);
    ok = HMAC(EVP_md5(), key, 16, data, alen + blen, out, &n) != NULL && n == 16;
    free(data);
    return ok ? 0 : -1;
}

/** MD5 of a key and a magic constant with its NUL, a key of MS-NLMP 3.4.5. */
static int derive(const uint8_t key[16], const char *magic, uint8_t out[16])
{
    uint8_t data[16 + 80];
    size_t n = strlen(magic) + 1;
    unsigned int len = 16;

    memcpy(data, key, 16);
    memcpy(data + 16, magic, n);
    return EVP_Digest(data, 16 + n, out, &len, EVP_md5(), NULL) == 1 && len == 16 ? 0 : -1;
}

/** ASCII `s` as UTF-16LE into `out`, upper-cased when `upper` is set. Returns
 * the bytes written. */
static size_t utf16(const char *s, int upper, uint8_t *out)
{
    size_t n = 0;

    for (; *s; s++) {
        char c = *s;

        if (upper && c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        out[n++] = (uint8_t)c;
        out[n++] = 0;
    }
    return n;
}

/**
 * FreeRDP's SspiNtlmSessionKeyCallback, answered as rdpd answers it: check
 * NTProofStr under the enrolled NT hash with rdp_ntlmv2_check() and give the
 * SessionBaseKey.
 */
static SECURITY_STATUS check(void *arg, const SEC_WINNT_AUTH_IDENTITY *id, const SecBuffer *proof,
                             const BYTE *ntproofstr, BYTE *basekey)
{
    struct server *s = arg;
    char domain[64] = "";

    s->asked++;
    s->user[0] = '\0';
    if (id->UserLength &&
        ConvertWCharNToUtf8((const WCHAR *)id->User, id->UserLength, s->user, sizeof(s->user)) < 0)
        return SEC_E_LOGON_DENIED;
    if (id->DomainLength && ConvertWCharNToUtf8((const WCHAR *)id->Domain, id->DomainLength, domain,
                                                sizeof(domain)) < 0)
        return SEC_E_LOGON_DENIED;
    if (rdp_ntlmv2_check(s->nthash, s->user, domain, proof->pvBuffer, proof->cbBuffer, ntproofstr,
                         basekey) != 1)
        return SEC_E_LOGON_DENIED;
    return SEC_E_OK;
}

/** Release what server_init() set up. */
static void server_free(struct server *s)
{
    if (s->have_ctx)
        s->t->DeleteSecurityContext(&s->ctx);
    if (s->have_cred)
        s->t->FreeCredentialsHandle(&s->cred);
    sspi_FreeSecNtlmSettings(s->settings);
    memset(s, 0, sizeof(*s));
}

/** Set up the server as CredSSP does for rdp-connection. Returns 0 or -1. */
static int server_init(struct server *s)
{
    SECURITY_STATUS st;

    memset(s, 0, sizeof(*s));
    if (rdp_nt_hash(PASSWORD, s->nthash) != 0)
        return fail("no NT hash");
    s->t = InitSecurityInterfaceEx(0);
    s->settings = sspi_AllocSecNtlmSettings();
    if (!s->t || !s->settings)
        return fail("no SSPI");
    s->settings->sessionKeyCallback = check;
    s->settings->sessionKeyCallbackArg = s;
    s->auth.identity.Version = SEC_WINNT_AUTH_IDENTITY_VERSION;
    s->auth.identity.Length = sizeof(SEC_WINNT_AUTH_IDENTITY_EX);
    s->auth.identity.Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE | SEC_WINNT_AUTH_IDENTITY_EXTENDED_v2;
    s->auth.version = SEC_WINNT_AUTH_IDENTITY_WINPR_V2_REVISION_1;
    s->auth.ntlmSettingsV2 = s->settings;
    st = s->t->AcquireCredentialsHandle(NULL, NTLM_SSP_NAME, SECPKG_CRED_INBOUND, NULL, &s->auth,
                                        NULL, NULL, &s->cred, NULL);
    if (st != SEC_E_OK)
        return fail("AcquireCredentialsHandle: %s", GetSecurityStatusString(st));
    s->have_cred = 1;
    return 0;
}

/** Give the server a message and take its answer into `out`, TOKEN_MAX bytes,
 * as CredSSP does. */
static SECURITY_STATUS server_accept(struct server *s, const uint8_t *in, size_t in_len,
                                     uint8_t *out, size_t *out_len)
{
    SecBuffer ib = {(ULONG)in_len, SECBUFFER_TOKEN, (void *)in};
    SecBuffer ob = {TOKEN_MAX, SECBUFFER_TOKEN, out};
    SecBufferDesc idesc = {SECBUFFER_VERSION, 1, &ib};
    SecBufferDesc odesc = {SECBUFFER_VERSION, 1, &ob};
    ULONG attrs = 0;
    SECURITY_STATUS st;

    st = s->t->AcceptSecurityContext(&s->cred, s->have_ctx ? &s->ctx : NULL, &idesc,
                                     ASC_REQ_MUTUAL_AUTH | ASC_REQ_CONFIDENTIALITY |
                                         ASC_REQ_CONNECTION | ASC_REQ_USE_SESSION_KEY |
                                         ASC_REQ_SEQUENCE_DETECT | ASC_REQ_EXTENDED_ERROR,
                                     SECURITY_NATIVE_DREP, &s->ctx, &odesc, &attrs, NULL);
    if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED)
        s->have_ctx = 1;
    *out_len = ob.cbBuffer;
    return st;
}

/** Seal SEALED_LEN bytes of `msg`, the first message of its direction, with
 * an SSPI context's EncryptMessage, or open them with DecryptMessage. */
static SECURITY_STATUS sspi_seal(SecurityFunctionTable *t, CtxtHandle *ctx, int open, uint8_t *msg,
                                 uint8_t sig[16])
{
    SecBuffer b[2] = {{SEALED_LEN, SECBUFFER_DATA, msg}, {16, SECBUFFER_TOKEN, sig}};
    SecBufferDesc d = {SECBUFFER_VERSION, 2, b};
    ULONG qop = 0;

    return open ? t->DecryptMessage(ctx, &d, 0, &qop) : t->EncryptMessage(ctx, 0, &d, 0);
}

/** The NEGOTIATE_MESSAGE of MS-NLMP 2.2.1.1, with no domain or workstation. */
static void client_negotiate(struct client *c)
{
    size_t n = 32;

    memset(c->negotiate, 0, sizeof(c->negotiate));
    memcpy(c->negotiate, "NTLMSSP", 8);
    put32(c->negotiate + 8, 1);
    put32(c->negotiate + 12, c->flags);
    if (c->flags & NEG_VERSION) {
        /* Windows 10, build 19041, NTLM revision 15. */
        c->negotiate[32] = 10;
        put16(c->negotiate + 34, 19041);
        c->negotiate[39] = 15;
        n = 40;
    }
    put32(c->negotiate + 20, (uint32_t)n);
    put32(c->negotiate + 28, (uint32_t)n);
    c->negotiate_len = n;
}

/**
 * Read the server's CHALLENGE_MESSAGE: its flags, and its target info with
 * the timestamp, which every NTLMv2 response repeats. Returns 0 or -1.
 */
static int client_read_challenge(struct client *c)
{
    const uint8_t *m = c->challenge;
    size_t len = c->challenge_len, off, at;

    if (len < 48 || memcmp(m, "NTLMSSP", 8) != 0 || get32(m + 8) != 2)
        return fail("the server's answer is no CHALLENGE_MESSAGE");
    c->challenge_flags = get32(m + 20);
    if ((c->challenge_flags & (NEG_UNICODE | NEG_NTLM | NEG_TARGET_INFO)) !=
        (NEG_UNICODE | NEG_NTLM | NEG_TARGET_INFO))
        return fail("the CHALLENGE_MESSAGE's flags 0x%08x lack UNICODE, NTLM or TARGET_INFO",
                    c->challenge_flags);
    c->avlen = get16(m + 40);
    off = get32(m + 44);
    if (c->avlen == 0 || off > len || c->avlen > len - off)
        return fail("the CHALLENGE_MESSAGE has no target info");
    c->avpairs = m + off;
    c->timestamp = NULL;
    for (at = 0; at + 4 <= c->avlen; at += 4 + get16(c->avpairs + at + 2)) {
        uint16_t id = get16(c->avpairs + at), n = get16(c->avpairs + at + 2);

        if (at + 4 + n > c->avlen)
            break;
        if (id == AV_EOL) {
            c->avlen = at;
            return c->timestamp ? 0 : fail("the target info has no timestamp");
        }
        if (id == AV_TIMESTAMP && n == 8)
            c->timestamp = c->avpairs + at + 4;
    }
    return fail("the target info has no end");
}

/**
 * The NTLMv2 response of MS-NLMP 3.3.2 under NTOWFv2 of the user: NTProofStr,
 * HMAC-MD5 of the server's challenge and the blob, then the blob, which holds
 * the server's time and AV pairs, with the MIC's flag when `c->mic` is set.
 * The exported session key goes under RC4 when KEY_EXCH is agreed. Returns 0
 * or -1.
 */
static int client_response(struct client *c)
{
    uint8_t name[128], nthash[16], ntowf[16], basekey[16], *blob = c->nt + 16;
    size_t n, blen = 28;
    struct rc4 r;

    if (c->avlen + 64 > sizeof(c->nt))
        return fail("the target info is too long");
    if (rdp_nt_hash(c->password, nthash) != 0)
        return fail("no NT hash");
    n = utf16(USER, 1, name);
    n += utf16(DOMAIN, 0, name + n);
    if (hmac_md5(nthash, name, n, NULL, 0, ntowf) < 0)
        return fail("no HMAC-MD5");

    memset(c->nt, 0, sizeof(c->nt));
    blob[0] = blob[1] = 1;
    memcpy(blob + 8, c->timestamp, 8);
    memcpy(blob + 16, "\x11\x22\x33\x44\x55\x66\x77\x88", 8);
    memcpy(blob + blen, c->avpairs, c->avlen);
    blen += c->avlen;
    if (c->mic) {
        put16(blob + blen, AV_FLAGS);
        put16(blob + blen + 2, 4);
        put32(blob + blen + 4, AV_FLAG_MIC);
        blen += 8;
    }
    blen += 4 + 4; /* MsvAvEOL, and the four zeros after the pairs */
    if (hmac_md5(ntowf, c->challenge + 24, 8, blob, blen, c->nt) < 0 ||
        hmac_md5(ntowf, c->nt, 16, NULL, 0, basekey) < 0)
        return fail("no HMAC-MD5");
    c->nt_len = 16 + blen;

    /* KeyExchangeKey is the SessionBaseKey under NTLMv2. */
    memcpy(c->exported, basekey, 16);
    if (c->challenge_flags & NEG_KEY_EXCH) {
        memcpy(c->exported, "\xa1\xb2\xc3\xd4\xe5\xf6\x07\x18\x29\x3a\x4b\x5c\x6d\x7e\x8f\x90", 16);
        memcpy(c->enckey, c->exported, 16);
        rc4_init(&r, basekey);
        rc4(&r, c->enckey, 16);
    }
    return 0;
}

/** Put a field of MS-NLMP 2.2.1.3 at `f` and its bytes at `*at`. */
static void put_field(uint8_t *msg, uint8_t *f, size_t *at, const uint8_t *data, size_t len)
{
    put16(f, (uint16_t)len);
    put16(f + 2, (uint16_t)len);
    put32(f + 4, (uint32_t)*at);
    if (len)
        memcpy(msg + *at, data, len);
    *at += len;
}

/**
 * The AUTHENTICATE_MESSAGE of MS-NLMP 2.2.1.3 with the agreed flags: the
 * fixed part, the version when agreed, the MIC when `c->mic` is set, and the
 * payload, whose last field ends the message as the server measures it. The
 * MIC is HMAC-MD5 of the three messages under the exported session key.
 * Returns 0 or -1.
 */
static int client_message(struct client *c)
{
    static const uint8_t lm[24];
    uint8_t name[64], *m = c->authenticate, *all;
    size_t fixed = 64 + (c->challenge_flags & NEG_VERSION ? 8 : 0), at, n;
    int rc;

    at = fixed + (c->mic ? 16 : 0);
    if (at + 3 * sizeof(name) + sizeof(lm) + c->nt_len + 16 > sizeof(c->authenticate))
        return fail("the AUTHENTICATE_MESSAGE is too long");
    memset(m, 0, sizeof(c->authenticate));
    memcpy(m, "NTLMSSP", 8);
    put32(m + 8, 3);
    put_field(m, m + 28, &at, name, utf16(DOMAIN, 0, name));
    put_field(m, m + 36, &at, name, utf16(USER, 0, name));
    put_field(m, m + 44, &at, name, utf16("CASE", 0, name));
    put_field(m, m + 12, &at, lm, sizeof(lm));
    put_field(m, m + 20, &at, c->nt, c->nt_len);
    put_field(m, m + 52, &at, c->enckey, c->challenge_flags & NEG_KEY_EXCH ? 16 : 0);
    put32(m + 60, c->challenge_flags);
    if (c->challenge_flags & NEG_VERSION) {
        m[64] = 10;
        put16(m + 66, 19041);
        m[71] = 15;
    }
    c->authenticate_len = at;
    if (!c->mic)
        return 0;
    all = malloc(c->negotiate_len + c->challenge_len + at);
    if (!all)
        return fail("no memory");
    memcpy(all, c->negotiate, c->negotiate_len);
    n = c->negotiate_len;
    memcpy(all + n, c->challenge, c->challenge_len);
    n += c->challenge_len;
    memcpy(all + n, m, at);
    rc = hmac_md5(c->exported, all, n + at, NULL, 0, m + fixed);
    free(all);
    return rc < 0 ? fail("no HMAC-MD5") : 0;
}

/** The keys of MS-NLMP 3.4.5 with which each side signs and seals. Returns 0
 * or -1. */
static int client_keys(struct client *c)
{
    uint8_t send[16], recv[16];

    if (derive(c->exported, "session key to client-to-server signing key magic constant",
               c->sign_send) < 0 ||
        derive(c->exported, "session key to server-to-client signing key magic constant",
               c->sign_recv) < 0 ||
        derive(c->exported, "session key to client-to-server sealing key magic constant", send) <
            0 ||
        derive(c->exported, "session key to server-to-client sealing key magic constant", recv) < 0)
        return fail("no MD5");
    rc4_init(&c->seal_send, send);
    rc4_init(&c->seal_recv, recv);
    return 0;
}

/**
 * Seal SEALED_LEN bytes of `msg` as the client, or open the server's, by
 * MS-NLMP 3.4.4.2: RC4 of the message, then of the first eight bytes of
 * HMAC-MD5 of the sequence number, 0, and the plain text. Opening returns 0
 * when the signature is right and -1 otherwise.
 */
static int client_seal(struct client *c, int open, uint8_t *msg, uint8_t sig[16])
{
    static const uint8_t seq[4];
    uint8_t digest[16], want[16];

    if (open)
        rc4(&c->seal_recv, msg, SEALED_LEN);
    if (hmac_md5(open ? c->sign_recv : c->sign_send, seq, 4, msg, SEALED_LEN, digest) < 0)
        return -1;
    if (!open)
        rc4(&c->seal_send, msg, SEALED_LEN);
    rc4(open ? &c->seal_recv : &c->seal_send, digest, 8);
    put32(want, 1);
    memcpy(want + 4, digest, 8);
    memcpy(want + 12, seq, 4);
    if (!open) {
        memcpy(sig, want, 16);
        return 0;
    }
    return memcmp(sig, want, 16) == 0 ? 0 : -1;
}

/**
 * Seal a message each way between the server and the case's client, as
 * CredSSP's public key and its answer go. Returns 0 or -1.
 */
static int seal_both(struct server *s, struct client *c)
{
    uint8_t msg[SEALED_LEN], sig[16];
    SECURITY_STATUS st;

    memcpy(msg, client_text, SEALED_LEN);
    if (client_seal(c, 0, msg, sig) < 0)
        return fail("the client cannot seal");
    st = sspi_seal(s->t, &s->ctx, 1, msg, sig);
    if (st != SEC_E_OK || memcmp(msg, client_text, SEALED_LEN) != 0)
        return fail("the server cannot open the client's sealed message: %s",
                    GetSecurityStatusString(st));
    memcpy(msg, server_text, SEALED_LEN);
    st = sspi_seal(s->t, &s->ctx, 0, msg, sig);
    if (st != SEC_E_OK)
        return fail("the server cannot seal: %s", GetSecurityStatusString(st));
    if (client_seal(c, 1, msg, sig) < 0 || memcmp(msg, server_text, SEALED_LEN) != 0)
        return fail("the client cannot open the server's sealed message");
    return 0;
}

/**
 * Sign in with the case's client, whose NEGOTIATE_MESSAGE has `flags`. With
 * `refuse` the server must refuse the NEGOTIATE_MESSAGE (1) or the
 * AUTHENTICATE_MESSAGE (3); otherwise it must sign the client in, having asked
 * the callback once of the client's user. Returns 0 when it did as it must,
 * and -1 otherwise.
 */
static int sign_in(uint32_t flags, int mic, const char *password, int refuse)
{
    struct server s;
    struct client *c = calloc(1, sizeof(*c));
    SECURITY_STATUS st;
    uint8_t out[TOKEN_MAX];
    size_t out_len;
    int rc = -1;

    if (!c)
        return fail("no memory");
    if (server_init(&s) < 0) {
        free(c);
        return -1;
    }
    c->flags = flags;
    c->mic = mic;
    c->password = password;
    client_negotiate(c);
    st = server_accept(&s, c->negotiate, c->negotiate_len, c->challenge, &c->challenge_len);
    if (refuse == 1)
        rc = st == SEC_I_CONTINUE_NEEDED ? fail("the server took the NEGOTIATE_MESSAGE") : 0;
    else if (st != SEC_I_CONTINUE_NEEDED)
        fail("the server refused the NEGOTIATE_MESSAGE: %s", GetSecurityStatusString(st));
    else if (client_read_challenge(c) == 0 && client_response(c) == 0 && client_message(c) == 0 &&
             client_keys(c) == 0) {
        st = server_accept(&s, c->authenticate, c->authenticate_len, out, &out_len);
        if (refuse == 3)
            rc = st == SEC_E_OK ? fail("the server took the AUTHENTICATE_MESSAGE") : 0;
        else if (st != SEC_E_OK)
            fail("the server refused the AUTHENTICATE_MESSAGE: %s", GetSecurityStatusString(st));
        else if (s.asked != 1 || strcmp(s.user, USER) != 0)
            fail("the callback was asked %d times, last of \"%s\"", s.asked, s.user);
        else
            rc = seal_both(&s, c);
    }
    server_free(&s);
    memset(c, 0, sizeof(*c));
    free(c);
    return rc;
}

/** Release what sspi_client_init() set up. */
static void sspi_client_free(struct sspi_client *k)
{
    if (k->have_ctx)
        k->t->DeleteSecurityContext(&k->ctx);
    if (k->have_cred)
        k->t->FreeCredentialsHandle(&k->cred);
    sspi_FreeAuthIdentity(&k->id);
    memset(k, 0, sizeof(*k));
}

/** Set up FreeRDP's client with the user's password. Returns 0 or -1. */
static int sspi_client_init(struct sspi_client *k)
{
    SECURITY_STATUS st;

    memset(k, 0, sizeof(*k));
    k->t = InitSecurityInterfaceEx(0);
    if (!k->t || sspi_SetAuthIdentity(&k->id, USER, DOMAIN, PASSWORD) < 0)
        return fail("no SSPI");
    st = k->t->AcquireCredentialsHandle(NULL, NTLM_SSP_NAME, SECPKG_CRED_OUTBOUND, NULL, &k->id,
                                        NULL, NULL, &k->cred, NULL);
    if (st != SEC_E_OK)
        return fail("the client's AcquireCredentialsHandle: %s", GetSecurityStatusString(st));
    k->have_cred = 1;
    return 0;
}

/** Have FreeRDP's client take `in`, none at the start, and give its next
 * message in `out`, as CredSSP does. */
static SECURITY_STATUS sspi_client_step(struct sspi_client *k, uint8_t *in, size_t in_len,
                                        uint8_t *out, size_t *out_len)
{
    SecBuffer ib = {(ULONG)in_len, SECBUFFER_TOKEN, in};
    SecBuffer ob = {TOKEN_MAX, SECBUFFER_TOKEN, out};
    SecBufferDesc idesc = {SECBUFFER_VERSION, 1, &ib};
    SecBufferDesc odesc = {SECBUFFER_VERSION, 1, &ob};
    ULONG attrs = 0;
    SECURITY_STATUS st;

    st = k->t->InitializeSecurityContext(
        &k->cred, k->have_ctx ? &k->ctx : NULL, NULL,
        ISC_REQ_MUTUAL_AUTH | ISC_REQ_CONFIDENTIALITY | ISC_REQ_USE_SESSION_KEY, 0,
        SECURITY_NATIVE_DREP, k->have_ctx ? &idesc : NULL, 0, &k->ctx, &odesc, &attrs, NULL);
    k->have_ctx = 1;
    if (st == SEC_I_COMPLETE_AND_CONTINUE || st == SEC_I_COMPLETE_NEEDED) {
        (void)!k->t->CompleteAuthToken(&k->ctx, &odesc);
        st = st == SEC_I_COMPLETE_NEEDED ? SEC_E_OK : SEC_I_CONTINUE_NEEDED;
    }
    *out_len = ob.cbBuffer;
    return st;
}

/**
 * Sign in with FreeRDP's own client, as rdp-probe and xfreerdp do, and seal a
 * message each way with it. Returns 0 or -1.
 */
static int sign_in_freerdp(void)
{
    struct server s;
    struct sspi_client k;
    uint8_t a[TOKEN_MAX], b[TOKEN_MAX], msg[SEALED_LEN], sig[16];
    size_t a_len = 0, b_len = 0;
    SECURITY_STATUS cs = SEC_I_CONTINUE_NEEDED, ss = SEC_I_CONTINUE_NEEDED;
    int rounds, rc = -1;

    memset(&k, 0, sizeof(k));
    if (server_init(&s) < 0 || sspi_client_init(&k) < 0)
        goto out;
    for (rounds = 0; rounds < 3 && cs == SEC_I_CONTINUE_NEEDED; rounds++) {
        cs = sspi_client_step(&k, a, a_len, b, &b_len);
        if (cs != SEC_E_OK && cs != SEC_I_CONTINUE_NEEDED) {
            fail("the client stopped: %s", GetSecurityStatusString(cs));
            goto out;
        }
        ss = server_accept(&s, b, b_len, a, &a_len);
        if (ss != SEC_E_OK && ss != SEC_I_CONTINUE_NEEDED) {
            fail("the server refused FreeRDP's client: %s", GetSecurityStatusString(ss));
            goto out;
        }
    }
    if (cs != SEC_E_OK || ss != SEC_E_OK) {
        fail("the exchange did not end");
        goto out;
    }
    memcpy(msg, client_text, SEALED_LEN);
    if (sspi_seal(k.t, &k.ctx, 0, msg, sig) != SEC_E_OK ||
        sspi_seal(s.t, &s.ctx, 1, msg, sig) != SEC_E_OK || memcmp(msg, client_text, SEALED_LEN)) {
        fail("the server cannot open the client's sealed message");
        goto out;
    }
    memcpy(msg, server_text, SEALED_LEN);
    if (sspi_seal(s.t, &s.ctx, 0, msg, sig) != SEC_E_OK ||
        sspi_seal(k.t, &k.ctx, 1, msg, sig) != SEC_E_OK || memcmp(msg, server_text, SEALED_LEN)) {
        fail("the client cannot open the server's sealed message");
        goto out;
    }
    rc = 0;
out:
    sspi_client_free(&k);
    server_free(&s);
    return rc;
}

/** Report a case: 0 when it passed, 1 when it failed. */
static int report(const char *name, int rc)
{
    if (rc == 0)
        printf("ntlm-case: pass: %s\n", name);
    else
        printf("ntlm-case: fail: %s: %s\n", name, why);
    fflush(stdout);
    why[0] = '\0';
    return rc != 0;
}

int main(void)
{
    /* A client that asks for the target's name and sends its version. */
    const uint32_t asks = JUMP_FLAGS | NEG_REQUEST_TARGET | NEG_OEM | NEG_ALWAYS_SIGN | NEG_VERSION;
    int fails = 0;

    /* Jump Desktop asks for no target name; with a MIC and without one. */
    fails += report("jump-desktop", sign_in(JUMP_FLAGS, 1, PASSWORD, 0));
    fails += report("jump-desktop-no-mic", sign_in(JUMP_FLAGS, 0, PASSWORD, 0));
    fails += report("request-target", sign_in(asks, 1, PASSWORD, 0));
    fails += report("freerdp", sign_in_freerdp());
    fails += report("wrong-password", sign_in(JUMP_FLAGS, 1, "another-password", 3));
    fails += report("no-ntlm", sign_in(JUMP_FLAGS & ~NEG_NTLM, 1, PASSWORD, 1));
    /* The server reads every name as UTF-16, so it requires UNICODE. */
    fails += report("oem-only", sign_in((JUMP_FLAGS & ~NEG_UNICODE) | NEG_OEM, 1, PASSWORD, 1));
    return fails ? 1 : 0;
}
