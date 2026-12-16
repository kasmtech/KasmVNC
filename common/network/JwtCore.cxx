/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "JwtCore.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <openssl/bio.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include "cJSON.h"

namespace kasm::jwt {

    namespace {

        struct JsonDeleter {
            void operator()(cJSON *j) const { cJSON_Delete(j); }
        };
        using Json = std::unique_ptr<cJSON, JsonDeleter>;

        struct PkeyDeleter {
            void operator()(EVP_PKEY *p) const { EVP_PKEY_free(p); }
        };
        std::shared_ptr<EVP_PKEY> wrap(EVP_PKEY *p) {
            return p ? std::shared_ptr<EVP_PKEY>(p, PkeyDeleter()) : nullptr;
        }

        struct MdCtxDeleter {
            void operator()(EVP_MD_CTX *c) const { EVP_MD_CTX_free(c); }
        };

        enum class Family { rsa, rsa_pss, ec, eddsa };

        struct AlgInfo {
            const char *name;
            Family family;
            int bits;              // hash size; EC curve size for ES*
        };

        constexpr AlgInfo ALGS[] = {
            {"RS256", Family::rsa, 256},     {"RS384", Family::rsa, 384},     {"RS512", Family::rsa, 512},
            {"PS256", Family::rsa_pss, 256}, {"PS384", Family::rsa_pss, 384}, {"PS512", Family::rsa_pss, 512},
            {"ES256", Family::ec, 256},      {"ES384", Family::ec, 384},      {"ES512", Family::ec, 512},
            {"EdDSA", Family::eddsa, 0},
        };

        const AlgInfo *findAlg(std::string_view name) {
            for (const auto &a : ALGS)
                if (name == a.name)
                    return &a;
            return nullptr;
        }

        const EVP_MD *digestFor(const AlgInfo &a) {
            if (a.family == Family::eddsa)
                return nullptr;
            const int bits = a.family == Family::ec ? (a.bits == 521 ? 512 : a.bits) : a.bits;
            switch (bits) {
                case 256: return EVP_sha256();
                case 384: return EVP_sha384();
                default: return EVP_sha512();
            }
        }

        // EC curve size in bits for an ES* algorithm (ES512 uses P-521).
        int curveBits(const AlgInfo &a) {
            return a.bits == 512 ? 521 : a.bits;
        }

        int coordinateBytes(int curveBits) {
            return (curveBits + 7) / 8;
        }

        bool keyAcceptable(EVP_PKEY *pkey) {
            switch (EVP_PKEY_base_id(pkey)) {
                case EVP_PKEY_RSA: return EVP_PKEY_bits(pkey) >= 2048;
                case EVP_PKEY_EC: {
                    const int b = EVP_PKEY_bits(pkey);
                    return b == 256 || b == 384 || b == 521;
                }
                case EVP_PKEY_ED25519: return true;
                default: return false;
            }
        }

        bool keySuits(EVP_PKEY *pkey, const AlgInfo &a) {
            switch (a.family) {
                case Family::rsa:
                case Family::rsa_pss: return EVP_PKEY_base_id(pkey) == EVP_PKEY_RSA && EVP_PKEY_bits(pkey) >= 2048;
                case Family::ec: return EVP_PKEY_base_id(pkey) == EVP_PKEY_EC && EVP_PKEY_bits(pkey) == curveBits(a);
                case Family::eddsa: return EVP_PKEY_base_id(pkey) == EVP_PKEY_ED25519;
            }
            return false;
        }

        // Members must be unique (RFC 7515 section 5.2, RFC 7519 section 4).
        Json parseObject(const std::string &text) {
            Json j(cJSON_ParseWithLength(text.data(), text.size()));
            if (!j || !cJSON_IsObject(j.get()))
                return nullptr;
            for (const cJSON *a = j->child; a; a = a->next) {
                if (!a->string)
                    return nullptr;
                for (const cJSON *b = a->next; b; b = b->next)
                    if (b->string && !strcmp(a->string, b->string))
                        return nullptr;
            }
            return j;
        }

        const char *stringMember(const cJSON *obj, const char *name) {
            const cJSON *m = cJSON_GetObjectItemCaseSensitive(obj, name);
            return cJSON_IsString(m) ? m->valuestring : nullptr;
        }

