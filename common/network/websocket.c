/*
 * WebSocket lib with support for "wss://" encryption.
 * Copyright 2010 Joel Martin
 * Licensed under LGPL version 3 (see docs/LICENSE.LGPL-3)
 *
 * You can make a cert/key with openssl using:
 * openssl req -new -x509 -days 365 -nodes -out self.pem -keyout self.pem
 * as taken from http://docs.python.org/dev/library/ssl.html#certificates
 */
#define _GNU_SOURCE

#include <ctype.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <stddef.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif
#include <dirent.h>
#include <inttypes.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>  // daemonizing
#include <pwd.h>
#include <grp.h>
#include <wordexp.h>
#include <openssl/err.h>
#include <openssl/bio.h> /* base64 encode/decode */
#include <openssl/sha.h> /* sha1 hash */
#include "websocket.h"
#include "identity.h"
#include "jsonescape.h"
#include "cJSON.h"
#include <network/Blacklist.h>
#include <network/audit.h>
#include "datelog.h"
#include "GetAPIEnums.h"

/* Sockets are not CRT file descriptors on Windows. */
#ifdef _WIN32
#define ws_close_socket(s) closesocket(s)
#else
#define ws_close_socket(s) close(s)
#endif

/*
 * Global state
 *
 *   Warning: not thread safe
 */
int pipe_error = 0;
settings_t settings;

extern int wakeuppipe[2];

extern char *extra_headers;
extern unsigned extra_headers_len;

void traffic(const char * token) {
    /*if ((settings.verbose) && (! settings.daemon)) {
        fprintf(stdout, "%s", token);
        fflush(stdout);
    }*/
}

void error(const char *msg)
{
    perror(msg);
}

void fatal(const char *msg)
{
    perror(msg);
    exit(1);
}

#define WS_MAX_BUF_SIZE 4096

// 2022-05-18 19:51:26,810 [INFO] websocket 0: 71.62.44.0 172.12.15.5 - "GET /api/get_frame_stats?client=auto HTTP/1.1" 403 2
static void weblog(const unsigned code, const unsigned websocket,
                   const uint8_t debug,
                   const char *origip, const char *ip,
                   const char *user, const uint8_t get,
                   const char *url, const uint64_t len)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm local;
    const time_t now = tv.tv_sec; /* tv_sec is a 32-bit long on Windows */
    localtime_r(&now, &local);

    char timebuf[128];
    strftime(timebuf, sizeof(timebuf), DATELOGFMT, &local);

    const unsigned msec = tv.tv_usec / 1000;
    const char *levelname = debug ? "DEBUG" : "INFO";

    fprintf(stderr, " %s,%03u [%s] websocket %u: %s %s %s \"%s %s HTTP/1.1\" %u %lu\n",
            timebuf, msec, levelname, websocket, origip, ip, user,
            get ? "GET" : "POST", url, code, len);
}

void wslog(char *logbuf, const unsigned websocket, const uint8_t debug)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm local;
    const time_t now = tv.tv_sec; /* tv_sec is a 32-bit long on Windows */
    localtime_r(&now, &local);

    char timebuf[128];
    strftime(timebuf, sizeof(timebuf), DATELOGFMT, &local);

    const unsigned msec = tv.tv_usec / 1000;
    const char *levelname = debug ? "DEBUG" : "INFO";

    sprintf(logbuf, " %s,%03u [%s] websocket %u: ",
            timebuf, msec, levelname, websocket);
}

/* resolve host with also IP address parsing */
int resolve_host(struct in_addr *sin_addr, const char *hostname)
{
    if (!inet_aton(hostname, sin_addr)) {
        struct addrinfo *ai, *cur;
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        if (getaddrinfo(hostname, NULL, &hints, &ai))
            return -1;
        for (cur = ai; cur; cur = cur->ai_next) {
            if (cur->ai_family == AF_INET) {
                *sin_addr = ((struct sockaddr_in *)cur->ai_addr)->sin_addr;
                freeaddrinfo(ai);
                return 0;
            }
        }
        freeaddrinfo(ai);
        return -1;
    }
    return 0;
}

static const char *parse_get(const char *const in, const char *const opt, unsigned *len) {
    const size_t opt_len = strlen(opt);
    const size_t request_len = strlen(in);
    *len = 0;

    if (!opt_len || request_len < opt_len)
        return "";

    const char *end = NULL;
    const char *start = in;

    for (start = in; start < in + request_len; start = ++end) {
        end = strchrnul(start, '&');

        const size_t param_len = end - start;
        const char *param = start + opt_len;

        if (param_len < opt_len || *param != '=')
            continue;

        if (!strncmp(start, opt, opt_len)) {
            *len = end - ++param;

            return param;
        }
    }

    return "";
}

static void percent_decode(const char *src, char *dst, const uint8_t filter) {
	while (1) {
		if (!*src)
			break;
		if (*src != '%') {
			*dst++ = *src++;
		} else {
			src++;
			if (!src[0] || !src[1])
				break;
			char hex[3];
			hex[0] = src[0];
			hex[1] = src[1];
			hex[2] = '\0';

			src += 2;
			*dst = strtol(hex, NULL, 16);

			if (filter) {
				// Avoid directory traversal
				if (*dst == '/')
					*dst = '_';
			}

			dst++;
		}
	}

	*dst = '\0';
}

static void percent_encode(const char *src, char *dst) {
	while (1) {
		if (!*src)
			break;
		if (isalnum(*src) || *src == '.' || *src == ',') {
			*dst++ = *src++;
		} else {
			*dst++ = '%';
			sprintf(dst, "%02X", *src);
			dst += 2;
			src++;
		}
	}

	*dst = '\0';
}

/*
 * SSL Wrapper Code
 */

ssize_t ws_recv(ws_ctx_t *ctx, void *buf, size_t len) {
    if (ctx->ssl) {
        //handler_msg("SSL recv\n");
        return SSL_read(ctx->ssl, buf, len);
    } else {
        return recv(ctx->sockfd, buf, len, 0);
    }
}

ssize_t ws_send(ws_ctx_t *ctx, const void *buf, size_t len) {
    if (ctx->ssl) {
        //handler_msg("SSL send\n");
        return SSL_write(ctx->ssl, buf, len);
    } else {
        return send(ctx->sockfd, buf, len, 0);
    }
}

void ws_send_close(ws_ctx_t *ctx, unsigned code, const char *reason) {
    unsigned char frame[2 + 2 + 120];
    size_t rlen = reason ? strlen(reason) : 0;
    if (rlen > 120)
        rlen = 120;
    frame[0] = 0x88;                      // FIN, opcode 8 (close)
    frame[1] = (unsigned char) (2 + rlen);    // unmasked, < 126
    frame[2] = (unsigned char) (code >> 8);
    frame[3] = (unsigned char) code;
    if (rlen)
        memcpy(frame + 4, reason, rlen);
    size_t sent = 0;
    while (sent < 4 + rlen) {
        const ssize_t n = ws_send(ctx, frame + sent, 4 + rlen - sent);
        if (n <= 0)
            return;
        sent += n;
    }
}

ws_ctx_t *alloc_ws_ctx() {
    ws_ctx_t *ctx;
    if (! (ctx = calloc(sizeof(ws_ctx_t), 1)) )
        { fatal("malloc()"); }

    if (! (ctx->cin_buf = malloc(BUFSIZE)) )
        { fatal("malloc of cin_buf"); }
    if (! (ctx->cout_buf = malloc(BUFSIZE)) )
        { fatal("malloc of cout_buf"); }
    if (! (ctx->tin_buf = malloc(BUFSIZE)) )
        { fatal("malloc of tin_buf"); }
    if (! (ctx->tout_buf = malloc(BUFSIZE)) )
        { fatal("malloc of tout_buf"); }

    ctx->ssl = NULL;
    ctx->ssl_ctx = NULL;
    return ctx;
}

void free_ws_ctx(ws_ctx_t *ctx) {
    if (ctx->ssl) {
        SSL_free(ctx->ssl);
        ctx->ssl = NULL;
    }

    if (ctx->ssl_ctx) {
        SSL_CTX_free(ctx->ssl_ctx);
        ctx->ssl_ctx = NULL;
    }

    free(ctx->cin_buf);
    free(ctx->cout_buf);
    free(ctx->tin_buf);
    free(ctx->tout_buf);
    free(ctx);
}

ws_ctx_t *ws_socket(ws_ctx_t *ctx, int socket) {
    ctx->sockfd = socket;
    return ctx;
}

ws_ctx_t *ws_socket_ssl(ws_ctx_t *ctx, int socket, const char * certfile, const char * keyfile) {
    int ret;
    char msg[1024];
    const char * use_keyfile;
    ws_socket(ctx, socket);

    if (keyfile && (keyfile[0] != '\0')) {
        // Separate key file
        use_keyfile = keyfile;
    } else {
        // Combined key and cert file
        use_keyfile = certfile;
    }

    ctx->ssl_ctx = SSL_CTX_new(SSLv23_server_method());
    if (ctx->ssl_ctx == NULL) {
        ERR_print_errors_fp(stderr);
        fatal("Failed to configure SSL context");
    }

    SSL_CTX_set_options(ctx->ssl_ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);

    if (SSL_CTX_use_PrivateKey_file(ctx->ssl_ctx, use_keyfile,
                                    SSL_FILETYPE_PEM) <= 0) {
        sprintf(msg, "Unable to load private key file %s\n", use_keyfile);
        fatal(msg);
    }

    if (SSL_CTX_use_certificate_chain_file(ctx->ssl_ctx, certfile) <= 0) {
        sprintf(msg, "Unable to load certificate file %s\n", certfile);
        fatal(msg);
    }

//    if (SSL_CTX_set_cipher_list(ctx->ssl_ctx, "DEFAULT") != 1) {
//        sprintf(msg, "Unable to set cipher\n");
//        fatal(msg);
//    }

    // Associate socket and ssl object
    ctx->ssl = SSL_new(ctx->ssl_ctx);
    if (!ctx->ssl) {
        ERR_print_errors_fp(stderr);
        return NULL;
    }
    SSL_set_fd(ctx->ssl, socket);

    // 0 means the TLS/SSL handshake was not successful
    // but was shut down controlled and by the specifications
    // of the TLS/SSL protocol
    ret = SSL_accept(ctx->ssl);
    if (ret <= 0) {
        ERR_print_errors_fp(stderr);
        return NULL;
    }

    return ctx;
}

void ws_socket_free(ws_ctx_t *ctx) {
    if (ctx->ssl) {
        SSL_free(ctx->ssl);
        ctx->ssl = NULL;
    }
    if (ctx->ssl_ctx) {
        SSL_CTX_free(ctx->ssl_ctx);
        ctx->ssl_ctx = NULL;
    }
    if (ctx->sockfd) {
        shutdown(ctx->sockfd, SHUT_RDWR);
        ws_close_socket(ctx->sockfd);
        ctx->sockfd = 0;
    }
}

int ws_b64_ntop(const unsigned char * const src, size_t srclen, char * dst, size_t dstlen) {
    int len = 0;
    int total_len = 0;

    BIO *buff, *b64f;
    BUF_MEM *ptr;

    b64f = BIO_new(BIO_f_base64());
    buff = BIO_new(BIO_s_mem());
    buff = BIO_push(b64f, buff);

    BIO_set_flags(buff, BIO_FLAGS_BASE64_NO_NL);
    BIO_set_close(buff, BIO_CLOSE);
    do {
        len = BIO_write(buff, src + total_len, srclen - total_len);
        if (len > 0)
            total_len += len;
    } while (len && BIO_should_retry(buff));

    BIO_flush(buff);

    BIO_get_mem_ptr(buff, &ptr);
    len = ptr->length;

    memcpy(dst, ptr->data, dstlen < len ? dstlen : len);
    dst[dstlen < len ? dstlen : len] = '\0';

    BIO_free_all(buff);

    if (dstlen < len)
        return -1;

    return len;
}

