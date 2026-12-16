/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/*
 * JSON Web Token (RFC 7519) verification and signing for web authentication.
 *
 * Only asymmetric JWS algorithms are accepted (RFC 8725 section 3.1): RS*,
 * PS*, ES* and EdDSA (Ed25519). "none" and HMAC are refused, so a public
 * verification key can never be turned into a signing secret.
 *
 * Every key carries the issuer it may sign for. A token must name that
 * issuer, the configured audience, a subject and an expiry. This keeps
 * tokens that KasmVNC issues itself apart from tokens of an external issuer
 * such as Kasm Workspaces.
 *
 * Nothing here reads configuration or the network: JwtAuth.cxx does that.
 */

#ifndef KASM_NETWORK_JWTCORE_H
#define KASM_NETWORK_JWTCORE_H

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

typedef struct evp_pkey_st EVP_PKEY;

namespace kasm::jwt {

    // Upper bound on an encoded token; anything longer is refused unparsed.
    constexpr size_t MAX_TOKEN_BYTES = 8192;
    // Subjects become the session user name and part of an internal socket
    // name, so they are short and drawn from a conservative character set.
    constexpr size_t MAX_SUBJECT_BYTES = 64;

    struct Key {
        std::string kid;        // "" if the key has no id
        std::string alg;        // "" = any algorithm that suits the key type
        std::string issuer;     // the only "iss" this key may sign for
        std::shared_ptr<EVP_PKEY> pkey;
    };

    class KeySet {
    public:
        // Adds every public key or certificate in PEM text. Returns the
        // number of keys added; 0 with err set if the text holds none.
        size_t addPem(const std::string &pem, const std::string &issuer, std::string &err);
        // Adds the signature keys of a JWK Set (RFC 7517 section 5). Keys
        // for encryption ("use":"enc") or of unsupported types are skipped.
        size_t addJwks(const std::string &json, const std::string &issuer, std::string &err);
        // PEM or JWK Set, chosen by content.
        size_t addText(const std::string &text, const std::string &issuer, std::string &err);
        void addKey(Key key);

        const std::vector<Key> &keys() const { return list; }
        bool empty() const { return list.empty(); }

    private:
        std::vector<Key> list;
    };

    struct Policy {
        std::string audience;          // required "aud" value
        long long leewaySeconds = 60;  // clock skew allowed for exp and nbf
        std::string defaultPerms = "rw";  // when the token has no kasmvnc_perms
    };

    // Length of Claims::tokenId: base64url of a SHA-256 digest.
    constexpr size_t TOKEN_ID_BYTES = 43;

    struct Claims {
        std::string subject;
        std::string issuer;
        bool read = false, write = false, owner = false;
        long long expires = 0;
        long long issuedAt = 0;    // "iat", 0 when the token has none
        // Names this token for revocation (logout): a digest of issuer and
        // "jti", or of the whole token when it has no jti. Never the token.
        std::string tokenId;
    };

    enum class Result {
        ok,
        malformed,          // not three base64url parts, bad JSON, duplicate members
        unsupported_alg,    // none, HMAC, unknown, or "crit" present
        unknown_key,        // no key matches kid/alg
        bad_signature,
        expired,
        not_yet_valid,
        wrong_issuer,
        wrong_audience,
        bad_subject,
        bad_permissions,
    };

    // Short reason for logs and audit records; never includes token data.
    const char *describe(Result r);

    Result verify(std::string_view token, const KeySet &keys, const Policy &policy, long long now, Claims &out);

    // 1-64 characters of A-Z a-z 0-9 . _ - @ + and backslash (DOMAIN\user)
    bool subjectValid(std::string_view sub);

    // Maps a user name to the platform's canonical account name (Windows:
    // DOMAIN\name). Returns false when the name is not a known account.
    using CanonicalName = std::function<bool(const std::string &name, std::string &canonical)>;

    // The name a verified token's user is known by on this server: what
    // Log Out, revocation, the console owner rule, prompts and audit records
    // all compare. A token this server signed (selfIssuer) already carries
    // that name. An outside issuer's subject goes through canonical (when
    // set), so "user" and "DOMAIN\user" are one user; a subject canonical
    // does not know is kept as it is. Returns false, to refuse the token,
    // when the canonical name is not a valid subject (e.g. too long).
    bool accountName(const Claims &claims, const std::string &selfIssuer,
        const CanonicalName &canonical, std::string &out);

