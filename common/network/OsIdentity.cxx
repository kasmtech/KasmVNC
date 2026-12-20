/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// IdentitySource os (identity.h): PAM on Linux, LogonUserExW on Windows.
// The prompt answering, name parsing, cache and throttle are in
// IdentityCore.cxx.

#include "identity.h"
#include "IdentityCore.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include <rdr/Exception.h>
#include <rfb/LogWriter.h>
#include <rfb/ServerCore.h>

#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#include <vector>
#else
#include <dlfcn.h>
#include <pwd.h>
#include <unistd.h>
#endif

using namespace kasm::identity;

namespace {

    rfb::LogWriter vlog("Identity");

    // A page load sends the password with every request in Basic mode.
    constexpr std::chrono::seconds CACHE_TTL(300);
    constexpr size_t CACHE_ENTRIES = 64;
    // Below the Windows default lockout threshold (10), so web guessing is
    // stopped here before it locks the account.
    constexpr unsigned MAX_FAILURES = 5;
    constexpr std::chrono::seconds FAILURE_WINDOW(15 * 60);

    struct State {
        std::mutex mutex;
        bool configured = false;
        bool os = false;
        std::unique_ptr<CredentialCache> cache;
        std::unique_ptr<FailureThrottle> throttle;
#ifdef _WIN32
        std::vector<unsigned char> owners, users, viewers;   // binary SIDs
        std::string defaultDomain = ".";  // IdentityDefaultDomain, normalized
#else
        std::string pamService;
#endif
    };

    State &state() {
        static auto *s = new State();
        return *s;
    }

    // ===================================================================
#ifndef _WIN32
    // PAM, loaded at run time: the portable packages are built without
    // libpam headers and must run on hosts whose PAM stack (and modules) we
    // do not ship. These are the Linux-PAM ABI values, stable since 0.x.
    constexpr int PAM_SUCCESS_ = 0;
    constexpr int PAM_CONV_ERR_ = 19;
    constexpr int PAM_BUF_ERR_ = 5;
    constexpr int PAM_NEW_AUTHTOK_REQD_ = 12;
    constexpr int PAM_ACCT_EXPIRED_ = 13;
    constexpr int PAM_MAXTRIES_ = 11;
    constexpr int PAM_PROMPT_ECHO_OFF_ = 1;
    constexpr int PAM_PROMPT_ECHO_ON_ = 2;
    constexpr int PAM_ERROR_MSG_ = 3;
    constexpr int PAM_USER_ = 2;
    constexpr int PAM_RHOST_ = 4;
    constexpr int PAM_DISALLOW_NULL_AUTHTOK_ = 0x0001;

    struct pam_message_ { int msg_style; const char *msg; };
    struct pam_response_ { char *resp; int resp_retcode; };
    struct pam_conv_ {
        int (*conv)(int, const pam_message_ **, pam_response_ **, void *);
        void *appdata_ptr;
    };

    struct PamApi {
        int (*start)(const char *, const char *, const pam_conv_ *, void **);
        int (*end)(void *, int);
        int (*authenticate)(void *, int);
        int (*acct_mgmt)(void *, int);
        int (*set_item)(void *, int, const void *);
        int (*get_item)(const void *, int, const void **);
        const char *(*strerror)(void *, int);
    };

    const PamApi *pam() {
        static PamApi api;
        static const bool loaded = [] {
            void *lib = dlopen("libpam.so.0", RTLD_NOW | RTLD_LOCAL);
            if (!lib)
                return false;
            api.start = (decltype(api.start)) dlsym(lib, "pam_start");
            api.end = (decltype(api.end)) dlsym(lib, "pam_end");
            api.authenticate = (decltype(api.authenticate)) dlsym(lib, "pam_authenticate");
            api.acct_mgmt = (decltype(api.acct_mgmt)) dlsym(lib, "pam_acct_mgmt");
            api.set_item = (decltype(api.set_item)) dlsym(lib, "pam_set_item");
            api.get_item = (decltype(api.get_item)) dlsym(lib, "pam_get_item");
            api.strerror = (decltype(api.strerror)) dlsym(lib, "pam_strerror");
            return api.start && api.end && api.authenticate && api.acct_mgmt &&
                   api.set_item && api.get_item && api.strerror;
        }();
        return loaded ? &api : nullptr;
    }