int ws_b64_pton(const char *const src, unsigned char *dst, size_t dstlen) {
    int len = 0;
    int total_len = 0;
    int pending = 0;

    BIO *buff, *b64f;

    b64f = BIO_new(BIO_f_base64());
    buff = BIO_new_mem_buf(src, -1);
    buff = BIO_push(b64f, buff);

    BIO_set_flags(buff, BIO_FLAGS_BASE64_NO_NL);
    BIO_set_close(buff, BIO_CLOSE);
    do {
        len = BIO_read(buff, dst + total_len, dstlen - total_len);
        if (len > 0)
            total_len += len;
    } while (len && BIO_should_retry(buff));

    dst[total_len] = '\0';

    pending = BIO_ctrl_pending(buff);

    BIO_free_all(buff);

    if (pending)
        return -1;

    return len;
}

/* ------------------------------------------------------- */
int encode_hybi(u_char const *src, size_t srclength,
                char *target, size_t targsize, unsigned int opcode)
{
    unsigned long long payload_offset = 2;
    int len = 0;

    if (opcode != OPCODE_TEXT && opcode != OPCODE_BINARY) {
        handler_emsg("Invalid opcode. Opcode must be 0x01 for text mode, or 0x02 for binary mode.\n");
        return -1;
    }

    target[0] = (char)((opcode & 0x0F) | 0x80);

    if ((int)srclength <= 0) {
        return 0;
    }

    if (opcode & OPCODE_TEXT) {
        len = ((srclength - 1) / 3) * 4 + 4;
    } else {
        len = srclength;
    }

    if (len <= 125) {
        target[1] = (char) len;
        payload_offset = 2;
    } else if ((len > 125) && (len < 65536)) {
        target[1] = (char) 126;
        *(u_short*)&(target[2]) = htons(len);
        payload_offset = 4;
    } else {
        handler_emsg("Sending frames larger than 65535 bytes not supported\n");
        return -1;
        //target[1] = (char) 127;
        // *(u_long*)&(target[2]) = htonl(b64_sz);
        //payload_offset = 10;
    }

    if (opcode & OPCODE_TEXT) {
        len = ws_b64_ntop(src, srclength, target+payload_offset, targsize-payload_offset);
    } else {
        memcpy(target+payload_offset, src, srclength);
        len = srclength;
    }

    if (len < 0) {
        return len;
    }

    return len + payload_offset;
}

int decode_hybi(unsigned char *src, size_t srclength,
                u_char *target, size_t targsize,
                unsigned int *opcode, unsigned int *left)
{
    unsigned char *frame, *mask, *payload, save_char;
    char cntstr[4];
    int masked = 0;
    int i = 0, len, framecount = 0;
    size_t remaining = 0;
    unsigned int target_offset = 0, hdr_length = 0, payload_length = 0;

    *left = srclength;
    frame = src;

    //printf("Deocde new frame\n");
    while (1) {
        // Need at least two bytes of the header
        // Find beginning of next frame. First time hdr_length, masked and
        // payload_length are zero
        frame += hdr_length + 4*masked + payload_length;
        //printf("frame[0..3]: 0x%x 0x%x 0x%x 0x%x (tot: %d)\n",
        //       (unsigned char) frame[0],
        //       (unsigned char) frame[1],
        //       (unsigned char) frame[2],
        //       (unsigned char) frame[3], srclength);

        if (frame > src + srclength) {
            //printf("Truncated frame from client, need %d more bytes\n", frame - (src + srclength) );
            break;
        }
        remaining = (src + srclength) - frame;
        if (remaining < 2) {
            //printf("Truncated frame header from client\n");
            break;
        }
        framecount ++;

        *opcode = frame[0] & 0x0f;
        masked = (frame[1] & 0x80) >> 7;

        if (*opcode == 0x8) {
            // client sent orderly close frame
            break;
        }

        payload_length = frame[1] & 0x7f;
        if (payload_length < 126) {
            hdr_length = 2;
            //frame += 2 * sizeof(char);
        } else if (payload_length == 126) {
            payload_length = (frame[2] << 8) + frame[3];
            hdr_length = 4;
        } else {
            handler_emsg("Receiving frames larger than 65535 bytes not supported\n");
            return -1;
        }
        if ((hdr_length + 4*masked + payload_length) > remaining) {
            continue;
        }
        //printf("    payload_length: %u, raw remaining: %u\n", payload_length, remaining);
        payload = frame + hdr_length + 4*masked;

        if (*opcode != OPCODE_TEXT && *opcode != OPCODE_BINARY) {
            handler_msg("Ignoring non-data frame, opcode 0x%x\n", *opcode);
            continue;
        }

        if (payload_length == 0) {
            handler_msg("Ignoring empty frame\n");
            continue;
        }

        if ((payload_length > 0) && (!masked)) {
            handler_emsg("Received unmasked payload from client\n");
            return -1;
        }

        // Terminate with a null for base64 decode
        save_char = payload[payload_length];
        payload[payload_length] = '\0';

        // unmask the data
        mask = payload - 4;
        for (i = 0; i < payload_length; i++) {
            payload[i] ^= mask[i%4];
        }

        if (*opcode & OPCODE_TEXT) {
            // base64 decode the data
            len = ws_b64_pton((const char*)payload, target+target_offset, targsize);
        } else {
            memcpy(target+target_offset, payload, payload_length);
            len = payload_length;
        }

        // Restore the first character of the next frame
        payload[payload_length] = save_char;
        if (len < 0) {
            handler_emsg("Base64 decode error code %d", len);
            return len;
        }
        target_offset += len;

        //printf("    len %d, raw %s\n", len, frame);
    }

    if (framecount > 1) {
        snprintf(cntstr, 3, "%d", framecount);
        traffic(cntstr);
    }

    *left = remaining;
    return target_offset;
}

static void trim_header(const char **start, const char **end) {
    while (*start < *end) {
        const unsigned char right = (unsigned char) *(*end - 1);
        if (isspace((unsigned char) **start))
            ++*start;
        else if (isspace(right))
            --*end;
        else
            break;
    }
}

typedef struct {
    const char *p;
    size_t size;
} str_view_t;

#define STR_VIEW(begin, end) ((str_view_t) {(begin), (size_t) ((end) - (begin))})

typedef struct {
    str_view_t method, target, path, query, version;
    str_view_t host, origin, ws_origin, upgrade, connection;
    str_view_t ws_version, ws_key, ws_protocol;
    str_view_t authorization, xff;
    unsigned authorization_count;
} http_req_t;

#define HDR_MAX 1024

static int str_view_eq(const str_view_t s, const char *lit) {
    const size_t size = strlen(lit);
    return s.p && s.size == size && !memcmp(s.p, lit, size);
}

static int str_view_ieq(const str_view_t s, const char *lit) {
    const size_t size = strlen(lit);
    return s.p && s.size == size && !strncasecmp(s.p, lit, size);
}

static int str_view_has_prefix(const str_view_t s, const char *lit) {
    const size_t size = strlen(lit);
    return s.p && s.size >= size && !memcmp(s.p, lit, size);
}

static str_view_t str_view_trim(const char *p, const char *end) {
    trim_header(&p, &end);
    return STR_VIEW(p, end);
}

static str_view_t str_view_next_token(const char **pos, const char *end) {
    const char *comma = memchr(*pos, ',', end - *pos);
    const char *token_end = comma ? comma : end;
    const str_view_t token = str_view_trim(*pos, token_end);

    *pos = comma ? comma + 1 : end;
    return token;
}

static int str_view_has_token(const str_view_t list, const char *tok) {
    if (!list.p)
        return 0;

    const char *p = list.p, *end = list.p + list.size;

    while (p < end) {
        if (str_view_ieq(str_view_next_token(&p, end), tok))
            return 1;
    }

    return 0;
}

static str_view_t str_view_first_token(const str_view_t list) {
    const str_view_t none = {0};
    if (!list.p)
        return none;

    const char *p = list.p, *end = list.p + list.size;

    while (p < end) {
        const str_view_t token = str_view_next_token(&p, end);
        if (token.size)
            return token;
    }

    return none;
}

#define HDR(name, field) {name, sizeof(name) - 1, offsetof(http_req_t, field)}

static const struct {
    const char *name;
    size_t len;
    size_t offset;
} hdr_map[] = {
    HDR("Host", host),
    HDR("Origin", origin),
    HDR("Sec-WebSocket-Origin", ws_origin),
    HDR("Upgrade", upgrade),
    HDR("Connection", connection),
    HDR("Sec-WebSocket-Version", ws_version),
    HDR("Sec-WebSocket-Key", ws_key),
    HDR("Sec-WebSocket-Protocol", ws_protocol),
    HDR("Authorization", authorization),
    HDR("X-Forwarded-For", xff),
};

#undef HDR

static int parse_http_request(const char *buf, http_req_t *req) {
    memset(req, 0, sizeof(*req));

    const char *head_end = strstr(buf, "\r\n\r\n");
    if (!head_end)
        return 0;

    const char *eol = strstr(buf, "\r\n");
    const char *method_end = memchr(buf, ' ', eol - buf);
    if (!method_end)
        return 0;

    const char *target_begin = method_end + 1;
    const char *target_end = memchr(target_begin, ' ', eol - target_begin);
    if (!target_end)
        return 0;

    req->method = STR_VIEW(buf, method_end);
    req->target = STR_VIEW(target_begin, target_end);
    req->version = STR_VIEW(target_end + 1, eol);

    const char *str = memchr(req->target.p, '?', req->target.size);
    req->path = STR_VIEW(target_begin, str ? str : target_end);
    if (str)
        req->query = STR_VIEW(str + 1, target_end);

    for (const char *line = eol + 2; line < head_end + 2; line = eol + 2) {
        eol = strstr(line, "\r\n");
        const char *colon = memchr(line, ':', eol - line);
        if (!colon)
            continue;

        const size_t name_len = colon - line;
        for (size_t i = 0; i < sizeof(hdr_map) / sizeof(hdr_map[0]); i++) {
            if (hdr_map[i].len != name_len || strncasecmp(line, hdr_map[i].name, name_len))
                continue;

            if (hdr_map[i].offset == offsetof(http_req_t, authorization))
                req->authorization_count++;

            str_view_t *field = (str_view_t *) ((char *) req + hdr_map[i].offset);
            if (!field->p)
                *field = str_view_trim(colon + 1, eol);
            break;
        }
    }

    return 1;
}

static int is_jwt_subprotocol(const str_view_t token) {
    return token.size > strlen(KASM_JWT_SUBPROTOCOL) && str_view_has_prefix(token, KASM_JWT_SUBPROTOCOL);
}

/* Sec-WebSocket-Protocol without its "kasmvnc.jwt.<token>" entries. A token
 * may make the header longer than HDR_MAX; the other entries may not, since
 * the chosen one is echoed back from a buffer of that size. */
static int ws_protocol_size_ok(const str_view_t protocols) {
    size_t tokens = 0;
    const char *p = protocols.p, *end = protocols.p + protocols.size;
    while (p < end) {
        const str_view_t token = str_view_next_token(&p, end);
        if (is_jwt_subprotocol(token))
            tokens += token.size;
    }
    return protocols.size <= KASM_WS_MAX_PROTOCOLS && protocols.size - tokens <= HDR_MAX;
}

