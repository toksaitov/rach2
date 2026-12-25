/* Rach2 dropbear feature selection. A compact, self-contained modern set that
 * fits the bundled libtomcrypt and Rach2's entropy/pty stack. */
#define DROPBEAR_CURVE25519 1
#define DROPBEAR_ECDH 1
#define DROPBEAR_CHACHA20POLY1305 1
#define DROPBEAR_AES128 1
#define DROPBEAR_AES256 1
#define DROPBEAR_ENABLE_CTR_MODE 1
#define DROPBEAR_SHA2_256_HMAC 1
#define DROPBEAR_SVR_PUBKEY_AUTH 1
#define DROPBEAR_SVR_PASSWORD_AUTH 1
#define DROPBEAR_ED25519 1
#define DO_MOTD 0
/* How much a sender may have under way on a channel. With upstream's 24 KiB
 * it waits for an answer after each 24 KiB, so any delay of the line makes an
 * upload slow. The memory is taken only while bytes wait here. */
#define DEFAULT_RECV_WINDOW 1048576