    int converse(int n, const pam_message_ **msg, pam_response_ **resp, void *data) {
        auto *conv = static_cast<Conversation *>(data);
        if (n <= 0 || n > 32)
            return PAM_CONV_ERR_;
        auto *out = static_cast<pam_response_ *>(calloc(n, sizeof(pam_response_)));
        if (!out)
            return PAM_BUF_ERR_;
        for (int i = 0; i < n; i++) {
            Conversation::Prompt kind;
            switch (msg[i]->msg_style) {
            case PAM_PROMPT_ECHO_OFF_: kind = Conversation::Prompt::Secret; break;
            case PAM_PROMPT_ECHO_ON_: kind = Conversation::Prompt::Visible; break;
            case PAM_ERROR_MSG_: kind = Conversation::Prompt::Error; break;
            default: kind = Conversation::Prompt::Info; break;
            }
            std::string a;
            bool ok = conv->answer(kind, a);
            if (ok && (kind == Conversation::Prompt::Secret || kind == Conversation::Prompt::Visible)) {
                out[i].resp = strdup(a.c_str());
                ok = out[i].resp != nullptr;
            }
            if (!a.empty())
                memset(&a[0], 0, a.size());
            if (!ok) {
                for (int j = 0; j <= i; j++) {
                    if (out[j].resp) {
                        memset(out[j].resp, 0, strlen(out[j].resp));
                        free(out[j].resp);
                    }
                }
                free(out);
                return PAM_CONV_ERR_;
            }
        }
        *resp = out;
        return PAM_SUCCESS_;
    }

    bool uidOf(const char *user, uid_t &uid) {
        struct passwd pw, *res = nullptr;
        char buf[4096];
        if (getpwnam_r(user, &pw, buf, sizeof(buf), &res) || !res)
            return false;
        uid = res->pw_uid;
        return true;
    }

    int checkOs(const std::string &user, const std::string &password, const std::string &otp,
                const char *ip, bool, kasm_jwt_identity &id, const char *&reason, bool &usedOtp) {
        State &s = state();
        // Only the account this server runs as: unix_chkpwd cannot check
        // anyone else for an unprivileged process anyway, and asking PAM
        // about other users would only feed their lockout counters.
        uid_t uid;
        if (!uidOf(user.c_str(), uid) || uid != geteuid()) {
            reason = "not the user this server runs as";
            return KASM_IDENTITY_DENIED;
        }

        const PamApi *api = pam();
        Conversation conv(password, otp);
        pam_conv_ pc = {converse, &conv};
        void *h = nullptr;
        int rc = api->start(s.pamService.c_str(), user.c_str(), &pc, &h);
        if (rc == PAM_SUCCESS_ && ip && ip[0])
            api->set_item(h, PAM_RHOST_, ip);
        if (rc == PAM_SUCCESS_)
            rc = api->authenticate(h, PAM_DISALLOW_NULL_AUTHTOK_);
        if (rc == PAM_SUCCESS_)
            rc = api->acct_mgmt(h, PAM_DISALLOW_NULL_AUTHTOK_);

        // A module may map the name (e.g. to its canonical form); the
        // result must still be this server's user.
        std::string canonical = user;
        if (rc == PAM_SUCCESS_) {
            const void *item = nullptr;
            if (api->get_item(h, PAM_USER_, &item) == PAM_SUCCESS_ && item)
                canonical = static_cast<const char *>(item);
            if (!uidOf(canonical.c_str(), uid) || uid != geteuid()) {
                reason = "PAM mapped the user to another account";
                if (h)
                    api->end(h, rc);
                return KASM_IDENTITY_DENIED;
            }
        } else if (conv.otpRequired()) {
            if (h)
                api->end(h, rc);
            reason = "one-time code required";
            return KASM_IDENTITY_OTP_REQUIRED;
        } else {
            switch (rc) {
            case PAM_NEW_AUTHTOK_REQD_: reason = "password expired"; break;
            case PAM_ACCT_EXPIRED_: reason = "account expired"; break;
            case PAM_MAXTRIES_: reason = "too many tries"; break;
            default: reason = "wrong password or not allowed"; break;
            }
            vlog.debug("PAM refused %s: %s", user.c_str(), h ? api->strerror(h, rc) : "pam_start failed");
        }
        if (h)
            api->end(h, rc);
        if (rc != PAM_SUCCESS_)
            return KASM_IDENTITY_DENIED;

        usedOtp = conv.otpUsed();
        snprintf(id.user, sizeof(id.user), "%s", canonical.c_str());
        id.read = id.write = id.owner = 1;
        return KASM_IDENTITY_OK;
    }