static int is_ws_upgrade(const http_req_t *r) {
    const uint8_t extralogs = r->path.size && memmem(r->path.p, r->path.size, "/websockify", 11);

#define err(x)                                                                 \
    do {                                                                       \
        if (extralogs)                                                         \
            wserr("/websockify request failed websocket checks, " x "\n");    \
    } while (0)
#define REQUIRE(cond, msg)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            err(msg);                                                          \
            return 0;                                                          \
        }                                                                      \
    } while (0)

    REQUIRE(str_view_eq(r->method, "GET") && str_view_has_token(r->upgrade, "websocket"), "not a GET request, or missing Upgrade header");
    REQUIRE(str_view_eq(r->version, "HTTP/1.1"), "not HTTP");
    REQUIRE(r->target.size <= HDR_MAX, "request path exceeds allowed length");

    REQUIRE(r->host.p, "missing Host header");
    REQUIRE(r->host.size <= HDR_MAX, "request host exceeds allowed length");

    const str_view_t origin = r->origin.p ? r->origin : r->ws_origin;
    REQUIRE(origin.p, "missing Sec-WebSocket-Origin header");
    REQUIRE(origin.size <= HDR_MAX, "Origin exceeds allowed length");

    REQUIRE(r->ws_version.p, "Unsupported WebSocket protocol");
    REQUIRE(str_view_eq(r->ws_version, "13"), "Unsupported WebSocket protocol version");

    REQUIRE(r->ws_key.p, "missing Sec-WebSocket-Key header");
    REQUIRE(r->ws_key.size <= HDR_MAX, "request Sec-WebSocket-Key exceeds allowed length");

    REQUIRE(r->connection.p, "missing Connection header");
    REQUIRE(r->connection.size <= HDR_MAX, "request Connection exceeds allowed length");

    REQUIRE(r->ws_protocol.p, "missing Sec-WebSocket-Protocol header");
    REQUIRE(ws_protocol_size_ok(r->ws_protocol), "request Sec-WebSocket-Protocol exceeds allowed length");

#undef REQUIRE
#undef err

    return 1;
}

static void gen_sha1(const str_view_t key, char *target) {
    SHA_CTX c;
    unsigned char hash[SHA_DIGEST_LENGTH];

    SHA1_Init(&c);
    SHA1_Update(&c, key.p, key.size);
    SHA1_Update(&c, HYBI_GUID, 36);
    SHA1_Final(hash, &c);

    ws_b64_ntop(hash, sizeof hash, target, HYBI10_ACCEPTHDRLEN);
}

static const char *name2mime(const char *name) {

    const char *end = strrchr(name, '.');
    if (!end)
        goto def;
    end++;

    // Everything under Downloads/ should be treated as binary
    if (strcasestr(name, "Downloads/"))
        goto def;

    #define CMP(s) if (!strncmp(end, s, sizeof(s) - 1))

    CMP("htm")
        return "text/html";
    CMP("txt")
        return "text/plain";

    CMP("css")
        return "text/css";
    CMP("js")
        return "application/javascript";

    CMP("gif")
        return "image/gif";
    CMP("jpg")
        return "image/jpeg";
    CMP("jpeg")
        return "image/jpeg";
    CMP("png")
        return "image/png";
    CMP("svg")
        return "image/svg+xml";

    #undef CMP

def:
    return "application/octet-stream";
}

static uint8_t isValidIp(const char *str, const unsigned len) {
    unsigned i;

    // Just a quick check for now
    for (i = 0; i < len; i++) {
        if (!isxdigit(str[i]) && str[i] != '.' && str[i] != ':')
            return 0;
    }

    return 1;
}

static void dirlisting(ws_ctx_t *ws_ctx, const char fullpath[], const char path[],
                       const char * const user, const char * const ip,
                       const char * const origip) {
    char buf[WS_MAX_BUF_SIZE];
    char enc[PATH_MAX * 3 + 1];
    unsigned i;

    // Redirect?
    const unsigned len = strlen(fullpath);
    if (fullpath[len - 1] != '/') {
        sprintf(buf, "HTTP/1.1 301 Moved Permanently\r\n"
                     "Server: KasmVNC/4.0\r\n"
                     "Location: %s/\r\n"
                     "Connection: close\r\n"
                     "Content-type: text/plain\r\n"
                     "%s"
                     "\r\n", path, extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        weblog(301, wsthread_handler_id, 0, origip, ip, user, 1, path, strlen(buf));
        return;
    }

    const char *start = memrchr(path, '/', len - 1);
    if (!start) start = path;

    // Directory listing
    sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/html\r\n"
                 "%s"
                 "\r\n<html><title>Directory Listing</title><body><h2>%s</h2><hr><ul>",
                 extra_headers ? extra_headers : "", path);
    ws_send(ws_ctx, buf, strlen(buf));
    unsigned totallen = strlen(buf);

    struct dirent **names;
    const unsigned num = scandir(fullpath, &names, NULL, alphasort);

    for (i = 0; i < num; i++) {
        if (!strcmp(names[i]->d_name, ".") || !strcmp(names[i]->d_name, ".."))
            continue;

        percent_encode(names[i]->d_name, enc);

        if (names[i]->d_type == DT_DIR)
	        sprintf(buf, "<li><a href=\"%s/\">%s/</a></li>", enc,
	                names[i]->d_name);
        else
	        sprintf(buf, "<li><a href=\"%s\">%s</a></li>", enc,
	                names[i]->d_name);

        ws_send(ws_ctx, buf, strlen(buf));
        totallen += strlen(buf);
    }

    sprintf(buf, "</ul></body></html>");
    ws_send(ws_ctx, buf, strlen(buf));
    totallen += strlen(buf);
    weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, path, totallen);
}

static void servefile(ws_ctx_t *ws_ctx, const char *in, const char * const user,
                      const char * const ip, const char * const origip) {
    char buf[WS_MAX_BUF_SIZE], path[PATH_MAX], fullpath[PATH_MAX];

    //fprintf(stderr, "http servefile input '%s'\n", in);

    if (strncmp(in, "GET ", 4)) {
        handler_msg("non-GET request, rejecting\n");
        goto nope;
    }
    in += 4;
    const char *end = strchr(in, ' ');
    unsigned len = end - in;

    if (len < 1 || len > 1024 || strstr(in, "../")) {
        handler_msg("Request too long (%u) or attempted dir traversal attack, rejecting\n", len);
        goto nope;
    }

    end = memchr(in, '?', len);
    if (end)
        len = end - in;

    memcpy(path, in, len);
    path[len] = '\0';
    if (!strcmp(path, "/")) {
        strcpy(path, "/index.html");
        len = strlen(path);
    }

    percent_decode(path, buf, 1);

    // in case they percent-encoded dots
    if (strstr(buf, "../")) {
        handler_msg("Attempted dir traversal attack, rejecting\n");
        goto nope;
    }

    handler_msg("Requested file '%s'\n", buf);
    sprintf(fullpath, "%s/%s", settings.httpdir, buf);

    DIR *dir = opendir(fullpath);
    if (dir) {
        closedir(dir);
        dirlisting(ws_ctx, fullpath, buf, user, ip, origip);
        return;
    }

    FILE *f = fopen(fullpath, "rb"); /* binary: Windows text mode alters the size */
    if (!f) {
        handler_msg("file not found or insufficient permissions\n");
        goto nope;
    }

    fseeko(f, 0, SEEK_END);
    const uint64_t filesize = ftello(f);
    rewind(f);

    sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: %s\r\n"
                 "Content-length: %" PRIu64 "\r\n"
                 "%s"
                 "\r\n",
                 name2mime(path), filesize, extra_headers ? extra_headers : "");
    const unsigned hdrlen = strlen(buf);
    ws_send(ws_ctx, buf, hdrlen);

    //fprintf(stderr, "http servefile output '%s'\n", buf);

    unsigned count;
    while ((count = fread(buf, 1, WS_MAX_BUF_SIZE, f))) {
        ws_send(ws_ctx, buf, count);
    }
    fclose(f);

    weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, path, hdrlen + filesize);

    return;
nope:
    sprintf(buf, "HTTP/1.1 404 Not Found\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "%s"
                 "\r\n"
                 "404", extra_headers ? extra_headers : "");
    ws_send(ws_ctx, buf, strlen(buf));
    weblog(404, wsthread_handler_id, 0, origip, ip, user, 1, path, strlen(buf));
}

static uint8_t allUsersPresent(const struct kasmpasswd_t * const inset) {
    struct kasmpasswd_t *fullset = readkasmpasswd(settings.passwdfile);
    if (!fullset->num) {
        free(fullset);
        return 0;
    }

    unsigned f, i;
    for (i = 0; i < inset->num; i++) {
        uint8_t found = 0;
        for (f = 0; f < fullset->num; f++) {
            if (!strcmp(inset->entries[i].user, fullset->entries[f].user)) {
                found = 1;
                break;
            }
        }

        if (!found)
            goto notfound;
    }

    free(fullset->entries);
    free(fullset);

    return 1;

notfound:

    free(fullset->entries);
    free(fullset);

    return 0;
}

static void send403(ws_ctx_t *ws_ctx, const char * const origip, const char * const ip) {
    char buf[WS_MAX_BUF_SIZE];
    sprintf(buf, "HTTP/1.1 403 Forbidden\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "%s"
                 "\r\n"
                 "403 Forbidden", extra_headers ? extra_headers : "");
    ws_send(ws_ctx, buf, strlen(buf));
    weblog(403, wsthread_handler_id, 0, origip, ip, "-", 1, "-", strlen(buf));
}

static void send400(ws_ctx_t *ws_ctx, const char * const origip, const char * const ip,
                    const char *info) {
    char buf[WS_MAX_BUF_SIZE];
    sprintf(buf, "HTTP/1.1 400 Bad Request\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "%s"
                 "\r\n"
                 "400 Bad Request%s", extra_headers ? extra_headers : "", info);
    ws_send(ws_ctx, buf, strlen(buf));
    weblog(400, wsthread_handler_id, 0, origip, ip, "-", 1, "-", strlen(buf));
}

static void send_response(ws_ctx_t *ws_ctx, const unsigned code, const char *status,
                          const char *more_headers, const char *ctype, const char *body,
                          const char *user, const char *origip, const char *ip,
                          const char *path) {
    char buf[WS_MAX_BUF_SIZE];
    const size_t body_len = body ? strlen(body) : 0;
    const int n = snprintf(buf, sizeof(buf), "HTTP/1.1 %u %s\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: %s\r\n"
                 "Content-length: %zu\r\n"
                 "Cache-Control: no-store\r\n"
                 "%s"
                 "%s"
                 "\r\n", code, status, ctype, body_len, more_headers ? more_headers : "",
                 extra_headers ? extra_headers : "");
    if (n < 0 || (size_t) n >= sizeof(buf))
        return;
    ws_send(ws_ctx, buf, n);
    if (body_len)
        ws_send(ws_ctx, body, body_len);
    weblog(code, wsthread_handler_id, 0, origip, ip, user, 1, path, n + body_len);
}

static void send401bearer(ws_ctx_t *ws_ctx, const char *origip, const char *ip,
                          const char *path) {
    // No Basic challenge: a browser would otherwise show its own login box.
    send_response(ws_ctx, 401, "Unauthorized",
                  "WWW-Authenticate: Bearer realm=\"KasmVNC\"\r\n", "text/plain",
                  "401 Unauthorized", "-", origip, ip, path);
}

/* A Basic challenge: the browser shows its login prompt, or retries with
 * credentials a script gave it (the web client's logout, webauth.js). */
static void send401basic(ws_ctx_t *ws_ctx, const char *origip, const char *ip,
                         const char *path) {
    send_response(ws_ctx, 401, "Unauthorized",
                  "WWW-Authenticate: Basic realm=\"Websockify\"\r\n", "text/plain",
                  "401 Unauthorized", "-", origip, ip, path);
}

/* The request target without the query string, e.g. "/api/auth/login". */
static void request_path(const char *req, char *out, const size_t cap) {
    out[0] = '\0';
    const char *start = strchr(req, ' ');
    if (!start)
        return;
    start++;
    size_t len = strcspn(start, " ?\r\n");
    if (len >= cap)
        len = cap - 1;
    memcpy(out, start, len);
    out[len] = '\0';
}

/* Value of a request header (case-insensitive name, without the colon),
 * trimmed; NULL if absent. Only the header block is searched. */
