/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "IdentityCore.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <stdexcept>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace kasm::identity {

    namespace {
        void wipe(std::string &s) {
            if (!s.empty())
                OPENSSL_cleanse(&s[0], s.size());
            s.clear();
        }

        constexpr size_t MAX_THROTTLED_USERS = 4096;
    }

    // ---- Conversation ----------------------------------------------------

    Conversation::Conversation(std::string pw, std::string code)
        : password(std::move(pw)), otp(std::move(code)) {}

    Conversation::~Conversation() {
        wipe(password);
        wipe(otp);
    }

    bool Conversation::answer(Prompt kind, std::string &out) {
        out.clear();
        if (kind == Prompt::Info || kind == Prompt::Error)
            return true;
        switch (answered++) {
        case 0:
            out = password;
            return true;
        case 1:
            if (otp.empty()) {
                otpMissing = true;
                return false;
            }
            usedOtp = true;
            out = otp;
            return true;
        default:
            // A third question (e.g. a new password for an expired one)
            // cannot be answered from the login form.
            return false;
        }
    }

    // ---- Windows account names -------------------------------------------

    bool normalizeDefaultDomain(const std::string &configured, std::string &out) {
        out.clear();
        std::string lower = configured;
        for (char &c : lower)
            if (c >= 'A' && c <= 'Z')
                c = (char) (c - 'A' + 'a');
        if (lower.empty() || lower == "." || lower == "localhost") {
            out = ".";
            return true;
        }
        if (configured.size() > 255)
            return false;
        auto alnum = [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        };
        if (!alnum((unsigned char) configured[0]))
            return false;
        for (unsigned char c : configured)
            if (!alnum(c) && c != '.' && c != '-' && c != '_')
                return false;
        out = configured;
        return true;
    }

    bool parseAccountName(const std::string &typed, AccountName &out,
                          const std::string &defaultDomain) {
        out = AccountName();
        if (typed.empty() || typed.size() > 256)
            return false;
        for (unsigned char c : typed)
            if (c < 0x20 || c == 0x7f || c == '/' || c == '"' || c == ':' || c == '*' ||
                c == '?' || c == '<' || c == '>' || c == '|')
                return false;

        const size_t slash = typed.find('\\');
        if (slash != std::string::npos) {
            if (typed.find('\\', slash + 1) != std::string::npos)
                return false;
            out.domain = typed.substr(0, slash);
            out.user = typed.substr(slash + 1);
            if (out.domain.empty() || out.user.empty() || out.user.find('@') != std::string::npos)
                return false;
            return true;
        }

        const size_t at = typed.find('@');
        if (at != std::string::npos) {
            if (at == 0 || at + 1 == typed.size() || typed.find('@', at + 1) != std::string::npos)
                return false;
            out.user = typed;
            out.upn = true;
            return true;
        }

        out.domain = defaultDomain.empty() ? std::string(".") : defaultDomain;
        out.user = typed;
        return true;
    }

    // ---- Permissions -----------------------------------------------------

    bool permissionsFor(const Membership &m, kasm_jwt_identity &id) {
        id.read = id.write = id.owner = 0;
        if (m.owners)
            id.read = id.write = id.owner = 1;
        else if (m.users)
            id.read = id.write = 1;
        else if (m.viewers)
            id.read = 1;
        return id.read;
    }

    bool looksLikeSid(const std::string &s) {
        if (s.size() < 5 || (s[0] != 'S' && s[0] != 's') || s[1] != '-')
            return false;
        for (size_t i = 2; i < s.size(); i++)
            if (!isdigit((unsigned char) s[i]) && s[i] != '-')
                return false;
        return true;
    }

    // ---- CredentialCache -------------------------------------------------

    CredentialCache::CredentialCache(std::chrono::seconds t, size_t max)
        : ttl(t), maxEntries(max) {
        if (RAND_bytes(secret, sizeof(secret)) != 1)
            throw std::runtime_error("no randomness for the credential cache");
    }

    std::string CredentialCache::keyFor(const std::string &user, const std::string &password) const {
        std::string msg = user;
        msg.push_back('\0');
        msg += password;
        unsigned char mac[EVP_MAX_MD_SIZE];
        unsigned int len = 0;
        HMAC(EVP_sha256(), secret, sizeof(secret),
             reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), mac, &len);
        wipe(msg);
        return std::string(reinterpret_cast<const char *>(mac), len);
    }

    bool CredentialCache::lookup(const std::string &user, const std::string &password,
                                 kasm_jwt_identity &id, Clock::time_point now) {
        const std::string key = keyFor(user, password);
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(key);
        if (it == entries.end())
            return false;
        if (now >= it->second.expires) {
            entries.erase(it);
            return false;
        }
        id = it->second.id;
        return true;
    }

    void CredentialCache::store(const std::string &user, const std::string &password,
                                const kasm_jwt_identity &id, Clock::time_point now) {
        if (!maxEntries || ttl.count() <= 0)
            return;
        const std::string key = keyFor(user, password);
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = entries.begin(); it != entries.end();)
            it = now >= it->second.expires ? entries.erase(it) : std::next(it);
        while (entries.size() >= maxEntries) {
            auto oldest = std::min_element(entries.begin(), entries.end(),
                [](const auto &a, const auto &b) { return a.second.expires < b.second.expires; });
            entries.erase(oldest);
        }
        entries[key] = Entry{user, id, now + ttl};
    }

    void CredentialCache::forget(const std::string &user) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = entries.begin(); it != entries.end();)
            it = it->second.user == user || user == it->second.id.user ? entries.erase(it) : std::next(it);
    }

    size_t CredentialCache::size() {
        std::lock_guard<std::mutex> lock(mutex);
        return entries.size();
    }

    // ---- FailureThrottle -------------------------------------------------

    FailureThrottle::FailureThrottle(unsigned max, std::chrono::seconds w)
        : maxFailures(max), window(w) {}

    std::string FailureThrottle::fold(const std::string &user) {
        std::string s = user;
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return (char) tolower(c); });
        return s;
    }

    bool FailureThrottle::blocked(const std::string &user, Clock::time_point now) {
        if (!maxFailures)
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        auto it = counts.find(fold(user));
        if (it == counts.end())
            return false;
        if (now - it->second.first >= window) {
            counts.erase(it);
            return false;
        }
        return it->second.failures >= maxFailures;
    }

    void FailureThrottle::failure(const std::string &user, Clock::time_point now) {
        if (!maxFailures)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        if (counts.size() >= MAX_THROTTLED_USERS) {
            for (auto it = counts.begin(); it != counts.end();)
                it = now - it->second.first >= window ? counts.erase(it) : std::next(it);
            if (counts.size() >= MAX_THROTTLED_USERS) {
                auto oldest = std::min_element(counts.begin(), counts.end(),
                    [](const auto &a, const auto &b) { return a.second.first < b.second.first; });
                counts.erase(oldest);
            }
        }
        Count &c = counts[fold(user)];
        if (!c.failures || now - c.first >= window) {
            c.failures = 0;
            c.first = now;
        }
        c.failures++;
    }

    void FailureThrottle::success(const std::string &user) {
        std::lock_guard<std::mutex> lock(mutex);
        counts.erase(fold(user));
    }

} // namespace kasm::identity
