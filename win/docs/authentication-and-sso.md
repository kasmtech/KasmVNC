# Authentication and Windows single sign-on (design proposal)

Status: **proposal, not implemented**. Written 2026-12-11 for FOUND-24 on
`feature/FOUND-24_windows_support` (base `afe06d38`). Nothing in sections 4 to
10 exists in the code yet. Claims about Windows APIs and other products cite a
source in [Sources](#sources) as `[Sn]`. Anything not tested is marked
**unverified**. Anything that is an inference rather than documented behaviour
is marked **(inference)**.

## 1. Summary

**Problem.** A KasmVNC web login is not a Windows identity. After a reboot or
sign-out, or while the machine is locked, a user who has passed KasmVNC's
HTTP Basic login then meets the Windows sign-in or lock screen in the browser
and signs in a second time. This happens in both `console` and
`virtual_display` mode.

**Recommendation.**

1. Add `security.authentication.method` with three values: `basic` (the
   default, today's behaviour), `jwt` and `windows`. Back it with a session
   layer shared by all methods: a short-lived, server-side session behind an
   `HttpOnly` `__Host-` cookie. Also add a WebSocket `Origin` check for every
   method, `basic` included.
2. Build `jwt` first, in shared code. It is the method for Kasm Workspaces and
   other platforms, and it applies to Linux Xvnc too. Use asymmetric
   algorithms only, require `iss`, `aud`, `exp` and a server binding, and take
   keys from pinned PEM keys or a JWKS URL.
3. For SSO into Windows, write a **KasmVNC credential provider** that the
   SYSTEM service feeds over an ACL-restricted named pipe with a one-time
   ticket. It submits a normal Windows logon or unlock on the console. Phase
   it by where the credential comes from:
   - `password`: method `windows`. The user types the Windows password once,
     on KasmVNC's own login page. This works on standalone, domain-joined and
     (unverified) Microsoft-account machines. It needs no new infrastructure.
   - `managed_account`: method `jwt` with local accounts that KasmVNC owns and
     whose passwords it rotates. This is for dedicated or kiosk accounts only,
     never for a person's existing account.
   - `certificate`: method `jwt` or `oidc` on domain-joined machines, using
     short-lived smart-card-logon certificates from AD CS. This is the same
     model as Omnissa True SSO and Citrix FAS. It is the only design that gives
     password-less SSO for real domain users, and it needs AD, AD CS and an
     enrollment component. Plan it last.
4. Reject auto-logon, Kerberos S4U, CredSSP and a stored per-user password.
   [Section 6.2](#62-approaches-compared) explains why.
5. Do not ship any SSO mode until the PoC in
   [section 11](#11-proof-of-concept-proposed-not-run) has shown, on the
   laptop, that a credential provider loaded in `virtual_display` mode can
   auto-submit and unlock.

The decisions needed from you are in [section 13](#13-open-questions-for-you).

## 2. Current state (findings)

### 2.1 What a user sees today

Sources: code reading at `afe06d38`; service behaviour verified on
windows-dev-002 on 2026-12-10/11 by the service and Event Log sessions
(`win-system-service-handover.md`, `win-eventlog-gpo-handover.md`); a
read-only check of the laptop on 2026-12-11 by this session.

| Situation | `console` | `virtual_display` |
|---|---|---|
| After boot, nobody signed in | Basic prompt, then the Windows sign-in screen (verified: "console-mode reboot also reaches the sign-in screen") | Basic prompt, then the boot lock screen and PIN prompt on the virtual monitor (verified, over NVENC) |
| User signed in, unlocked | Basic prompt, then the live desktop of whoever is signed in at the console | The same desktop, on the virtual monitors; physical screens off |
| Locked | Basic prompt, then the lock screen; Ctrl+Alt+Del and unlock work from the browser (verified in console mode) | Same (lock/unlock tested in console mode only) |
| After sign-out | The worker ends with the session, the browser disconnects, kasmweb reconnects and shows the new sign-in screen | Same |

So a user always authenticates twice unless someone is already signed in and
unlocked. In that case the web user gets **someone else's unlocked session**
with only a KasmVNC password, which is the larger risk.

The laptop on 2026-12-11 (read-only): Windows 11 Home 26300, workgroup (not
domain, Entra or workplace joined), one enabled account `matth` whose
`PrincipalSource` is **MicrosoftAccount**, service running in
`virtual_display`, `SoftwareSASGeneration=1`, 22 registered credential
providers (stock). The service log shows that after the last restart Windows
logged session 1 in and locked it in the same second ("logon", then "lock" at
04:55:01). That pattern matches Automatic Restart Sign-On [S20]
**(inference)**, which only Windows can trigger.

### 2.2 How web sessions relate to Windows sessions

They do not. Specifically:

- The service runs one worker, as SYSTEM, in whichever session owns the
  physical console (`WTSGetActiveConsoleSessionId`). It follows sign-in,
  sign-out, lock, unlock and fast user switching (`Service.cxx`,
  `win/BUILDING-windows.md`, "Console session changes").
- Every web user who passes Basic auth connects to that one worker and sees
  the same desktop. `.kasmpasswd` users are not Windows accounts, and nothing
  maps one to the other. `win/BUILDING-windows.md` already states this under
  "Remaining risks".
- The web identity reaches the RFB layer only as a string. `websockify.c`
  builds `user@address_sec.usec` (Windows: registered in-process through
  `internalsock_win32.c`; Linux: an abstract Unix socket name).
  `VNCSConnectionST` takes the part before `@` and **re-reads `.kasmpasswd`**
  in `getPerms()` to find `r`/`w`/`o` permissions. Permissions therefore
  depend on a kasmpasswd entry existing for that name. A token-based method
  must carry the role some other way ([section 4.6](#46-carrying-identity-and-role-to-the-rfb-connection)).

### 2.3 Authentication code, end to end

| Piece | Where | Notes |
|---|---|---|
| TLS | `websocket.c` `do_handshake` | The first byte decides TLS or plain. `network.ssl.require_ssl` (default `true`) refuses plain. OpenSSL on both platforms. |
| IP blacklist | `Blacklist.cxx`, `bl_addFailure` | `security.brute_force_protection.blacklist_threshold` 5, `blacklist_timeout` 10 s. Per IP, keyed on `X-Forwarded-For` if present (see below). |
| Basic auth | `websocket.c` ~L1922-2006 | Every HTTP request and the WebSocket upgrade carry `Authorization: Basic`. The password is checked with `kasmpasswd_verify` (`crypt_r`, SHA-256 crypt `$5$`). No session or cookie exists: the browser resends the password with every request. |
| kasmpasswd | `unix/kasmvncpasswd/kasmpasswd.c` | `user:hash:perms`, perms from `r`, `w`, `o`. Re-read from disk on every request and on every RFB connect. |
| Owner API | `websocket.c` `ownerapi()` / `ownerapi_post()` | `/api/get_screenshot`, `create_user`, `remove_user`, `update_user`, `get_users`, `get_sessions`, `get_frame_stats`, `get_bottleneck_stats`, `send_full_frame`, `clear_clipboard`, `downloads`, `system/stats`. Only `o` users. Several **mutate state on GET** (for example `create_user?name=…&password=…`). |
| Read/write/owner on the RFB side | `VNCSConnectionST::getPerms` | Strips `WRITER_PERMS` / `AccessView` from `accessRights`. |
| `-disableBasicAuth` | `ServerCore.cxx` | Everyone gets read and write. It is not a YAML key; Workspaces-style deployments pass it on the command line. |
| Audit | `common/network/audit.{h,c}` | `KASM_AUDIT_AUTH_SUCCEEDED` (once per WebSocket) and `KASM_AUDIT_AUTH_FAILED`. Windows sinks them to event IDs 2010/2011 in `KasmVNC/Operational`. |
| HTTPS client | `common/rfb/webrtc/TurnCredentials.cxx` | An existing OpenSSL HTTPS client with CA file and timeout handling. **Reusable for a JWKS fetch.** |
| JSON | `common/network/cJSON.c` | **Reusable for JWT parsing.** |
| Legacy password validators | `common/rfb/WinPasswdValidator.cxx` (`LogonUser`, network logon), `UnixPasswordValidator.cxx` (PAM) | Behind the RFB `Plain` security type, which the browser never negotiates. Dead for the web path, but they show the intended API calls. |
| Origin header | `websocket.c` `parse_handshake` | **Parsed and stored, never checked.** |
| X-Forwarded-For | `websocket.c` | Trusted from any peer. It sets the address used for the blacklist and the audit log. |

Three existing weaknesses matter for any new method. They are **(inference)**
from reading the code and were not exploited or tested:

1. **No WebSocket Origin check.** A page on another origin can open
   `wss://kasmvnc-host/websockify`. If the browser attaches cached Basic
   credentials to that cross-site upgrade, the page can drive the desktop.
   This is cross-site WebSocket hijacking. Whether a given browser attaches
   cached Basic credentials cross-site needs testing per browser.
2. **State-changing owner API on GET.** The same ambient-credential problem
   lets another site trigger `/api/create_user`. With cookie-based sessions
   this becomes the classic CSRF case. `SameSite=Strict` helps, but the API
   should move to POST with an Origin check.
3. **Untrusted `X-Forwarded-For`.** A client can choose the address that the
   per-IP blacklist and the audit log record. That defeats brute-force
   protection, which matters much more once `windows` exposes Windows
   passwords.

These also affect the shipped Linux server. If they are confirmed against a
released version, route them through Kasm's coordinated disclosure and PSIRT
process rather than handling them only as FOUND-24 work.

## 3. Requirements and threat model

Assets: the console desktop (which may be a signed-in user's session), Windows
credentials, the owner API, and the KasmVNC worker (SYSTEM, without
privileges).

Adversaries:

| Adversary | Capability | Main controls |
|---|---|---|
| A1 network attacker | reaches the port, no credentials | TLS, method choice, rate limits keyed on the real peer, no pre-auth parsing beyond the HTTP header |
| A2 malicious web page | runs script in a user's browser on another origin | Origin check, `SameSite=Strict` cookies, no ambient Basic credentials, POST-only state changes |
| A3 a valid KasmVNC user | read-only or write role | role enforced at the RFB layer, SSO only for the user's own mapped account |
| A4 local unprivileged Windows user | can run code in their own session | the named pipe ACL and client verification, no secrets on disk or in the registry |
| A5 a token issuer compromise or key leak | can mint JWTs | `aud` plus server binding, short lifetime, key rotation via JWKS, revocation list |

Organisation standards that apply: MFA on admin access, least privilege with
no wildcards, managed identity over static keys, encryption in transit and at
rest, audit logs that leave the host (the `KasmVNC/Operational` channel and
WEF, see [event-log.md](event-log.md)), and no secrets in plaintext logs or
files.

## 4. Authentication to KasmVNC

### 4.1 Options

**`basic` (today).** Browser Basic prompt and kasmpasswd.
- Threats: password on every request, so a longer exposure window; no MFA;
  the ambient-credential problems in 2.3.
- Keep it as the default so upgrades change nothing.
- Shared with Linux.
- Effort to harden: small (the Origin check plus a trusted-proxy list for
  `X-Forwarded-For`).

**`jwt`.** A platform authenticates the user (with whatever MFA it enforces)
and hands the browser a signed JWT. KasmVNC only verifies it.
- Threats: a key or issuer compromise (A5), token theft and replay,
  algorithm confusion [S30].
- Dependencies: OpenSSL (EVP verify for RS256/PS256/ES256/EdDSA) and cJSON.
  Both are already in the tree on Linux and Windows. No new library is
  needed.
- Shared with Linux.
- Effort: medium (about 1 to 1.5 kLOC plus tests).
- **Recommended first.**

**`windows`.** KasmVNC's own login page takes a Windows user name and
password. The service checks them with `LogonUserW`
(`LOGON32_LOGON_NETWORK`) [S16].
- Threats: the Windows password crosses the browser, so TLS is mandatory and
  the server refuses `windows` with `require_ssl: false`. Online guessing
  locks Windows accounts out [S17], which an attacker can use as a DoS. A
  password alone is not MFA.
- Dependencies: none new.
- Windows only. The Linux analogue would be PAM through the existing
  `pam.c`, offered later as `pam` if wanted.
- Effort: small for validation; medium with the login page and session layer.
- It is the only method that gives SSO with no new infrastructure.
- **Recommended second, paired with SSO `password`.**

**`oidc`.** KasmVNC is a relying party against Entra ID, Okta or Keycloak,
using the authorization code flow with PKCE.
- Threats: a client secret (prefer `private_key_jwt` or a certificate
  credential), redirect URI handling, state and nonce handling [S33].
- Dependencies: the `jwt` verifier and HTTPS client, plus about 600 LOC for
  the flow.
- Shared with Linux.
- Effort: medium once `jwt` exists.
- **Recommended third.** It gives standalone servers IdP MFA without a
  platform.

**SAML.** Not recommended. XML signature validation is a well-known source of
bypasses, and OIDC covers the same IdPs.

**Kerberos/SPNEGO (`Negotiate`).**
- Works only for domain-joined browsers that allow the host (allow-list
  policies) [S24][S25], and needs an `HTTP/host` SPN [S23].
- Server side: SSPI on Windows, GSSAPI plus a keytab on Linux.
- It yields an identity but no reusable credential, so Windows SSO still
  needs the certificate path.
- Narrow audience. **Defer.**

**Client certificates (mTLS) and smart cards.**
- TLS client authentication is easy in OpenSSL. The certificate maps to a
  user through the SAN or UPN.
- Browser UX is poor, and the private key stays on the client, so it cannot
  be used for a Windows smart-card logon on the server (inference).
- **Defer.** It can be offered as a second factor for `basic`/`windows`.

**WebAuthn and passkeys.**
- Origin-bound assertions [S35]. Good as a **second factor** registered
  against KasmVNC itself.
- They cannot be turned into a Windows logon on the server, because the
  assertion is bound to KasmVNC's origin and the authenticator is on the
  client [S35] (inference).
- **Recommended as the MFA for `windows` and `basic`** (phase 4).

**Combinations.** `jwt` plus `windows` (a platform token, then a Windows
password for SSO) only makes sense when there is no other credential source.
The schema below allows it as `second_factor: windows_password`, but it
recreates the double login. Prefer `managed_account` or `certificate`.

### 4.2 Comparison

| Method | Who authenticates | MFA | Gives a credential usable for Windows SSO | Platforms | Infra needed | Effort | Recommendation |
|---|---|---|---|---|---|---|---|
| `basic` | KasmVNC (kasmpasswd) | no (WebAuthn later) | no | Linux + Windows | none | – | default, harden |
| `jwt` | external platform | the platform's | no (identity only) | Linux + Windows | an issuer and keys | M | **phase 1** |
| `windows` | Windows (`LogonUser`) | no (WebAuthn later) | **yes (password)** | Windows (PAM later) | none | S–M | **phase 2** |
| `oidc` | IdP | the IdP's | no | Linux + Windows | IdP app registration | M | phase 3 |
| SPNEGO | AD KDC | no | no | both (domain) | AD, SPN | M | defer |
| mTLS / smart card | CA | possession factor | no | both | PKI | S–M | defer / second factor |
| WebAuthn | KasmVNC | yes | no | both | none | M | phase 4, second factor |
| SAML | IdP | the IdP's | no | both | IdP | L | no |

### 4.3 JWT profile

KasmVNC accepts a JWT from two places. **Bootstrap** is the primary one;
**proxy header** suits a platform that already reverse-proxies all KasmVNC
traffic, such as Workspaces:

1. **Bootstrap (one-time).** The platform makes the browser `POST` a form to
   `https://<kasmvnc>/api/auth/jwt` (form_post, so the token never appears in a
   URL, and `weblog` logs URLs). KasmVNC verifies the token, requires a `jti`,
   records it as used until `exp` (single use), and answers `303` to `/` with
   its own session cookie (4.5).
2. **Proxy header.** `Authorization: Bearer <jwt>` on every request,
   including the WebSocket upgrade. `jti` is not single-use here because the
   proxy re-sends the token. Lifetimes must be short, and the peer must be in
   `trusted_proxies`.

Tokens in a query string are refused, because they would end up in access
logs and `Referer` headers.

Validation (fail closed: any failure gives 401 and audit event 2011 with a
reason):

- **Algorithms.** The `alg` value must be in a configured list chosen from
  `RS256`, `PS256`, `ES256`, `ES384` or `EdDSA`. `none`, every `HS*`, and any
  `alg` not in the list are refused before any key is looked up. The key's
  type must match `alg`, which prevents an RSA public key being used as an
  HMAC secret [S30]. Keys are selected by `kid`.
- **Header.** `typ` must equal `kasmvnc+jwt` (explicit typing per [S30] §3.11,
  so an ID token or access token issued for something else cannot be
  replayed here). `crit`, `jku`, `x5u` and embedded `jwk` are refused: keys
  come only from configuration.
- **Claims** [S31]:
  - `iss`: exact match.
  - `aud`: must contain the configured audience.
  - `exp` is required, as is `nbf` or `iat`. Clock skew is at most
    `max_clock_skew_seconds` (default 60, maximum 300).
  - `exp - iat` must not exceed `max_token_lifetime_seconds` (default 300).
  - `sub` is required.
  - `kasmvnc_server` must equal this server's configured `server_id`. This is
    the binding to one server or session, so a token for host A does not open
    host B even if both trust the same issuer.
- **Identity claims.** These claim names are configurable:
  - `username`: default `preferred_username`, falling back to `sub`. It
    appears in audit events and in RFB as the user. The characters are
    restricted to `[A-Za-z0-9._@-]` and the length to `USERNAME_LEN`.
  - `kasmvnc_role`: `owner`, `write` or `view`. If it is missing the role is
    `view`, the least privilege.
  - `windows_account` (optional): `DOMAIN\user`, a UPN, or `.\user`, used only
    by SSO. If it is missing there is no SSO.
- **Keys.**
  - `public_keys_file`: PEM keys, or a JWKS file, in `%ProgramData%\KasmVNC`
    (ACL SY/BA) or `/etc/kasmvnc`. Simplest and offline. Rotation means
    pushing the file.
  - Or `jwks_url`: HTTPS only, validated with the system store or
    `jwks_ca_file`. Cached by `kid`, refreshed every `jwks_refresh_seconds`
    (default 3600), at most once a minute when an unknown `kid` appears, and
    the last good set is kept if a fetch fails [S32].
  - Both may be set. Event 1051 when a fetch fails.
- **Revocation.**
  - Short lifetimes are the main control.
  - The owner API adds `POST /api/auth/revoke` (by `sub`, `jti` or `sid`),
    which ends matching KasmVNC sessions and RFB connections at once.
  - Optional `revocation_list_url` (a signed JWT whose payload lists revoked
    `sid` values) can come later.
- **Refresh for long sessions.**
  - An established WebSocket is not cut off at `exp`, exactly as today with
    Basic.
  - The KasmVNC session cookie covers kasmweb's automatic reconnects until
    `session.max_lifetime_seconds`. After that the user goes back through the
    platform.
  - Optional `max_connection_seconds` forces re-authentication even on a live
    connection.

**How this compares with Workspaces on Linux.**

- The public session images' `vnc_startup.sh` writes `kasm_user` (`-wo`,
  write and owner) and `kasm_viewer` (`-r`) into `~/.kasmpasswd` from
  `$VNC_PW`. The same secret is passed as `--auth-token` to the upload, audio
  and gamepad services [S40].
- Kasm's troubleshooting documentation says the last NGINX in the path
  injects an `Authorization` header with a unique token that the client
  never sees, and that KasmVNC then logs "BasicAuth matched" [S41].
- So Workspaces uses `basic`, with the platform's proxy holding a per-session
  secret.
- **Not verifiable from public sources:** that the token is exactly
  `kasm_user:$VNC_PW`, and how the platform generates it. Confirm with the
  Workspaces team.
- **(inference)** The proxy-header mode of `jwt` is a drop-in replacement for
  that header. It would remove the long-lived per-session password, and the
  password's exposure on process command lines, from the design.

### 4.4 `windows` method

- **Login page.** A form in kasmweb (served without authentication, like the
  login page of any web app). It posts to `/api/auth/login` and leads to the
  session cookie (4.5). Not Basic: with Basic the browser would resend the
  Windows password on every request.
- **Validation.**
  - The worker receives the form, then forwards the user name and password to
    the service over the existing parent/worker relationship (a new pipe,
    section 6.4), because the worker has no privileges.
  - The service calls `LogonUserExW(…, LOGON32_LOGON_NETWORK, …)`. A network
    logon is enough to check credentials and get a token [S16]. It does not
    cache credentials or create a desktop session.
  - It then checks group membership with `CheckTokenMembership`.
- **Authorisation by Windows groups**, never "any valid account". The local
  groups are created by the MSI. In a domain they can be nested with domain
  groups.

  | Group | Role |
  |---|---|
  | `KasmVNC Owners` | owner |
  | `KasmVNC Users` | write |
  | `KasmVNC Viewers` | view |

  Members of none of these are refused even when the password is right. A
  wrong password and "not allowed" give the same generic error to the
  browser, while the audit event records the real reason.
- **Lockout.**
  - Failed sign-ins count toward the lockout threshold [S17]. That a failed
    `LogonUser` network logon counts is an **inference**, not documented;
    the PoC should confirm it.
  - Windows 11 22H2 and later enable a lockout policy at setup, and
    Microsoft's baseline recommends 10 attempts [S18]. Microsoft does not
    publish the exact defaults. The laptop, checked with `net accounts`, has
    threshold 10, duration 10 minutes and window 10 minutes.
  - KasmVNC applies its own per-user and per-IP throttle that stays below the
    Windows threshold: by default 3 failures per account per 15 minutes, then
    refuse without calling `LogonUser`. This keeps internet guessing from
    locking real accounts and keeps the Windows counter for console use.
  - The per-IP blacklist must key on the real peer, with `X-Forwarded-For`
    honoured only from `trusted_proxies` (2.3).
- **NTLM versus Kerberos.**
  - With `LOGON32_PROVIDER_DEFAULT`, domain accounts are expected to use
    Kerberos when a DC is reachable, and NTLM otherwise. This is
    **unverified**: no Microsoft page found states it, and it was not tested
    on a domain. `LOGON32_LOGON_NETWORK` does not cache credentials and needs
    no SeTcb [S16].
  - Local accounts always use NTLM/MSV1_0. KasmVNC does not choose, and the
    network never sees NTLM traffic from KasmVNC except to the DC.
- **Microsoft accounts.**
  - The laptop's only account is an MSA. A network logon with MSA
    credentials is **unverified**.
  - No Microsoft source gives the domain string that a provider must
    serialize for an MSA or Entra password.
  - Windows can be set to "only allow Windows Hello sign-in for Microsoft
    accounts", which removes the password option [S36]. On the laptop
    `DevicePasswordLessBuildVersion` is 2, which **(inference)** means that
    option is on.
  - Users who sign in only with Windows Hello (PIN or face) may not know
    their account password at all. For them only `jwt` plus `managed_account` or
  `certificate` avoids a password.
- **MFA.** A Windows password is one factor. To meet "MFA on admin access":
  - require `second_factor: webauthn` for members of `KasmVNC Owners`;
  - recommend `jwt` or `oidc` with IdP MFA for any internet-facing server.

### 4.5 Session layer (shared by every method)

After any successful primary authentication, KasmVNC creates a server-side
session:

- 256 random bits; only its SHA-256 is stored, in worker memory; the lookup
  compares in constant time.
- It holds user, role, method, `sub`/`sid`, created/last-seen, and the SSO
  ticket state.
- The cookie is
  `__Host-kasmvnc_sid=<b64url>; Secure; HttpOnly; SameSite=Strict; Path=/`
  [S34], with no `Domain` attribute.
- Idle timeout `session.idle_timeout_seconds` (default 1800), absolute
  `session.max_lifetime_seconds` (default 28800).
- Sessions die with the worker. The browser then goes back through the login
  page or platform, which is acceptable and avoids persisting session secrets.
- Every HTTP request and WebSocket upgrade then authenticates by the cookie.
  Basic stays available as today when `method: basic`.
- **Origin check (all methods).** The WebSocket upgrade and every `POST`
  require `Origin` to equal the server's own origin or one of
  `allowed_origins`. Any other origin gets 403 and event 2011 with reason
  "origin". Owner API endpoints that change state become `POST`-only. The
  `GET` forms stay only behind `legacy_get_api: true`, default `false` for new
  installs; this is a compatibility decision for you.
- **Logout.** `POST /api/auth/logout` deletes the session and, if SSO is on,
  applies `windows.sso.on_disconnect`.

### 4.6 Carrying identity and role to the RFB connection

Today the role is re-read from kasmpasswd by name. Proposal:

- Introduce `struct kasm_auth_identity { user, role, method, windows_account,
  session_id }`.
- `websocket.c` registers it under the connection's identity key, which is
  already unique (`user@address_sec.usec`):
  - Windows: in `internalsock_win32.c`'s in-process table, replacing the
    plain string.
  - Linux: in an in-process map protected by a mutex. The websocket threads
    run inside Xvnc, so no IPC is needed.
- `VNCSConnectionST` takes the record instead of calling `getPerms()`. For
  `basic`, the record is filled from kasmpasswd exactly as now, so behaviour
  does not change.

## 5. Configuration schema

### 5.1 YAML

Under `security` to sit beside `brute_force_protection`. The SSO part lives in
`windows` because it means nothing on Linux.

```yaml
security:
  authentication:
    # basic | jwt | windows | oidc (phase 3).
    # Unknown values stop the server (fail closed).
    method: basic
    # none | webauthn (phase 4) | windows_password.
    # webauthn may be required for owners only.
    second_factor: none
    second_factor_for: owners            # owners | all
    allowed_origins: []                  # extra origins; the server's own origin is always allowed
    trusted_proxies: []                  # peers whose X-Forwarded-For is honoured; CIDRs, no 0.0.0.0/0
    legacy_get_api: false
    session:
      idle_timeout_seconds: 1800
      max_lifetime_seconds: 28800
    jwt:
      server_id: ""                      # required with jwt; matched against the kasmvnc_server claim
      issuer: ""                         # required
      audience: ""                       # required
      algorithms: [ES256, RS256]         # subset of RS256 PS256 ES256 ES384 EdDSA
      public_keys_file: ""               # PEM or JWKS file; one of this or jwks_url required
      jwks_url: ""                       # https only
      jwks_ca_file: ""
      jwks_refresh_seconds: 3600
      max_clock_skew_seconds: 60         # 0-300
      max_token_lifetime_seconds: 300    # 30-3600
      accept_from: [bootstrap]           # bootstrap | authorization_header
      claims:
        username: preferred_username
        role: kasmvnc_role
        windows_account: kasmvnc_windows_account
    windows:
      # Groups are SIDs or names. Names are resolved at start; event 1052 if one is missing.
      owner_groups: ["KasmVNC Owners"]
      write_groups: ["KasmVNC Users"]
      view_groups: ["KasmVNC Viewers"]
      max_failures_per_account: 3
      failure_window_seconds: 900

windows:
  sso:
    # off | password | managed_account | certificate (phase 5)
    mode: off
    unlock: true              # also unlock a locked session that belongs to the same account
    other_user_signed_in: deny # deny | view_only
    on_disconnect: lock       # lock | logoff | none   (after the last writer leaves)
    on_disconnect_delay_seconds: 60
    managed_account:
      group: "KasmVNC Managed Users"   # only members are ever touched
      password_length: 32
```

**Fail-closed rules.** Each of these is validated in `config.cxx`; event 1002
stops the server until fixed, as for any invalid configuration:

- `jwt` without `issuer`, `audience`, `server_id` or a key source.
- `windows` (method or SSO `password`) with `network.ssl.require_ssl: false`.
- `windows` on Linux.
- SSO `password` with a method other than `windows`.
- SSO `managed_account` or `certificate` with a method that supplies no
  `windows_account` claim.
- An algorithm outside the allowed set.
- `trusted_proxies` containing `0.0.0.0/0` or `::/0`.
- SSO configured while the credential provider is not registered: event 1050.
  The server still runs with SSO off, and the users see the normal Windows
  sign-in. This is the only non-fatal case, because it fails towards today's
  behaviour, not towards weaker security.

Defaults reproduce today's behaviour: `basic`, SSO `off`. The two new checks
(Origin and `legacy_get_api: false`) are the only behaviour change for
existing installs.

### 5.2 Group Policy (`HKLM\SOFTWARE\Policies\KasmVNC`)

Added to `Policy.cxx`, `KasmVNC.admx` and `policy-coverage.yaml`, locked like
every non-streaming policy:

| Policy | Type | YAML key | Values |
|---|---|---|---|
| AuthenticationMethod | REG_SZ | `security.authentication.method` | `basic`, `jwt`, `windows`, `oidc` |
| SecondFactor | REG_SZ | `security.authentication.second_factor` | `none`, `webauthn` |
| AllowedOrigins | REG_MULTI_SZ | `security.authentication.allowed_origins` | origins |
| TrustedProxies | REG_MULTI_SZ | `security.authentication.trusted_proxies` | addresses or CIDRs |
| JwtIssuer | REG_SZ | `…jwt.issuer` | URL |
| JwtAudience | REG_SZ | `…jwt.audience` | string |
| JwtServerId | REG_SZ | `…jwt.server_id` | string |
| JwtJwksUrl | REG_SZ | `…jwt.jwks_url` | https URL |
| JwtPublicKeysFile | REG_EXPAND_SZ | `…jwt.public_keys_file` | path |
| SessionIdleTimeout | REG_DWORD | `…session.idle_timeout_seconds` | 60-86400 |
| SessionMaxLifetime | REG_DWORD | `…session.max_lifetime_seconds` | 300-604800 |
| WindowsOwnerGroups / WindowsUserGroups / WindowsViewerGroups | REG_MULTI_SZ | `…windows.*_groups` | names or SIDs |
| SsoMode | REG_SZ | `windows.sso.mode` | `off`, `password`, `managed_account`, `certificate` |
| SsoUnlock | REG_DWORD | `windows.sso.unlock` | 0/1 |
| SsoOtherUserSignedIn | REG_SZ | `windows.sso.other_user_signed_in` | `deny`, `view_only` |
| SsoOnDisconnect | REG_SZ | `windows.sso.on_disconnect` | `lock`, `logoff`, `none` |

No secret goes into policy. The JWKS URL and key file path are not secrets;
public keys are public. An OIDC client credential (phase 3) would be a
certificate in `LocalMachine\My` referenced by thumbprint, never a registry
string.

## 6. Single sign-on into Windows

### 6.1 Constraint from the architecture

Only Winlogon creates an interactive console logon session. It does that by
asking credential providers, which LogonUI loads, for a serialized credential
[S1][S3]. A SYSTEM service cannot create a desktop session for a user any
other way that Windows documents. So any SSO design that produces a normal
desktop (Explorer, the user's profile, network credentials for SMB and SSO to
other services) ends in a **credential provider** on the console. The
real choice is **which credential it submits** and **where that credential
comes from**.

### 6.2 Approaches compared

| Approach | What the CP submits | Standalone | Domain-joined | Entra-joined | Infra | Verdict |
|---|---|---|---|---|---|---|
| CP + password from the `windows` method | `KERB_INTERACTIVE_UNLOCK_LOGON` [S2] | yes (local accounts) | yes | password logon of Entra accounts **unverified**. The Entra passwordless experience hides the password tile for the last Windows Hello user ("Other user" still allows one) [S5] | none | **phase 2** |
| CP + KasmVNC-managed local account | `KERB_INTERACTIVE_UNLOCK_LOGON` with a password the service just rotated | yes | yes (local accounts on members) | local accounts only | none | **phase 3**, dedicated accounts only |
| CP + short-lived logon certificate (True SSO / FAS model) | `KERB_CERTIFICATE_LOGON` with the key in a KasmVNC KSP or virtual smart card [S2][S9][S11][S13] | no | yes | **unverified**; Entra CBA for Windows sign-in has its own requirements [S10] | AD, AD CS with an enrollment agent, NTAuth, KDC certs | **phase 5**, domain only |
| Kerberos S4U (`KERB_S4U_LOGON`) | – | – | – | – | – | **no**: the token has no network credentials and no interactive session [S7][S8] |
| Auto-logon (`AutoAdminLogon`) | – | – | – | – | – | **no**: one fixed account for everyone, a stored password (LSA secret at best) [S19], and it signs in at boot before any web user authenticates |
| Automatic Restart Sign-On | – | – | – | – | – | **no**: Windows uses it only after its own restarts [S20] |
| CredSSP / NLA / Remote Credential Guard | – | – | – | – | – | **no**: RDP-client protocols that browsers do not implement [S21][S22] |
| Store each user's password (vault) | – | – | – | – | – | **no**: a reversible password store for every user, and it breaks on every password change |

**Why the managed-account mode must never touch a person's own account.**

- Setting a local account's password administratively (rather than the user
  changing it) loses access to that user's DPAPI-protected data: saved
  credentials, EFS keys and some browser secrets. Microsoft names an
  administrative reset of a local user's password as a way DPAPI master keys
  become stranded [S6].
- KasmVNC therefore only rotates accounts in `KasmVNC Managed Users`, which an
  administrator creates for KasmVNC use, such as kiosk, lab or per-platform
  users.
- The service sets a fresh random password (`NetUserSetInfo` level 1003)
  immediately before each SSO logon and again after logon. The password lives
  only in service memory for those few seconds.
- MSA and domain accounts are never in scope.

### 6.3 Recommended architecture

```
browser ──TLS── worker (SYSTEM, no privileges, console session)
                  │  authenticates the web user (4.x), owns the KasmVNC session
                  │  \\.\pipe\KasmVNC.svc  (worker → service, existing parent/child trust)
                  ▼
               service (LocalSystem, session 0)
                  │  LogonUser check (windows), password rotation (managed_account),
                  │  logon ticket, policy (other user / unlock / sign-out), audit
                  │  \\.\pipe\KasmVNC.cp.<sessionId>  (service → credential provider)
                  ▼
               KasmVNC credential provider (in LogonUI.exe, SYSTEM, console session)
                  │  GetSerialization → KERB_INTERACTIVE_UNLOCK_LOGON
                  ▼
               Winlogon / LSA → user session; the worker follows the input desktop as today
```

```mermaid
sequenceDiagram
    autonumber
    participant B as Browser (kasmweb)
    participant W as Worker (SYSTEM, console session)
    participant S as Service (LocalSystem, session 0)
    participant CP as KasmVNC credential provider (LogonUI)
    participant L as Winlogon / LSA
    B->>W: POST /api/auth/login (user, password) over TLS
    W->>S: CheckCredentials(user, password) [pipe KasmVNC.svc]
    S->>L: LogonUserExW(NETWORK), CheckTokenMembership
    L-->>S: token / failure
    S-->>W: role, SID (password kept encrypted in S memory only)
    W-->>B: 303 + Set-Cookie __Host-kasmvnc_sid
    B->>W: WebSocket upgrade (cookie, Origin checked)
    W->>S: SsoRequest(session id, user SID, desktop state)
    alt console shows sign-in (no session) or is locked by the same SID
        S->>CP: Ticket(nonce) ready [pipe KasmVNC.cp.N]
        CP->>S: Fetch(nonce), pipe client = LogonUI.exe/SYSTEM/session N verified
        S-->>CP: user, domain, password (one use, then wiped)
        CP->>L: auto-submit GetSerialization (CPUS_LOGON or CPUS_UNLOCK_WORKSTATION)
        L-->>CP: ReportResult(status, substatus)
        CP->>S: Result(status)
        S->>S: Event 2051 or 2052, wipe the credential
    else another user is signed in
        S-->>W: deny (event 2054) - the browser shows "in use by another user"
    end
    W-->>B: framebuffer of the user's desktop
```

### 6.4 Behaviour rules

**Identity mapping.**

- `windows`: the account that authenticated is the account that is signed
  in. Mapping is identity.
- `jwt`/`oidc`: the `windows_account` claim names it.
  - With `managed_account`, the claim must name a member of
    `KasmVNC Managed Users`.
  - With `certificate`, the claim must be a UPN in the domain, and the
    certificate template enforces it.
  - The service resolves the name to a SID (`LookupAccountNameW`) and
    compares SIDs from then on, never names.
- Entra-joined machines: Entra users would use `certificate` or a future
  Entra-specific path. **Untested and out of scope for phase 2.**

**Another user is already signed in** (console session has a user who is not
the mapped SID):

- `deny` (default): the web session is refused with a message, plus event
  2054. Nothing on the console changes.
- `view_only`: connect read-only and do not unlock.

Fast user switching to start a second session is deliberately not offered:
the worker follows the console, so switching would take the console away from
the local user (inference from the session-change table).

**Lock and unlock.**

- With `unlock: true`, a locked session whose owner SID matches is unlocked.
  Since Windows 10, unlock normally arrives as `CPUS_LOGON`, but Windows
  still sends `CPUS_UNLOCK_WORKSTATION` in some cases. The provider must
  build `KerbWorkstationUnlockLogon` for the latter [S1][S2].
- Auto-submit uses the documented path: `GetCredentialCount` returns
  `pbAutoLogonWithDefault = TRUE`, then LogonUI calls `GetSerialization`
  immediately. When a ticket arrives, the provider calls
  `ICredentialProviderEvents::CredentialsChanged` [S37].
- With `false`, the user sees the lock screen as today.
- **Unverified** whether Windows 11 still shows third-party providers on the
  lock screen for a session signed in with Windows Hello. The PoC tests it.

**Sign-out and disconnect.**

- When the last write-capable client of an SSO-started session leaves, the
  service waits `on_disconnect_delay_seconds` (so reconnects do not lock),
  then:
  - `lock`: lock the console session. `LockWorkStation` must run on the
    user's interactive desktop. The worker is in that session but runs as
    SYSTEM, and whether the call works from there is **unverified**; the
    fallback is a small helper started in the user's session with the user's
    token (`WTSQueryUserToken`). `WTSDisconnectSession` is not a substitute:
    on the console it disconnects the session rather than showing the lock
    screen (inference).
  - `logoff`: `WTSLogoffSession`.
  - `none`.
- `POST /api/auth/logout` triggers the same action immediately.

**Password change or expiry.**

- A logon that fails with `STATUS_PASSWORD_EXPIRED` or
  `STATUS_PASSWORD_MUST_CHANGE` produces no auto-retry.
- The CP stops auto-submitting and falls back to its normal tile, so Windows
  shows its own change-password UI in the browser, plus event 2052 with the
  status.
- After a change made elsewhere, the old password simply fails the `windows`
  web login. No cached password exists to go stale.
- For `managed_account`, the service owns the password and expiry is
  disabled on those accounts.

**Credential protection.**

- **In transit.** TLS 1.2+ browser to worker (required, 5.1). The worker →
  service and service → CP pipes are local only (`PIPE_REJECT_REMOTE_CLIENTS`).
- **In memory.**
  - The password is held in one buffer, encrypted with
    `CryptProtectMemory(CRYPTPROTECTMEMORY_SAME_PROCESS)` between uses.
  - It is wiped with `SecureZeroMemory` after the CP fetch, after a failed
    logon, or after 60 s, whichever is first. It is never kept for unlocking
    later: unlocking needs a new web login or a new ticket.
  - The worker wipes its copy as soon as the service answers.
- **Never on disk.**
  - No registry values, no files, and no `Credential Manager`.
  - Logs and events never contain passwords, tokens or cookie values; this
    extends the "What is never logged" list in
    [event-log.md](event-log.md). Only `jti`, `sid` and a SHA-256 prefix of
    the session ID appear, for correlation.
  - Crash minidumps: `CrashHandler.cxx` writes
    `MiniDumpWithIndirectlyReferencedMemory`, which includes memory that the
    stacks point to. A password buffer referenced from a stack could land in a
    dump. The service should write the dumps of its credential-handling
    threads without that flag, or use a dump callback to exclude the
    credential buffer. Dumps already sit in the SY/BA-only folder; treat them
    as secrets.

**How the CP and the service authenticate each other.**

- The service creates `\\.\pipe\KasmVNC.cp.<sessionId>` with a DACL that
  allows only `SYSTEM` (no Administrators, no wildcard SIDs), plus
  `PIPE_REJECT_REMOTE_CLIENTS` and `FILE_FLAG_FIRST_PIPE_INSTANCE`, so nobody
  else can squat the name.
- On connect, the service checks the client. Any failure gets event 2055 and
  a disconnect:
  - `GetNamedPipeClientProcessId` gives the PID;
  - its image is `%SystemRoot%\System32\LogonUI.exe` (Microsoft's pages
    say "Logon UI" without naming the executable, so the PoC must confirm
    the host process)
    (`QueryFullProcessImageNameW`);
  - its session is the console session;
  - its token user is `S-1-5-18`.
- The CP checks the server end with `GetNamedPipeServerProcessId`: its image
  is the installed `kasmvncserver.exe` and its token is SYSTEM in session 0.
- **One-time ticket.**
  - The service announces a 128-bit nonce. The CP must echo it to fetch the
    credential.
  - The ticket expires after 30 s and is invalid after one fetch.
  - The ticket is bound to the console session ID and to the input desktop
    being `Winlogon`.
- The worker → service pipe uses the same rules: client image
  `kasmvncserver.exe`, the PID equals the worker PID the service started, and
  the session equals the console session.

**Ctrl+Alt+Del.** If "Do not require Ctrl+Alt+Del" is disabled, LogonUI
shows the SAS screen before any provider [S1] (unverified detail). The
service already sends SAS (`SendSAS`, needs `SoftwareSASGeneration` ≥ 1),
so before the ticket the service sends SAS if the SAS screen is up.

### 6.5 What each SSO mode needs

| Mode | Standalone (Home/Pro) | Domain-joined | Entra-joined | Needs |
|---|---|---|---|---|
| `password` | yes (local accounts; MSA **unverified**, and not when "Windows Hello only" is on [S36]) | yes (**untested here**) | **unverified**; constrained by the passwordless experience [S5] | CP registered; `windows` method; TLS |
| `managed_account` | yes | yes (local accounts) | local accounts (**untested**) | CP; the `KasmVNC Managed Users` group; `jwt`/`oidc` |
| `certificate` | no | yes (**untested**) | **unverified** | AD, AD CS template (Smart Card Logon EKU, UPN SAN), NTAuth, DC/KDC certificates, an enrollment agent certificate held by a KasmVNC enrollment component, ideally the same pattern as True SSO / FAS [S11][S13] |

The laptop can only test `password` (local or MSA) and `managed_account`.
Every domain and Entra conclusion in this document is untested.

## 7. Audit events (new)

Added to `kasmvnc-events.man`. The existing 2010/2011 gain fields. Nothing
secret is logged (4.5, 6.4).

| ID | Channel | Level | Keyword | Event | Fields |
|---|---|---|---|---|---|
| 2010 | Operational | Info | Audit Success | Web login succeeded (**changed**) | Address, User, **Method**, **Role**, **SessionHash** |
| 2011 | Operational | Warning | Audit Failure | Web login failed (**changed**) | Address, User, **Method**, Reason (`password`, `not_in_group`, `throttled`, `jwt_signature`, `jwt_claims:<name>`, `jwt_expired`, `jwt_replay`, `origin`, …) |
| 2012 | Operational | Info | Audit Success | Web session ended | User, SessionHash, Reason (`logout`, `idle`, `max_lifetime`, `revoked`, `worker_restart`) |
| 2013 | Operational | Warning | Audit Failure | Account throttled by KasmVNC | User, Address, Failures, WindowSeconds |
| 2014 | Operational | Info | | Sessions revoked through the API | Actor, Selector, Count |
| 2050 | Operational | Info | | SSO requested | User, WindowsAccountSid, Mode, Scenario (`logon` / `unlock`) |
| 2051 | Operational | Info | Audit Success | SSO succeeded | User, WindowsAccountSid, SessionId, Scenario |
| 2052 | Operational | Warning | Audit Failure | SSO failed | User, WindowsAccountSid, Scenario, NtStatus, SubStatus |
| 2053 | Operational | Info | | Post-disconnect action | WindowsAccountSid, SessionId, Action (`lock` / `logoff`) |
| 2054 | Operational | Warning | | SSO refused: another user signed in, or no mapping | User, Reason |
| 2055 | Operational | Warning | Audit Failure | Pipe client rejected | Pipe, ClientPid, ClientImage, Reason |
| 2056 | Operational | Info | Audit Success | Managed account password rotated | WindowsAccountSid |
| 1050 | Admin | Error | | SSO configured but credential provider missing or wrong version | Expected, Found |
| 1051 | Admin | Warning | | JWKS fetch failed (last good keys kept) | Url, Message, KeysAge |
| 1052 | Admin | Error | | Authentication configuration invalid | Message |

Windows' own Security log already records the resulting logon (4624 with logon
type 2 interactive or 7 unlock, and the process `LogonUI.exe`), but only
where audit policy enables it. Correlate on time, SID and the session ID in
2051. The MSI should not change the machine's audit policy; document the
correlation for SIEM teams instead.

## 8. What the MSI must provision

| Item | Detail | Phase |
|---|---|---|
| Event manifest | Re-register the updated `kasmvnc-events.man` (`wevtutil um` / `im`, as in event-log.md) | 1 |
| ADMX/ADML | The new policies in `policy\` | 1 |
| JWT key material | An empty `%ProgramData%\KasmVNC\jwt-keys` path with the existing SY/BA DACL; no default keys | 1 |
| TLS certificate | Still required. Recommend the pending "certificate by thumbprint from `LocalMachine\My`" follow-up so a CA-issued, non-exportable key can be used | 1–2 |
| Local groups | `KasmVNC Owners`, `KasmVNC Users`, `KasmVNC Viewers` (`NetLocalGroupAdd`), empty. Removed at uninstall only if empty | 2 |
| Credential provider | `KasmVNCCredentialProvider.dll` in `C:\Program Files\KasmVNC` (Authenticode-signed; LogonUI loads it as SYSTEM). COM registration `HKLM\SOFTWARE\Classes\CLSID\{CLSID}\InprocServer32` (ThreadingModel `Apartment`) and `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{CLSID}` [S3]. Registered only when the feature is selected. Uninstall removes both keys **before** deleting the DLL | 2 |
| Credential provider filter | **Not shipped.** Microsoft advises third parties not to use filters to hide system providers. Administrators who want that use the "Exclude credential providers" policy [S4][S38] | – |
| `KasmVNC Managed Users` group | Only if `managed_account` is selected | 3 |
| Enrollment | Nothing in the MSI. `certificate` needs an enrollment agent certificate and template set up by the AD CS admin, as a separate component and procedure | 5 |
| Service account | **None new.** The service stays LocalSystem, because LogonUser, NetUserSetInfo and the pipe checks need it. No static credentials are provisioned anywhere | – |
| Policy not changed | The MSI does not change `SoftwareSASGeneration`, `DisableCAD`, lockout policy or audit policy. It documents them | – |

Recovery and undo: a broken credential provider cannot stop sign-in, because
LogonUI still shows the other providers, and Microsoft advises always
keeping a system provider available for recovery [S1]. If a bad DLL crashes LogonUI, boot to
Safe Mode or WinRE and delete the `Credential Providers\{CLSID}` key. The PoC
procedure in section 11 records this.

## 9. Linux parity

| Change | Shared code | Linux effect |
|---|---|---|
| Session layer, cookie, Origin check, POST-only owner API, `trusted_proxies` | `websocket.c` | Yes. Linux Xvnc gets them. The Origin check and `legacy_get_api: false` change behaviour for Linux users of the GET API and must be in the release notes. The Perl `vncserver` and `vncserver-native` need the YAML keys |
| `jwt` (and later `oidc`) | `websocket.c` plus new `common/network/jwt.{c,h}` (OpenSSL + cJSON) | Yes, identical. Workspaces on Linux could adopt it |
| Identity record to RFB (4.6) | `websockify.c`, `VNCSConnectionST`, `internalsock_win32.c` | Yes. Replaces the abstract-socket-name parsing with an in-process map |
| `windows` method | service and worker on Windows | No. Linux refuses the value. A `pam` method using `common/rfb/pam.c` could follow, if wanted |
| SSO / credential provider | Windows only | No equivalent needed: a Linux Xvnc session already runs as its Unix user, with no console logon screen |
| Audit fields | `audit.h` | Linux has no Event Log sink today. The fields are added to the record, so a future syslog/journald sink gets them |
| Unit tests | `kasmvnc-unit-tests` | `jwt` and the session layer get unit tests there, run in `builder/test-unit` (Linux) and the Windows CI build |

## 10. Untested and unverified

- Everything for domain-joined and Entra-joined machines: the laptop is a
  Windows Home workgroup machine.
- MSA password logon through `LogonUser` and through a CP serialization (the
  domain string Windows expects for an MSA).
- Whether the lock screen of a Windows Hello session accepts a third-party
  provider's unlock.
- `LockWorkStation` from the SYSTEM worker in the user's session.
- That the CP is loaded in `virtual_display` mode (it should be, because
  LogonUI runs on the console session whatever the display; inference).
- The three code weaknesses in 2.3 (not exploited, inferred from code).
- Every product behaviour attributed to Omnissa, Citrix or Workspaces is
  taken from their public documentation and was not tested.

## 11. Proof of concept (proposed, not run)

The one unknown that blocks phase 2 is whether a KasmVNC credential provider
can, on this hardware and Windows build, in `virtual_display` mode:

- be loaded by LogonUI;
- connect to a SYSTEM pipe and pass the client checks;
- auto-submit a logon from the sign-in screen;
- auto-submit an unlock from the lock screen.

The PoC would use a **throw-away local test account** with a random password
that the PoC generates and never prints, so your real password is never
involved. That is also the only workable choice on this laptop: its one real
account is a Microsoft account that appears to be set to Windows Hello-only
sign-in (section 4.4), so it has no password tile to automate.

It is a security-relevant change and **needs your approval first**. Steps on
192.168.8.111:

1. `net user kasmsso-test <random> /add`, done by a script that generates and
   holds the password in memory only, then passes it over the pipe.
2. Copy `KasmVNCCredentialProviderPoC.dll` to `C:\Program Files\KasmVNC\poc\`.
   Register its CLSID and the `Credential Providers\{CLSID}` key.
3. Sign out, trigger a ticket, and watch the browser. Then lock and trigger an
   unlock.

Undo:

1. Delete `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\{CLSID}`.
2. Delete `HKLM\SOFTWARE\Classes\CLSID\{CLSID}`.
3. Delete the `poc` folder.
4. `net user kasmsso-test /delete`, then delete its profile folder.

If LogonUI fails, boot to Safe Mode (by default it loads only inbox
providers) and do step 1 (unverified for Safe Mode).

Before any of that, take a system image, given the 12-11 boot failure.

## 12. Phased plan

| Phase | Scope | Exit criteria |
|---|---|---|
| 0 | Fix the three weaknesses in 2.3 (Origin check, `trusted_proxies`, POST-only owner API behind `legacy_get_api`) | Unit tests; the Linux spec suite; Workspaces compatibility confirmed |
| 1 | Session layer, `jwt` (bootstrap + header), identity record to RFB, events 2010–2014, 1051–1052, policies, Linux parity | Unit tests for every validation rule, including the `alg` confusion, `none`, wrong `typ`, expired, skew, replay and wrong `server_id` cases; a Workspaces-style test issuer in the functional tests |
| 2 | `windows` method, login page, groups, throttle; the credential provider with SSO `password` (logon + unlock), pipes, events 2050–2055, 1050; MSI pieces | The PoC passed; laptop tests for logon, unlock, other user, disconnect lock, expired password; a domain lab test before release |
| 3 | `managed_account`; `oidc` | An Entra or Keycloak test tenant |
| 4 | WebAuthn second factor | Required for owners when enabled |
| 5 | `certificate` SSO (enrollment component, KSP or virtual smart card) | Domain lab with AD CS; review against the True SSO / FAS designs |

## 13. Open questions for you

1. **Default posture change.** May phase 0 turn on the Origin check and turn
   off the GET forms of the owner API by default, on Linux as well? This
   affects any integration that calls `/api/create_user` by GET. Workspaces
   is the one to check.
2. **Workspaces.** Should `jwt` be designed with the Workspaces team as its
   first issuer? Who owns the claim names and the `server_id` binding?
3. **Order.** `jwt` first (platform use), or `windows` plus the credential
   provider first (standalone use, which is where the double login hurts)?
   This document recommends `jwt` first because it is shared and lower risk.
4. **Other user signed in.** Is `deny` the right default, or should
   owners be able to take over?
5. **On disconnect.** Is `lock` after 60 s the right default for
   SSO-started sessions?
6. **MSA and Windows Hello users.** These users may have no usable password.
   Is it acceptable that they get SSO only through `jwt` plus
   `managed_account` (in practice a separate account), or `certificate` on
   domains?
7. **PoC.** Approve the credential provider PoC on the laptop (section 11),
   which creates a test local account and registers a credential provider?
8. **Legal and compliance.** These go to Kasm legal/compliance, not to
   engineering:
   - whether remote browser access to a Windows client OS by users other
     than the licensed user needs particular Microsoft licensing;
   - whether handling Windows passwords in KasmVNC (the `windows` method)
     creates obligations in customer contracts or certifications.

## Sources

Sources are filled in from primary documentation. Retrieved 2026-12-11.

| | Source |
|---|---|
| S1 | Credential providers in Windows. https://learn.microsoft.com/en-us/windows/win32/secauthn/credential-providers-in-windows |
| S2 | KERB_INTERACTIVE_UNLOCK_LOGON. https://learn.microsoft.com/en-us/windows/win32/api/ntsecapi/ns-ntsecapi-kerb_interactive_unlock_logon ; CREDENTIAL_PROVIDER_USAGE_SCENARIO. https://learn.microsoft.com/en-us/windows/win32/api/credentialprovider/ne-credentialprovider-credential_provider_usage_scenario |
| S3 | Registration: no single Microsoft reference page found. Evidence is the Windows-classic-samples CredentialProvider sample (`Register.reg`), https://github.com/microsoft/Windows-classic-samples/tree/main/Samples/CredentialProvider , and https://learn.microsoft.com/en-us/samples/microsoft/windows-classic-samples/credential-provider |
| S4 | ICredentialProviderFilter. https://learn.microsoft.com/en-us/windows/win32/api/credentialprovider/nn-credentialprovider-icredentialproviderfilter |
| S5 | Windows passwordless experience. https://learn.microsoft.com/en-us/windows/security/identity-protection/passwordless-experience/ |
| S6 | CryptUpdateProtectedState (DPAPI). https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptupdateprotectedstate ; DPAPI backup keys on domain controllers. https://learn.microsoft.com/en-us/windows/win32/seccng/cng-dpapi-backup-keys-on-ad-domain-controllers |
| S7 | KERB_S4U_LOGON. https://learn.microsoft.com/en-us/windows/win32/api/ntsecapi/ns-ntsecapi-kerb_s4u_logon ; LsaLogonUser. https://learn.microsoft.com/en-us/windows/win32/api/ntsecapi/nf-ntsecapi-lsalogonuser |
| S8 | Task Scheduler security contexts (S4U has no network access). https://learn.microsoft.com/en-us/windows/win32/TaskSchd/security-contexts-for-running-tasks |
| S9 | KERB_CERTIFICATE_LOGON. https://learn.microsoft.com/en-us/windows/win32/api/ntsecapi/ns-ntsecapi-kerb_certificate_logon ; smart card logon with third-party CAs (NTAuth, KDC certificate, EKU, UPN SAN). https://learn.microsoft.com/en-us/troubleshoot/windows-server/certificates-and-public-key-infrastructure-pki/enabling-smart-card-logon-third-party-certification-authorities |
| S10 | Entra certificate-based authentication for Windows smart card sign-in. https://learn.microsoft.com/en-us/entra/identity/authentication/concept-certificate-based-authentication-smartcard |
| S11 | Omnissa Horizon True SSO. https://docs.omnissa.com/HorizonOverviewDeployment/UsingSingleSign-OnforLoggingIn ; https://docs.omnissa.com/Horizon-Administration-V2312/SettingUpTrueSSO |
| S13 | Citrix Federated Authentication Service architectures. https://docs.citrix.com/en-us/federated-authentication-service/current-release/deployment-architectures |
| S16 | LogonUserA. https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-logonusera |
| S17 | Account lockout threshold. https://learn.microsoft.com/en-us/previous-versions/windows/it-pro/windows-10/security/threat-protection/security-policy-settings/account-lockout-threshold |
| S18 | KB5020282, account lockout for local administrators. https://support.microsoft.com/en-us/topic/kb5020282-account-lockout-available-for-local-administrators-bce45c4d-f28d-43ad-b6fe-70156cb2dc00 |
| S19 | Turn on automatic logon. https://learn.microsoft.com/en-us/troubleshoot/windows-server/user-profiles-and-logon/turn-on-automatic-logon ; Protecting the automatic logon password. https://learn.microsoft.com/en-us/windows/win32/secauthn/protecting-the-automatic-logon-password ; Sysinternals Autologon. https://learn.microsoft.com/en-us/sysinternals/downloads/autologon |
| S20 | Winlogon Automatic Restart Sign-On. https://learn.microsoft.com/en-us/windows-server/identity/ad-ds/manage/component-updates/winlogon-automatic-restart-sign-on--arso- |
| S21 | MS-CSSP (CredSSP). https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-cssp/ ; MS-RDPBCGR. https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpbcgr/8e11581d-094f-461a-9fde-ba51af90cf8b |
| S22 | Remote Credential Guard. https://learn.microsoft.com/en-us/windows/security/identity-protection/remote-credential-guard |
| S23 | RFC 4559 (Negotiate over HTTP). https://www.rfc-editor.org/rfc/rfc4559 ; SPN checklist (archived). https://learn.microsoft.com/en-us/archive/blogs/webtopics/service-principal-name-spn-checklist-for-kerberos-authentication-with-iis-7-07-5 |
| S24 | Chromium HTTP authentication. https://www.chromium.org/developers/design-documents/http-authentication/ |
| S25 | Edge AuthServerAllowlist. https://learn.microsoft.com/en-au/deployedge/microsoft-edge-browser-policies/authserverallowlist ; Firefox Authentication policy. https://firefox-admin-docs.mozilla.org/reference/policies/authentication/ |
| S30 | RFC 8725, JWT Best Current Practices. https://www.rfc-editor.org/rfc/rfc8725 ; RFC 9068 (validation order, explicit typ). https://www.rfc-editor.org/rfc/rfc9068 |
| S31 | RFC 7519, JSON Web Token. https://www.rfc-editor.org/rfc/rfc7519 |
| S32 | RFC 7517, JSON Web Key. https://www.rfc-editor.org/rfc/rfc7517 |
| S33 | OpenID Connect Core 1.0, ID token validation §3.1.3.7. https://openid.net/specs/openid-connect-core-1_0.html |
| S34 | draft-ietf-httpbis-rfc6265bis (still a draft; `__Host-` prefix, SameSite). https://datatracker.ietf.org/doc/draft-ietf-httpbis-rfc6265bis/ |
| S35 | WebAuthn Level 3 (origin and RP ID checks). https://www.w3.org/TR/webauthn-3/ ; FIDO2 key sign-in to Windows needs Entra or hybrid join. https://learn.microsoft.com/en-us/entra/identity/authentication/howto-authentication-passwordless-security-key-windows |
| S36 | Microsoft Support: Windows Hello-only sign-in for Microsoft accounts. https://support.microsoft.com/en-us/topic/585a71d7-2295-4878-aeac-a014984df856 |
| S37 | ICredentialProvider::GetCredentialCount. https://learn.microsoft.com/en-us/windows/win32/api/credentialprovider/nf-credentialprovider-icredentialprovider-getcredentialcount |
| S38 | Policy CSP ADMX_CredentialProviders (exclude providers). https://learn.microsoft.com/en-us/windows/client-management/mdm/policy-csp-admx-credentialproviders |
| S39 | Entra join is not available on Home editions. https://learn.microsoft.com/en-us/entra/identity/devices/concept-directory-join |
| S40 | kasmtech/workspaces-core-images `vnc_startup.sh`. https://github.com/kasmtech/workspaces-core-images/blob/develop/src/common/startup_scripts/vnc_startup.sh |
| S41 | Kasm docs, advanced connection troubleshooting. https://docs.kasm.com/docs/how-to/workspaces-sessions/container-workspace/advanced-connection-troubleshooting/index.html |

The research found no Microsoft source for three things, so they are
unverified here:

- the domain string for serializing an MSA or Entra password;
- that third-party credential providers work on Home editions;
- that a failed `LogonUser` increments the lockout counter.

AD domain join on Home is not supported according to community answers only.
Entra join is documented as unavailable on Home [S39], so the laptop cannot
test Entra scenarios at all.
