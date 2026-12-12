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
    //  - a token is refused until it would have expired anyway, and every
    //    websocket opened with it closes;
    //  - for HTTP Basic, which the server cannot revoke, the websockets the
    //    user opened before the logout close.
    // A generation counter changes with every logout, so the websocket
    // proxies can poll cheaply. Thread safe.
    class LogoutRegistry {
    public:
        // At most maxTokens revoked tokens and maxUsers Basic logouts are
        // kept. When the token list is full, expired entries go first, then
        // the one that expires soonest (it is the least useful to whoever
        // holds a copy), and evicted() counts it. A Basic logout is kept for
        // basicHold seconds, long enough for every websocket to see it.
        LogoutRegistry(size_t maxTokens, size_t maxUsers, long long basicHold);

        // Refuses tokenId until "until" (Unix time). Returns false, and
        // changes nothing, for an empty id or a time already past.
        bool revokeToken(const std::string &tokenId, long long until, long long now);
        bool tokenRevoked(const std::string &tokenId, long long now);

        // Ends the Basic sessions of user that were authenticated before
        // this call.
        void endBasicSessions(const std::string &user, long long now);

        // The current generation. A websocket records it when it is
        // authenticated and later asks ended() with it.
        uint64_t generation();

        // True when a websocket authenticated at generation "since" must
        // close: its token (tokenId, may be "") is revoked, or basicUser
        // (nullptr when not authenticated with Basic) has logged out since.
        bool ended(const std::string &tokenId, const char *basicUser, uint64_t since, long long now);

        size_t tokens();
        size_t users();
        size_t evicted();

    private:
        void prune(long long now);

        struct BasicLogout {
            uint64_t generation;
            long long at;
        };
        std::mutex mutex;
        size_t maxTokens, maxUsers;
        long long basicHold;
        uint64_t gen = 1;
        size_t evictions = 0;
        std::map<std::string, long long> revoked;    // token id -> refused until
        std::map<std::string, BasicLogout> basic;    // user -> last logout
    };

    // RFC 4648 section 5, without padding.
    std::string base64urlEncode(std::string_view data);
    bool base64urlDecode(std::string_view in, std::string &out);

} // namespace kasm::jwt

#endif
