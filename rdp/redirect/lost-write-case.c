/* Exercise a late write with a fake client and the real drive cache. */

int rdp_files_main(int argc, char **argv);

#define main rdp_files_main
#define rdp_msg_send_head send_to_client
#include "files.c"
#undef rdp_msg_send_head
#undef main

static char client_file[2 * RDP_FILE_CHUNK];
static uint64_t listed_size;
static uint32_t late;
static unsigned writes;

/** Give an answer to the drive thread as if it came over the socket. */
static void answer(uint32_t id, uint64_t value, const void *data, size_t len)
{
    static struct rdp_msg msg;
    struct rdp_file_reply reply = {.id = id, .value = value};

    msg.hdr.len = sizeof(reply) + len;
    memcpy(msg.body, &reply, sizeof(reply));
    if (len)
        memcpy(msg.body + sizeof(reply), data, len);
    handle_reply(&msg);
}

/** Answer the first write and delay the second past its silence limit. */
int send_to_client(int sock, uint32_t type, uint32_t flags, const void *head, size_t hlen,
                   const void *body, size_t len)
{
    const struct rdp_file_ask *q = head;

    if (sock != SOCK || type != RDP_FILE_ASK || flags || hlen != sizeof(*q))
        abort();
    switch (q->op) {
    case RDP_FILE_WRITE:
        if (++writes == 2) {
            late = q->id;
            asks->heard -= SILENT_S + 1;
            break;
        }
        if (q->offset + len > sizeof(client_file))
            abort();
        memcpy(client_file + q->offset, body, len);
        answer(q->id, len, NULL, 0);
        break;
    case RDP_FILE_LIST: {
        struct rdp_file_entry entry = {.size = listed_size, .len = 1};
        uint8_t data[RDP_FILE_ENTRY_SIZE(1)] = {0};

        memcpy(data, &entry, sizeof(entry));
        data[sizeof(entry)] = 'f';
        answer(q->id, 1, data, sizeof(data));
        break;
    }
    case RDP_FILE_SIZE:
        abort();
    default:
        answer(q->id, 1, NULL, 0);
    }
    return 0;
}

/** Require both the stale listing and the delayed reply to leave writes blocked. */
int main(void)
{
    const char *path = "/drives/test/f";
    struct rdp_file_drive drive = {.id = 1, .present = 1, .name = "test"};
    struct fuse_file_info fi = {.flags = O_WRONLY};
    static char data[sizeof(client_file)];
    pthread_condattr_t attr;
    struct stat st;
    off_t offset;

    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&answered, &attr);
    pthread_condattr_destroy(&attr);
    handle_drive(&drive);
    memset(data, 'a', RDP_FILE_CHUNK);
    memset(data + RDP_FILE_CHUNK, 'b', RDP_FILE_CHUNK);
    if (files_open(path, &fi) || files_write(path, data, sizeof(data), 0, &fi) != -EIO ||
        !late || files_getattr(path, &st, &fi) || st.st_size != RDP_FILE_CHUNK) {
        fprintf(stderr, "lost-write-case: the stale listing did not follow an unanswered write\n");
        return 1;
    }
    offset = st.st_size;
    memcpy(client_file + offset, data + offset, RDP_FILE_CHUNK);
    listed_size = sizeof(client_file);
    answer(late, RDP_FILE_CHUNK, NULL, 0);
    if (files_write(path, "x", 1, offset, &fi) != -EIO || writes != 2 ||
        files_getattr(path, &st, &fi) || st.st_size != sizeof(client_file) ||
        memcmp(client_file, data, sizeof(data))) {
        fprintf(stderr, "lost-write-case: an append could replace the late write\n");
        return 1;
    }
    files_release(path, &fi);
    drive.present = 0;
    handle_drive(&drive);
    drive.present = 1;
    handle_drive(&drive);
    if (files_open(path, &fi) || files_truncate(path, 0, &fi) != -EIO ||
        files_write(path, "x", 1, offset, &fi) != -EIO || writes != 2) {
        fprintf(stderr, "lost-write-case: the drive forgot the unanswered write\n");
        return 1;
    }
    files_release(path, &fi);
    puts("lost-write-case: an unanswered write keeps the drive from changing");
    return 0;
}
