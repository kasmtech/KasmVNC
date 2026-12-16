/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Server side of JWT web authentication: configuration, key loading, the
// JWK Set refresh thread and the C API in jwt.h. The token logic itself is
// in JwtCore.cxx.

#include "jwt.h"
#include "JwtCore.h"
#include "identity.h"

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <rdr/Exception.h>
#include <rfb/LogWriter.h>
#include <rfb/ServerCore.h>
#include <rfb/webrtc/TurnConfig.h>
#include <rfb/webrtc/TurnCredentials.h>

namespace {

    using Clock = std::chrono::steady_clock;

    rfb::LogWriter vlog("JwtAuth");

    // Issuer of the tokens this server signs itself; external keys are bound
    // to JwtIssuer, so neither can sign for the other.
    constexpr const char *SELF_ISSUER = "kasmvnc";

    constexpr auto JWKS_REFRESH = std::chrono::minutes(15);
    constexpr auto JWKS_RETRY = std::chrono::seconds(30);
    constexpr auto JWKS_MIN_INTERVAL = std::chrono::seconds(60);
    constexpr auto SESSION_HANDOVER = std::chrono::minutes(2);
    constexpr size_t MAX_KEY_FILE = 1024 * 1024;

    struct Session {
        kasm_jwt_identity id;
        Clock::time_point added;
    };

    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        bool configured = false;
        bool enabled = false;

        kasm::jwt::KeySet localKeys;     // JwtPublicKeyFile and our own key
        kasm::jwt::KeySet remoteKeys;    // last good JwtJwksUrl fetch
        kasm::jwt::Policy policy;

        std::shared_ptr<EVP_PKEY> signingKey;
        std::string signingKid;
        long long lifetime = 3600;

        std::string issuer, jwksUrl, jwksCaFile;
        Clock::time_point lastFetch{};
        bool fetchRequested = false;

