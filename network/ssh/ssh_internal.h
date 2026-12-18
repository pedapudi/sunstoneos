/* The SSH engine's shared state and helpers (docs/designs/ssh.md). */
#ifndef SUNSTONE_SSH_INTERNAL_H
#define SUNSTONE_SSH_INTERNAL_H

#include "ssh.h"
#include "ssh_editor.h"
#include "a733_storage_digest.h"

#include <string.h>

/* RFC 4253 6.1 gives the minimum supported payload size. */
#define SSH_MIN_PAYLOAD_BYTES 32768u
#define SSH_TAG 16u
/* RFC 4253 6 gives the maximum incoming padding. The length, padding count and authentication tag also take space. */
#define SSH_MAX_WIRE_OVERHEAD (4u + 1u + 255u + SSH_TAG)
/* Room an encrypted packet with payload p needs in the output queue: length, padding byte, up to 15 bytes of
 * padding with the 4 always required, and the tag. */
#define SSH_WIRE(p) ((size_t)(p) + 4u + 1u + 19u + SSH_TAG)
#define SSH_VERSION "SSH-2.0-SunstoneOS_1"
/* The read and write size OpenSSH uses, plus the SFTP request or reply header and path. */
#define SFTP_DATA_MAX 32768u
#define SFTP_MESSAGE_MAX (SFTP_DATA_MAX + 1024u)

enum {
    SSH_MSG_DISCONNECT = 1, SSH_MSG_IGNORE = 2, SSH_MSG_UNIMPLEMENTED = 3, SSH_MSG_DEBUG = 4,
    SSH_MSG_SERVICE_REQUEST = 5, SSH_MSG_SERVICE_ACCEPT = 6,
    SSH_MSG_KEXINIT = 20, SSH_MSG_NEWKEYS = 21, SSH_MSG_KEX_ECDH_INIT = 30, SSH_MSG_KEX_ECDH_REPLY = 31,
    SSH_MSG_USERAUTH_REQUEST = 50, SSH_MSG_USERAUTH_FAILURE = 51, SSH_MSG_USERAUTH_SUCCESS = 52,
    SSH_MSG_USERAUTH_PK_OK = 60,
    SSH_MSG_GLOBAL_REQUEST = 80, SSH_MSG_REQUEST_FAILURE = 82,
    SSH_MSG_CHANNEL_OPEN = 90, SSH_MSG_CHANNEL_OPEN_CONFIRMATION = 91, SSH_MSG_CHANNEL_OPEN_FAILURE = 92,
    SSH_MSG_CHANNEL_WINDOW_ADJUST = 93, SSH_MSG_CHANNEL_DATA = 94, SSH_MSG_CHANNEL_EXTENDED_DATA = 95,
    SSH_MSG_CHANNEL_EOF = 96, SSH_MSG_CHANNEL_CLOSE = 97, SSH_MSG_CHANNEL_REQUEST = 98,
    SSH_MSG_CHANNEL_SUCCESS = 99, SSH_MSG_CHANNEL_FAILURE = 100,
};

/* RFC 4253 11.1 and RFC 4254 5.1. */
enum {
    SSH_DISCONNECT_PROTOCOL_ERROR = 2, SSH_DISCONNECT_KEY_EXCHANGE_FAILED = 3, SSH_DISCONNECT_MAC_ERROR = 5,
    SSH_DISCONNECT_SERVICE_NOT_AVAILABLE = 7, SSH_DISCONNECT_BY_APPLICATION = 11,
    SSH_DISCONNECT_NO_MORE_AUTH_METHODS_AVAILABLE = 14,
    SSH_OPEN_ADMINISTRATIVELY_PROHIBITED = 1, SSH_OPEN_UNKNOWN_CHANNEL_TYPE = 3, SSH_OPEN_RESOURCE_SHORTAGE = 4,
};

/* Readers and writers of the SSH data types (RFC 4251 5). A reader that runs short sets bad and returns zeros. */
struct ssh_rd { const uint8_t *p; size_t n; bool bad; };
struct ssh_wr { uint8_t *p; size_t n, cap; bool bad; };