    void configurePlatform(State &s) {
        s.pamService = static_cast<const char *>(rfb::Server::identityPamService);
        if (s.pamService.empty() || s.pamService.find('/') != std::string::npos)
            throw rdr::Exception("IdentityPamService must name a file in /etc/pam.d");
        if (!pam())
            throw rdr::Exception("IdentitySource os needs libpam.so.0, which could not be loaded");
        // Without its own file PAM falls back to "other", which denies
        // everything on some distributions and allows more than intended on
        // others: insist on an explicit stack.
        const std::string etc = "/etc/pam.d/" + s.pamService, vendor = "/usr/lib/pam.d/" + s.pamService;
        if (access(etc.c_str(), R_OK) != 0 && access(vendor.c_str(), R_OK) != 0)
            throw rdr::Exception("IdentitySource os: PAM service file %s is missing. Create it with "
                                 "the system's login stack, e.g. on Debian/Ubuntu '@include common-auth' "
                                 "and '@include common-account', on Fedora/RHEL 'auth include system-auth' "
                                 "and 'account include system-auth'", etc.c_str());
        struct passwd pw, *res = nullptr;
        char buf[4096];
        getpwuid_r(geteuid(), &pw, buf, sizeof(buf), &res);
        vlog.info("Web logins checked by PAM service '%s'; only %s may sign in (as owner)",
                  s.pamService.c_str(), res ? res->pw_name : "this server's user");
    }

    // ===================================================================
#else  // _WIN32