static const char *header_value(const char *req, const char *name, size_t *len) {
    const char *end = strstr(req, "\r\n\r\n");
    const size_t name_len = strlen(name);
    const char *line = strstr(req, "\r\n");
    while (end && line && line < end) {
        line += 2;
        if (!strncasecmp(line, name, name_len) && line[name_len] == ':') {
            const char *v = line + name_len + 1;
            while (*v == ' ' || *v == '\t')
                v++;
            const char *e = strstr(v, "\r\n");
            if (!e)
                return NULL;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t'))
                e--;
            *len = e - v;
            return v;
        }
        line = strstr(line, "\r\n");
    }
    return NULL;
}

/* "Authorization: Bearer <token>" (RFC 6750 section 2.1). */
static const char *bearer_token(const char *req, size_t *len) {
    size_t hl;
    const char *v = header_value(req, "Authorization", &hl);
    if (!v || hl <= 7 || strncasecmp(v, "Bearer ", 7))
        return NULL;
    v += 7;
    hl -= 7;
    while (hl && *v == ' ') {
        v++;
        hl--;
    }
    if (!hl)
        return NULL;
    *len = hl;
    return v;
}

/* A "kasmvnc.jwt.<token>" entry of Sec-WebSocket-Protocol. */
static const char *subprotocol_token(const str_view_t protocols, size_t *len) {
    if (!protocols.p)
        return NULL;
    const char *p = protocols.p, *end = protocols.p + protocols.size;
    while (p < end) {
        const str_view_t token = str_view_next_token(&p, end);
        if (is_jwt_subprotocol(token)) {
            *len = token.size - strlen(KASM_JWT_SUBPROTOCOL);
            return token.p + strlen(KASM_JWT_SUBPROTOCOL);
        }
    }
    return NULL;
}

/* The subprotocol to answer with: the first non-empty entry that is not a
 * token; empty if there is none. */
static str_view_t choose_protocol(const str_view_t protocols) {
    const str_view_t none = {0};
    if (!protocols.p)
        return none;
    const char *p = protocols.p, *end = protocols.p + protocols.size;
    while (p < end) {
        const str_view_t token = str_view_next_token(&p, end);
        if (token.size && !is_jwt_subprotocol(token))
            return token;
    }
    return none;
}

/* Checks a password against KasmPasswordFile. Returns 1 and the user's
 * permissions if it matches. An unknown user costs a hash as well, so the
 * response time does not reveal which user names exist. */
static int check_kasmpasswd(const char *user, const char *pw, unsigned char *read,
                            unsigned char *write, unsigned char *owner) {
    static const char dummy[] =
        "$5$kasmvncdummysalt$AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    int ok = 0, found = 0;
    if (!settings.passwdfile)
        return 0;
    struct kasmpasswd_t *set = readkasmpasswd(settings.passwdfile);
    for (unsigned i = 0; i < set->num; i++) {
        if (!strcmp(set->entries[i].user, user)) {
            found = 1;
            if (kasmpasswd_verify(pw, set->entries[i].password)) {
                ok = 1;
                *read = set->entries[i].read;
                *write = set->entries[i].write;
                *owner = set->entries[i].owner;
            }
            break;
        }
    }
    if (!found)
        kasmpasswd_verify(pw, dummy);
    free(set->entries);
    free(set);
    return ok;
}

/* Verifies a token and logs/audits a refusal. Returns 1 on success. */
static int jwt_check(const char *token, const size_t len, struct kasm_jwt_identity *id,
                     const char *ip) {
    const char *reason = "";
    if (len > 8192) {
        reason = "token too long";
    } else if (kasm_jwt_verify(token, len, id, &reason)) {
        return 1;
    }
    wserr("Authentication attempt failed, JWT refused: %s\n", reason);
    kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, "", reason);
    bl_addFailure(ip);
    return 0;
}

/* GET /api/auth/info: tells the web client how to authenticate. Needs no
 * credentials in jwt mode; in basic mode the request has passed Basic auth. */
static int desktop_signout_available(void) {
    return settings.desktopSignOutAvailableCb && settings.desktopSignOutCb &&
           settings.desktopSignOutAvailableCb();
}

/* GET /api/auth/info: tells the web client how to authenticate, and
 * whether Log out can also sign the user out of their desktop session
 * (desktop_logout; otherwise the client offers only Disconnect). Needs no
 * credentials in jwt mode; in basic mode the request has passed Basic auth.
 *
 * In jwt mode a request with "Authorization: Bearer <token>" also learns
 * whether the server still takes that token ("token": "ok" or "refused").
 * A browser is not told why a websocket upgrade failed, so this is how the
 * web client tells a revoked or expired token (show the login form) from an
 * unreachable server. Not counted as a failure or audited: the websocket
 * refusal that prompts the question already was, and only the holder of a
 * token can ask about it (a signature cannot be guessed).
 *
 * desktop_logout is true where the server can sign a desktop out, but once
 * the request names a login (a token the server takes, or Basic
 * credentials) only for a login that may control the desktop: a view-only
 * one cannot, so it is offered Disconnect alone. Without a token (the login
 * form, before sign-in) it says what the server can do; the web client asks
 * again with its token. */
static void auth_info(ws_ctx_t *ws_ctx, const char *handshake, const char *ip,
                      const char *origip, const char *path) {
    char body[224];
    const char *token_state = "";
    int may_sign_out = -1;    /* -1: the request names no login */
    if (kasm_jwt_enabled()) {
        size_t toklen;
        const char *tok = bearer_token(handshake, &toklen);
        struct kasm_jwt_identity id;
        const char *reason = "";
        if (tok) {
            const int ok = toklen <= 8192 && kasm_jwt_verify(tok, toklen, &id, &reason);
            token_state = ok ? ", \"token\": \"ok\"" : ", \"token\": \"refused\"";
            if (ok)
                may_sign_out = id.write;
        }
        memset(&id, 0, sizeof(id));
    } else if (ws_ctx->basic_auth) {
        // With IdentitySource os, jwt holds the login's permissions; a
        // KasmPasswordFile user is no desktop account (as in logout_answer).
        may_sign_out = ws_ctx->jwt_auth && ws_ctx->jwt.write;
    }
    // Log out signs the desktop out only for a login that may control it
    // (logout_answer): a view-only one is offered Disconnect alone.
    const char *desktop = desktop_signout_available() && may_sign_out != 0 ? "true" : "false";
#ifdef _WIN32
    const char *os = "Windows";    /* desktop_os: names the session in the web client */
#else
    const char *os = "Linux";
#endif
    if (kasm_jwt_enabled())
        snprintf(body, sizeof(body),
                 "{\"method\": \"jwt\", \"login\": %s, \"desktop_logout\": %s, \"desktop_os\": \"%s\"%s}",
                 kasm_jwt_login_enabled() ? "true" : "false", desktop, os, token_state);
    else
        snprintf(body, sizeof(body),
                 "{\"method\": \"basic\", \"login\": false, \"desktop_logout\": %s, \"desktop_os\": \"%s\"}",
                 desktop, os);
    send_response(ws_ctx, 200, "OK", NULL, "application/json", body, "-", origip, ip, path);
}

/* POST /api/auth/login {"username": ..., "password": ...}: checks a
 * KasmPasswordFile user and returns a token this server signs. */
static void auth_login(ws_ctx_t *ws_ctx, const char *req, const char *ip,
                       const char *origip, const char *path) {
    char out[8192 + 256], token[8192];
    size_t clen;

    if (strncmp(req, "POST ", 5)) {
        send_response(ws_ctx, 405, "Method Not Allowed", "Allow: POST\r\n", "text/plain",
                      "405 Method Not Allowed", "-", origip, ip, path);
        return;
    }
    if (!kasm_jwt_login_enabled()) {
        send_response(ws_ctx, 404, "Not Found", NULL, "text/plain", "404 Not Found",
                      "-", origip, ip, path);
        return;
    }
    // Only JSON: a cross-site form cannot send it without a CORS preflight.
    const char *ctype = header_value(req, "Content-Type", &clen);
    if (!ctype || clen < 16 || strncasecmp(ctype, "application/json", 16)) {
        send_response(ws_ctx, 415, "Unsupported Media Type", NULL, "text/plain",
                      "415 Unsupported Media Type", "-", origip, ip, path);
        return;
    }

    const char *body = strstr(req, "\r\n\r\n");
    cJSON *json = body ? cJSON_Parse(body + 4) : NULL;
    const cJSON *juser = cJSON_GetObjectItemCaseSensitive(json, "username");
    const cJSON *jpw = cJSON_GetObjectItemCaseSensitive(json, "password");
    const cJSON *jotp = cJSON_GetObjectItemCaseSensitive(json, "otp");
    int printable = cJSON_IsString(juser);
    for (const char *c = printable ? juser->valuestring : ""; *c; c++)
        if ((unsigned char) *c < 0x20 || *c == 0x7f)
            printable = 0;    // the name goes into log lines
    if (!printable || !cJSON_IsString(jpw) || !juser->valuestring[0] ||
        strlen(juser->valuestring) > KASM_JWT_MAX_SUBJECT || strlen(jpw->valuestring) > 256 ||
        (jotp && !cJSON_IsNull(jotp) && (!cJSON_IsString(jotp) || strlen(jotp->valuestring) > 64))) {
        cJSON_Delete(json);
        send_response(ws_ctx, 400, "Bad Request", NULL, "text/plain", "400 Bad Request",
                      "-", origip, ip, path);
        return;
    }

    char user[KASM_JWT_MAX_SUBJECT + 1];
    strcpy(user, juser->valuestring);
    unsigned char read = 0, write = 0, owner = 0;
    int ok, os_rc = KASM_IDENTITY_DENIED;
    const char *reason = "unknown user or wrong password";
    if (kasm_identity_os()) {
        // The OS may map the typed name (e.g. to DOMAIN\user): the token
        // carries the canonical one.
        struct kasm_jwt_identity id;
        const char *otp = cJSON_IsString(jotp) ? jotp->valuestring : NULL;
        os_rc = kasm_identity_check(user, jpw->valuestring, otp, ip, KASM_IDENTITY_SIGN_IN, &id,
                                    &reason);
        ok = os_rc == KASM_IDENTITY_OK;
        if (ok) {
            strcpy(user, id.user);
            read = id.read;
            write = id.write;
            owner = id.owner;
        }
    } else {
        ok = check_kasmpasswd(user, jpw->valuestring, &read, &write, &owner);
    }
    // Scrub the secrets from the parser's copy before freeing it.
    memset(jpw->valuestring, 0, strlen(jpw->valuestring));
    if (cJSON_IsString(jotp))
        memset(jotp->valuestring, 0, strlen(jotp->valuestring));
    cJSON_Delete(json);

    if (os_rc == KASM_IDENTITY_OTP_REQUIRED) {
        // Not a failure for the IP blacklist: the real user gets here on
        // every login. The per-user throttle counts it (OsIdentity.cxx).
        wserr("Login for user %s needs a one-time code\n", user);
        kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, user, reason);
        send_response(ws_ctx, 401, "Unauthorized", NULL, "application/json",
                      "{\"error\": \"otp_required\"}", user, origip, ip, path);
        return;
    }

    long long lifetime = 0;
    if (!ok || !kasm_jwt_issue(user, read, write, owner, token, sizeof(token), &lifetime)) {
        wserr("Login failed for user %s: %s\n", user, ok ? "user has no permissions or no token" : reason);
        kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, user, ok ? "user has no permissions" : reason);
        bl_addFailure(ip);
        send_response(ws_ctx, 401, "Unauthorized", NULL, "application/json",
                      "{\"error\": \"invalid_credentials\"}", user, origip, ip, path);
        return;
    }

    kasm_audit(KASM_AUDIT_AUTH_SUCCEEDED, ip, user, "login token issued");
    snprintf(out, sizeof(out),
             "{\"token\": \"%s\", \"token_type\": \"Bearer\", \"expires_in\": %lld}",
             token, lifetime);
    memset(token, 0, sizeof(token));
    send_response(ws_ctx, 200, "OK", NULL, "application/json", out, user, origip, ip, path);
    memset(out, 0, sizeof(out));
}

