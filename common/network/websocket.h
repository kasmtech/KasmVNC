#include <openssl/ssl.h>
#include <stdint.h>
#include "kasmpasswd.h"
#include "jwt.h"
#include "websocket_reconnect.h"

#define BUFSIZE 65536
#define DBUFSIZE (BUFSIZE * 3) / 4 - 20

#define SERVER_HANDSHAKE_HYBI "HTTP/1.1 101 Switching Protocols\r\n\
Upgrade: websocket\r\n\
Connection: Upgrade\r\n\
Sec-WebSocket-Accept: %s\r\n\
Sec-WebSocket-Protocol: %s\r\n\
\r\n"

#define HYBI_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

#define HYBI10_ACCEPTHDRLEN 29

#define POLICY_RESPONSE "<cross-domain-policy><allow-access-from domain=\"*\" to-ports=\"*\" /></cross-domain-policy>\n"

#define OPCODE_TEXT    0x01
#define OPCODE_BINARY  0x02

/* Prefix of the Sec-WebSocket-Protocol entry that carries a JWT. Browsers
 * cannot set an Authorization header on a websocket; a subprotocol entry
 * keeps the token out of the URL and so out of access logs. */
#define KASM_JWT_SUBPROTOCOL "kasmvnc.jwt."
#define KASM_WS_MAX_PROTOCOLS (1024 + 8192 + 16)

typedef struct {
    char path[1024+1];
    char host[1024+1];
    char origin[1024+1];
    char version[1024+1];
    char connection[1024+1];
    /* Room for a token offered as a "kasmvnc.jwt.<token>" subprotocol. */
    char protocols[KASM_WS_MAX_PROTOCOLS+1];
    char key1[1024+1];
} headers_t;

typedef struct {
    int        sockfd;
    SSL_CTX   *ssl_ctx;
    SSL       *ssl;
    int        opcode;
    headers_t *headers;
    char      *cin_buf;
    char      *cout_buf;
    char      *tin_buf;
    char      *tout_buf;

    char      user[USERNAME_LEN];
    char      ip[64];

    /* Set when a JWT authenticated the websocket; jwt holds its subject
     * and permissions for the RFB connection (see jwt.h). */
    unsigned char jwt_auth;
    struct kasm_jwt_identity jwt;

    /* Logout (jwt.h): set when HTTP Basic authenticated the websocket as
     * user, and the logout generation taken before its credentials were
     * checked. ws_logged_out() uses them. */
    unsigned char basic_auth;
    unsigned long long logout_since, logout_seen;
} ws_ctx_t;

struct wspass_t {
    int csock;
    unsigned id;
    char ip[64];
};

struct kasmpasswd_entry_t;

typedef struct {
    int verbose;
    int listen_sock;
    unsigned int handler_id;
    const char *cert;
    const char *key;
    uint8_t disablebasicauth;
    const char *passwdfile;
    int ssl_only;
    const char *httpdir;

    void *messager;
    uint8_t *(*screenshotCb)(void *messager, uint16_t w, uint16_t h, const uint8_t q,
                             const uint8_t dedup, uint32_t *len);
    uint8_t (*adduserCb)(void *messager, const char name[], const char pw[],
                          const uint8_t read, const uint8_t write, const uint8_t owner);
    uint8_t (*removeCb)(void *messager, const char name[]);
    uint8_t (*updateUserCb)(void *messager, const char name[], const uint64_t mask,
                           const char password[],
                           const uint8_t read, const uint8_t write, const uint8_t owner);
    uint8_t (*addOrUpdateUserCb)(void *messager, const struct kasmpasswd_entry_t *entry);
    void (*bottleneckStatsCb)(void *messager, char *buf, uint32_t len);
    void (*frameStatsCb)(void *messager, char *buf, uint32_t len);
    void (*resetFrameStatsCb)(void *messager);

    uint8_t (*requestFrameStatsNoneCb)(void *messager);
    uint8_t (*requestFrameStatsOwnerCb)(void *messager);
    uint8_t (*requestFrameStatsAllCb)(void *messager);
    uint8_t (*requestFrameStatsOneCb)(void *messager, const char *client);

    uint8_t (*ownerConnectedCb)(void *messager);
    uint8_t (*numActiveUsersCb)(void *messager);
    void (*getUsersCb)(void *messager, const char **buf);
    uint8_t (*getClientFrameStatsNumCb)(void *messager);
    uint8_t (*serverFrameStatsReadyCb)(void *messager);

    void (*clearClipboardCb)(void *messager);

    void (*getSessionsCb)(void *messager, char **buf);

    void (*get_system_stats_cb)(void *messager, const char **ptr, uint32_t *len);

    /* Signing a web user out of their desktop session (Log out with
     * "desktop": true, see identity.h). NULL, or available returning 0,
     * where the platform cannot. signout returns nonzero on success, else
     * sets *reason to a short constant. */
    int (*desktopSignOutAvailableCb)(void);
    int (*desktopSignOutCb)(const char *user, const char *ip, const char **reason);
} settings_t;