    std::wstring widen(const std::string &s) {
        if (s.empty())
            return std::wstring();
        int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), nullptr, 0);
        if (n <= 0)
            return std::wstring();
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int) s.size(), &w[0], n);
        return w;
    }

    std::string narrow(const wchar_t *w) {
        int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1)
            return std::string();
        std::string s(n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
        return s;
    }

    void wipeW(std::wstring &w) {
        if (!w.empty())
            SecureZeroMemory(&w[0], w.size() * sizeof(wchar_t));
        w.clear();
    }

    // Resolves a group given by SID string or name to a binary SID. An
    // empty spec means no group (nobody gets that role).
    std::vector<unsigned char> resolveGroup(const char *param, const std::string &spec) {
        std::vector<unsigned char> sid;
        if (spec.empty())
            return sid;
        const std::wstring w = widen(spec);
        if (looksLikeSid(spec)) {
            PSID p = nullptr;
            if (!ConvertStringSidToSidW(w.c_str(), &p))
                throw rdr::Exception("%s: '%s' is not a valid SID", param, spec.c_str());
            sid.assign((unsigned char *) p, (unsigned char *) p + GetLengthSid(p));
            LocalFree(p);
        } else {
            DWORD sidLen = 0, domLen = 0;
            SID_NAME_USE use;
            LookupAccountNameW(nullptr, w.c_str(), nullptr, &sidLen, nullptr, &domLen, &use);
            if (!sidLen)
                throw rdr::Exception("%s: group '%s' not found (error %lu)", param, spec.c_str(), GetLastError());
            sid.resize(sidLen);
            std::wstring dom(domLen, L'\0');
            if (!LookupAccountNameW(nullptr, w.c_str(), sid.data(), &sidLen, &dom[0], &domLen, &use))
                throw rdr::Exception("%s: group '%s' not found (error %lu)", param, spec.c_str(), GetLastError());
            if (use != SidTypeGroup && use != SidTypeAlias && use != SidTypeWellKnownGroup)
                throw rdr::Exception("%s: '%s' is not a group", param, spec.c_str());
        }
        return sid;
    }

    std::string describeSid(const std::vector<unsigned char> &sid) {
        if (sid.empty())
            return "(none)";
        wchar_t name[256], dom[256];
        DWORD nl = 256, dl = 256;
        SID_NAME_USE use;
        if (LookupAccountSidW(nullptr, (PSID) sid.data(), name, &nl, dom, &dl, &use))
            return dom[0] ? narrow(dom) + "\\" + narrow(name) : narrow(name);
        LPWSTR str = nullptr;
        std::string out = "(unknown)";
        if (ConvertSidToStringSidW((PSID) sid.data(), &str)) {
            out = narrow(str);
            LocalFree(str);
        }
        return out;
    }

    // A user account's canonical name, DOMAIN\name, as a password login
    // reports it. A name without a domain is in IdentityDefaultDomain (by
    // default a local account, as for LogonUserExW with domain ".").
    // Returns "" for anything else.
    std::string lookupCanonical(const std::string &typed) {
        AccountName acct;
        if (!parseAccountName(typed, acct, state().defaultDomain))
            return std::string();
        std::wstring query;
        if (acct.upn) {
            query = widen(acct.user);
        } else if (acct.domain == ".") {
            wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
            DWORD cl = MAX_COMPUTERNAME_LENGTH + 1;
            if (!GetComputerNameW(computer, &cl))
                return std::string();
            query = std::wstring(computer) + L"\\" + widen(acct.user);
        } else {
            query = widen(acct.domain) + L"\\" + widen(acct.user);
        }
        if (query.empty())
            return std::string();

        DWORD sidLen = 0, domLen = 0;
        SID_NAME_USE use;
        LookupAccountNameW(nullptr, query.c_str(), nullptr, &sidLen, nullptr, &domLen, &use);
        if (!sidLen)
            return std::string();
        std::vector<unsigned char> sid(sidLen);
        std::wstring dom(domLen ? domLen : 1, L'\0');
        if (!LookupAccountNameW(nullptr, query.c_str(), sid.data(), &sidLen, &dom[0], &domLen, &use) ||
            use != SidTypeUser)
            return std::string();
        wchar_t name[256], domain[256];
        DWORD nl = 256, dl = 256;
        if (!LookupAccountSidW(nullptr, (PSID) sid.data(), name, &nl, domain, &dl, &use) || !domain[0])
            return std::string();
        return narrow(domain) + "\\" + narrow(name);
    }

    // Token subjects come with every request, so lookups (which may ask a
    // domain controller) are remembered for a minute, unknown names too.
    struct CanonicalEntry {
        std::string name;    // "" when not a user account
        Clock::time_point expires;
    };
    constexpr std::chrono::seconds CANONICAL_TTL(60);
    constexpr size_t CANONICAL_ENTRIES = 256;
    std::mutex canonicalMutex;
    std::map<std::string, CanonicalEntry> &canonicalCache() {
        static auto *m = new std::map<std::string, CanonicalEntry>();
        return *m;
    }

    std::string canonicalName(const std::string &typed) {
        std::string key = typed;
        for (char &c : key)
            if (c >= 'A' && c <= 'Z')
                c = (char) (c - 'A' + 'a');
        const auto now = Clock::now();
        {
            std::lock_guard<std::mutex> lock(canonicalMutex);
            auto it = canonicalCache().find(key);
            if (it != canonicalCache().end() && it->second.expires > now)
                return it->second.name;
        }
        const std::string name = lookupCanonical(typed);
        std::lock_guard<std::mutex> lock(canonicalMutex);
        auto &cache = canonicalCache();
        if (cache.size() >= CANONICAL_ENTRIES && !cache.count(key))
            cache.clear();
        cache[key] = CanonicalEntry{name, now + CANONICAL_TTL};
        return name;
    }

    // Membership as recorded in the logon token. Deny-only groups count:
    // UAC filters a local administrator's network logon so that
    // Administrators is deny-only, but the account is still a member.
    Membership membershipOf(HANDLE token, const State &s) {
        Membership m;
        DWORD len = 0;
        GetTokenInformation(token, TokenGroups, nullptr, 0, &len);
        std::vector<unsigned char> buf(len ? len : 1);
        if (!len || !GetTokenInformation(token, TokenGroups, buf.data(), len, &len))
            return m;
        const auto *groups = reinterpret_cast<const TOKEN_GROUPS *>(buf.data());
        for (DWORD i = 0; i < groups->GroupCount; i++) {
            const SID_AND_ATTRIBUTES &g = groups->Groups[i];
            if (!(g.Attributes & (SE_GROUP_ENABLED | SE_GROUP_USE_FOR_DENY_ONLY)))
                continue;
            auto is = [&](const std::vector<unsigned char> &want) {
                return !want.empty() && EqualSid(g.Sid, (PSID) want.data());
            };
            m.owners |= is(s.owners);
            m.users |= is(s.users);
            m.viewers |= is(s.viewers);
        }
        return m;
    }

    // The token's user: binary SID, SAM name and domain (the computer name
    // for a local account). False if the SID cannot be read or named.
    struct Account {
        std::vector<unsigned char> sid;
        std::wstring name, domain;
    };
    bool accountOf(HANDLE token, Account &a) {
        DWORD len = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &len);
        std::vector<unsigned char> buf(len ? len : 1);
        if (!len || !GetTokenInformation(token, TokenUser, buf.data(), len, &len))
            return false;
        const auto *tu = reinterpret_cast<const TOKEN_USER *>(buf.data());
        wchar_t name[256], dom[256];
        DWORD nl = 256, dl = 256;
        SID_NAME_USE use;
        if (!IsValidSid(tu->User.Sid) || !LookupAccountSidW(nullptr, tu->User.Sid, name, &nl, dom, &dl, &use))
            return false;
        a.sid.assign((unsigned char *) tu->User.Sid, (unsigned char *) tu->User.Sid + GetLengthSid(tu->User.Sid));
        a.name = name;
        a.domain = dom;
        return true;
    }

    std::mutex hookMutex;
    std::function<void(const OsLogin &)> &osLoginHook() {
        static auto *hook = new std::function<void(const OsLogin &)>();
        return *hook;
    }

    int checkOs(const std::string &user, const std::string &password, const std::string &,
                const char *ip, bool signIn, kasm_jwt_identity &id, const char *&reason,
                bool &usedOtp) {
        State &s = state();
        usedOtp = false;
        AccountName acct;
        if (!parseAccountName(user, acct, s.defaultDomain)) {
            reason = "malformed user name";
            return KASM_IDENTITY_DENIED;
        }
        std::wstring wuser = widen(acct.user), wdomain = widen(acct.domain), wpw = widen(password);
        if (wuser.empty() || (!password.empty() && wpw.empty())) {
            wipeW(wpw);
            reason = "user name or password is not valid UTF-8";
            return KASM_IDENTITY_DENIED;
        }

        HANDLE token = nullptr;
        // A network logon only checks the credentials: no profile, no
        // desktop, no cached credentials, and no SeTcbPrivilege needed.
        const BOOL ok = LogonUserExW(wuser.c_str(), acct.upn ? nullptr : wdomain.c_str(), wpw.c_str(),
                                     LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT,
                                     &token, nullptr, nullptr, nullptr, nullptr);
        const DWORD err = ok ? 0 : GetLastError();
        if (!ok) {
            wipeW(wpw);
            switch (err) {
            case ERROR_PASSWORD_EXPIRED:
            case ERROR_PASSWORD_MUST_CHANGE: reason = "password expired"; break;
            case ERROR_ACCOUNT_LOCKED_OUT: reason = "account locked out"; break;
            case ERROR_ACCOUNT_DISABLED: reason = "account disabled"; break;
            case ERROR_ACCOUNT_EXPIRED: reason = "account expired"; break;
            case ERROR_ACCOUNT_RESTRICTION: reason = "account restriction (e.g. blank password)"; break;
            case ERROR_LOGON_TYPE_NOT_GRANTED: reason = "network logon not granted to this account"; break;
            case ERROR_INVALID_LOGON_HOURS:
            case ERROR_INVALID_WORKSTATION: reason = "logon hours or workstation restriction"; break;
            case ERROR_NO_LOGON_SERVERS: reason = "no logon server available"; break;
            default: reason = "unknown user or wrong password"; break;
            }
            vlog.debug("LogonUserExW for %s failed: error %lu", user.c_str(), err);
            return KASM_IDENTITY_DENIED;
        }

        const Membership m = membershipOf(token, s);
        Account account;
        const bool named = accountOf(token, account);
        CloseHandle(token);

        if (!permissionsFor(m, id)) {
            wipeW(wpw);
            reason = "not a member of the owners, users or viewers group";
            return KASM_IDENTITY_DENIED;
        }
        snprintf(id.user, sizeof(id.user), "%s",
                 named ? (narrow(account.domain.c_str()) + "\\" + narrow(account.name.c_str())).c_str()
                       : user.c_str());

        std::function<void(const OsLogin &)> hook;
        if (signIn) {
            std::lock_guard<std::mutex> lock(hookMutex);
            hook = osLoginHook();
        }
        if (hook && named)
            hook(OsLogin{account.name, account.domain, wpw, account.sid, id, ip ? ip : ""});
        wipeW(wpw);
        return KASM_IDENTITY_OK;
    }

    void configurePlatform(State &s) {
        s.owners = resolveGroup("IdentityOwnersGroup", static_cast<const char *>(rfb::Server::identityOwnersGroup));
        s.users = resolveGroup("IdentityUsersGroup", static_cast<const char *>(rfb::Server::identityUsersGroup));
        s.viewers = resolveGroup("IdentityViewersGroup", static_cast<const char *>(rfb::Server::identityViewersGroup));
        if (s.owners.empty() && s.users.empty() && s.viewers.empty())
            throw rdr::Exception("IdentitySource os needs at least one of IdentityOwnersGroup, "
                                 "IdentityUsersGroup and IdentityViewersGroup");
        const std::string configuredDomain =
            static_cast<const char *>(rfb::Server::identityDefaultDomain);
        if (!normalizeDefaultDomain(configuredDomain, s.defaultDomain))
            throw rdr::Exception("IdentityDefaultDomain is not a domain name: use a NetBIOS or DNS "
                                 "domain name, or leave it empty for this computer's accounts");
        vlog.info("Web logins checked by Windows; owners %s, users %s, viewers %s; names without a "
                  "domain are %s",
                  describeSid(s.owners).c_str(), describeSid(s.users).c_str(), describeSid(s.viewers).c_str(),
                  s.defaultDomain == "." ? "local accounts" : ("in domain " + s.defaultDomain).c_str());
    }

    std::function<bool()> &osLoginWantedFn() {
        static auto *wanted = new std::function<bool()>();
        return *wanted;
    }

    bool osLoginWanted() {
        std::function<bool()> wanted;
        {
            std::lock_guard<std::mutex> lock(hookMutex);
            wanted = osLoginWantedFn();
        }
        return wanted && wanted();
    }