/* POST /api/auth/logout.
 *
 * Disconnect (no body, or {}): ends the web login of this browser only;
 * the user's other browsers stay connected.
 *  - jwt: the presented token is refused until it expires and the
 *    websockets opened with it close. A token already logged out gets 200
 *    again.
 *  - basic: the server cannot revoke a password, which the browser keeps
 *    sending, and cannot tell which browser sent a request, so it closes
 *    nothing: the web client has already closed its own connection, and
 *    then replaces the browser's credentials (see the empty-password case
 *    in do_handshake).
 * Either way, with IdentitySource os the user's cached OS logon is dropped.
 *
 * Log Out ({"desktop": true}): ends every web login of the user, then signs
 * them out of their desktop session where the platform can (desktop_logout
 * in /api/auth/info), for a login that may control the desktop. Every
 * websocket of that user closes, however it was authenticated, and the
 * user's tokens issued before now are refused (kasm_web_logout_user). The
 * web logins end even when the desktop sign-out is refused; the answer says
 * whether it happened ("desktop_logged_out") and if not, why
 * ("desktop_error").
 *
 * Without web authentication there is nothing to end: 404. */
static int logout_wants_desktop(const char *req) {
    const char *body = strstr(req, "\r\n\r\n");
    cJSON *json = body ? cJSON_Parse(body + 4) : NULL;
    const int wanted = json && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "desktop"));
    cJSON_Delete(json);
    return wanted;
}

/* Fills out with the logout answer, signing user out of the desktop first
 * when the request asks for it. */
/* How long Log out waits for the user's websockets to close (each proxy
 * thread checks for a logout once a second) before it signs the desktop
 * out. */
#define LOGOUT_CLOSE_WAIT_MS 2500

static void logout_answer(const char *req, const char *user, const int write,
                          const char *ip, char *out, const size_t outlen) {
    if (!logout_wants_desktop(req)) {
        snprintf(out, outlen, "{\"logged_out\": true}");
        return;
    }
    const char *reason = "this server cannot sign users out of their desktop";
    int ok = 0;
    if (!write)
        reason = "a view-only login cannot sign the desktop out";
    else if (desktop_signout_available()) {
        // Signing out may end this server at once. Let every browser of
        // the user hear "logged out" first: one that only sees its
        // connection drop reconnects, and with Basic its credentials still
        // work, so single sign-on would sign the desktop straight back in.
        if (!ws_wait_logins_closed(user, LOGOUT_CLOSE_WAIT_MS))
            wserr("Log out of %s: %u connection(s) still open; signing the desktop out anyway\n",
                  user, ws_logins_open(user));
        ok = settings.desktopSignOutCb(user, ip, &reason);
    }
    if (ok) {
        wserr("User %s signed out of the desktop session\n", user);
        snprintf(out, outlen, "{\"logged_out\": true, \"desktop_logged_out\": true}");
    } else {
        wserr("Desktop sign-out of %s refused: %s\n", user, reason);
        // reason is one of the hook's constants: no quotes or backslashes.
        snprintf(out, outlen, "{\"logged_out\": true, \"desktop_logged_out\": false, \"desktop_error\": \"%s\"}",
                 reason);
    }
}

static void auth_logout(ws_ctx_t *ws_ctx, const char *req, const int jwt_mode,
                        const char *ip, const char *origip, const char *path) {
    char ok[512];
    size_t clen;

    if (strncmp(req, "POST ", 5)) {
        if (ws_ctx->basic_auth) {
            // Part of replacing the browser's Basic credentials: the
            // challenge makes it offer the ones the web client gave it.
            send401basic(ws_ctx, origip, ip, path);
            return;
        }
        send_response(ws_ctx, 405, "Method Not Allowed", "Allow: POST\r\n", "text/plain",
                      "405 Method Not Allowed", "-", origip, ip, path);
        return;
    }
    if (!jwt_mode && !ws_ctx->basic_auth) {
        send_response(ws_ctx, 404, "Not Found", NULL, "text/plain", "404 Not Found",
                      "-", origip, ip, path);
        return;
    }
    // Only JSON: a cross-site form, which a browser would send with the
    // Basic credentials it keeps, cannot send it without a CORS preflight.
    const char *ctype = header_value(req, "Content-Type", &clen);
    if (!ctype || clen < 16 || strncasecmp(ctype, "application/json", 16)) {
        send_response(ws_ctx, 415, "Unsupported Media Type", NULL, "text/plain",
                      "415 Unsupported Media Type", "-", origip, ip, path);
        return;
    }

    const int everywhere = logout_wants_desktop(req);
    if (!jwt_mode) {
        if (everywhere)
            kasm_web_logout_user(ws_ctx->user, 0);
        kasm_identity_forget(ws_ctx->user);
        if (everywhere) {
            wserr("User %s logged out (all of the user's connections closed)\n", ws_ctx->user);
            kasm_audit(KASM_AUDIT_LOGOUT, ip, ws_ctx->user, "all connections");
        } else {
            wserr("User %s disconnected (Basic login ended)\n", ws_ctx->user);
            kasm_audit(KASM_AUDIT_LOGOUT, ip, ws_ctx->user, "basic login");
        }
        // With IdentitySource os, jwt holds the login's permissions.
        logout_answer(req, ws_ctx->user, ws_ctx->jwt_auth && ws_ctx->jwt.write, ip, ok, sizeof(ok));
        send_response(ws_ctx, 200, "OK", NULL, "application/json", ok, ws_ctx->user,
                      origip, ip, path);
        return;
    }

    size_t toklen;
    const char *tok = bearer_token(req, &toklen);
    struct kasm_jwt_identity id;
    const char *reason = "no token";
    if (tok && toklen <= 8192 && kasm_jwt_verify(tok, toklen, &id, &reason)) {
        kasm_web_logout_token(&id);
        if (everywhere)
            kasm_web_logout_user(id.user, id.expires);
        kasm_identity_forget(id.user);
        if (everywhere) {
            wserr("User %s logged out (all of the user's tokens and connections ended)\n", id.user);
            kasm_audit(KASM_AUDIT_LOGOUT, ip, id.user, "all connections");
        } else {
            wserr("User %s disconnected (token revoked)\n", id.user);
            kasm_audit(KASM_AUDIT_LOGOUT, ip, id.user, "token");
        }
        logout_answer(req, id.user, id.write, ip, ok, sizeof(ok));
        send_response(ws_ctx, 200, "OK", NULL, "application/json", ok, id.user,
                      origip, ip, path);
        return;
    }
    if (tok && !strcmp(reason, KASM_JWT_REVOKED)) {
        // Logged out already (a second click, another tab of the same login).
        send_response(ws_ctx, 200, "OK", NULL, "application/json", "{\"logged_out\": true}", "-",
                      origip, ip, path);
        return;
    }
    if (tok && toklen > 8192)
        reason = "token too long";
    wserr("Logout refused: %s\n", reason);
    kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, "", reason);
    if (tok)    // a token that does not verify; none at all is no guess
        bl_addFailure(ip);
    send401bearer(ws_ctx, origip, ip, path);
}

/* Open websockets per user (ws_login_opened). A user past the table's size
 * is not counted, so Log out does not wait for them: as before. */
#define LIVE_LOGINS_MAX 128
static pthread_mutex_t live_logins_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char user[USERNAME_LEN];
    unsigned open;
} live_logins[LIVE_LOGINS_MAX];

void ws_login_opened(const char *user) {
    if (!user || !user[0] || !strcmp(user, "-"))
        return;
    pthread_mutex_lock(&live_logins_mutex);
    int slot = -1;
    for (int i = 0; i < LIVE_LOGINS_MAX; i++) {
        if (live_logins[i].open && !strcasecmp(live_logins[i].user, user)) {
            slot = i;
            break;
        }
        if (slot < 0 && !live_logins[i].open)
            slot = i;
    }
    if (slot >= 0) {
        if (!live_logins[slot].open)
            snprintf(live_logins[slot].user, sizeof(live_logins[slot].user), "%s", user);
        live_logins[slot].open++;
    }
    pthread_mutex_unlock(&live_logins_mutex);
}

void ws_login_closed(const char *user) {
    if (!user || !user[0])
        return;
    pthread_mutex_lock(&live_logins_mutex);
    for (int i = 0; i < LIVE_LOGINS_MAX; i++) {
        if (live_logins[i].open && !strcasecmp(live_logins[i].user, user)) {
            live_logins[i].open--;
            break;
        }
    }
    pthread_mutex_unlock(&live_logins_mutex);
}

unsigned ws_logins_open(const char *user) {
    unsigned n = 0;
    if (!user || !user[0])
        return 0;
    pthread_mutex_lock(&live_logins_mutex);
    for (int i = 0; i < LIVE_LOGINS_MAX; i++) {
        if (live_logins[i].open && !strcasecmp(live_logins[i].user, user)) {
            n = live_logins[i].open;
            break;
        }
    }
    pthread_mutex_unlock(&live_logins_mutex);
    return n;
}

int ws_wait_logins_closed(const char *user, unsigned ms) {
    for (unsigned waited = 0;; waited += 50) {
        if (!ws_logins_open(user))
            return 1;
        if (waited >= ms)
            return 0;
        usleep(50 * 1000);
    }
}

/* Set once, by the thread that stops the server; read by the proxy threads
 * after their RFB connection closed, which happens after it is set. */
static volatile int reconnect_requested;

void ws_request_reconnect(void) {
    reconnect_requested = 1;
}

int ws_reconnect_requested(void) {
    return reconnect_requested;
}

unsigned ws_final_close_code(int logged_out, int reconnect) {
    if (logged_out)
        return KASM_WS_CLOSE_LOGGED_OUT;
    if (reconnect)
        return KASM_WS_CLOSE_RECONNECT;
    return 0;
}

int ws_logged_out(ws_ctx_t *ctx) {
    const unsigned long long gen = kasm_web_logout_generation();
    if (gen == ctx->logout_seen)
        return 0;
    ctx->logout_seen = gen;
    return kasm_web_logout_ended(ctx->jwt_auth ? ctx->jwt.token_id : "",
                                 ctx->jwt_auth || ctx->basic_auth ? ctx->user : NULL, ctx->logout_since);
}

/* Reads the rest of a request body announced by Content-Length, so POST
 * handlers see all of it. Returns the new total length. */
static ssize_t read_body(ws_ctx_t *ws_ctx, char *req, const size_t cap, ssize_t total) {
    size_t vlen;
    const char *hdr_end = strstr(req, "\r\n\r\n");
    const char *v = header_value(req, "Content-Length", &vlen);
    if (!hdr_end || !v || !isdigit((unsigned char) v[0]))
        return total;
    const unsigned long want = strtoul(v, NULL, 10);
    const size_t head = hdr_end + 4 - req;
    if (want > cap - 1 - head)
        return total;    // too large for the request buffer; handlers refuse it
    unsigned tries;
    for (tries = 0; tries < 50 && (size_t) total < head + want; tries++) {
        const ssize_t n = ws_recv(ws_ctx, req + total, cap - 1 - total);
        if (n <= 0)
            break;
        total += n;
        req[total] = '\0';
    }
    return total;
}

