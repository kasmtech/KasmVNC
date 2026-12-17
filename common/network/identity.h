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
 * flags:
 *   KASM_IDENTITY_CACHED lets a recent success for the same user and
 *   password answer without asking the OS again (for HTTP Basic, which
 *   resends the password with every request). A success that needed a
 *   one-time code is never cached.
 *   KASM_IDENTITY_SIGN_IN lets this login sign the user in to the console
 *   (Windows single sign-on): the login page, and a Basic websocket
 *   upgrade, which is the connection to the desktop. The page's other
 *   requests (files, API) never do: a page load would otherwise issue a
 *   ticket per request while the console is locked. */
#define KASM_IDENTITY_CACHED  1
#define KASM_IDENTITY_SIGN_IN 2
int kasm_identity_check(const char *user, const char *password, const char *otp,
                        const char *ip, int flags, struct kasm_jwt_identity *id,
                        const char **reason);

/* Drops the cached successes of user (as typed or canonical), so the next
 * Basic request asks the OS again. Called on logout. */
void kasm_identity_forget(const char *user);

/* Writes the canonical name of the user account user (as typed: "user",
 * "DOMAIN\user", "user@upn.suffix") to out and returns 1. Returns 0, and
 * leaves out unchanged, when IdentitySource is not os, the name is not a
 * user account, or the canonical name does not fit outlen.
 *   Windows: DOMAIN\name, as a password login reports it.
 *   Linux:   always 0. Only this server's own user signs in, under the
 *            name it was given, so there is nothing to map. */
int kasm_identity_canonical(const char *user, char *out, size_t outlen);

#ifdef __cplusplus
}

#ifdef _WIN32
#include <functional>
#include <string>
#include <vector>

namespace kasm::identity {
    // A password Windows has just accepted (not a cached success). The
    // Windows server uses it for single sign-on into the console (SsoBroker).
    // The references are valid during the call only; the password is wiped
    // afterwards, so a hook that needs it must copy and protect it.
    struct OsLogin {
        const std::wstring &user;            // SAM name, from the token's SID
        const std::wstring &domain;          // its domain, or the computer for a local account
        const std::wstring &password;
        const std::vector<unsigned char> &sid;   // binary user SID
        const kasm_jwt_identity &id;         // canonical name and permissions
        const char *ip;                      // client address
    };
    // Installs the hook (empty removes it). Set it once at startup. It runs
    // on the connection thread that checked the password and must not block.
    void setOsLoginHook(std::function<void(const OsLogin &)> hook);
    // Whether the hook would act on a login now. While it returns true, a
    // cached Basic success is checked by the OS again so the hook runs.
    // Called for every Basic request: keep it cheap, and return false once
    // the hook has what it needs (e.g. a single sign-on ticket is pending).
    void setOsLoginWanted(std::function<bool()> wanted);
}
#endif

#include <functional>
#include <string>

namespace kasm::identity {
    // Signing a web user out of their desktop session: Log out in the web
    // client, as opposed to Disconnect, which leaves the desktop running.
    // A platform that can do it installs the hook: the Windows service
    // worker with single sign-on (SsoBroker). Elsewhere there is no hook,
    // desktopSignOutAvailable() is false and the web client offers only
    // Disconnect. The hook gets the canonical user name and the client
    // address, and returns false with a short constant reason when it did
    // not sign the user out. It runs on a connection thread.
    using DesktopSignOut = std::function<bool(const std::string &user, const char *ip,
                                              const char *&reason)>;
    void setDesktopSignOut(DesktopSignOut signOut);
    bool desktopSignOutAvailable();
    bool desktopSignOut(const std::string &user, const char *ip, const char *&reason);

    // Reads IdentitySource and its parameters. Throws rdr::Exception for a
    // configuration that cannot be enforced (unknown source, no libpam, a
    // group that does not resolve), so the server does not start with a
    // weaker login than asked for. Runs once; later calls do nothing.
    void configureFromParameters();
}
#endif

#endif