#endif  // _WIN32

#ifndef _WIN32
    bool osLoginWanted() { return false; }
#endif

    std::mutex &signOutMutex() {
        static auto *m = new std::mutex();
        return *m;
    }
    kasm::identity::DesktopSignOut &signOutHook() {
        static auto *hook = new kasm::identity::DesktopSignOut();
        return *hook;
    }

} // namespace

namespace kasm::identity {

    void configureFromParameters() {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.configured)
            return;
        const std::string source = static_cast<const char *>(rfb::Server::identitySource);
        if (source == "kasmpasswd") {
            s.configured = true;
            return;
        }
        if (source != "os")
            throw rdr::Exception("IdentitySource must be 'kasmpasswd' or 'os', not '%s'", source.c_str());
        configurePlatform(s);
        s.cache.reset(new CredentialCache(CACHE_TTL, CACHE_ENTRIES));
        s.throttle.reset(new FailureThrottle(MAX_FAILURES, FAILURE_WINDOW));
        s.os = true;
        s.configured = true;
    }

#ifdef _WIN32
    void setOsLoginHook(std::function<void(const OsLogin &)> hook) {
        std::lock_guard<std::mutex> lock(hookMutex);
        osLoginHook() = std::move(hook);
    }

    void setOsLoginWanted(std::function<bool()> wanted) {
        std::lock_guard<std::mutex> lock(hookMutex);
        osLoginWantedFn() = std::move(wanted);
    }