static uint8_t ownerapi_post(ws_ctx_t *ws_ctx, const char *in, const char * const user,
                             const char * const ip, const char * const origip) {
    char buf[WS_MAX_BUF_SIZE], path[PATH_MAX];
    uint8_t ret = 0; // 0 = continue checking

    in += 5;
    const char *end = strchr(in, ' ');
    unsigned len = end - in;

    if (len < 1 || len > 1024 || strstr(in, "../")) {
        handler_msg("Request too long (%u) or attempted dir traversal attack, rejecting\n", len);
        return 0;
    }

    end = memchr(in, '?', len);
    if (end) {
        handler_msg("Attempted GET params in a POST request, rejecting\n");
        return 0;
    }

    memcpy(path, in, len);
    path[len] = '\0';

    handler_msg("Requested owner POST api '%s'\n", path);

    in = strstr(in, "\r\n\r\n");
    if (!in) {
        handler_msg("No content\n");
        return 0;
    }
    in += 4;

    #define entry(x) if (!strcmp(path, x))

    struct kasmpasswd_t *set = NULL;
    unsigned s;

    entry("/api/create_user") {
        set = parseJsonUsers(in);
        if (!set) {
            wserr("JSON parse error\n");
            goto nope;
        }

        for (s = 0; s < set->num; s++) {
            if (!set->entries[s].user[0] || !set->entries[s].password[0]) {
                wserr("Username or password missing\n");
                goto nope;
            }

            char hash[PASSWORD_LEN];
            kasmpasswd_hash(set->entries[s].password, hash);
            strcpy(set->entries[s].password, hash);

            if (!settings.addOrUpdateUserCb(settings.messager, &set->entries[s])) {
                wserr("Couldn't add or update user\n");
                goto nope;
            }
        }

        free(set->entries);
        free(set);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: 6\r\n"
                 "%s"
                 "\r\n"
                 "200 OK", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 0, path, strlen(buf));

        ret = 1;
    } else entry("/api/remove_user") {
        set = parseJsonUsers(in);
        if (!set) {
            wserr("JSON parse error\n");
            goto nope;
        }

        if (!allUsersPresent(set)) {
            wserr("One or more users didn't exist\n");
            goto nope;
        }

        for (s = 0; s < set->num; s++) {
            if (!set->entries[s].user[0]) {
                wserr("Username missing\n");
                goto nope;
            }

            if (!settings.removeCb(settings.messager, set->entries[s].user)) {
                wserr("Invalid params to remove_user\n");
                goto nope;
            }
        }

        free(set->entries);
        free(set);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: 6\r\n"
                 "%s"
                 "\r\n"
                 "200 OK", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 0, path, strlen(buf));

        ret = 1;
    } else entry("/api/update_user") {
        set = parseJsonUsers(in);
        if (!set) {
            wserr("JSON parse error\n");
            goto nope;
        }

        if (!allUsersPresent(set)) {
            wserr("One or more users didn't exist\n");
            goto nope;
        }

        for (s = 0; s < set->num; s++) {
            if (!set->entries[s].user[0]) {
                wserr("Username missing\n");
                goto nope;
            }

            uint64_t mask = USER_UPDATE_READ_MASK | USER_UPDATE_WRITE_MASK |
                            USER_UPDATE_OWNER_MASK;

            if (set->entries[s].password[0]) {
                char hash[PASSWORD_LEN];
                kasmpasswd_hash(set->entries[s].password, hash);
                strcpy(set->entries[s].password, hash);

                mask |= USER_UPDATE_PASSWORD_MASK;
            }

            if (!settings.updateUserCb(settings.messager, set->entries[s].user, mask,
                                       set->entries[s].password,
                                       set->entries[s].read,
                                       set->entries[s].write, set->entries[s].owner)) {
                handler_msg("Invalid params to update_user\n");
                goto nope;
            }
        }

        free(set->entries);
        free(set);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: 6\r\n"
                 "%s"
                 "\r\n"
                 "200 OK", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 0, path, strlen(buf));

        ret = 1;
    } else entry("/api/send_full_frame") {
        write(wakeuppipe[1], "", 1);
        send_response(ws_ctx, 200, "OK", NULL, "text/plain", "200 OK", user, origip, ip, path);
        ret = 1;
    } else entry("/api/clear_clipboard") {
        settings.clearClipboardCb(settings.messager);
        write(wakeuppipe[1], "", 1);
        send_response(ws_ctx, 200, "OK", NULL, "text/plain", "200 OK", user, origip, ip, path);
        ret = 1;
    }

    #undef entry

    return ret;
nope:
    sprintf(buf, "HTTP/1.1 400 Bad Request\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "%s"
                 "\r\n"
                 "400 Bad Request", extra_headers ? extra_headers : "");
    ws_send(ws_ctx, buf, strlen(buf));
    weblog(400, wsthread_handler_id, 0, origip, ip, user, 0, path, strlen(buf));
    return 1;
}

static uint8_t ownerapi(ws_ctx_t *ws_ctx, const char *in, const char * const user,
                        const char * const ip, const char * const origip) {
    char buf[WS_MAX_BUF_SIZE], path[PATH_MAX], args[PATH_MAX] = "", origpath[PATH_MAX];
    uint8_t ret = 0; // 0 = continue checking

    if (strncmp(in, "GET ", 4)) {
        if (!strncmp(in, "POST ", 5))
            return ownerapi_post(ws_ctx, in, user, ip, origip);

        handler_msg("non-GET, non-POST request, rejecting\n");
        return 0;
    }
    in += 4;
    const char *end = strchr(in, ' ');
    unsigned len = end - in;

    if (len < 1 || len > 1024 || strstr(in, "../")) {
        handler_msg("Request too long (%u) or attempted dir traversal attack, rejecting\n", len);
        return 0;
    }

    memcpy(origpath, in, len);
    origpath[len] = '\0';

    end = memchr(in, '?', len);
    if (end) {
        len = end - in;
        end++;

        const char *argend = strchr(end, ' ');
        strncpy(args, end, argend - end);
        args[argend - end] = '\0';
    }

    memcpy(path, in, len);
    path[len] = '\0';

    if (strstr(args, "password=")) {
        handler_msg("Requested owner api '%s' with args (skipped, includes password)\n", path);
    } else {
        handler_msg("Requested owner api '%s' with args '%s'\n", path, args);
    }

    #define entry(x) if (!strcmp(path, x))

    const char *param;

    entry("/api/get_screenshot") {
        uint8_t q = 7, dedup = 0;
        uint16_t w = 4096, h = 4096;

        param = parse_get(args, "width", &len);
        if (len && isdigit(param[0]))
            w = atoi(param);

        param = parse_get(args, "height", &len);
        if (len && isdigit(param[0]))
            h = atoi(param);

        param = parse_get(args, "quality", &len);
        if (len && isdigit(param[0]))
            q = atoi(param);

        param = parse_get(args, "deduplicate", &len);
        if (len && isalpha(param[0])) {
            if (!strncmp(param, "true", len))
                dedup = 1;
        }

        uint8_t *staging = settings.screenshotCb(settings.messager, w, h, q, dedup, &len);
        if (!staging) {
            handler_emsg("Screenshot request failed (w=%u h=%u q=%u)\n", w, h, q)
            goto nope;
        }

        if (len == 16) {
            sprintf(buf, "HTTP/1.1 200 OK\r\n"
                     "Server: KasmVNC/4.0\r\n"
                     "Connection: close\r\n"
                     "Content-type: text/plain\r\n"
                     "Content-length: %u\r\n"
                     "%s"
                     "\r\n", len, extra_headers ? extra_headers : "");
            ws_send(ws_ctx, buf, strlen(buf));
            ws_send(ws_ctx, staging, len);
            weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf) + len);

            handler_msg("Screenshot hadn't changed and dedup was requested, sent hash\n");
            ret = 1;
        } else if (len) {
            sprintf(buf, "HTTP/1.1 200 OK\r\n"
                     "Server: KasmVNC/4.0\r\n"
                     "Connection: close\r\n"
                     "Content-type: image/jpeg\r\n"
                     "Content-length: %u\r\n"
                     "%s"
                     "\r\n", len, extra_headers ? extra_headers : "");
            ws_send(ws_ctx, buf, strlen(buf));
            ws_send(ws_ctx, staging, len);
            weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf) + len);

            handler_msg("Sent screenshot %u bytes\n", len);
            ret = 1;
        }

        free(staging);

        if (!len) {
            handler_msg("Invalid params to screenshot\n");
            goto nope;
        }
    } else if (!strcmp(path, "/api/create_user") || !strcmp(path, "/api/remove_user") ||
               !strcmp(path, "/api/update_user")) {
        // These change accounts, so they take POST with a JSON body only: a
        // GET can be triggered cross-site by a link or an <img>, and its
        // query string (with the password) ends up in logs and history.
        handler_msg("Refused GET %s, POST only\n", path);
        send_response(ws_ctx, 405, "Method Not Allowed", "Allow: POST\r\n", "text/plain",
                      "405 Method Not Allowed", user, origip, ip, origpath);
        ret = 1;
    } else entry("/api/get_bottleneck_stats") {
        char statbuf[4096];
        settings.bottleneckStatsCb(settings.messager, statbuf, 4096);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: %lu\r\n"
                 "%s"
                 "\r\n", strlen(statbuf), extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        ws_send(ws_ctx, statbuf, strlen(statbuf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf) + strlen(statbuf));

        handler_msg("Sent bottleneck stats to API caller\n");
        ret = 1;
    } else entry("/api/get_users")
    {
        const char *ptr;
        settings.getUsersCb(settings.messager, &ptr);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: %lu\r\n"
                 "%s"
                 "\r\n", strlen(ptr), extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        ws_send(ws_ctx, ptr, strlen(ptr));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf) + strlen(ptr));

        free((char *) ptr);

        handler_msg("Sent user list to API caller\n");
        ret = 1;
    } else entry("/api/get_sessions") {

        char *sessionData;
        settings.getSessionsCb(settings.messager, &sessionData);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: %lu\r\n"
                 "%s"
                 "\r\n", strlen(sessionData), extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        ws_send(ws_ctx, sessionData, strlen(sessionData));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf) + strlen(sessionData));

        free((char *) sessionData);

        handler_msg("Sent session list to API caller\n");
        ret = 1;
    } else entry("/api/get_frame_stats") {
        char statbuf[4096], decname[1024];
        unsigned waitfor;

        param = parse_get(args, "client", &len);
        if (len) {
            memcpy(buf, param, len);
            buf[len] = '\0';
            percent_decode(buf, decname, 0);
        } else {
            handler_msg("client param required\n");
            goto nope;
        }

        if (!decname[0])
            goto nope;

        if (!strcmp(decname, "none")) {
            waitfor = 0;
            if (!settings.requestFrameStatsNoneCb(settings.messager))
                goto nope;
        } else if (!strcmp(decname, "auto")) {
            waitfor = settings.ownerConnectedCb(settings.messager);
            if (!waitfor) {
                if (!settings.requestFrameStatsNoneCb(settings.messager))
                    goto nope;
            } else {
                if (!settings.requestFrameStatsOwnerCb(settings.messager))
                    goto nope;
            }
        } else if (!strcmp(decname, "all")) {
            waitfor = settings.numActiveUsersCb(settings.messager);
            if (!settings.requestFrameStatsAllCb(settings.messager))
                goto nope;
        } else {
            waitfor = 1;
            if (!settings.requestFrameStatsOneCb(settings.messager, decname))
                goto nope;
        }

        unsigned waits;
        {
            uint8_t failed = 1;
            for (waits = 0; waits < 500; waits++) { // wait up to 10s
                usleep(20 * 1000);
                if (settings.serverFrameStatsReadyCb(settings.messager)) {
                    failed = 0;
                    break;
                }
            }

            if (failed) {
                handler_msg("Main thread didn't respond, aborting (bug, if nothing happened for 10s)\n");
                settings.resetFrameStatsCb(settings.messager);
                goto timeout;
            }
        }

        if (waitfor) {
            for (waits = 0; waits < 20; waits++) { // wait up to 2s
                if (settings.getClientFrameStatsNumCb(settings.messager) >= waitfor)
                    break;
                usleep(100 * 1000);
            }
        }

        settings.frameStatsCb(settings.messager, statbuf, 4096);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: %lu\r\n"
                 "%s"
                 "\r\n", strlen(statbuf), extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        ws_send(ws_ctx, statbuf, strlen(statbuf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf) + strlen(statbuf));

        handler_msg("Sent frame stats to API caller\n");
        ret = 1;
    } else entry("/api/send_full_frame") {
        write(wakeuppipe[1], "", 1);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: 6\r\n"
                 "%s"
                 "\r\n"
                 "200 OK", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf));

        ret = 1;
    } else entry("/api/clear_clipboard") {
        settings.clearClipboardCb(settings.messager);
        write(wakeuppipe[1], "", 1);

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "Content-length: 6\r\n"
                 "%s"
                 "\r\n"
                 "200 OK", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf));

        ret = 1;
    } else entry("/api/downloads") {
        char subpath[PATH_MAX] = "", startpath[PATH_MAX] = "~/Downloads", allpath[PATH_MAX];
        param = parse_get(args, "path", &len);
        if (len) {
            memcpy(buf, param, len);
            buf[len] = '\0';
            percent_decode(buf, subpath, 0);

            if (strstr(subpath, "../")) {
                handler_msg("Attempted directory traversal in /api/downloads\n");
                goto nope;
            }
        }

        wordexp_t wexp;
        if (!wordexp(startpath, &wexp, WRDE_NOCMD))
            strcpy(startpath, wexp.we_wordv[0]);
        else
            goto nope;
        wordfree(&wexp);

        snprintf(allpath, PATH_MAX, "%s/%s", startpath, subpath);
        allpath[PATH_MAX - 1] = '\0';

        DIR *dir = opendir(allpath);
        if (!dir) {
            handler_msg("Requested dir does not exist\n");
            goto nope;
        }

        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                "Server: KasmVNC/4.0\r\n"
                "Connection: close\r\n"
                "Content-type: text/json\r\n"
                "%s"
                "\r\n", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));
        len = 15;

        ws_send(ws_ctx, "{ \"files\": [\n", 13);

        struct dirent *ent;
        unsigned char sent = 0;
        while ((ent = readdir(dir))) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
                continue;

            snprintf(path, PATH_MAX, "%s/%s", allpath, ent->d_name);
            struct stat st;
            if (lstat(path, &st))
                continue;

            char own[LOGIN_NAME_MAX], grp[LOGIN_NAME_MAX], perms[32];
            sprintf(perms, "%03o", st.st_mode & 0777);

            struct passwd pwdt, *pwdptr;
            if (getpwuid_r(st.st_uid, &pwdt, buf, sizeof(buf), &pwdptr)) {
                sprintf(own, "(unknown uid %u)", st.st_uid);
            } else {
                strcpy(own, pwdt.pw_name);
            }

            struct group grpt, *grpptr;
            if (getgrgid_r(st.st_gid, &grpt, buf, sizeof(buf), &grpptr)) {
                sprintf(grp, "(unknown gid %u)", st.st_gid);
            } else {
                strcpy(grp, grpt.gr_name);
            }

            sprintf(buf, "%s{ \"filename\": \"", sent ? ",\n" : "");
            ws_send(ws_ctx, buf, strlen(buf));
            len += strlen(buf);

            size_t max_out_length = 2 * strlen(ent->d_name) + 1; // worst case scenario
            char *filename = malloc(max_out_length);

            JSON_escape(ent->d_name, filename);
            size_t size = strlen(filename);
            ws_send(ws_ctx, filename, size);
            len += size;

            free(filename);

            sprintf(buf, "\", "
                    "\"date_modified\": %lu, "
                    "\"date_created\": %lu, "
                    "\"is_dir\": %s, "
                    "\"size\": %lu, "
                    "\"owner\": \"%s\", "
                    "\"group\": \"%s\", "
                    "\"perms\": \"%s\" }",
                    st.st_mtime,
                    st.st_ctime,
                    S_ISDIR(st.st_mode) ? "true" : "false",
                    S_ISDIR(st.st_mode) ? 0 : st.st_size,
                    own,
                    grp,
                    perms);
            sent = 1;
            ws_send(ws_ctx, buf, strlen(buf));
            len += strlen(buf);
        }

        ws_send(ws_ctx, "]}", 2);

        closedir(dir);
        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, len);

        ret = 1;
    } else entry("/api/system/stats") {
        sprintf(buf, "HTTP/1.1 200 OK\r\n"
                "Server: KasmVNC/4.0\r\n"
                "Connection: close\r\n"
                "Content-type: text/json\r\n"
                "%s"
                "\r\n", extra_headers ? extra_headers : "");
        ws_send(ws_ctx, buf, strlen(buf));

        const char *stats_ptr;
        uint32_t stats_len;
        settings.get_system_stats_cb(settings.messager, &stats_ptr, &stats_len);
        ws_send(ws_ctx, stats_ptr, stats_len);

        weblog(200, wsthread_handler_id, 0, origip, ip, user, 1, origpath, stats_len);

        handler_msg("Sent system stats to API caller\n");
        ret = 1;
    }

    #undef entry

    return ret;

