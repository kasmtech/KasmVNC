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

struct kasm_jwt_identity {
    char user[KASM_JWT_MAX_SUBJECT + 1];
    unsigned char read, write, owner;
    long long expires;              /* Unix time */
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
