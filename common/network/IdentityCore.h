/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Platform-neutral parts of IdentitySource os (identity.h): how PAM prompts
// are answered, Windows account name parsing, group membership to
// permissions, the Basic credential cache and the per-user failure throttle.
// No OS calls, so the unit tests run all of it on Linux.

#ifndef KASM_NETWORK_IDENTITYCORE_H
#define KASM_NETWORK_IDENTITYCORE_H

#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>

#include "jwt.h"

namespace kasm::identity {

    using Clock = std::chrono::steady_clock;

    // Answers the prompts of one PAM conversation. The stack's first prompt
    // that wants an answer gets the password and the second gets the
    // one-time code, whether or not the module echoes it: pam_unix, SSSD's
    // "First factor"/"Second factor", pam_oath and pam_google_authenticator
    // all fit. The user name is never prompted for, because pam_start
    // already sets PAM_USER. A stack that wants password and code in one
    // prompt (e.g. OpenLDAP's otp overlay) gets them both typed into the
    // password field.
    class Conversation {
    public:
        enum class Prompt { Secret, Visible, Info, Error };

        Conversation(std::string password, std::string otp);
        ~Conversation();

        // Sets answer and returns true for a prompt that gets one (Info and
        // Error get an empty answer). Returns false to fail the conversation:
        // a second answer is wanted but there is no code (otpRequired()), or
        // the stack asks more than two questions.
        bool answer(Prompt kind, std::string &answer);

        bool otpRequired() const { return otpMissing; }
        bool otpUsed() const { return usedOtp; }

    private:
        std::string password, otp;
        int answered = 0;
        bool otpMissing = false, usedOtp = false;
    };

    // A Windows account as typed: "DOMAIN\user", "user@upn.suffix", ".\user"
    // or "user" (an account in defaultDomain). domain "." means the local
    // SAM; an empty domain with upn set means pass the whole name as a UPN.
    struct AccountName {
        std::string domain, user;
        bool upn = false;
    };
    bool parseAccountName(const std::string &typed, AccountName &out,
                          const std::string &defaultDomain = ".");

    // IdentityDefaultDomain: the domain of a name typed without one. "",
    // "." and "localhost" mean this computer (out = "."); otherwise a
    // NetBIOS or DNS domain name (letters, digits, '.', '-', '_', at most
    // 255, starting with a letter or digit), kept as given. Returns false
    // for anything else.
    bool normalizeDefaultDomain(const std::string &configured, std::string &out);

    // Group membership to permissions: owners get r/w/o, users r/w, viewers
    // r. Returns false (and clears the permissions) for a member of none.
    struct Membership {
        bool owners = false, users = false, viewers = false;
    };
    bool permissionsFor(const Membership &m, kasm_jwt_identity &id);

    // True for a string that looks like a SID ("S-1-5-32-544"), which the
    // Windows code resolves with ConvertStringSidToSid instead of by name.
    bool looksLikeSid(const std::string &s);

    // Recent Basic successes, so a page load (dozens of requests, each with
    // the password) costs one OS check. Keyed by HMAC-SHA256 of user and
    // password under a random per-process key: the password itself is not
    // kept. Holds at most maxEntries; the oldest goes first.
    class CredentialCache {
    public:
        CredentialCache(std::chrono::seconds ttl, size_t maxEntries);
        bool lookup(const std::string &user, const std::string &password,
                    kasm_jwt_identity &id, Clock::time_point now);
        void store(const std::string &user, const std::string &password,
                   const kasm_jwt_identity &id, Clock::time_point now);
        // Drops the entries of user, matched as typed or as the canonical
        // name the OS returned (logout knows only the canonical one).
        void forget(const std::string &user);
        size_t size();

    private:
        std::string keyFor(const std::string &user, const std::string &password) const;

        struct Entry {
            std::string user;
            kasm_jwt_identity id;
            Clock::time_point expires;
        };
        std::mutex mutex;
        std::chrono::seconds ttl;
        size_t maxEntries;
        unsigned char secret[32];
        std::map<std::string, Entry> entries;
    };

    // Refuses a user after maxFailures failed checks within window, without
    // asking the OS, so guessing from the web cannot run up the OS or domain
    // lockout counter. A success clears the user's count. User names are
    // compared case-insensitively (Windows names are).
    class FailureThrottle {
    public:
        FailureThrottle(unsigned maxFailures, std::chrono::seconds window);
        bool blocked(const std::string &user, Clock::time_point now);
        void failure(const std::string &user, Clock::time_point now);
        void success(const std::string &user);

    private:
        static std::string fold(const std::string &user);
        struct Count {
            unsigned failures = 0;
            Clock::time_point first;
        };
        std::mutex mutex;
        unsigned maxFailures;
        std::chrono::seconds window;
        std::map<std::string, Count> counts;
    };

} // namespace kasm::identity

#endif