        std::map<std::string, Session> sessions;
    };

    State &state() {
        static auto *s = new State();    // never destroyed: the refresh thread outlives main()
        return *s;
    }

    // Logouts (jwt.h). Bounded: 16384 revoked tokens are far more than the
    // logouts one server sees within a token lifetime; past that the token
    // closest to expiry is forgotten first, and the server logs it.
    constexpr size_t LOGOUT_MAX_TOKENS = 16384;
    constexpr size_t LOGOUT_MAX_USERS = 4096;
    constexpr long long LOGOUT_MIN_HOLD = 120;    // seconds; proxies poll every second

    kasm::jwt::LogoutRegistry &logouts() {
        static auto *r = new kasm::jwt::LogoutRegistry(LOGOUT_MAX_TOKENS, LOGOUT_MAX_USERS, LOGOUT_MIN_HOLD);
        return *r;
    }

    // Where logouts outlive the process (kasm_web_logout_persist); "" keeps
    // them in memory only.
    std::mutex persistMutex;
    std::string persistPath;

    void persistLogouts() {
        std::lock_guard<std::mutex> lock(persistMutex);
        if (persistPath.empty())
            return;
        const std::string text = logouts().save(std::time(nullptr));
        const std::string tmp = persistPath + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            // User names and token ids: owner only, set before anything is
            // written. On Windows the data folder's ACL does this.
            std::error_code pec;
            std::filesystem::permissions(tmp,
                std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                std::filesystem::perm_options::replace, pec);
            f << text;
            if (!f.flush()) {
                vlog.error("Cannot write %s: logouts are kept in memory only until the next restart", tmp.c_str());
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, persistPath, ec);
        if (ec)
            vlog.error("Cannot replace %s: %s", persistPath.c_str(), ec.message().c_str());
    }

    // Mirrors logouts().generation(), so the proxies' once-a-second poll
    // takes no lock while nobody logs out.
    std::atomic<unsigned long long> logoutGeneration{1};

    // Raises logoutGeneration to g; concurrent logouts may finish in any order.
    void publishGeneration(unsigned long long g) {
        unsigned long long cur = logoutGeneration.load();
        while (cur < g && !logoutGeneration.compare_exchange_weak(cur, g)) {
        }
    }

    long long leeway() {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        return s.policy.leewaySeconds;
    }

    std::string readKeyFile(const char *what, const std::string &path, bool secret) {
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            throw rdr::Exception("%s %s is not a readable file", what, path.c_str());
#ifndef _WIN32
        // A private key readable by other accounts can forge any login.
        if (secret && (st.st_mode & (S_IRWXG | S_IRWXO)))
            throw rdr::Exception("%s %s must not be accessible by group or others (chmod 600)", what, path.c_str());
#else
        (void) secret;    // the installer restricts the ACL of %ProgramData%\KasmVNC
#endif
        if (static_cast<size_t>(st.st_size) > MAX_KEY_FILE)
            throw rdr::Exception("%s %s is larger than 1 MiB", what, path.c_str());
        std::ifstream in(path, std::ios::binary);
        if (!in)
            throw rdr::Exception("%s %s cannot be read", what, path.c_str());
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    // Key id of our own signing key: base64url SHA-256 of its public key.
    std::string keyId(EVP_PKEY *pkey) {
        unsigned char *der = nullptr;
        const int len = i2d_PUBKEY(pkey, &der);
        if (len <= 0)
            return "";
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int dlen = 0;
        const bool ok = EVP_Digest(der, static_cast<size_t>(len), digest, &dlen, EVP_sha256(), nullptr) == 1;
        OPENSSL_free(der);
        return ok ? kasm::jwt::base64urlEncode(std::string_view(reinterpret_cast<char *>(digest), dlen)) : "";
    }

    void refreshLoop() {
        State &s = state();
        for (;;) {
            std::string url, ca, issuer;
            {
                std::lock_guard<std::mutex> lock(s.mutex);
                url = s.jwksUrl;
                ca = s.jwksCaFile;
                issuer = s.issuer;
                s.fetchRequested = false;
                s.lastFetch = Clock::now();
            }
            std::string reason;
            const auto body = rfb::turn::httpsGet(url, ca, "application/json", reason);
            kasm::jwt::KeySet fetched;
            std::string err;
            const bool ok = body && fetched.addJwks(*body, issuer, err) > 0;

            std::unique_lock<std::mutex> lock(s.mutex);
            if (ok) {
                vlog.info("Loaded %zu signing key(s) from JwtJwksUrl", fetched.keys().size());
                s.remoteKeys = std::move(fetched);
            } else {
                // Keep the last good keys: an issuer outage must not lock everyone out,
                // and a key it withdraws disappears at the next good fetch.
                vlog.error("JwtJwksUrl fetch failed (%s)%s", body ? err.c_str() : reason.c_str(),
                    s.remoteKeys.empty() ? "; tokens of JwtIssuer cannot be verified yet" : "; keeping the previous keys");
            }
            const auto next = Clock::now() + (ok ? JWKS_REFRESH : JWKS_RETRY);
            s.wake.wait_until(lock, next, [&] {
                return s.fetchRequested && Clock::now() - s.lastFetch >= JWKS_MIN_INTERVAL;
            });
        }
    }

} // namespace

namespace kasm::jwt {

    void configureFromParameters() {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.configured)
            return;

        const std::string method = static_cast<const char *>(rfb::Server::webAuthMethod);
        if (method == "basic") {
            s.configured = true;
            return;
        }
        if (method != "jwt")
            throw rdr::Exception("WebAuthMethod must be 'basic' or 'jwt', not '%s'", method.c_str());

        s.issuer = static_cast<const char *>(rfb::Server::jwtIssuer);
        s.jwksUrl = static_cast<const char *>(rfb::Server::jwtJwksUrl);
        s.jwksCaFile = static_cast<const char *>(rfb::Server::jwtJwksCaFile);
        const std::string publicKeyFile = static_cast<const char *>(rfb::Server::jwtPublicKeyFile);
        const std::string signingKeyFile = static_cast<const char *>(rfb::Server::jwtSigningKeyFile);

        s.policy.audience = static_cast<const char *>(rfb::Server::jwtAudience);
        s.policy.leewaySeconds = rfb::Server::jwtClockSkew;
        s.policy.defaultPerms = static_cast<const char *>(rfb::Server::jwtDefaultPermissions);
        s.lifetime = rfb::Server::jwtTokenLifetime;

        bool r, w, o;
        if (s.policy.audience.empty())
            throw rdr::Exception("WebAuthMethod jwt needs JwtAudience");
        if (!s.policy.defaultPerms.empty() && !parsePerms(s.policy.defaultPerms, r, w, o))
            throw rdr::Exception("JwtDefaultPermissions may contain only r, w and o");

