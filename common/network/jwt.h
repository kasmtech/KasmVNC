/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/*
 * JWT web authentication, as seen from the websocket server (websocket.c,
 * websockify.c) and the RFB connection (VNCSConnectionST).
 *
 * With WebAuthMethod=jwt the websocket upgrade and every /api/ request need
 * a token signed by a configured key. The token comes from an issuer such as
 * Kasm Workspaces, or from this server's own POST /api/auth/login when
 * JwtSigningKeyFile is set. JwtAuth.cxx implements this API; the unit tests
 * provide their own.
 *
 * All functions are thread safe. None of them logs a token.
 */

#ifndef KASM_NETWORK_JWT_H
#define KASM_NETWORK_JWT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KASM_JWT_MAX_SUBJECT 64
#define KASM_JWT_TOKEN_ID_LEN 43
/* kasm_jwt_verify's reason for a token that was logged out. */
#define KASM_JWT_REVOKED "token revoked by logout"

struct kasm_jwt_identity {
    char user[KASM_JWT_MAX_SUBJECT + 1];
    unsigned char read, write, owner;
    long long expires;              /* Unix time */
    /* Names the token for logout (a digest, never the token itself);
     * "" when the identity did not come from a token. */
    char token_id[KASM_JWT_TOKEN_ID_LEN + 1];
};

/* Nonzero when WebAuthMethod is jwt. */
int kasm_jwt_enabled(void);

/* Verifies a token. On success fills id and returns 1; otherwise returns 0
 * and sets *reason to a short constant string (no token data). */
int kasm_jwt_verify(const char *token, size_t len, struct kasm_jwt_identity *id,
                    const char **reason);

/* Nonzero when this server issues tokens (JwtSigningKeyFile is set). */
int kasm_jwt_login_enabled(void);

/* Issues a token for a user who has just proved their password. Writes a
 * NUL-terminated token to out and its lifetime in seconds to *lifetime.
 * Returns the token length, or 0 on failure. */
size_t kasm_jwt_issue(const char *user, int read, int write, int owner,
                      char *out, size_t outlen, long long *lifetime);

/* Hands the permissions of a token-authenticated websocket to the RFB
 * connection it opens. identity is the internal "user@address_sec.usec"
 * name (websockify.c); entries not taken within two minutes are dropped. */
void kasm_jwt_session_put(const char *identity, const struct kasm_jwt_identity *id);

/* Removes and returns the entry for identity. Returns 1 if there was one. */
int kasm_jwt_session_take(const char *identity, struct kasm_jwt_identity *id);

/*
 * Web logout (POST /api/auth/logout). These work in every WebAuthMethod.
 *
 * kasm_web_logout_token (Disconnect, and part of Log Out): kasm_jwt_verify
 * refuses the token (id->token_id) until it expires, and every websocket
 * opened with it closes. Returns 0 if id names no token.
 *
 * kasm_web_logout_user (Log Out): every websocket user opened before this
 * call closes, however it was authenticated, and the user's tokens issued
 * at or before it (by "iat") are refused while one could still be valid:
 * this server's token lifetime, or token_expires (the presented token's,
 * 0 if none) when later. A Basic password cannot be revoked: the browser
 * keeps sending it until the web client replaces it (see webauth.js).
 *
 * kasm_web_logout_generation: a counter that changes with every logout. A
 * websocket records it before its credentials are checked, and the proxy
 * asks kasm_web_logout_ended about it once a second; while the counter is
 * unchanged no lock is needed.
 *
 * kasm_web_logout_ended: nonzero when a websocket that recorded generation
 * since must close. token_id is "" and user NULL when not applicable.
 */
int kasm_web_logout_token(const struct kasm_jwt_identity *id);
void kasm_web_logout_user(const char *user, long long token_expires);
unsigned long long kasm_web_logout_generation(void);
int kasm_web_logout_ended(const char *token_id, const char *user, unsigned long long since);

/* Keeps logouts in the file path (token ids and user names, no tokens), so
 * a server process that restarts still refuses what was logged out: the
 * Windows worker restarts whenever the console moves, e.g. after Log out
 * signed the user out of Windows. Restores what the file holds; call once
 * at start-up, before any login. NULL or "" keeps them in memory only. */
void kasm_web_logout_persist(const char *path);

#ifdef __cplusplus
}

namespace kasm::jwt {
    // Reads the Jwt* and WebAuthMethod parameters, loads keys and starts
    // the JWK Set refresh. Throws rdr::Exception for a configuration that
    // cannot be enforced, so the server does not start without the
    // authentication it was asked for. Runs once; later calls do nothing.
    void configureFromParameters();
}
#endif

#endif