#ifdef __cplusplus
extern "C" {
#endif

int resolve_host(struct in_addr *sin_addr, const char *hostname);

ssize_t ws_recv(ws_ctx_t *ctx, void *buf, size_t len);

ssize_t ws_send(ws_ctx_t *ctx, const void *buf, size_t len);

/* Nonzero when a logout has ended this websocket's login (jwt.h): the
 * proxy then closes it. Cheap while nobody logs out. */
int ws_logged_out(ws_ctx_t *ctx);

/* The proxy registers each signed-in websocket while it runs (user is the
 * login's user), so that Log out can wait for them to close with
 * KASM_WS_CLOSE_LOGGED_OUT before it signs the desktop out: the sign-out
 * may end this server before a proxy thread sends that close, and a
 * browser without it reconnects (with Basic, successfully). */
void ws_login_opened(const char *user);
void ws_login_closed(const char *user);
/* Open websockets of user (case-insensitive, as OS account names are). */
unsigned ws_logins_open(const char *user);
/* Waits until user has no websocket open, at most ms milliseconds. Returns
 * nonzero when none is left. */
int ws_wait_logins_closed(const char *user, unsigned ms);

/* WebSocket close code (RFC 6455 private range) the proxy sends when a
 * logout ended the login: the web client forgets its credentials and does
 * not reconnect. */
#define KASM_WS_CLOSE_LOGGED_OUT 4001

/* WebSocket close code the proxy sends once the server has asked its
 * clients to connect again (ws_request_reconnect): the web client then
 * reconnects by itself. The RFB disconnect notice says the same, but it
 * can be lost: closing the RFB side while the browser's latest messages
 * are still unread resets the internal connection, and the reset discards
 * the notice before the proxy reads it. The close frame does not travel
 * on that connection. */
#define KASM_WS_CLOSE_RECONNECT 4002

/* The close code, if any, the proxy sends when a connection ends:
 * KASM_WS_CLOSE_LOGGED_OUT when a logout ended it, else
 * KASM_WS_CLOSE_RECONNECT after ws_request_reconnect(), else 0. */
unsigned ws_final_close_code(int logged_out, int reconnect);

/* Sends a close frame with code and a short reason (under 120 bytes). */
void ws_send_close(ws_ctx_t *ctx, unsigned code, const char *reason);

/* base64.c declarations */
//int b64_ntop(u_char const *src, size_t srclength, char *target, size_t targsize);
//int b64_pton(char const *src, u_char *target, size_t targsize);

void wslog(char *logbuf, const unsigned websocket, const uint8_t debug);

extern __thread unsigned wsthread_handler_id;

#define gen_handler_msg(stream, ...) \
    if (settings.verbose) { \
        char logbuf[2][1024]; \
        wslog(logbuf[0], wsthread_handler_id, 1); \
        snprintf(logbuf[1], sizeof(logbuf[1]), __VA_ARGS__); \
        fprintf(stream, "%s%s", logbuf[0], logbuf[1]); \
    }

#define wserr(...) \
    { \
        char logbuf[2][1024]; \
        wslog(logbuf[0], wsthread_handler_id, 0); \
        snprintf(logbuf[1], sizeof(logbuf[1]), __VA_ARGS__); \
        fprintf(stderr, "%s%s", logbuf[0], logbuf[1]); \
    }

#define handler_msg(...) gen_handler_msg(stderr, __VA_ARGS__);
#define handler_emsg(...) gen_handler_msg(stderr, __VA_ARGS__);

void traffic(const char * token);

int encode_hybi(u_char const *src, size_t srclength,
                char *target, size_t targsize, unsigned int opcode);
int decode_hybi(unsigned char *src, size_t srclength,
                u_char *target, size_t targsize,
                unsigned int *opcode, unsigned int *left);

void *start_server(void *unused);

#ifdef __cplusplus
} // extern C
#endif