    // Parses a kasmvnc_perms value ("r", "rw", "rwo", ...). Owner and write
    // imply read. Returns false for an empty string or another character.
    bool parsePerms(std::string_view perms, bool &read, bool &write, bool &owner);

    // Loads a PEM private key (RSA >= 2048 bits, EC P-256/384/521 or Ed25519).
    std::shared_ptr<EVP_PKEY> loadPrivateKey(const std::string &pem, std::string &err);

    // The public half of a private key, for verifying the tokens it signs.
    std::shared_ptr<EVP_PKEY> publicKeyOf(EVP_PKEY *priv, std::string &err);

    // Signs a token for subject with the algorithm that suits the key
    // (RS256, ES256/384/512 or EdDSA). Returns "" on failure.
    std::string sign(EVP_PKEY *priv, const std::string &kid, const std::string &issuer,
        const std::string &audience, const std::string &subject, const std::string &perms,
        long long now, long long lifetime);

    // Web logouts (POST /api/auth/logout), so that logging out also ends
    // what a copy of the credentials could still do:
    //  - Disconnect ends one login: its token is refused until it would
    //    have expired anyway, and every websocket opened with it closes. A
    //    Basic Disconnect needs no entry: the browser closes its own
    //    connection, and the server cannot revoke a password.
    //  - Log Out ends every login of the user: each websocket the user
    //    opened before it closes, however it was authenticated, and the
    //    user's tokens issued at or before it are refused.
    // A generation counter changes with every logout, so the websocket
    // proxies can poll cheaply. Thread safe.
    class LogoutRegistry {
    public:
        // At most maxTokens revoked tokens and maxUsers user logouts are
        // kept. When the token list is full, expired entries go first, then
        // the one that expires soonest (it is the least useful to whoever
        // holds a copy), and evicted() counts it. When the user list is
        // full, the oldest logout goes. A user logout is kept at least
        // minHold seconds, long enough for every websocket to see it.
        LogoutRegistry(size_t maxTokens, size_t maxUsers, long long minHold);

        // Refuses tokenId until "until" (Unix time). Returns false, and
        // changes nothing, for an empty id or a time already past.
        bool revokeToken(const std::string &tokenId, long long until, long long now);
        bool tokenRevoked(const std::string &tokenId, long long now);

        // Log Out: ends every session of user authenticated before this
        // call, and refuses the user's tokens issued at or before now until
        // "until" (the latest such a token could still be accepted).
        void endUserSessions(const std::string &user, long long until, long long now);

        // True when a token of user issued at issuedAt (Unix time; 0 when
        // the token has no "iat") was ended by a Log Out. A token without
        // "iat" cannot be told from a later login, so it is not refused;
        // its websockets still close.
        bool userTokenEnded(const std::string &user, long long issuedAt, long long now);

        // The current generation. A websocket records it when it is
        // authenticated and later asks ended() with it.
        uint64_t generation();

        // True when a websocket authenticated as user (nullptr or "" when
        // unknown) at generation "since" must close: its token (tokenId,
        // may be "") is revoked, or user has logged out since.
        bool ended(const std::string &tokenId, const char *user, uint64_t since, long long now);

        size_t tokens();
        size_t users();
        size_t evicted();

        // The entries still in force at now, one per line, for a server
        // whose process restarts (the Windows worker after a console move)
        // to keep its logouts. Holds token ids (digests) and user names,
        // never tokens. load() adds the valid lines of such a text and
        // skips the rest; a loaded user logout refuses older tokens but
        // closes no websocket opened after the load.
        std::string save(long long now);
        void load(const std::string &text, long long now);

    private:
        void prune(long long now);

        struct UserLogout {
            uint64_t generation;
            long long at, until;
        };
        std::mutex mutex;
        size_t maxTokens, maxUsers;
        long long minHold;
        uint64_t gen = 1;
        size_t evictions = 0;
        std::map<std::string, long long> revoked;          // token id -> refused until
        std::map<std::string, UserLogout> userLogouts;    // user -> last Log Out
    };

    // RFC 4648 section 5, without padding.
    std::string base64urlEncode(std::string_view data);
    bool base64urlDecode(std::string_view in, std::string &out);

} // namespace kasm::jwt

#endif