        bool numberMember(const cJSON *obj, const char *name, long long &out) {
            const cJSON *m = cJSON_GetObjectItemCaseSensitive(obj, name);
            if (!cJSON_IsNumber(m) || !std::isfinite(m->valuedouble))
                return false;
            if (m->valuedouble > 9.0e15 || m->valuedouble < -9.0e15)
                return false;
            out = static_cast<long long>(m->valuedouble);
            return true;
        }

        // --- Minimal DER, to build SubjectPublicKeyInfo from JWK members without
        // the version-specific (and in OpenSSL 3 deprecated) key setters.

        std::string derLength(size_t n) {
            if (n < 0x80)
                return std::string(1, static_cast<char>(n));
            std::string bytes;
            while (n) {
                bytes.insert(bytes.begin(), static_cast<char>(n & 0xff));
                n >>= 8;
            }
            return std::string(1, static_cast<char>(0x80 | bytes.size())) + bytes;
        }

        std::string der(unsigned char tag, const std::string &content) {
            return std::string(1, static_cast<char>(tag)) + derLength(content.size()) + content;
        }

        std::string derUnsigned(std::string v) {
            size_t z = 0;
            while (z + 1 < v.size() && v[z] == 0)
                z++;
            v.erase(0, z);
            if (v.empty())
                v.assign(1, '\0');
            if (static_cast<unsigned char>(v[0]) & 0x80)
                v.insert(v.begin(), '\0');
            return der(0x02, v);
        }

        std::string oid(std::initializer_list<unsigned char> bytes) {
            return der(0x06, std::string(bytes.begin(), bytes.end()));
        }

        std::shared_ptr<EVP_PKEY> fromSpki(const std::string &spki) {
            const unsigned char *p = reinterpret_cast<const unsigned char *>(spki.data());
            EVP_PKEY *k = d2i_PUBKEY(nullptr, &p, static_cast<long>(spki.size()));
            ERR_clear_error();
            return wrap(k);
        }

        std::shared_ptr<EVP_PKEY> rsaFromJwk(const cJSON *jwk) {
            const char *n = stringMember(jwk, "n"), *e = stringMember(jwk, "e");
            std::string nb, eb;
            if (!n || !e || !base64urlDecode(n, nb) || !base64urlDecode(e, eb) || nb.empty() || eb.empty())
                return nullptr;
            const std::string alg = der(0x30, oid({0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01}) + std::string("\x05\x00", 2));
            const std::string rsaKey = der(0x30, derUnsigned(nb) + derUnsigned(eb));
            return fromSpki(der(0x30, alg + der(0x03, std::string(1, '\0') + rsaKey)));
        }

        std::shared_ptr<EVP_PKEY> ecFromJwk(const cJSON *jwk) {
            const char *crv = stringMember(jwk, "crv"), *x = stringMember(jwk, "x"), *y = stringMember(jwk, "y");
            if (!crv || !x || !y)
                return nullptr;
            std::string curve;
            int bits;
            if (!strcmp(crv, "P-256")) {
                curve = oid({0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07});
                bits = 256;
            } else if (!strcmp(crv, "P-384")) {
                curve = oid({0x2b, 0x81, 0x04, 0x00, 0x22});
                bits = 384;
            } else if (!strcmp(crv, "P-521")) {
                curve = oid({0x2b, 0x81, 0x04, 0x00, 0x23});
                bits = 521;
            } else {
                return nullptr;
            }
            std::string xb, yb;
            const size_t size = static_cast<size_t>(coordinateBytes(bits));
            if (!base64urlDecode(x, xb) || !base64urlDecode(y, yb) || xb.size() != size || yb.size() != size)
                return nullptr;
            const std::string alg = der(0x30, oid({0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01}) + curve);
            return fromSpki(der(0x30, alg + der(0x03, std::string("\x00\x04", 2) + xb + yb)));
        }

        std::shared_ptr<EVP_PKEY> okpFromJwk(const cJSON *jwk) {
            const char *crv = stringMember(jwk, "crv"), *x = stringMember(jwk, "x");
            std::string xb;
            if (!crv || strcmp(crv, "Ed25519") || !x || !base64urlDecode(x, xb) || xb.size() != 32)
                return nullptr;
            const std::string alg = der(0x30, oid({0x2b, 0x65, 0x70}));
            return fromSpki(der(0x30, alg + der(0x03, std::string(1, '\0') + xb)));
        }