#endif

    void setDesktopSignOut(DesktopSignOut signOut) {
        std::lock_guard<std::mutex> lock(signOutMutex());
        signOutHook() = std::move(signOut);
    }

    bool desktopSignOutAvailable() {
        std::lock_guard<std::mutex> lock(signOutMutex());
        return static_cast<bool>(signOutHook());
    }

    bool desktopSignOut(const std::string &user, const char *ip, const char *&reason) {
        DesktopSignOut hook;
        {
            std::lock_guard<std::mutex> lock(signOutMutex());
            hook = signOutHook();
        }
        if (!hook) {
            reason = "this server cannot sign users out of their desktop";
            return false;
        }
        reason = "";
        return hook(user, ip ? ip : "", reason);
    }

} // namespace kasm::identity

extern "C" {

int kasm_identity_os(void) {
    State &s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    return s.os;
}

int kasm_identity_check(const char *user, const char *password, const char *otp,
                        const char *ip, int flags, struct kasm_jwt_identity *id,
                        const char **reason) {
    State &s = state();
    *reason = "";
    memset(id, 0, sizeof(*id));
    if (!kasm_identity_os() || !user || !user[0] || !password) {
        *reason = "operating system logins are off";
        return KASM_IDENTITY_DENIED;
    }
    const std::string u = user;
    const auto now = Clock::now();

    // A cached success never reaches the OS login hook. When the hook would
    // act now (single sign-on into a locked or signed-out console) and this
    // login may sign in, the OS checks the password again so the hook gets
    // it: otherwise a reconnect within CACHE_TTL of the last login would
    // leave the console locked.
    const bool signIn = flags & KASM_IDENTITY_SIGN_IN;
    if ((flags & KASM_IDENTITY_CACHED) && !(signIn && osLoginWanted()) &&
        s.cache->lookup(u, password, *id, now))
        return KASM_IDENTITY_OK;
    if (s.throttle->blocked(u, now)) {
        *reason = "too many failed attempts for this user; try again later";
        return KASM_IDENTITY_DENIED;
    }

    bool usedOtp = false;
    const char *why = "";
    const int rc = checkOs(u, password, otp ? otp : "", ip, signIn, *id, why, usedOtp);
    *reason = why;
    if (rc == KASM_IDENTITY_OK) {
        s.throttle->success(u);
        if (!usedOtp)
            s.cache->store(u, password, *id, now);
    } else {
        // "One-time code required" usually means the password was right,
        // so it counts too: otherwise it would be an unthrottled password
        // oracle. The real user's next attempt, with the code, clears it.
        s.throttle->failure(u, now);
        if (rc == KASM_IDENTITY_DENIED)
            s.cache->forget(u);
    }
    return rc;
}

void kasm_identity_forget(const char *user) {
    State &s = state();
    if (!kasm_identity_os() || !user || !user[0])
        return;
    s.cache->forget(user);
}

int kasm_identity_canonical(const char *user, char *out, size_t outlen) {
    if (!kasm_identity_os() || !user || !user[0] || !out || !outlen)
        return 0;
#ifdef _WIN32
    const std::string name = canonicalName(user);
    if (name.empty() || name.size() >= outlen)
        return 0;
    memcpy(out, name.c_str(), name.size() + 1);
    return 1;
#else
    return 0;
#endif
}

}
