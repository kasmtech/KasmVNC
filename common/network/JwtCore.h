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
#include <memory>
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

    struct Claims {
        std::string subject;
        std::string issuer;
        bool read = false, write = false, owner = false;
        long long expires = 0;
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

    // RFC 4648 section 5, without padding.
    std::string base64urlEncode(std::string_view data);
    bool base64urlDecode(std::string_view in, std::string &out);

} // namespace kasm::jwt

#endif
