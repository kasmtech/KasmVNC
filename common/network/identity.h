/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/*
 * Identity source for web logins (IdentitySource parameter).
 *
 * "kasmpasswd" (default): users and permissions come from KasmPasswordFile;
 * websocket.c checks them itself.
 *
 * "os": the operating system checks the user name and password.
 *   Linux:   PAM (service IdentityPamService). Only the user this server runs
 *            as may sign in, with owner permissions. A PAM stack that asks
 *            for a second secret (OTP) gets the one-time code.
 *   Windows: LogonUserExW network logon. Permissions come from membership in
 *            IdentityOwnersGroup (owner), IdentityUsersGroup (write) and
 *            IdentityViewersGroup (view); members of none are refused.
 *
 * OsIdentity.cxx implements this API; the unit tests provide their own.
 * All functions are thread safe and may block (PAM, domain controllers):
 * call them from a connection thread only. None of them logs a password.
 */

#ifndef KASM_NETWORK_IDENTITY_H
#define KASM_NETWORK_IDENTITY_H

#include "jwt.h"

#ifdef __cplusplus
extern "C" {
#endif

enum kasm_identity_result {
    KASM_IDENTITY_OK = 0,
    KASM_IDENTITY_DENIED = 1,        /* wrong password, not allowed, locked ... */
    KASM_IDENTITY_OTP_REQUIRED = 2,  /* right so far; the stack wants a one-time code */
};

/* Nonzero when IdentitySource is os. */
int kasm_identity_os(void);

/* Checks user and password (and otp, which may be NULL or empty) against the
 * operating system. On KASM_IDENTITY_OK fills id with the canonical user name
 * and permissions (expires is 0). Otherwise sets *reason to a short constant
 * for logs and the audit record; the browser should get a generic error.
 * ip is the client address, given to PAM as PAM_RHOST.
 *
 * cached: nonzero lets a recent success for the same user and password
 * answer without asking the OS again (for HTTP Basic, which resends the
 * password with every request). A success that needed a one-time code is
 * never cached. */
int kasm_identity_check(const char *user, const char *password, const char *otp,
                        const char *ip, int cached, struct kasm_jwt_identity *id,
                        const char **reason);

/* Drops the cached successes of user (as typed or canonical), so the next
 * Basic request asks the OS again. Called on logout. */
void kasm_identity_forget(const char *user);

#ifdef __cplusplus
}

namespace kasm::identity {
    // Reads IdentitySource and its parameters. Throws rdr::Exception for a
    // configuration that cannot be enforced (unknown source, no libpam, a
    // group that does not resolve), so the server does not start with a
    // weaker login than asked for. Runs once; later calls do nothing.
    void configureFromParameters();
}
#endif

#endif