        const bool external = !publicKeyFile.empty() || !s.jwksUrl.empty();
        if (external && s.issuer.empty())
            throw rdr::Exception("JwtPublicKeyFile and JwtJwksUrl need JwtIssuer, the issuer their keys sign for");
        if (!external && !s.issuer.empty())
            throw rdr::Exception("JwtIssuer is set but neither JwtPublicKeyFile nor JwtJwksUrl gives its keys");
        if (!external && signingKeyFile.empty())
            throw rdr::Exception("WebAuthMethod jwt needs JwtPublicKeyFile, JwtJwksUrl or JwtSigningKeyFile");
        if (s.issuer == SELF_ISSUER)
            throw rdr::Exception("JwtIssuer '%s' is reserved for tokens this server issues", SELF_ISSUER);

        if (!publicKeyFile.empty()) {
            std::string err;
            if (!s.localKeys.addText(readKeyFile("JwtPublicKeyFile", publicKeyFile, false), s.issuer, err))
                throw rdr::Exception("JwtPublicKeyFile %s: %s", publicKeyFile.c_str(), err.c_str());
            vlog.info("Loaded %zu key(s) for issuer %s from %s", s.localKeys.keys().size(), s.issuer.c_str(),
                publicKeyFile.c_str());
        }

        if (!s.jwksUrl.empty()) {
            if (!rfb::turn::parseHttpsEndpoint(s.jwksUrl))
                throw rdr::Exception("JwtJwksUrl must be an https:// URL");
        }

        if (!signingKeyFile.empty()) {
            std::string err;
            s.signingKey = loadPrivateKey(readKeyFile("JwtSigningKeyFile", signingKeyFile, true), err);
            if (!s.signingKey)
                throw rdr::Exception("JwtSigningKeyFile %s: %s", signingKeyFile.c_str(), err.c_str());
            auto pub = publicKeyOf(s.signingKey.get(), err);
            if (!pub)
                throw rdr::Exception("JwtSigningKeyFile %s: %s", signingKeyFile.c_str(), err.c_str());
            s.signingKid = keyId(pub.get());
            s.localKeys.addKey({s.signingKid, "", SELF_ISSUER, pub});
            vlog.info("Issuing login tokens (lifetime %llds) signed with %s", s.lifetime, signingKeyFile.c_str());
        }

        if (!s.jwksUrl.empty())
            std::thread(refreshLoop).detach();

        s.enabled = true;
        s.configured = true;
        vlog.info("Web authentication: JWT (audience %s%s%s)", s.policy.audience.c_str(),
            s.issuer.empty() ? "" : ", issuer ", s.issuer.c_str());
    }

} // namespace kasm::jwt

extern "C" {

int kasm_jwt_enabled(void) {
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.enabled;
}

int kasm_jwt_login_enabled(void) {
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.enabled && s.signingKey;
}

int kasm_jwt_verify(const char *token, size_t len, struct kasm_jwt_identity *id, const char **reason) {
    State &s = state();
    kasm::jwt::KeySet keys;
    kasm::jwt::Policy policy;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.enabled) {
            *reason = "JWT authentication is not enabled";
            return 0;
        }
        keys = s.localKeys;
        for (const auto &k : s.remoteKeys.keys())
            keys.addKey(k);
        policy = s.policy;
    }

    kasm::jwt::Claims claims;
    const auto result = kasm::jwt::verify(std::string_view(token, len), keys, policy, std::time(nullptr), claims);
    if (result != kasm::jwt::Result::ok) {
        *reason = kasm::jwt::describe(result);
        if (result == kasm::jwt::Result::unknown_key) {
            // The issuer may have rotated its keys: refetch (rate limited).
            std::lock_guard<std::mutex> lock(s.mutex);
            if (!s.jwksUrl.empty()) {
                s.fetchRequested = true;
                s.wake.notify_all();
            }
        }
        return 0;
    }
    // With Windows accounts as the identity source, an outside issuer may
    // name the user "user" where a password login says "DOMAIN\user": use
    // the account name, so Log Out, the console owner rule and the audit
    // records see one user.
    kasm::jwt::CanonicalName canonical;
    if (kasm_identity_os())
        canonical = [](const std::string &name, std::string &out) {
            char buf[KASM_JWT_MAX_SUBJECT * 4 + 1];
            if (!kasm_identity_canonical(name.c_str(), buf, sizeof(buf)))
                return false;
            out = buf;
            return true;
        };
    std::string user;
    if (!kasm::jwt::accountName(claims, SELF_ISSUER, canonical, user)) {
        *reason = "account name too long or not a valid subject";
        return 0;
    }
    if (logouts().tokenRevoked(claims.tokenId, std::time(nullptr)) ||
        logouts().userTokenEnded(user, claims.issuedAt, std::time(nullptr))) {
        *reason = KASM_JWT_REVOKED;
        return 0;
    }

    memset(id, 0, sizeof(*id));
    snprintf(id->user, sizeof(id->user), "%s", user.c_str());
    id->read = claims.read;
    id->write = claims.write;
    id->owner = claims.owner;
    id->expires = claims.expires;
    snprintf(id->token_id, sizeof(id->token_id), "%s", claims.tokenId.c_str());
    *reason = "";
    return 1;
}