static inline uint32_t ssh_be32(const uint8_t *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void ssh_put_be32(uint8_t *p, uint32_t v)
{ p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

uint8_t ssh_get_u8(struct ssh_rd *r);
uint32_t ssh_get_u32(struct ssh_rd *r);
bool ssh_get_bool(struct ssh_rd *r);
const uint8_t *ssh_get_string(struct ssh_rd *r, size_t *len);
bool ssh_get_is(struct ssh_rd *r, const char *expected); /* The next string equals expected. */
void ssh_put_u8(struct ssh_wr *w, uint8_t v);
void ssh_put_u32(struct ssh_wr *w, uint32_t v);
void ssh_put_bytes(struct ssh_wr *w, const void *p, size_t n);
void ssh_put_string(struct ssh_wr *w, const void *p, size_t n);
void ssh_put_cstring(struct ssh_wr *w, const char *s);
void ssh_put_mpint(struct ssh_wr *w, const uint8_t *be, size_t n); /* An unsigned big-endian integer as mpint. */
/* True when the comma-separated name list holds name. */
bool ssh_list_has(const uint8_t *list, size_t len, const char *name);

/* The random generator: ChaCha20 keystream with fast key erasure, keyed from entropy (design section 5). */
struct ssh_rng { uint8_t key[32]; bool seeded; };
void ssh_rng_mix(struct ssh_rng *g, const uint8_t seed[32]);
void ssh_rng_bytes(struct ssh_rng *g, void *out, size_t n);

/* chacha20-poly1305@openssh.com for one direction (OpenSSH PROTOCOL.chacha20poly1305). key[0..32) encrypts the
 * packet and gives the Poly1305 key; key[32..64) encrypts the length. */
struct ssh_cipher { bool on; uint8_t key[64]; };
uint32_t ssh_cipher_length(const struct ssh_cipher *k, uint32_t seq, const uint8_t in[4]);
void ssh_cipher_seal(const struct ssh_cipher *k, uint32_t seq, uint8_t *packet, size_t len); /* len from the length
                                                                         field on; appends the 16-byte tag */
bool ssh_cipher_open(const struct ssh_cipher *k, uint32_t seq, uint8_t *packet, size_t len); /* verifies the tag
                                                                         after len bytes, then decrypts */

/* SHA-256 is the storage digest's portable code (include/a733_storage_digest.h). */
void ssh_sha256_string(struct storage_digest *d, const void *p, size_t n);  /* Adds an SSH string. */

/* A channel: a session that runs a shell or one command (RFC 4254 6). */
enum ssh_chan_mode { CHAN_IDLE, CHAN_SHELL, CHAN_EXEC, CHAN_SFTP };
struct ssh_sftp;
struct ssh_chan;
struct ssh_held;

struct ssh_cmd {
    const struct ssh_command *def;
    struct ssh_chan *chan;
    int argc;
    char **argv;                /* argc + 1 pointers into words, allocated for each command line. */
    struct ssh_pipe *input, *output;
    size_t input_bytes, output_bytes;
    bool application_io, private_input;
    uint64_t state[4];
    uint64_t wake_us, period_us, next_us;
    bool started, finished, admitted, handles_interrupt;
    int status;
};

/* Join adjacent commands with one appropriately sized and mapped edge. */
struct ssh_pipe *ssh_pipe_connect(struct ssh_server *, struct ssh_cmd *producer, struct ssh_cmd *consumer,
                                  size_t default_bytes);

struct ssh_chan {
    struct ssh_chan *next;
    struct ssh_conn *conn;
    uint32_t id, peer_id;
    uint32_t peer_window, peer_max;
    uint32_t window;            /* Our receive window as declared. */
    uint32_t unacked;           /* Bytes consumed and not yet returned to the client in a window adjustment. */
    uint8_t *in;                /* Input ring of `window` bytes: the command's standard input. */
    size_t in_head, in_len;
    enum ssh_chan_mode mode;
    uint32_t credit;            /* Bytes the client may still send: window less received plus returned. */
    bool pty, eof_in, eof_sent, close_sent, close_received, interrupted, finished, prompt_due, shell_exit, in_escape;
    bool private_input;          /* A parsed stage reserves input through its completion. */
    int exit_status;
    char *line;                 /* The shell's line being edited, config.line_bytes. */
    size_t line_len;
    struct ssh_program *program;
    char *cwd;
    const char *diagnostic;
    struct ssh_editor editor;
    bool pending_lf, previous_cr;
    uint64_t progress;
    struct ssh_sftp *sftp;
};

struct ssh_server {
    struct ssh_env env;
    struct ssh_config config;
    bool local;                 /* ssh_server_create_local: commands only, no connection. */
    struct ssh_rng rng;
    uint8_t host_secret[64], host_public[32];
};

enum ssh_phase { PH_VERSION, PH_PACKETS, PH_DONE };

struct ssh_dir { struct ssh_cipher cipher; uint32_t seq; uint64_t packets_since_kex; };

struct ssh_conn {
    struct ssh_server *server;
    enum ssh_phase phase;
    unsigned reason;
    uint64_t now, opened_us;
    /* Version strings without CR LF. */
    char peer_version[256];
    size_t peer_version_len;
    /* Input: bytes as received, one packet at most beyond what was processed. */
    uint8_t *in;
    size_t in_cap, in_len;
    uint32_t in_packet_len;     /* Of the packet at the head, once its length is known; 0 before. */
    bool in_plain;              /* The packet at the head is decrypted and waits to be processed. */
    /* Output: encrypted bytes from out_head to out_len. */
    uint8_t *out;
    size_t out_cap, out_head, out_len;
    uint8_t *payload;           /* A payload being built or a signed request being checked. */
    size_t payload_cap;
    struct ssh_held *held;      /* Replies made during a key exchange, sent after the server's NEWKEYS. */
    struct ssh_dir rx, tx;
    /* Key exchange. */
    bool kexinit_sent, kexinit_received, reply_sent, newkeys_sent, first_kex_done, strict, ignore_next;
    bool hybrid;    /* The negotiated exchange is mlkem768x25519-sha256. */
    uint8_t *kexinit_ours, *kexinit_peer;
    size_t kexinit_ours_len, kexinit_peer_len;
    uint8_t session_id[32];
    struct ssh_cipher next_rx;  /* Active at the peer's NEWKEYS. */
    /* Authentication. */
    bool userauth_accepted, authenticated;
    unsigned auth_failures;
    /* Channels. */
    struct ssh_chan *chans;
    uint32_t next_chan_id;
};

/* A channel's end (ssh_session.c), and the SSH transport's half of a channel (ssh_channel.c): its editor and file
 * transfer state, the payload bytes its next data message may carry, and that message. */
void ssh_chan_free(struct ssh_chan *ch);
void ssh_chan_transport_free(struct ssh_chan *ch);
size_t ssh_chan_data_room(const struct ssh_chan *ch, bool err);
size_t ssh_chan_send(struct ssh_chan *ch, const uint8_t *data, size_t n, bool err);
/* Free bytes at the end of a connection's output queue, after moving its unsent bytes to the front when NEED does not
 * fit (ssh_session.c). */
size_t ssh_out_free(struct ssh_conn *c, size_t need);
/* A local connection's queued output (ssh_local_open): room for plain bytes, and their append. */
size_t ssh_local_room(const struct ssh_conn *c);
size_t ssh_local_append(struct ssh_conn *c, const uint8_t *data, size_t n);

/* Transport, for the connection layer. */
size_t ssh_out_room(const struct ssh_conn *c);              /* Payload bytes the next packet may carry. */
bool ssh_send(struct ssh_conn *c, const uint8_t *payload, size_t len);
bool ssh_can_send_data(const struct ssh_conn *c);         /* False during a key exchange (RFC 4253 7.1). */
void ssh_disconnect(struct ssh_conn *c, unsigned reason, const char *why);
void ssh_log(struct ssh_conn *c, const char *line);
long ssh_base64_decode(const uint8_t *in, size_t n, uint8_t *out, size_t cap);
const uint8_t *ssh_ed25519_key(const uint8_t *blob, size_t len);

/* The connection layer. */
bool ssh_channel_message(struct ssh_conn *c, uint8_t type, struct ssh_rd *r);  /* False: retry later. */
void ssh_channels_poll(struct ssh_conn *c, uint64_t *deadline);
void ssh_channels_free(struct ssh_conn *c);
bool ssh_global_request(struct ssh_conn *c, struct ssh_rd *r);
const struct ssh_command *ssh_find_command(const struct ssh_server *s, const char *name);
/* The i-th built-in command of this server, or NULL past the last: the general ones, then the file commands when the
 * server serves files. */
const struct ssh_command *ssh_builtin(const struct ssh_server *s, size_t i);
/* The step that answers NAME help, NAME -h and NAME --help for a command with a usage line (ssh_commands.c). */
extern const struct ssh_command ssh_describe;

bool ssh_duration_us(const char *text, uint64_t *out);
int ssh_shell_start(struct ssh_chan *, const char *, size_t);
void ssh_shell_poll(struct ssh_chan *, uint64_t *deadline);
void ssh_shell_stop(struct ssh_chan *);
const char *ssh_shell_cwd(const struct ssh_chan *);
char *ssh_shell_path(struct ssh_chan *, const char *);
void ssh_shell_free_path(struct ssh_chan *, char *);
/* Channel input and output for the SFTP server: bytes taken from the input ring, and bytes sent as channel data. */
size_t ssh_chan_read(struct ssh_chan *ch, uint8_t *out, size_t n);
void ssh_chan_discard_input(struct ssh_chan *ch);
size_t ssh_chan_write(struct ssh_chan *ch, const uint8_t *data, size_t n, bool err);
/* Paths are relative to "/", the served root: writes the absolute path with "." and ".." resolved, ".." stopping at the
 * root, and no repeated or trailing "/". False for a NUL in the path or a result longer than cap - 1 bytes. */
bool ssh_path_normalize(const uint8_t *in, size_t n, char *out, size_t cap);
bool ssh_sftp_start(struct ssh_chan *ch);
bool ssh_sftp_poll(struct ssh_chan *ch);
bool ssh_sftp_idle(const struct ssh_chan *ch);
void ssh_sftp_free(struct ssh_chan *ch);

/* ML-KEM-768 (ssh_mlkem.c): the encapsulation of the hybrid key exchange. False when the public key fails FIPS 203's
 * modulus check. */
#define SSH_MLKEM768_PUBLIC 1184u
#define SSH_MLKEM768_CIPHERTEXT 1088u
bool ssh_mlkem768_encapsulate(const uint8_t pk[SSH_MLKEM768_PUBLIC], const uint8_t random[32],
                              uint8_t ct[SSH_MLKEM768_CIPHERTEXT], uint8_t shared[32]);

/* Authentication. */
bool ssh_userauth(struct ssh_conn *c, const uint8_t *payload, size_t len);

/* Text built in a fixed buffer, always terminated and cut where the buffer ends. The engine formats its few lines with
 * these, not with the C library's printf family, which in newlib converts floating point and so uses the FP and SIMD
 * registers; the OS image builds the service with -mgeneral-regs-only and its exception path must not reach them
 * (checks/irq-general-regs.py). n counts the characters stored. */
struct ssh_text {
    char *p;
    size_t cap, n;
};
void ssh_text_init(struct ssh_text *t, char *buf, size_t cap);
/* At most max characters of s. */
void ssh_text_strn(struct ssh_text *t, const char *s, size_t max);
void ssh_text_str(struct ssh_text *t, const char *s);
/* v in decimal, right-aligned with spaces to width characters. */
void ssh_text_u64(struct ssh_text *t, uint64_t v, unsigned width);
/* Spaces until the text is column characters long. */
void ssh_text_pad(struct ssh_text *t, size_t column);

#endif