nope:
    sprintf(buf, "HTTP/1.1 400 Bad Request\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "%s"
                 "\r\n"
                 "400 Bad Request", extra_headers ? extra_headers : "");
    ws_send(ws_ctx, buf, strlen(buf));
    weblog(400, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf));
    return 1;

timeout:
    sprintf(buf, "HTTP/1.1 503 Service Unavailable\r\n"
                 "Server: KasmVNC/4.0\r\n"
                 "Connection: close\r\n"
                 "Content-type: text/plain\r\n"
                 "%s"
                 "\r\n"
                 "503 Service Unavailable", extra_headers ? extra_headers : "");
    ws_send(ws_ctx, buf, strlen(buf));
    weblog(503, wsthread_handler_id, 0, origip, ip, user, 1, origpath, strlen(buf));
    return 1;
}

ws_ctx_t *do_handshake(int sock, char * const ip) {
    char handshake[16 * 1024], response[4096], sha1[29];
    ws_ctx_t *ws_ctx;
    // Taken before any credential is checked: a logout from now on ends
    // this connection (ws_logged_out).
    const unsigned long long logout_gen = kasm_web_logout_generation();

    // Peek, but don't read the data
    ssize_t len = recv(sock, handshake, 1024, MSG_PEEK);
    if (len <= 0) {
        handler_msg("ignoring empty handshake\n");
        return NULL;
    }

    handshake[len] = 0;

    // wss
    if (memcmp(handshake, "\x16", 1) == 0 || memcmp(handshake, "\x80", 1) == 0) {
        // SSL
        if (!settings.cert) {
            handler_msg("SSL connection but no cert specified\n");
            return NULL;
        }

        if (access(settings.cert, R_OK) != 0) {
            handler_msg("SSL connection but '%s' not found\n", settings.cert);
            return NULL;
        }
        ws_ctx = alloc_ws_ctx();
        if (!ws_socket_ssl(ws_ctx, sock, settings.cert, settings.key)) {
            handler_emsg("SSL handshake failed\n");
            free_ws_ctx(ws_ctx);
            return NULL;
        }
        handler_msg("using SSL socket\n");
    } else if (settings.ssl_only) {
        handler_msg("non-SSL connection disallowed\n");
        return NULL;
    } else { // ws
        ws_ctx = alloc_ws_ctx();
        ws_socket(ws_ctx, sock);
        handler_msg("using plain (not SSL) socket\n");
    }
    ssize_t offset = 0;
    for (ssize_t i = 0; i < 10; i++) {
        /* (offset + 1): reserve one byte for the trailing '\0' */
        if (0 > (len = ws_recv(ws_ctx, handshake + offset, sizeof(handshake) - (offset + 1)))) {
            handler_emsg("Read error during handshake: %zd %m\n", offset);
            free_ws_ctx(ws_ctx);
            return NULL;
        }

        if (0 == len) {
            handler_emsg("Client closed during handshake\n");
            free_ws_ctx(ws_ctx);
            return NULL;
        }

        offset += len;
        handshake[offset] = 0;
        if (strstr(handshake, "\r\n\r\n"))
            break;

        if (sizeof(handshake) <= (size_t)offset + 1) {
            handler_emsg("Oversized handshake\n");
            send400(ws_ctx, "-", ip, ", too large");
            free_ws_ctx(ws_ctx);
            return NULL;
        }

        if (9 == i) {
            handler_emsg("Incomplete handshake\n");
            free_ws_ctx(ws_ctx);
            return NULL;
        }
        usleep(10);
    }

    if (!strncmp(handshake, "POST ", 5))
        offset = read_body(ws_ctx, handshake, sizeof(handshake), offset);

    ws_ctx->logout_since = ws_ctx->logout_seen = logout_gen;

    http_req_t req;
    parse_http_request(handshake, &req);

    // Proxied?
    char origin_ip[64];
    const ssize_t origin_ip_len = sizeof(origin_ip);
    memcpy(origin_ip, ip, origin_ip_len);
    if (req.xff.p) {
        const char *fwd = req.xff.p;
        const char *end = fwd + req.xff.size;
        const char *comma = memchr(fwd, ',', req.xff.size);
        if (comma)
            end = comma;

        trim_header(&fwd, &end);

        // Sanity checks, in case it's malicious input
        if (end == fwd || end - fwd >= origin_ip_len || !isValidIp(fwd, end - fwd)) {
            wserr("An invalid X-Forwarded-For was passed, maybe an attack\n");
        } else {
            memcpy(ip, fwd, end - fwd);
            ip[end - fwd] = '\0';
            handler_msg("X-Forwarded-For ip '%s'\n", ip);
        }
    }

    // Early URL parsing for the auth denies
    char url[2048] = "-";
    if (req.target.size) {
        const size_t n = req.target.size > 1024 ? 1024 : req.target.size;
        memcpy(url, req.target.p, n);
        url[n] = '\0';
    }

    if (bl_isBlacklisted(ip)) {
        wserr("IP %s is blacklisted, dropping\n", ip);
        sprintf(response, "HTTP/1.1 401 Forbidden\r\n"
                          "\r\n");
        ws_send(ws_ctx, response, strlen(response));
        weblog(401, wsthread_handler_id, 0, origin_ip, ip, "-", 1, url, strlen(response));
        free_ws_ctx(ws_ctx);
        return NULL;
    }

    char reqpath[1024];
    request_path(handshake, reqpath, sizeof(reqpath));
    const uint8_t is_api = !strncmp(reqpath, "/api/", 5);

    // WebAuthMethod jwt: tokens guard the websocket and /api/ (below); the
    // web client's static files and /api/auth/ need none.
    const int jwt_mode = kasm_jwt_enabled();

    unsigned char owner = 0;
    char inuser[USERNAME_LEN] = "-";
    if (!jwt_mode && !settings.disablebasicauth) {
        const char *hdr = req.authorization.p;
        const size_t header_len = req.authorization.size;
        const unsigned nauth = req.authorization_count;

        const uint8_t basic = nauth && header_len > 6 && !strncasecmp(hdr, "Basic", 5) &&
                              (hdr[5] == ' ' || hdr[5] == '\t');
        if (!nauth || (nauth == 1 && !basic)) {
            // No Basic credentials is no guess, so no strike against the IP
            // blacklist: every browser's first request, Chromium's credential
            // replacement on logout (webauth.js), a page left open after a
            // restart. Wrong credentials are what the blacklist counts.
            wserr("Authentication attempt failed, BasicAuth required, but client didn't send any\n");
            sprintf(response, "HTTP/1.1 401 Unauthorized\r\n"
                              "WWW-Authenticate: Basic realm=\"Websockify\"\r\n"
                              "%s"
                              "\r\n", extra_headers ? extra_headers : "");
            ws_send(ws_ctx, response, strlen(response));
            weblog(401, wsthread_handler_id, 0, origin_ip, ip, "-", 1, url, strlen(response));
            free_ws_ctx(ws_ctx);
            return NULL;
        }

        if (nauth > 1) {
            wserr("Authentication attempt failed, client sent multiple Authorization headers\n");
            kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, "", "multiple Authorization headers");
            bl_addFailure(ip);
            send403(ws_ctx, origin_ip, ip);
            free_ws_ctx(ws_ctx);
            return NULL;
        }

        const char *hdr_end = hdr + header_len;
        hdr += 5;
        trim_header(&hdr, &hdr_end);
        len = hdr_end - hdr;
        if (len > 256) {
            wserr("Authentication attempt failed, client sent invalid BasicAuth\n");
            kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, "", "malformed Authorization header");
            bl_addFailure(ip);
            send403(ws_ctx, origin_ip, ip);
            free_ws_ctx(ws_ctx);
            return NULL;
        }
        char tmp[257];
        memcpy(tmp, hdr, len);
        tmp[len] = '\0';
        len = ws_b64_pton(tmp, response, 256);

        unsigned char auth_ok = 0;
        const char *os_reason = NULL;
        int os_rc = KASM_IDENTITY_DENIED;

        // Do we need to read it from the file?
        char *resppw = strchr(response, ':');
        if (resppw && *resppw)
            resppw++;
        if (len > 0 && resppw && !*resppw) {
            // An empty password is never a login: it is how the web client's
            // logout replaces the Basic credentials the browser keeps
            // (webauth.js). /api/auth/logout accepts it, so the browser
            // stores it in place of the real ones; anything else challenges,
            // so the next page load shows the browser's login prompt.
            // Neither counts as a failure.
            memset(response, 0, sizeof(response));
            if (!strcmp(reqpath, "/api/auth/logout"))
                send_response(ws_ctx, 200, "OK", NULL, "application/json",
                              "{\"logged_out\": true}", "-", origin_ip, ip, reqpath);
            else
                send401basic(ws_ctx, origin_ip, ip, reqpath);
            free_ws_ctx(ws_ctx);
            return NULL;
        }
        if (kasm_identity_os()) {
            // IdentitySource os: the OS checks the password. A recent success
            // answers from the cache, since every request repeats it.
            if (len > 0 && resppw && resppw - response < KASM_JWT_MAX_SUBJECT + 2) {
                memcpy(inuser, response, resppw - response - 1);
                inuser[resppw - response - 1] = '\0';
                // Only the websocket (the connection to the desktop) may
                // sign the user in to the console; the page's files and
                // API calls answer from the cache (identity.h).
                const int upgrade = str_view_has_token(req.upgrade, "websocket");
                os_rc = kasm_identity_check(inuser, resppw, NULL, ip,
                                            KASM_IDENTITY_CACHED | (upgrade ? KASM_IDENTITY_SIGN_IN : 0),
                                            &ws_ctx->jwt, &os_reason);
                if (os_rc == KASM_IDENTITY_OK) {
                    auth_ok = 1;
                    ws_ctx->jwt_auth = 1;    // the RFB connection takes these permissions
                    strcpy(ws_ctx->user, ws_ctx->jwt.user);
                    strcpy(inuser, ws_ctx->jwt.user);
                    owner = ws_ctx->jwt.owner;
                }
            } else {
                os_reason = "malformed credentials";
            }
            memset(response, 0, sizeof(response));
        } else if (settings.passwdfile) {
            if (resppw && *resppw && resppw - response < USERNAME_LEN + 1) {
                struct kasmpasswd_t *set = readkasmpasswd(settings.passwdfile);
                if (!set->num) {
                    wserr("Error: BasicAuth configured to read password from file %s, but the file doesn't exist or has no valid users\n",
                            settings.passwdfile);
                } else {
                    memcpy(inuser, response, resppw - response - 1);
                    inuser[resppw - response - 1] = '\0';

                    for (unsigned i = 0; i < set->num; i++) {
                        if (!strcmp(set->entries[i].user, inuser)) {
                            if (kasmpasswd_verify(resppw, set->entries[i].password)) {
                                auth_ok = 1;
                                strcpy(ws_ctx->user, inuser);
                                if (set->entries[i].owner)
                                    owner = 1;
                            }
                            break;
                        }
                    }

                    if (!auth_ok)
                        wserr("Authentication attempt failed, user %s does not exist or wrong password\n", inuser);
                }
                free(set->entries);
                free(set);
            }
        }

        if (len <= 0 || !auth_ok) {
            // wserr is a block: keep the braces.
            if (os_rc == KASM_IDENTITY_OTP_REQUIRED) {
                wserr("Authentication attempt failed for user %s: one-time code required, which HTTP Basic cannot send (use the jwt login page)\n", inuser);
            } else if (os_reason) {
                wserr("Authentication attempt failed for user %s: %s\n", inuser, os_reason);
            } else {
                wserr("Authentication attempt failed, wrong password for user %s\n", inuser);
            }
            kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, inuser,
                       os_reason ? os_reason :
                       settings.passwdfile ? "unknown user or wrong password"
                                           : "no password file configured");
            bl_addFailure(ip);
            sprintf(response, "HTTP/1.1 401 Forbidden\r\n"
                              "%s"
                              "\r\n", extra_headers ? extra_headers : "");
            ws_send(ws_ctx, response, strlen(response));
            weblog(401, wsthread_handler_id, 0, origin_ip, ip, inuser, 1, url, strlen(response));
            free_ws_ctx(ws_ctx);
            return NULL;
        }
        ws_ctx->basic_auth = 1;
        handler_emsg("BasicAuth matched\n");
    }

    //handler_msg("handshake: %s\n", handshake);
    if (!is_ws_upgrade(&req)) {
        handler_emsg("Invalid WS request, maybe a HTTP one\n");

        if (is_api) {
            handler_emsg("HTTP request under /api/\n");

            if (!strcmp(reqpath, "/api/auth/info")) {
                auth_info(ws_ctx, handshake, ip, origin_ip, reqpath);
                goto done;
            }
            if (!strcmp(reqpath, "/api/auth/login")) {
                if (jwt_mode)
                    auth_login(ws_ctx, handshake, ip, origin_ip, reqpath);
                else
                    send_response(ws_ctx, 404, "Not Found", NULL, "text/plain", "404 Not Found",
                                  inuser, origin_ip, ip, reqpath);
                goto done;
            }
            if (!strcmp(reqpath, "/api/auth/logout")) {
                auth_logout(ws_ctx, handshake, jwt_mode, ip, origin_ip, reqpath);
                goto done;
            }

            if (jwt_mode) {
                size_t toklen;
                const char *tok = bearer_token(handshake, &toklen);
                struct kasm_jwt_identity id;
                if (!tok) {
                    // No token is no guess: not a blacklist strike.
                    wserr("Authentication attempt failed, API request without a Bearer token\n");
                    kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, "", "no token");
                }
                if (!tok || !jwt_check(tok, toklen, &id, ip)) {
                    send401bearer(ws_ctx, origin_ip, ip, reqpath);
                    goto done;
                }
                strcpy(inuser, id.user);
                owner = id.owner;
            }

            if (owner) {
                if (ownerapi(ws_ctx, handshake, inuser, ip, origin_ip))
                    goto done;
            } else {
                sprintf(response, "HTTP/1.1 401 Unauthorized\r\n"
                        "Server: KasmVNC/4.0\r\n"
                        "Connection: close\r\n"
                        "Content-type: text/plain\r\n"
                        "%s"
                        "\r\n"
                        "401 Unauthorized", extra_headers ? extra_headers : "");
                ws_send(ws_ctx, response, strlen(response));
                weblog(401, wsthread_handler_id, 0, origin_ip, ip, inuser, 1, url, strlen(response));
                goto done;
            }
        }

        if (settings.httpdir && settings.httpdir[0])
            servefile(ws_ctx, handshake, inuser, ip, origin_ip);