        // JWS ECDSA signatures are R || S; OpenSSL wants an ASN.1 sequence.
        bool rawToDer(const std::string &raw, int curve, std::string &out) {
            const size_t size = static_cast<size_t>(coordinateBytes(curve));
            if (raw.size() != 2 * size)
                return false;
            ECDSA_SIG *sig = ECDSA_SIG_new();
            if (!sig)
                return false;
            BIGNUM *r = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data()), static_cast<int>(size), nullptr);
            BIGNUM *s = BN_bin2bn(reinterpret_cast<const unsigned char *>(raw.data()) + size, static_cast<int>(size), nullptr);
            if (!r || !s || !ECDSA_SIG_set0(sig, r, s)) {
                BN_free(r);
                BN_free(s);
                ECDSA_SIG_free(sig);
                return false;
            }
            unsigned char *buf = nullptr;
            const int len = i2d_ECDSA_SIG(sig, &buf);
            ECDSA_SIG_free(sig);
            if (len <= 0)
                return false;
            out.assign(reinterpret_cast<char *>(buf), static_cast<size_t>(len));
            OPENSSL_free(buf);
            return true;
        }

        bool derToRaw(const unsigned char *der, size_t len, int curve, std::string &out) {
            const unsigned char *p = der;
            ECDSA_SIG *sig = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(len));
            if (!sig)
                return false;
            const BIGNUM *r = nullptr, *s = nullptr;
            ECDSA_SIG_get0(sig, &r, &s);
            const int size = coordinateBytes(curve);
            out.assign(static_cast<size_t>(2 * size), '\0');
            const bool ok = BN_bn2binpad(r, reinterpret_cast<unsigned char *>(&out[0]), size) == size &&
                            BN_bn2binpad(s, reinterpret_cast<unsigned char *>(&out[size]), size) == size;
            ECDSA_SIG_free(sig);
            return ok;
        }

        bool verifySignature(EVP_PKEY *pkey, const AlgInfo &a, std::string_view input, const std::string &sig) {
            std::string derSig;
            const std::string *use = &sig;
            if (a.family == Family::ec) {
                if (!rawToDer(sig, curveBits(a), derSig))
                    return false;
                use = &derSig;
            }
            std::unique_ptr<EVP_MD_CTX, MdCtxDeleter> ctx(EVP_MD_CTX_new());
            EVP_PKEY_CTX *pctx = nullptr;
            if (!ctx || EVP_DigestVerifyInit(ctx.get(), &pctx, digestFor(a), nullptr, pkey) != 1) {
                ERR_clear_error();
                return false;
            }
            if (a.family == Family::rsa_pss) {
                if (EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) != 1 ||
                    EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) != 1) {
                    ERR_clear_error();
                    return false;
                }
            }
            const int r = EVP_DigestVerify(ctx.get(), reinterpret_cast<const unsigned char *>(use->data()), use->size(),
                reinterpret_cast<const unsigned char *>(input.data()), input.size());
            ERR_clear_error();
            return r == 1;
        }

        bool audienceMatches(const cJSON *payload, const std::string &audience) {
            const cJSON *aud = cJSON_GetObjectItemCaseSensitive(payload, "aud");
            if (cJSON_IsString(aud))
                return audience == aud->valuestring;
            if (!cJSON_IsArray(aud))
                return false;
            for (const cJSON *a = aud->child; a; a = a->next)
                if (cJSON_IsString(a) && audience == a->valuestring)
                    return true;
            return false;
        }

        int noPassword(char *, int, int, void *) {
            return 0;    // never prompt on the console for an encrypted key
        }

    } // namespace

    // --- base64url

    std::string base64urlEncode(std::string_view data) {
        static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        std::string out;
        out.reserve((data.size() * 4 + 2) / 3);
        size_t i = 0;
        for (; i + 2 < data.size(); i += 3) {
            const unsigned v = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8) |
                               static_cast<unsigned char>(data[i + 2]);
            out += table[(v >> 18) & 63];
            out += table[(v >> 12) & 63];
            out += table[(v >> 6) & 63];
            out += table[v & 63];
        }
        if (i + 1 == data.size()) {
            const unsigned v = static_cast<unsigned char>(data[i]) << 16;
            out += table[(v >> 18) & 63];
            out += table[(v >> 12) & 63];
        } else if (i + 2 == data.size()) {
            const unsigned v = (static_cast<unsigned char>(data[i]) << 16) | (static_cast<unsigned char>(data[i + 1]) << 8);
            out += table[(v >> 18) & 63];
            out += table[(v >> 12) & 63];
            out += table[(v >> 6) & 63];
        }
        return out;
    }

    bool base64urlDecode(std::string_view in, std::string &out) {
        out.clear();
        if (in.size() % 4 == 1)
            return false;
        unsigned acc = 0;
        int bits = 0;
        for (const char c : in) {
            int v;
            if (c >= 'A' && c <= 'Z')
                v = c - 'A';
            else if (c >= 'a' && c <= 'z')
                v = c - 'a' + 26;
            else if (c >= '0' && c <= '9')
                v = c - '0' + 52;
            else if (c == '-')
                v = 62;
            else if (c == '_')
                v = 63;
            else
                return false;    // includes '=' padding, '+', '/' and whitespace
            acc = (acc << 6) | static_cast<unsigned>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out += static_cast<char>((acc >> bits) & 0xff);
            }
        }
        // Leftover bits must be zero, so every token has one encoding.
        return (acc & ((1u << bits) - 1)) == 0;
    }

    // --- keys

    void KeySet::addKey(Key key) {
        list.push_back(std::move(key));
    }

    size_t KeySet::addPem(const std::string &pem, const std::string &issuer, std::string &err) {
        std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
        if (!bio) {
            err = "out of memory";
            return 0;
        }
        size_t added = 0;
        bool rejected = false;
        for (;;) {
            char *name = nullptr, *header = nullptr;
            unsigned char *data = nullptr;
            long len = 0;
            if (PEM_read_bio(bio.get(), &name, &header, &data, &len) != 1)
                break;
            std::shared_ptr<EVP_PKEY> pkey;
            const unsigned char *p = data;
            if (!strcmp(name, "PUBLIC KEY")) {
                pkey = wrap(d2i_PUBKEY(nullptr, &p, len));
            } else if (!strcmp(name, "CERTIFICATE")) {
                X509 *cert = d2i_X509(nullptr, &p, len);
                if (cert) {
                    pkey = wrap(X509_get_pubkey(cert));
                    X509_free(cert);
                }
            }
            OPENSSL_free(name);
            OPENSSL_free(header);
            OPENSSL_free(data);
            if (pkey && keyAcceptable(pkey.get())) {
                addKey({"", "", issuer, pkey});
                added++;
            } else if (pkey) {
                rejected = true;
            }
        }
        ERR_clear_error();
        if (!added)
            err = rejected ? "no usable key (RSA keys need 2048 bits; EC keys P-256, P-384 or P-521)"
                           : "no PUBLIC KEY or CERTIFICATE block";
        return added;
    }

    size_t KeySet::addJwks(const std::string &json, const std::string &issuer, std::string &err) {
        Json root(cJSON_ParseWithLength(json.data(), json.size()));
        const cJSON *keys = root ? cJSON_GetObjectItemCaseSensitive(root.get(), "keys") : nullptr;
        if (!cJSON_IsArray(keys)) {
            err = "not a JWK Set (no \"keys\" array)";
            return 0;
        }
        size_t added = 0;
        for (const cJSON *jwk = keys->child; jwk; jwk = jwk->next) {
            if (!cJSON_IsObject(jwk))
                continue;
            const char *kty = stringMember(jwk, "kty");
            const char *use = stringMember(jwk, "use");
            const char *alg = stringMember(jwk, "alg");
            const char *kid = stringMember(jwk, "kid");
            if (!kty || (use && strcmp(use, "sig")))
                continue;
            const cJSON *ops = cJSON_GetObjectItemCaseSensitive(jwk, "key_ops");
            if (ops) {
                bool canVerify = false;
                for (const cJSON *o = cJSON_IsArray(ops) ? ops->child : nullptr; o; o = o->next)
                    if (cJSON_IsString(o) && !strcmp(o->valuestring, "verify"))
                        canVerify = true;
                if (!canVerify)
                    continue;
            }
            if (alg && !findAlg(alg))
                continue;    // HMAC, "none" or unknown: never usable
            std::shared_ptr<EVP_PKEY> pkey;
            if (!strcmp(kty, "RSA"))
                pkey = rsaFromJwk(jwk);
            else if (!strcmp(kty, "EC"))
                pkey = ecFromJwk(jwk);
            else if (!strcmp(kty, "OKP"))
                pkey = okpFromJwk(jwk);
            if (!pkey || !keyAcceptable(pkey.get()))
                continue;
            if (alg && !keySuits(pkey.get(), *findAlg(alg)))
                continue;
            addKey({kid ? kid : "", alg ? alg : "", issuer, pkey});
            added++;
        }
        if (!added)
            err = "the JWK Set holds no usable signature key";
        return added;
    }

    size_t KeySet::addText(const std::string &text, const std::string &issuer, std::string &err) {
        const size_t first = text.find_first_not_of(" \t\r\n");
        if (first != std::string::npos && text[first] == '{')
            return addJwks(text, issuer, err);
        return addPem(text, issuer, err);
    }

    // --- verification

    const char *describe(Result r) {
        switch (r) {
            case Result::ok: return "ok";
            case Result::malformed: return "malformed token";
            case Result::unsupported_alg: return "unsupported algorithm";
            case Result::unknown_key: return "no matching key";
            case Result::bad_signature: return "bad signature";
            case Result::expired: return "token expired";
            case Result::not_yet_valid: return "token not yet valid";
            case Result::wrong_issuer: return "wrong issuer";
            case Result::wrong_audience: return "wrong audience";
            case Result::bad_subject: return "invalid subject";
            case Result::bad_permissions: return "invalid permissions";
        }
        return "unknown";
    }

    bool subjectValid(std::string_view sub) {
        if (sub.empty() || sub.size() > MAX_SUBJECT_BYTES)
            return false;
        for (const char c : sub) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                            c == '_' || c == '-' || c == '@' || c == '+' ||
                            c == '\\';    // Windows DOMAIN\user (IdentitySource os)
            if (!ok)
                return false;
        }
        return true;
    }

    bool accountName(const Claims &claims, const std::string &selfIssuer,
        const CanonicalName &canonical, std::string &out) {
        out = claims.subject;
        if (claims.issuer == selfIssuer || !canonical)
            return true;
        std::string name;
        if (!canonical(claims.subject, name))
            return true;
        if (!subjectValid(name))
            return false;
        out = name;
        return true;
    }

    bool parsePerms(std::string_view perms, bool &read, bool &write, bool &owner) {
        read = write = owner = false;
        if (perms.empty())
            return false;
        for (const char c : perms) {
            if (c == 'r')
                read = true;
            else if (c == 'w')
                write = true;
            else if (c == 'o')
                owner = true;
            else
                return false;
        }
        if (write || owner)
            read = true;
        return true;
    }

    Result verify(std::string_view token, const KeySet &keys, const Policy &policy, long long now, Claims &out) {
        out = Claims();
        if (token.empty() || token.size() > MAX_TOKEN_BYTES)
            return Result::malformed;
        const size_t dot1 = token.find('.');
        const size_t dot2 = dot1 == std::string_view::npos ? dot1 : token.find('.', dot1 + 1);
        if (dot2 == std::string_view::npos || token.find('.', dot2 + 1) != std::string_view::npos || dot1 == 0 ||
            dot2 == dot1 + 1 || dot2 + 1 == token.size())
            return Result::malformed;

        std::string headerText, payloadText, sig;
        if (!base64urlDecode(token.substr(0, dot1), headerText) ||
            !base64urlDecode(token.substr(dot1 + 1, dot2 - dot1 - 1), payloadText) ||
            !base64urlDecode(token.substr(dot2 + 1), sig))
            return Result::malformed;

        const Json header = parseObject(headerText);
        if (!header)
            return Result::malformed;
        const char *algName = stringMember(header.get(), "alg");
        if (!algName)
            return Result::malformed;
        // No extension is understood, so any critical one must be refused.
        if (cJSON_GetObjectItemCaseSensitive(header.get(), "crit"))
            return Result::unsupported_alg;
        const AlgInfo *alg = findAlg(algName);
        if (!alg)
            return Result::unsupported_alg;
        const cJSON *kidItem = cJSON_GetObjectItemCaseSensitive(header.get(), "kid");
        if (kidItem && !cJSON_IsString(kidItem))
            return Result::malformed;
        const std::string kid = kidItem ? kidItem->valuestring : "";

        // A token's kid selects keys with that id; keys without an id are
        // tried as well, for issuers that publish a single unnamed key.
        const std::string_view signingInput = token.substr(0, dot2);
        const Key *signer = nullptr;
        bool candidate = false;
        for (const auto &k : keys.keys()) {
            if (!k.alg.empty() && k.alg != alg->name)
                continue;
            if (!kid.empty() && !k.kid.empty() && k.kid != kid)
                continue;
            if (!keySuits(k.pkey.get(), *alg))
                continue;
            candidate = true;
            if (verifySignature(k.pkey.get(), *alg, signingInput, sig)) {
                signer = &k;
                break;
            }
        }
        if (!candidate)
            return Result::unknown_key;
        if (!signer)
            return Result::bad_signature;

        // Claims are read only after the signature checks out.
        const Json payload = parseObject(payloadText);
        if (!payload)
            return Result::malformed;

        const char *iss = stringMember(payload.get(), "iss");
        if (!iss || signer->issuer != iss)
            return Result::wrong_issuer;
        if (policy.audience.empty() || !audienceMatches(payload.get(), policy.audience))
            return Result::wrong_audience;

        long long exp = 0, nbf = 0, iat = 0;
        if (!numberMember(payload.get(), "exp", exp))
            return Result::malformed;
        if (now > exp + policy.leewaySeconds)
            return Result::expired;
        if (cJSON_GetObjectItemCaseSensitive(payload.get(), "nbf")) {
            if (!numberMember(payload.get(), "nbf", nbf))
                return Result::malformed;
            if (now + policy.leewaySeconds < nbf)
                return Result::not_yet_valid;
        }
        if (cJSON_GetObjectItemCaseSensitive(payload.get(), "iat")) {
            if (!numberMember(payload.get(), "iat", iat))
                return Result::malformed;
            if (now + policy.leewaySeconds < iat)
                return Result::not_yet_valid;
        }

        const char *sub = stringMember(payload.get(), "sub");
        if (!sub || !subjectValid(sub))
            return Result::bad_subject;

        const cJSON *permsItem = cJSON_GetObjectItemCaseSensitive(payload.get(), "kasmvnc_perms");
        std::string perms;
        if (permsItem) {
            if (!cJSON_IsString(permsItem))
                return Result::bad_permissions;
            perms = permsItem->valuestring;
        } else {
            perms = policy.defaultPerms;
        }
        if (!parsePerms(perms, out.read, out.write, out.owner))
            return Result::bad_permissions;

        // Revocation id: issuer and jti, or the whole token without a jti.
        const char *jti = stringMember(payload.get(), "jti");
        std::string idInput;
        if (jti && jti[0])
            idInput = std::string("jti") + '\0' + iss + '\0' + jti;
        else
            idInput = std::string("token") + '\0' + std::string(token);
        unsigned char digest[EVP_MAX_MD_SIZE];
        unsigned int dlen = 0;
        if (EVP_Digest(idInput.data(), idInput.size(), digest, &dlen, EVP_sha256(), nullptr) != 1) {
            ERR_clear_error();
            return Result::malformed;
        }

        out.subject = sub;
        out.issuer = iss;
        out.expires = exp;
        out.issuedAt = iat;
        out.tokenId = base64urlEncode(std::string_view(reinterpret_cast<char *>(digest), dlen));
        return Result::ok;
    }

    // --- logout

    LogoutRegistry::LogoutRegistry(size_t tokensMax, size_t usersMax, long long hold)
        : maxTokens(tokensMax), maxUsers(usersMax), minHold(hold) {}

    void LogoutRegistry::prune(long long now) {
        for (auto it = revoked.begin(); it != revoked.end();)
            it = now >= it->second ? revoked.erase(it) : std::next(it);
        for (auto it = userLogouts.begin(); it != userLogouts.end();)
            it = now >= it->second.until ? userLogouts.erase(it) : std::next(it);
    }

    bool LogoutRegistry::revokeToken(const std::string &tokenId, long long until, long long now) {
        if (tokenId.empty() || until <= now || !maxTokens)
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        prune(now);
        if (!revoked.count(tokenId)) {
            while (revoked.size() >= maxTokens) {
                auto soonest = std::min_element(revoked.begin(), revoked.end(),
                    [](const auto &a, const auto &b) { return a.second < b.second; });
                revoked.erase(soonest);
                evictions++;
            }
        }
        long long &entry = revoked[tokenId];
        entry = std::max(entry, until);
        gen++;
        return true;
    }

    bool LogoutRegistry::tokenRevoked(const std::string &tokenId, long long now) {
        if (tokenId.empty())
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = revoked.find(tokenId);
        return it != revoked.end() && now < it->second;
    }

    void LogoutRegistry::endUserSessions(const std::string &user, long long until, long long now) {
        if (user.empty() || !maxUsers)
            return;
        std::lock_guard<std::mutex> lock(mutex);
        prune(now);
        long long keep = std::max(until, now + minHold);
        const auto prev = userLogouts.find(user);
        if (prev != userLogouts.end()) {
            // An earlier Log Out may cover tokens that live longer.
            keep = std::max(keep, prev->second.until);
        } else {
            while (userLogouts.size() >= maxUsers) {
                auto oldest = std::min_element(userLogouts.begin(), userLogouts.end(),
                    [](const auto &a, const auto &b) { return a.second.generation < b.second.generation; });
                userLogouts.erase(oldest);
            }
        }
        // A websocket authenticated before this records a smaller generation
        // than the logout's; one authenticated afterwards, an equal one.
        userLogouts[user] = {++gen, now, keep};
    }

    bool LogoutRegistry::userTokenEnded(const std::string &user, long long issuedAt, long long now) {
        if (user.empty() || issuedAt <= 0)
            return false;
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = userLogouts.find(user);
        return it != userLogouts.end() && now < it->second.until && issuedAt <= it->second.at;
    }

    uint64_t LogoutRegistry::generation() {
        std::lock_guard<std::mutex> lock(mutex);
        return gen;
    }

    bool LogoutRegistry::ended(const std::string &tokenId, const char *user, uint64_t since, long long now) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!tokenId.empty()) {
            const auto it = revoked.find(tokenId);
            if (it != revoked.end() && now < it->second)
                return true;
        }
        if (user && user[0]) {
            const auto it = userLogouts.find(user);
            if (it != userLogouts.end() && it->second.generation > since)
                return true;
        }
        return false;
    }

    size_t LogoutRegistry::tokens() {
        std::lock_guard<std::mutex> lock(mutex);
        return revoked.size();
    }

    size_t LogoutRegistry::users() {
        std::lock_guard<std::mutex> lock(mutex);
        return userLogouts.size();
    }

    // Format: "t <until> <token id>" and "u <at> <until> <user>", the user
    // name last since it may contain spaces.
    std::string LogoutRegistry::save(long long now) {
        std::lock_guard<std::mutex> lock(mutex);
        prune(now);
        std::string out;
        for (const auto &t : revoked)
            out += "t " + std::to_string(t.second) + " " + t.first + "\n";
        for (const auto &u : userLogouts)
            if (u.first.find_first_of("\r\n") == std::string::npos)
                out += "u " +std::to_string(u.second.at) + " " + std::to_string(u.second.until) + " " + u.first + "\n";
        return out;
    }

    void LogoutRegistry::load(const std::string &text, long long now) {
        size_t pos = 0;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos)
                end = text.size();
            std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            char kind = 0;
            long long a = 0, b = 0;
            int used = 0;
            if (line.size() > 2 && line[0] == 't' &&
                std::sscanf(line.c_str(), "%c %lld %n", &kind, &a, &used) == 2 && used > 0) {
                const std::string id = line.substr(used);
                if (id.size() == TOKEN_ID_BYTES && id.find(' ') == std::string::npos)
                    revokeToken(id, a, now);
            } else if (line.size() > 2 && line[0] == 'u' &&
                       std::sscanf(line.c_str(), "%c %lld %lld %n", &kind, &a, &b, &used) == 3 && used > 0) {
                const std::string user = line.substr(used);
                if (user.empty() || b <= now || a > now || !maxUsers)
                    continue;
                std::lock_guard<std::mutex> lock(mutex);
                if (!userLogouts.count(user) && userLogouts.size() >= maxUsers)
                    continue;
                UserLogout &e = userLogouts[user];
                // Generation 0: no websocket of this process predates it.
                e.generation = 0;
                e.at = std::max(e.at, a);
                e.until = std::max(e.until, b);
            }
        }
    }

    size_t LogoutRegistry::evicted() {
        std::lock_guard<std::mutex> lock(mutex);
        return evictions;
    }

    // --- signing

    std::shared_ptr<EVP_PKEY> loadPrivateKey(const std::string &pem, std::string &err) {
        std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
        auto pkey = bio ? wrap(PEM_read_bio_PrivateKey(bio.get(), nullptr, noPassword, nullptr)) : nullptr;
        ERR_clear_error();
        if (!pkey) {
            err = "no unencrypted PEM private key";
            return nullptr;
        }
        if (!keyAcceptable(pkey.get())) {
            err = "unsupported key (use RSA of 2048 bits or more, EC P-256/384/521 or Ed25519)";
            return nullptr;
        }
        return pkey;
    }

    std::shared_ptr<EVP_PKEY> publicKeyOf(EVP_PKEY *priv, std::string &err) {
        unsigned char *buf = nullptr;
        const int len = i2d_PUBKEY(priv, &buf);
        if (len <= 0) {
            ERR_clear_error();
            err = "cannot derive the public key";
            return nullptr;
        }
        auto pub = fromSpki(std::string(reinterpret_cast<char *>(buf), static_cast<size_t>(len)));
        OPENSSL_free(buf);
        if (!pub)
            err = "cannot derive the public key";
        return pub;
    }

    std::string sign(EVP_PKEY *priv, const std::string &kid, const std::string &issuer, const std::string &audience,
        const std::string &subject, const std::string &perms, long long now, long long lifetime) {
        const AlgInfo *alg = nullptr;
        switch (EVP_PKEY_base_id(priv)) {
            case EVP_PKEY_RSA: alg = findAlg("RS256"); break;
            case EVP_PKEY_EC:
                alg = findAlg(EVP_PKEY_bits(priv) == 256 ? "ES256" : EVP_PKEY_bits(priv) == 384 ? "ES384" : "ES512");
                break;
            case EVP_PKEY_ED25519: alg = findAlg("EdDSA"); break;
            default: return "";
        }
        if (!keySuits(priv, *alg))
            return "";

        Json header(cJSON_CreateObject());
        cJSON_AddStringToObject(header.get(), "alg", alg->name);
        cJSON_AddStringToObject(header.get(), "typ", "JWT");
        if (!kid.empty())
            cJSON_AddStringToObject(header.get(), "kid", kid.c_str());

        unsigned char nonce[16];
        if (RAND_bytes(nonce, sizeof(nonce)) != 1)
            return "";
        Json payload(cJSON_CreateObject());
        cJSON_AddStringToObject(payload.get(), "iss", issuer.c_str());
        cJSON_AddStringToObject(payload.get(), "aud", audience.c_str());
        cJSON_AddStringToObject(payload.get(), "sub", subject.c_str());
        cJSON_AddNumberToObject(payload.get(), "iat", static_cast<double>(now));
        cJSON_AddNumberToObject(payload.get(), "nbf", static_cast<double>(now));
        cJSON_AddNumberToObject(payload.get(), "exp", static_cast<double>(now + lifetime));
        cJSON_AddStringToObject(payload.get(), "jti",
            base64urlEncode(std::string_view(reinterpret_cast<char *>(nonce), sizeof(nonce))).c_str());
        cJSON_AddStringToObject(payload.get(), "kasmvnc_perms", perms.c_str());

        std::unique_ptr<char, decltype(&cJSON_free)> h(cJSON_PrintUnformatted(header.get()), cJSON_free);
        std::unique_ptr<char, decltype(&cJSON_free)> p(cJSON_PrintUnformatted(payload.get()), cJSON_free);
        if (!h || !p)
            return "";
        const std::string input = base64urlEncode(h.get()) + "." + base64urlEncode(p.get());

        std::unique_ptr<EVP_MD_CTX, MdCtxDeleter> ctx(EVP_MD_CTX_new());
        size_t sigLen = 0;
        if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, digestFor(*alg), nullptr, priv) != 1 ||
            EVP_DigestSign(ctx.get(), nullptr, &sigLen, reinterpret_cast<const unsigned char *>(input.data()),
                input.size()) != 1) {
            ERR_clear_error();
            return "";
        }
        std::string sig(sigLen, '\0');
        if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char *>(&sig[0]), &sigLen,
                reinterpret_cast<const unsigned char *>(input.data()), input.size()) != 1) {
            ERR_clear_error();
            return "";
        }
        sig.resize(sigLen);
        if (alg->family == Family::ec) {
            std::string raw;
            if (!derToRaw(reinterpret_cast<const unsigned char *>(sig.data()), sig.size(), curveBits(*alg), raw))
                return "";
            sig = raw;
        }
        return input + "." + base64urlEncode(sig);
    }

} // namespace kasm::jwt