int kasm_web_logout_token(const struct kasm_jwt_identity *id) {
    if (!id || !id->token_id[0])
        return 0;
    auto &r = logouts();
    const size_t before = r.evicted();
    // verify() accepts a token until exp + leeway, so refuse it as long.
    if (!r.revokeToken(id->token_id, id->expires + leeway(), std::time(nullptr)))
        return 0;
    if (r.evicted() != before)
        vlog.error("More than %zu tokens revoked at once: the one closest to expiry is accepted again",
            LOGOUT_MAX_TOKENS);
    publishGeneration(r.generation());
    persistLogouts();
    return 1;
}

void kasm_web_logout_user(const char *user, long long token_expires) {
    if (!user || !user[0])
        return;
    long long lifetime;
    {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        lifetime = s.lifetime;
    }
    // Refuse the user's tokens as long as one issued before now could be
    // accepted: our own last lifetime + leeway, or longer when the token
    // presented says so (an external issuer).
    const long long now = std::time(nullptr);
    const long long until = std::max(now + lifetime, token_expires) + leeway();
    auto &r = logouts();
    r.endUserSessions(user, until, now);
    publishGeneration(r.generation());
    persistLogouts();
}

void kasm_web_logout_persist(const char *path) {
    std::lock_guard<std::mutex> lock(persistMutex);
    persistPath = path ? path : "";
    if (persistPath.empty())
        return;
    std::ifstream f(persistPath, std::ios::binary);
    if (!f)
        return;    // nothing logged out yet
    std::ostringstream text;
    text << f.rdbuf();
    auto &r = logouts();
    r.load(text.str(), std::time(nullptr));
    if (r.tokens() || r.users())
        vlog.info("Restored %zu token and %zu user logout(s) from %s", r.tokens(), r.users(), persistPath.c_str());
}

unsigned long long kasm_web_logout_generation(void) {
    return logoutGeneration.load();
}

int kasm_web_logout_ended(const char *token_id, const char *user, unsigned long long since) {
    return logouts().ended(token_id ? token_id : "", user, since, std::time(nullptr));
}

size_t kasm_jwt_issue(const char *user, int read, int write, int owner, char *out, size_t outlen,
    long long *lifetime) {
    State &s = state();
    std::shared_ptr<EVP_PKEY> key;
    std::string kid, audience;
    long long life;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.enabled || !s.signingKey)
            return 0;
        key = s.signingKey;
        kid = s.signingKid;
        audience = s.policy.audience;
        life = s.lifetime;
    }
    if (!kasm::jwt::subjectValid(user)) {
        vlog.error("Cannot issue a token for user '%s': token user names may use only "
                   "A-Z a-z 0-9 . _ - @ + (at most 64)", user);
        return 0;
    }
    std::string perms;
    if (read || write || owner)
        perms += 'r';
    if (write)
        perms += 'w';
    if (owner)
        perms += 'o';
    if (perms.empty())
        return 0;    // a user with no rights gets no token
    const std::string token =
        kasm::jwt::sign(key.get(), kid, SELF_ISSUER, audience, user, perms, std::time(nullptr), life);
    if (token.empty() || token.size() + 1 > outlen)
        return 0;
    memcpy(out, token.c_str(), token.size() + 1);
    *lifetime = life;
    return token.size();
}

void kasm_jwt_session_put(const char *identity, const struct kasm_jwt_identity *id) {
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto now = Clock::now();
    for (auto it = s.sessions.begin(); it != s.sessions.end();) {
        if (now - it->second.added > SESSION_HANDOVER)
            it = s.sessions.erase(it);
        else
            ++it;
    }
    s.sessions[identity] = {*id, now};
}

int kasm_jwt_session_take(const char *identity, struct kasm_jwt_identity *id) {
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.sessions.find(identity);
    if (it == s.sessions.end())
        return 0;
    *id = it->second.id;
    s.sessions.erase(it);
    return 1;
}

} // extern "C"