done:
        free_ws_ctx(ws_ctx);
        return NULL;
    }

    char response_protocol[HDR_MAX + 1] = "null";

    if (jwt_mode) {
        // A header from a proxy or a non-browser client wins over the
        // subprotocol entry a browser uses.
        size_t toklen;
        const char *tok = bearer_token(handshake, &toklen);
        if (!tok)
            tok = subprotocol_token(req.ws_protocol, &toklen);
        if (!tok) {
            // No token is no guess: not a blacklist strike.
            wserr("Authentication attempt failed, websocket without a token\n");
            kasm_audit(KASM_AUDIT_AUTH_FAILED, ip, "", "no token");
        }
        if (!tok || !jwt_check(tok, toklen, &ws_ctx->jwt, ip)) {
            send401bearer(ws_ctx, origin_ip, ip, reqpath);
            free_ws_ctx(ws_ctx);
            return NULL;
        }
        ws_ctx->jwt_auth = 1;
        strcpy(ws_ctx->user, ws_ctx->jwt.user);
        strcpy(inuser, ws_ctx->jwt.user);
    }

    const str_view_t protocol = choose_protocol(req.ws_protocol);
    ws_ctx->opcode = OPCODE_BINARY;
    if (protocol.size) {
        memcpy(response_protocol, protocol.p, protocol.size);
        response_protocol[protocol.size] = '\0';

        if (str_view_eq(protocol, "base64"))
            ws_ctx->opcode = OPCODE_TEXT;
    }

    // One audit record per websocket session, not per static file: the
    // browser sends the same credentials with every HTTP request.
    if (jwt_mode)
        kasm_audit(KASM_AUDIT_AUTH_SUCCEEDED, ip, inuser, "token");
    else if (!settings.disablebasicauth)
        kasm_audit(KASM_AUDIT_AUTH_SUCCEEDED, ip, inuser, "");

    handler_msg("using protocol HyBi/IETF 6455\n");
    gen_sha1(req.ws_key, sha1);
    snprintf(response, sizeof(response), SERVER_HANDSHAKE_HYBI, sha1, response_protocol);

    //handler_msg("response: %s\n", response);
    ws_send(ws_ctx, response, strlen(response));

    return ws_ctx;
}

void proxy_handler(ws_ctx_t *ws_ctx);

__thread unsigned wsthread_handler_id;

void *subthread(void *ptr) {

    struct wspass_t * const pass = ptr;

    const int csock = pass->csock;
    wsthread_handler_id = pass->id;

    ws_ctx_t *ws_ctx;

    ws_ctx = do_handshake(csock, pass->ip);
    if (ws_ctx == NULL) {
        handler_msg("No connection after handshake\n");
        goto out;   // Child process exits
    }

    memcpy(ws_ctx->ip, pass->ip, sizeof(pass->ip));

    proxy_handler(ws_ctx);
    if (pipe_error) {
        handler_emsg("Closing due to SIGPIPE\n");
    }
out:
    free((void *) pass);

    if (ws_ctx) {
        ws_socket_free(ws_ctx);
        free_ws_ctx(ws_ctx);
    } else {
        shutdown(csock, SHUT_RDWR);
        ws_close_socket(csock);
    }
    handler_msg("handler exit\n");

    return NULL;
}

void *start_server(void *unused) {
    int csock;
    struct sockaddr_storage cli_addr;
    socklen_t clilen;

//    printf("Waiting for connections on %s:%d\n",
//            settings.listen_host, settings.listen_port);

    while (1) {
        clilen = sizeof(cli_addr);
        pipe_error = 0;
        do {
            csock = accept(settings.listen_sock,
                           (struct sockaddr *) &cli_addr,
                           &clilen);
        } while (csock == -1 && errno == EINTR);

        if (csock < 0) {
            error("ERROR on accept");
            continue;
        }

        struct wspass_t *pass = calloc(1, sizeof(struct wspass_t));
        if (!pass) {
            error("ERROR: out of memory");
            ws_close_socket(csock);

            continue;
        }

        char log_buf[1024];
        wslog(log_buf, settings.handler_id, 0);

        const size_t prefix = strlen(log_buf);
        char *msg_buf = log_buf + prefix;
        const size_t max_len = sizeof(log_buf) - prefix;

        const int gni = getnameinfo((struct sockaddr *) &cli_addr, clilen, pass->ip, sizeof(pass->ip), NULL, 0,
                                    NI_NUMERICHOST);
        if (gni) {
            free(pass);
            ws_close_socket(csock);

            snprintf(msg_buf, max_len, "failed to get client address: %s, dropping\n", gai_strerror(gni));
            fprintf(stderr, "%s", log_buf);

            continue;
        }

        snprintf(msg_buf, max_len, "got client connection from %s\n", pass->ip);
        fprintf(stderr, "%s", log_buf);

        pthread_t tid;
        pass->id = settings.handler_id;
        pass->csock = csock;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

        pthread_create(&tid, &attr, subthread, pass);

        pthread_attr_destroy(&attr);

        settings.handler_id += 1;
    }
    handler_msg("websockify exit\n");

    return NULL;
}
