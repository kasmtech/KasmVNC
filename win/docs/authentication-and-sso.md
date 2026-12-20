# Authentication and Windows single sign-on (design proposal)

Status: **proposal, partly implemented**. Written 2026-12-11 for FOUND-24 on
`feature/FOUND-24_windows_support` (base `afe06d38`). Implemented on
`claude/win-auth-sso`: the `jwt` method, phase 1
([section 4.3](#43-jwt-implemented-phase-1)), and `POST`-only account
endpoints ([section 4.5](#45-session-layer-shared-by-every-method)). The rest
of sections 4 to 10 does not exist in the code yet. Claims about Windows APIs and other products cite a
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
   default, today's behaviour), `jwt` and `windows`. A server-side session
   layer for all methods remains a later option. Origin checks and HTTP
   header hardening stay with the front-end proxy (your decision).
2. **Done (phase 1):** `jwt`, in shared code, so Linux Xvnc has it too. Only
   the websocket and the `/api/` handlers need a token. Two workflows: the
   client connects with a token from an issuer such as Kasm Workspaces, or
   the bundled page shows a login form and KasmVNC issues the token itself.
   Asymmetric algorithms only; `iss`, `aud`, `exp` and `sub` required; keys
   from a PEM/JWKS file or a JWKS URL.

   *What a JWKS URL is:* an HTTPS address where an issuer publishes its
   current **public** signing keys as a JSON Web Key Set (RFC 7517 [S32]),
   conventionally `https://<issuer>/.well-known/jwks.json`. Each key has an
   id (`kid`) that the issuer puts in every token's header, so a verifier
   fetches the set, picks the key by `kid` and checks the signature. The
   issuer can rotate keys by publishing the new one beside the old, with no
   change on each KasmVNC server. For Workspaces this means one new,
   unauthenticated endpoint on the Workspaces API that returns the public
   half of the key it signs KasmVNC tokens with. Only public keys are
   published; the private key never leaves Workspaces.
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
| IP blacklist | `Blacklist.cxx`, `bl_addFailure` | `security.brute_force_protection.blacklist_threshold` 5, `blacklist_timeout` 10 s. Per IP, keyed on `X-Forwarded-For` if present (see below). Counts guesses only: a wrong password, a malformed `Authorization` header or a token that does not verify, on any endpoint. A request with no credentials at all (no `Authorization` header, no token) is challenged but is not a strike. |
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

### 4.3 JWT (implemented, phase 1)

**Status: implemented** on `claude/win-auth-sso` in shared code, so Linux Xvnc
and the Windows server both have it. This replaces the earlier proposal
(bootstrap POST, server cookie, `typ`, `server_id`), following your review on
2026-12-11:

- In a Kasm Workspaces deployment, NGINX authenticates every proxied request
  by its JWT. Header hardening (Origin, CSP and the like) is the
  implementer's job at the front-end proxy, as in the Workspaces hardening
  guide. KasmVNC therefore adds **no Origin check**.
- Only the websocket and the `/api/` handlers need a token. The web client's
  static files need none, so the login page can load.
- KasmVNC can **issue** tokens itself (when it has a signing key), **verify**
  tokens from another issuer such as Workspaces, or both.
- Workspaces integration details come later. Phase 1 supports a key file and
  a JWKS URL, and the claim profile can be adjusted afterwards.

**Two workflows.**

1. **Issuer-provided token (Workspaces).** The client connects to the
   websocket with a token produced by the issuer. Accepted from:
   - `Authorization: Bearer <token>` on the upgrade request, which a proxy
     such as NGINX can inject or a non-browser client can send;
   - a `Sec-WebSocket-Protocol` entry `kasmvnc.jwt.<token>`, for browsers,
     because the WebSocket API cannot set headers. kasmweb offers
     `["binary", "kasmvnc.jwt.<token>"]`; the server always answers with a
     non-token entry (`binary`), so the token is never echoed;
   - for the bundled web client, the issuer opens the page as
     `…/index.html#jwt=<token>`. The fragment is never sent to a server (no
     access logs); kasmweb removes it from the address bar and keeps the token
     in `sessionStorage` for the tab.

   Tokens in a query string are not accepted.
2. **KasmVNC login page.** With `jwt.signing_key_file` set, kasmweb asks
   `GET /api/auth/info` (no credentials needed), shows a sign-in form, and
   posts `{"username", "password"}` as `application/json` to
   `POST /api/auth/login`. KasmVNC checks the user against
   `kasm_password_file` and answers
   `{"token", "token_type": "Bearer", "expires_in"}` with
   `Cache-Control: no-store`. The client then connects to the websocket with
   that token (workflow 1). JSON only, so a cross-site form cannot post it
   without a CORS preflight. Failures count toward the brute-force blacklist
   and are audited. An unknown user costs a password hash too, so timing does
   not reveal user names.

**Token check.** A browser is not told why a websocket failed to open. So
when a connection fails before it opens, kasmweb sends its token again, as
`Authorization: Bearer`, to `GET /api/auth/info`. In jwt mode the answer then
also carries `"token": "ok"` or `"token": "refused"`. For a refused token (a
Log out revoked it, or it expired), kasmweb forgets the token. It shows the
login form, or, for a token handed over by an issuer, asks the user to open
the session again from the issuer. The check is neither audited nor counted
toward the blacklist: the websocket refusal before it already was, and only
the holder of a token can ask about it.

**Owner API.** `/api/*` (other than `/api/auth/*`) needs
`Authorization: Bearer` with a token carrying owner permission (`o`).
Subprotocol tokens are not accepted there.

**Verification** (`common/network/JwtCore.cxx`; any failure gives 401
`WWW-Authenticate: Bearer`, an audit record with the reason and, when a
token was sent, a blacklist failure):

- **Algorithms:** RS256/384/512, PS256/384/512, ES256/384/512 and EdDSA
  (Ed25519) only. `none` and every `HS*` are refused before any key is
  tried, so a public key can never become an HMAC secret [S30]. The key type
  and size must suit `alg` (RSA at least 2048 bits; ES256 needs P-256, and so
  on). A JWKS key's own `alg`, `use` and `key_ops` are honoured. A token with
  `crit` is refused.
- **Keys select by `kid`.** Keys without a `kid` are tried as well.
- **Issuer binding.** Every key is bound to one issuer: keys from
  `public_key_file` and `jwks_url` to `jwt.issuer`, KasmVNC's own signing key
  to the reserved issuer `kasmvnc`. So the external issuer cannot mint
  KasmVNC's login tokens, and KasmVNC's key cannot speak for the external
  issuer.
- **Claims:**
  - `iss` must equal the issuer of the key that verified the signature.
  - `aud` (string or array) must contain `jwt.audience` (default `kasmvnc`).
  - `exp` is required; `nbf` and `iat`, if present, must not be in the
    future. All allow `clock_skew_seconds` (default 60, maximum 300).
  - `sub` is required: 1–64 characters of `A-Z a-z 0-9 . _ - @ + \`. It
    becomes the session user name. With `identity_source: os` on Windows,
    an outside issuer's `sub` that names a user account becomes that
    account's canonical name (see below).
  - `kasmvnc_perms`: `r`, `w`, `o` as in kasmvncpasswd (owner and write imply
    read). Without it, `jwt.default_permissions` applies (default `rw`; empty
    refuses such tokens).
- **Strict encoding:** base64url without padding, canonical trailing bits;
  duplicate JSON members refused; 8 KiB maximum.
- **Keys:**
  - `public_key_file`: PEM public keys or certificates, or a JWK Set.
  - `jwks_url`: https only, verified against the system roots or
    `jwks_ca_file`. Fetched at start in the background and every 15 minutes,
    and again (at most once a minute) when a token names an unknown key. The
    last good set is kept when a fetch fails [S32].
  - Both may be set.
- **Fail closed at start:** an unknown method, `jwt` without any key source,
  `public_key_file`/`jwks_url` without `issuer`, `issuer` without keys, the
  reserved issuer `kasmvnc`, a signing key readable by group or others
  (Linux), an unusable key file or a non-https JWKS URL all stop the server.

**Permissions to the RFB connection.** `websockify.c` registers the token's
permissions under the internal connection name (`user@address_sec.usec`);
`VNCSConnectionST` takes them when the connection arrives and keeps them for
its lifetime. Token users need not exist in `kasm_password_file`. In `jwt`
mode a connection without a token gets no rights.

**Lifetime.** An open websocket is not cut off at `exp`, exactly as with
Basic today. Reconnects use the stored token while it is valid; after that
kasmweb shows the login form again, or (without a login endpoint) tells the
user to reopen the session from the issuer. Issued tokens last
`token_lifetime_seconds` (default 3600).

**Logout (implemented).** The web client's **Log out** button (it replaces
noVNC's Disconnect) ends the web login. Before, a page reload signed
straight back in: from the token in `sessionStorage`, or from the Basic
credentials the browser keeps. Log out now:

1. disconnects the RFB connection;
2. sends `POST /api/auth/logout` (`application/json`, POST only, like the
   other account APIs);
3. removes the token from `sessionStorage`;
4. with Basic, replaces the browser's saved credentials (below).

The page then shows the login form (`jwt` with a login endpoint), or a
"logged out" status. A page reload asks for credentials again.

Server side (`auth_logout` in `websocket.c`, `LogoutRegistry` in
`JwtCore.cxx`, the same code on Linux and Windows):

- **`jwt`:** the request needs the token as `Authorization: Bearer`. The
  token is **revoked** until `exp` + `clock_skew_seconds`, so a copy of it
  stops working too. `kasm_jwt_verify` then refuses it with "token revoked
  by logout", for the websocket and the owner API alike. The revocation
  list is keyed by a **token id**: SHA-256 of issuer and `jti`, or of the
  whole token when it has no `jti`. Tokens are never stored. A second
  logout with the same token answers 200 and does not count as a failure.
  A missing or invalid token gets 401 and an audit record; an invalid one
  is also a blacklist strike, like any other API call.
- **Connections close.** Every websocket proxy records a logout generation
  before its credentials are checked, and checks it once a second (the
  `select` timeout in `do_proxy`). This costs one atomic read while nobody
  logs out. A proxy whose token was revoked closes, and with it the RFB
  connection. On **Disconnect**, other tokens of the same user stay open:
  one browser's login ends, not every login of the user.
- **Log out** (`{"desktop": true}`) ends every login of the user
  (`kasm_web_logout_user`, `LogoutRegistry::endUserSessions`): every
  websocket that user name opened before it closes, whether a token or
  Basic authenticated it, and `kasm_jwt_verify` refuses the user's tokens
  whose `iat` is at or before the logout. The entry is kept while such a
  token could still be accepted: this server's `token_lifetime_seconds`, or
  the presented token's `exp` when later, plus `clock_skew_seconds`. A
  token without `iat` cannot be told from a later login, so it is not
  refused; its websockets still close. At most 4096 user logouts are kept
  (the oldest goes first).
- **The browsers are told.** A websocket closed by a logout gets close
  code **4001** ("logged out"), also when the server ended the connection
  first. The web client then forgets that browser's credentials (token,
  or Basic replacement), does not reconnect even if the server asked it to,
  and shows "You were logged out from another browser or tab". Without
  this, the other browser kept its token, and Connect signed straight back
  in.
- **Asked to reconnect.** When the Windows console moves, the worker
  stops and the service starts one in the new session; every websocket then
  closes with code **4002** ("reconnect") and the web client connects again
  by itself. The RFB disconnect notice (reconnect flag) says the same, but
  it was lost when the worker closed a connection whose latest client
  messages it had not read yet: that resets the internal connection to the
  websocket proxy, which drops the notice. The close frame does not travel
  on that connection. A logout (4001) wins over it.
- **Logouts survive a worker restart (Windows service).** Log out signs
  Windows out, the console moves, and the service starts a new worker. The
  revocations used to live only in the worker's memory, so the new worker
  accepted the revoked tokens again. The service worker now keeps them in
  `%ProgramData%\KasmVNC\web-logouts.state` (SYSTEM and Administrators
  only, like the rest of that folder; token ids and user names, never
  tokens) and restores them at start-up. Xvnc on Linux does the same in
  `~/.vnc/web-logouts.<display>.state` (mode 0600, one file per display), so
  a token revoked before an Xvnc restart stays refused.
- **Bounded.** At most 16384 revoked tokens are kept. Expired entries go
  first, then the entry that expires soonest (the server logs an error when
  that happens). Only holders of valid tokens can add entries, and with a
  1-hour lifetime this is far more than one server sees.
- **`identity_source: os`:** the user's entries in the Basic credential
  cache are dropped, matched by the canonical name (`HOST\alice`) as well
  as the typed one.
- **Basic:** the server **cannot revoke a password**: the browser keeps it
  and sends it with every request, and requests do not say which browser
  sent them. So Disconnect closes nothing on the server (the web client
  has already closed its own connection; the user's other browsers stay
  connected), and only Log out closes the user's websockets. Both drop the
  OS cache entry. Then the web client replaces the browser's credentials:
  - Scripts cannot clear the browser's credential cache. A request that
    succeeds with other credentials replaces them, though (Chromium's and
    Firefox's caches hold one set of credentials per realm).
  - kasmweb sends `XMLHttpRequest GET api/auth/logout` with user `logout`
    and an empty password. The server answers the real credentials there
    with a Basic challenge, and the empty password with 200. The browser
    then keeps `logout:` for the realm.
  - On the next page load the server challenges `logout:` (401
    `WWW-Authenticate: Basic`), so the browser shows its login prompt.
  - **An empty Basic password is never a login.** It counts as no blacklist
    failure and writes no audit record, and the OS is not asked.
  - Chromium first sends that request without credentials. Such a request
    gets the challenge without a blacklist strike, as does every request
    without credentials. Strikes are never reset, so otherwise every logout
    would move the user's own address closer to the blacklist.
- **No web authentication** (`disableBasicAuth`, not `jwt`): 404. There is
  no login to end.
- Audited as event 2012 (Web logout: Address, User, Ended = `token` or
  `basic login` for Disconnect, `all connections` for Log out; see
  `win/docs/event-log.md`).

Verified with the unit tests (`websocket_auth_test`, `jwt_test`,
`identity_test`, `webauth.test.js`). The Basic replacement was checked in
headless Chromium and Firefox (Playwright 1.51) against a mock server with
the same Basic rules (see the commit message). Not yet tried on the laptop.

**Not in phase 1** (from the earlier proposal): a server-side session cookie,
single-use `jti`, a `server_id` binding, revocation by an administrator (only
logout revokes, see above), and the `typ` check. Workspaces tokens decide
whether these are needed.

**How this compares with Workspaces on Linux today.**

- The public session images' `vnc_startup.sh` writes `kasm_user` (`-wo`,
  write and owner) and `kasm_viewer` (`-r`) into `~/.kasmpasswd` from
  `$VNC_PW` [S40].
- Kasm's troubleshooting documentation says the last NGINX in the path
  injects an `Authorization` header that the client never sees, and that
  KasmVNC then logs "BasicAuth matched" [S41].
- The Bearer-header form of `jwt` can replace that header, and removes the
  long-lived per-session password from the design. The claim names
  (`kasmvnc_perms`) and the issuer/audience values are to be agreed with the
  Workspaces team.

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
- **Origin check and HTTP header hardening: left to the implementer
  (decided 2026-12-11).** KasmVNC does not check `Origin`. In Kasm
  Workspaces the NGINX front end authenticates every proxied request by its
  JWT and is hardened per the Workspaces hardening guide to the deployment's
  domain. Operators who expose KasmVNC directly set the header policy at
  their own proxy. The `jwt` method needs no cookie, so it has no
  cross-site-request exposure of its own: a token is only sent by script.
- **Owner API over GET (done).** `create_user`, `remove_user` and
  `update_user` now answer 405 (`Allow: POST`) to `GET`, in every method;
  the `POST` forms are unchanged. `clear_clipboard` and `send_full_frame`
  gained a `POST` form but **still accept `GET`**, because they change no
  account data and existing Workspaces callers may use `GET`. Decided
  2026-12-11: keep `GET` for these two for now.
- **Logout.** `POST /api/auth/logout` exists now, without the session layer
  (4.3, "Logout"). It revokes the presented token, closes that login's
  connections, and with Basic closes the user's connections and has the
  client replace the browser's credentials. Once the session layer exists, it
  also deletes the session and, if SSO is on, applies
  `windows.sso.on_disconnect`.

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

### 4.7 Identity source (implemented)

The authentication *method* (`basic`, `jwt`) says how the browser proves who
it is. The *identity source* says who checks a user name and password when
one is typed: a `basic` login, or the `jwt` login page
(`POST /api/auth/login`). Tokens from an external issuer never touch it.

`security.authentication.identity_source` (`-IdentitySource`):

- `kasmpasswd` (default): `KasmPasswordFile`, as before.
- `os`: the operating system. Code: `common/network/OsIdentity.cxx` (OS
  calls), `IdentityCore.cxx` (platform-neutral logic, unit tested),
  `identity.h` (the C API `websocket.c` uses).

**Linux (PAM).**

- PAM service `os.pam_service` (`-IdentityPamService`, default
  `kasmvnc`), loaded at run time with `dlopen("libpam.so.0")`, so the
  portable packages need no libpam at build time. The server refuses to
  start without libpam or without `/etc/pam.d/<service>` (or
  `/usr/lib/pam.d/<service>`): PAM's fallback `other` denies everything on
  some distributions and allows too much on others. The packages do not ship
  the file yet; the admin creates it:

  ```
  # /etc/pam.d/kasmvnc, Debian and Ubuntu
  @include common-auth
  @include common-account

  # /etc/pam.d/kasmvnc, Fedora, RHEL, Oracle
  auth     include system-auth
  account  include system-auth

  # /etc/pam.d/kasmvnc, openSUSE
  auth     include common-auth
  account  include common-account
  ```

  Whatever that stack uses then works: local accounts, SSSD (Active
  Directory, FreeIPA), LDAP, Kerberos.
- **Only the user the server runs as** may sign in, and gets owner
  permissions. No groups. Other names are refused before PAM is asked (an
  unprivileged process cannot check other users' local passwords through
  `unix_chkpwd` anyway, and asking would only feed their lockout counters).
  After PAM, the name PAM reports (`PAM_USER`) must still map to the same UID.
- `pam_authenticate` then `pam_acct_mgmt`, both with
  `PAM_DISALLOW_NULL_AUTHTOK`; `PAM_RHOST` is the client address. No
  `pam_setcred` or session: this checks a password, it does not log in.

**One-time codes (Linux, generic).** The conversation answers the stack's
first prompt with the password and the second with the one-time code,
whatever the module and whether it echoes: `pam_oath`,
`pam_google_authenticator`, SSSD's "First factor / Second factor". A stack
that wants password and code in one prompt (OpenLDAP's `otp` overlay) gets
them typed together into the password field. When the stack asks a second
question and the form sent no code, `POST /api/auth/login` answers
`401 {"error": "otp_required"}` and the login page shows a "One-time code"
field, keeps the password and submits both. A third question (such as a new
password for an expired one) fails the login. `basic` cannot carry a code,
so a stack with a second factor refuses every `basic` login.

**Windows (`LogonUserExW`).**

- `LOGON32_LOGON_NETWORK`: checks the credentials only. No profile, no
  desktop, no cached credentials, no privilege needed. Names: `user` (an
  account in `os.default_domain`), `.\user`, `DOMAIN\user`,
  `user@upn.suffix`.
- `os.default_domain` (`-IdentityDefaultDomain`, Group Policy
  `DefaultDomain`) is the domain of a name typed without one. Empty (the
  default), `.` or `localhost` means this computer's local accounts; set it
  to a NetBIOS or DNS domain name (`CORP`, `corp.example.com`) so domain
  users can type just `alice`. A name with a domain or a UPN is never
  changed. A local account is then still reachable as `.\alice`.
- Permissions from membership in three groups, each a name or a SID
  (SIDs work in every Windows language):

  | Key (parameter) | Default | Permissions |
  |---|---|---|
  | `os.owners_group` (`-IdentityOwnersGroup`) | `S-1-5-32-544` (BUILTIN\Administrators) | view, control, owner |
  | `os.users_group` (`-IdentityUsersGroup`) | `S-1-5-11` (Authenticated Users) | view, control |
  | `os.viewers_group` (`-IdentityViewersGroup`) | empty (nobody) | view |

  The highest role wins; a member of none is refused. An empty value means
  nobody has that role. The groups are resolved at startup; a name that
  does not resolve stops the server.
- A view-only login (a `viewers_group` member here, and equally an `r`
  token or a kasmpasswd user without `w`) only watches. The server drops
  its keyboard, mouse, touch, clipboard, resize and unix relay messages,
  and they do not count as user activity (idle lock, idle timeout). It
  cannot answer a connection prompt, change encoding settings or sign out
  the desktop, and it never takes the session over: where a new connection
  would close the others (`NeverShared` with `DisconnectClients`), a
  view-only one is refused instead while anyone else is connected
  (`common/rfb/ViewOnly.h`).
- Deny-only groups count as membership: UAC filters a local
  administrator's network logon so that Administrators is deny-only, yet
  the account is an administrator.
- The canonical name (`DOMAIN\user`, from the token's SID) is what logs,
  audit records and issued tokens carry. JWT subjects therefore accept `\`.
  A local account whose name contains a space can use `basic` but cannot get
  a login token (subjects allow no spaces).
- An outside issuer's token (`jwt.issuer`) is mapped to the same name once
  its signature checks out: `sub` `user` (in `os.default_domain`, as for a
  password login), `DOMAIN\user` or a UPN becomes `DOMAIN\user` as Windows
  spells it. So a Log out by the password login also ends the token's
  connections and refuses the token, and the prompts, the console owner
  rule and the audit records see one user. A `sub` that is not a user
  account is kept as it is. A token whose account name is not a valid
  subject (longer than 64 characters, or with a space in it) is refused.
  Lookups are remembered for a minute. Tokens KasmVNC issues already carry
  the canonical name. On Linux the subject is kept: only the server's own
  user signs in, under the name it was given.
- No one-time codes: Windows has no generic password-plus-code API.

**Both platforms.**

- With `basic`, every request carries the password. A success is cached for
  5 minutes, keyed by HMAC-SHA256 of user and password under a random
  per-process key (the password is not kept), so a page load costs one OS
  check. A success that needed a one-time code is never cached. A changed
  password still works for up to those 5 minutes.
- Per-user throttle: after 5 failures in 15 minutes a user is refused
  without asking the OS, below the Windows default lockout threshold (10),
  so web guessing cannot lock the account out. "One-time code required"
  counts as a failure (it usually means the password was right, so it would
  otherwise be an unthrottled password oracle); the next success clears
  the count. The per-IP blacklist applies as before, except to
  `otp_required`.
- The permissions reach the RFB connection the same way a token's do, so
  `KasmPasswordFile` is not consulted.
- Group Policy: the new keys are `deferred` in
  `win/admx/policy-coverage.yaml`, with the other authentication keys.

**Verified (2026-12-12).**

- Windows, windows-dev-002, local accounts, service in `virtual_display`
  mode: Basic and the jwt login page; an Administrators member gets owner,
  a Users member view and control; `DOMAIN\user` and `.\user`; wrong
  password and no credentials refused; websocket opens; Event Log audit
  records carry the canonical name and the real refusal reason.
- Linux, Ubuntu 22.04 container, local account through `common-auth`:
  the server's user gets an owner token; a wrong password and another user
  are refused; with `pam_oath` (TOTP) added to the stack, the password
  alone gets `otp_required`, password plus code gets a token, and a
  replayed or wrong code is refused.
- Not verified: domain accounts, SSSD/LDAP stacks, a Windows account in
  none of the role groups, the viewers group, and the login page's code
  field in a browser (its request logic is unit tested).

## 5. Configuration schema

### 5.1 YAML

**Implemented (phase 1).** Keys in `unix/vncserver-native/settings.inc`,
`unix/kasmvnc_defaults.yaml` and the Perl `vncserver`; the matching Xvnc /
`kasmvncserver.exe` parameters are in `common/rfb/ServerCore.cxx`:

```yaml
security:
  authentication:
    method: basic                 # basic | jwt   (-WebAuthMethod)
    jwt:
      # public_key_file: /etc/kasmvnc/jwt-issuer.pem   # PEM keys/certificates or a JWK Set (-JwtPublicKeyFile)
      # jwks_url: https://issuer.example.com/.well-known/jwks.json   (-JwtJwksUrl)
      # jwks_ca_file: /etc/kasmvnc/issuer-ca.pem       # default: system roots (-JwtJwksCaFile)
      # issuer: https://issuer.example.com             # required with a key file or JWKS URL (-JwtIssuer)
      audience: kasmvnc                                # (-JwtAudience)
      clock_skew_seconds: 60                           # 0-300 (-JwtClockSkew)
      default_permissions: rw                          # for tokens without kasmvnc_perms (-JwtDefaultPermissions)
      # signing_key_file: /etc/kasmvnc/jwt-signing.pem # enables POST /api/auth/login (-JwtSigningKeyFile)
      token_lifetime_seconds: 3600                     # 60-86400 (-JwtTokenLifetime)
    identity_source: kasmpasswd                        # kasmpasswd | os (-IdentitySource), see 4.7
    os:
      pam_service: kasmvnc                             # Linux (-IdentityPamService)
      # owners_group: S-1-5-32-544                     # Windows, name or SID (-IdentityOwnersGroup)
      # users_group: S-1-5-11                          # Windows (-IdentityUsersGroup)
      # viewers_group: ""                              # Windows (-IdentityViewersGroup)
      # default_domain: ""                             # Windows, "" = local accounts (-IdentityDefaultDomain)
```

The rest of this section is the full design, kept for later phases; its
`jwt` block is superseded by the keys above.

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
    # none | password (implemented) | managed_account | certificate (phase 5)
    mode: none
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

**Phase 1 status.** No policies yet: the phase 1 `jwt` keys are recorded as
`deferred` in `win/admx/policy-coverage.yaml` until the Workspaces
integration settles them, and `signing_key_file` as `not_applicable` (a
private key path for a per-machine secret). The table below is the plan.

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
| SsoMode | REG_SZ | `windows.sso.mode` | `none`, `password`, `managed_account`, `certificate` |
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

> **As built (section 11.1):** the worker, not the service, hosts the SSO pipe
> to the credential provider. The diagram below is the original design.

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
  - The ticket is bound to the console session ID and is issued only when
    that session has no user or is locked by the same account. Not to the
    input desktop: Windows 11 shows the lock screen on the user's Default
    desktop (found on the laptop, 2026-12-13).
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
| 2012 | Operational | Info | Audit Success | Web logout (**implemented**, 4.3). With the session layer, it may become "Web session ended" | Implemented: Address, User, Ended (`token`, `basic login`, `all connections`). Proposed: SessionHash, Reason (`logout`, `idle`, `max_lifetime`, `revoked`, `worker_restart`) |
| 2013 | Operational | Warning | Audit Failure | Account throttled by KasmVNC | User, Address, Failures, WindowSeconds |
| 2014 | Operational | Info | | Sessions revoked through the API | Actor, Selector, Count |
| 2050 | Operational | Info | | SSO ticket issued (**implemented**) | Address, User, Scenario (`logon` / `unlock`), SessionId |
| 2051 | Operational | Info | Audit Success | SSO ticket handed to the credential provider (**implemented**; Windows itself records whether the logon succeeded, 4624/4625) | Address, User, Scenario, SessionId |
| 2052 | Operational | Warning | | SSO ticket expired unused (**implemented**). The planned "SSO failed" with NtStatus needs a provider-to-worker report, not built | Address, User, Scenario, SessionId |
| 2053 | Operational | Info | | Post-disconnect action | WindowsAccountSid, SessionId, Action (`lock` / `logoff`) |
| 2054 | Operational | Warning | | SSO not attempted: another account signed in, view-only login, errors (**implemented**) | Address, User, Reason |
| 2055 | Operational | Warning | Audit Failure | Pipe client rejected (**implemented**) | Pipe, ClientPid, Reason |
| 2056 | Operational | Info | Audit Success | Managed account password rotated | WindowsAccountSid |
| 2060 | Operational | Warning | Audit Failure | Web user refused: another Windows account owns the session (**implemented**, 11.2) | Address, User, SessionOwner, SessionId |
| 2061 | Operational | Warning | | Connection closed: another account signed in to the session (**implemented**, 11.2) | Address, User, SessionOwner, SessionId |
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
| POST-only `create_user`/`remove_user`/`update_user` (done) | `websocket.c` | Yes. A `GET` to these now gets 405 on Linux too; must be in the release notes |
| Session layer, cookie, `trusted_proxies` (not built) | `websocket.c` | Yes, when built. Origin check dropped: left to the implementer |
| `jwt` phase 1 (done) | `websocket.c`, `common/network/JwtCore.{h,cxx}`, `JwtAuth.cxx`, `jwt.h` (OpenSSL + cJSON) | Yes, identical: same parameters, YAML keys in `vncserver-native` and the Perl `vncserver`. Workspaces on Linux can adopt it |
| Token permissions to RFB (done) | `websockify.c`, `VNCSConnectionST` | Yes. A mutex-protected in-process map keyed by the connection's internal name, on both platforms |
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
  provider's unlock (the PoC used a password-only local account).
- `LockWorkStation` from the SYSTEM worker in the user's session.
- The three code weaknesses in 2.3 (not exploited, inferred from code).
- Every product behaviour attributed to Omnissa, Citrix or Workspaces is
  taken from their public documentation and was not tested.

## 11. Proof of concept (run 2026-12-12)

The code is in [`win/credprov-poc/`](../credprov-poc/README.md). It is outside
the CMake build and throw-away: no Event Log, no policy, no service
integration. A one-shot `kasmsso-poc-server.exe` stands in for the KasmVNC
service: run elevated over SSH, it reads user, domain and password from stdin
and hands them once to the provider in LogonUI. The provider shows a tile only
while a ticket is waiting.

Tested on windows-dev-002 (Windows 11 Home, workgroup, KasmVNC service in
`virtual_display` mode) with the local test account `kasmid-user`. Your
Windows Hello account was not used.

| Test | Result |
|---|---|
| LogonUI loads the statically linked provider from `C:\Program Files\KasmVNC\poc` | Pass |
| Pipe trust checks. Server: client is SYSTEM, `System32\LogonUI.exe`, in the console session. Provider: server image path, elevated | Pass |
| Sign-in from the sign-in screen (after disconnecting the console session) | Pass: about 1 s from the screen appearing to `STATUS_SUCCESS`; desktop started |
| Unlock of a locked kasmid-user session | Pass: about 1 s |
| Reconnect to a disconnected session from a fresh sign-in screen | Pass: Windows reattached the console to the existing session |
| Wrong password in the ticket | `0xC000006D`, session stays locked, no retry loop |
| Kill-switch file present | No ticket collected; works again once the file is removed |
| Valid ticket on the **same** LogonUI after a failed attempt | **Fails**: `GetSerialization` is called but nothing is submitted (no 4624/4625) |

Findings for phase 2:

1. **Windows 11 reports the lock screen as `CPUS_LOGON`**, not
   `CPUS_UNLOCK_WORKSTATION`. `KerbInteractiveLogon` for the session's own
   user unlocks it. The provider must not depend on the scenario to tell a
   lock from a sign-in.
2. **A failed submission blocks that LogonUI instance** until someone
   dismisses the error. That is presumably the "password is incorrect" message;
   it is inferred, because nobody was watching the screen. New tickets are
   ignored meanwhile. Consequences:
   - The service must verify the password first (`LogonUserExW`, which
     `identity_source: os` already does) before issuing a ticket, so a bad
     ticket can only come from a race such as a password change.
   - The provider should report the failure to the service. The service
     recovers by disconnecting the console session, which gives a fresh
     LogonUI (verified above).
3. **A bad ticket counts toward the account lockout threshold**, like a typed
   password.
4. **The provider loads in `virtual_display` mode**, as section 10 inferred.
5. **One ticket per enumeration.** The provider drops a used credential and
   goes back to zero tiles.

Undo (also in the README): run `uninstall-poc.ps1` elevated. It deletes the
`Credential Providers\{E6EA68DB-366A-4B50-9935-AE133F53269A}` and
`Classes\CLSID\{…}` keys and the `poc` folder. If LogonUI still holds the DLL,
the folder is deleted at the next reboot. While the PoC is installed, the file
`C:\ProgramData\KasmVNC\cp-poc-disable` disables it. If LogonUI ever fails,
recover over SSH (sshd is a separate service) or in Safe Mode (inbox providers
only; not tested). A restore point from 01:52 the same day exists. No new one
was created, because Windows allows only one per 24 hours.

### 11.1 Production SSO, first part (implemented 2026-12-12)

**Status:** implemented on `claude/win-auth-sso`, `windows.sso.mode: password`
only. `unlock`, `other_user_signed_in`, `on_disconnect` and
`managed_account` are not built yet; the values below are fixed behaviour.

- **Configuration.** `windows.sso.mode` is `auto`, `none` or `password`
  (`-SsoMode`). `auto` (the default in `kasmvnc_windows.yaml` since
  2026-12-17, see [msi-installer.md](msi-installer.md)) means `password`
  when identity is `os`, TLS is required and the credential provider is
  registered, and `none` otherwise, with a log line saying why. An explicit
  `password` without the registered provider logs event 1050. The disabled value is `none`, not `off`: YAML 1.1 reads `off`
  as a boolean. `password` requires `identity_source: os` and
  `network.ssl.require_ssl: true`; otherwise the worker stops with event 1002.
  The key is Windows-only (`windowsOnlyOptions()`); Group Policy is
  `deferred` in `policy-coverage.yaml`.
- **Where the pipe lives (differs from section 6.3).** The worker
  (`kasmvncserver -ServiceWorker`, SYSTEM with privileges removed, in the
  console session) hosts `\.\pipe\KasmVNC.sso.<session id>`, not the
  service. The worker is the process that just checked the password, so the
  password never crosses a process boundary before the ticket. The pipe exists
  only while a ticket waits (30 s): DACL `D:P(A;;GA;;;SY)`,
  `FILE_FLAG_FIRST_PIPE_INSTANCE`, `PIPE_REJECT_REMOTE_CLIENTS`. The ticket is
  held with `CryptProtectMemory(SAME_PROCESS)`, delivered once and wiped.
- **Trigger.** `OsIdentity` calls a Windows-only hook after a fresh,
  successful `LogonUserExW` check (not a cached one), before it wipes the
  password. The hook decides the scenario from the console session:
  no user signed in → `logon`; the same SID, locked → `unlock`; another
  account → refused (2054); a view-only login → refused (2054); the
  account's own unlocked session → nothing.
- **Mutual checks.** The worker accepts only `System32\LogonUI.exe` running as
  SYSTEM in the same session (else 2055). The provider accepts only
  `kasmvncserver.exe` from its own folder, running as SYSTEM in the same
  session. The provider polls once a second while LogonUI shows it.
- **Provider.** `KasmVNCCredentialProvider.dll`, CLSID
  `{561449E1-928A-4C0A-8C97-EB63773BE1B4}`, static CRT. Register with
  `kasmvncserver.exe -InstallCredentialProvider`, remove with
  `-UninstallCredentialProvider` (deletes the provider key first). Log:
  `%ProgramData%\KasmVNC\logs\credential-provider.log`. Kill switch: create
  `%ProgramData%\KasmVNC\credential-provider-disable`.
- **Events implemented:** 2050, 2051, 2052, 2054, 2055 (section 7). Event
  1050 is not: a missing provider registration logs a warning only.

**Laptop result (windows-dev-002, `kasmid-user`, 04:11).** A browser login
issued the ticket (2050); LogonUI collected it (2051); the provider reported
status 0 and the console reconnected to the user's existing disconnected
session. Unit tests: C++ 281/0 (plain and sanitizers), frontend 254/0.

**Findings.**

1. **LogonUI loads providers only when a sign-in screen starts.** A sign-in
   screen that was already showing when the provider was registered never
   collects the ticket (the first attempt expired, 2052). Registering needs a
   new sign-in screen: switch user, sign out or reboot. The install message
   says so.
2. **The virtual display wedges after an SSO reconnect.** The new worker
   resizes its virtual monitor at startup; the driver does that as remove and
   re-add. That lands about 0.5 s into Windows' session reconnect. Windows
   commits `1 path, 0 active` and never commits a mode again, for any session,
   until a reboot. The desktop then runs very slowly through the GDI fallback.
   **Fixed:** a new worker keeps the monitors as they are and skips
   SetDisplayConfig when the layout already matches. Verified 2026-12-13:
   browser resize to 1764x1124, disconnect, SSO reconnect; the driver got a
   swap chain at once and the desktop was fast.
3. **Windows 11 shows the lock screen on the user's Default desktop.** The
   input desktop is Winlogon only while the password box is up, so the first
   unlock attempt issued no ticket. The worker now decides from the session
   state only. Verified 2026-12-13 02:12: locked `kasmid-user` session, web
   login, 2050 and 2051 `unlock`, provider status 0, session unlocked.

**Still to test:** another user signed in, expired password, a domain
member.

**Undo.** `kasmvncserver.exe -UninstallCredentialProvider`, then set
`windows.sso.mode: none` (or remove the key) and restart the service.

### 11.2 Console session access (implemented 2026-12-13)

**Flaw found in testing.** With `kasmid-user` signed in on the console, a
second browser logged in as `kasmid-admin` and got `kasmid-user`'s live
desktop: both browsers saw and drove the same session. KasmVNC checked that
the web login was a valid Windows account with a KasmVNC role, but never
that it owned the session the server shows. SSO refused to sign
`kasmid-admin` in (2054), but nothing stopped the connection. This is the
"someone else's unlocked session" gap of section 2, made reachable by
`identity_source: os`. Linux has no equivalent: there, OS logins are limited
to the account the server runs as.

**Rule** (`consoleAccessAllowed()` in `ServicePolicy.h`, unit tested), with
`identity_source: os`:

- A worker shows exactly one Windows session. When an account is signed in
  to it, only a web login for that account (compared by SID) is admitted.
  Everyone else is refused, whatever their KasmVNC role (2060). The browser
  shows "Another Windows account is signed in to this computer".
- At the sign-in screen any authenticated login is admitted, to sign in by
  hand or through SSO.
- When someone signs in to the session in place (no existing session to
  reconnect), every connection of another account is closed (2061). The
  worker checks once a second and on each input desktop switch; the switch to
  the user's desktop comes after the sign-in.
- When the owner cannot be determined, nobody is admitted.
- The same account may connect from several browsers, as before.

The check is `SDesktop::authorizeUser()`, called after authentication in
`VNCSConnectionST::queryConnection()`; it allows everything by default, so
Xvnc is unchanged. `VNCServerST::closeClientsIf()` closes authenticated
clients by user.

**Verified on the laptop:** `kasmid-admin` refused while `kasmid-user` was
signed in (2060); both admitted at the sign-in screen; signing in as
`kasmid-admin` in place closed only `kasmid-user`'s connection (2061), and
its reconnect was refused. A sign-in that reconnects an existing session
moves the console, restarts the worker and ends every connection.

With `identity_source: kasmpasswd` (or JWT subjects that are not Windows
accounts) logins are not Windows accounts, and the worker shows whoever is
signed in, as before. Section 11.3 records that this stays.

### 11.3 Concurrent users (decided 2026-12-14)

Every connection has two identities: the **web identity** (the KasmVNC user
and its role: owner, user, viewer) and the **desktop account** (the OS account
whose desktop it sees). KasmVNC shows one desktop today, on both platforms.

**Session settings ignore who connects.** `user_session.session_type`,
`new_session_disconnects_existing_exclusive_session` and
`concurrent_connections_prompt` apply to every additional connection, whether
it is the same KasmVNC user in another browser or a different user. A
different user is prompted, takes over or is refused exactly as the same user
would be. This is intended and stays: there is no separate rule for different
users.

**Behaviour by identity source (current, kept):**

| Identity source | Platform | Different web user | Desktop account |
|---|---|---|---|
| `kasmpasswd` | Linux | Joins the desktop; session settings and its role apply | The Unix account Xvnc runs as |
| `kasmpasswd` | Windows | Joins the desktop; session settings and its role apply | Whoever is signed in to the console session |
| `os` | Linux | Only the Unix account Xvnc runs as can log in (`OsIdentity`) | That account |
| `os` | Windows | Refused while another Windows account is signed in (11.2); admitted at the sign-in screen | The account signed in to the console |

**Disconnect, Log out, idle lock and switch user (implemented 2026-12-14,
Windows with `windows.sso.mode: password`).**

- The web client has **Disconnect**: it ends this browser's web login (its
  token revoked, or the browser's Basic credentials replaced) and closes
  only this browser's connection. The user's other browsers stay connected
  and the desktop keeps running.
- **Log out** is shown only when the server offers it (`desktop_logout` in
  `GET /api/auth/info`): today the Windows service worker with single
  sign-on. A request that names its login (a token the server takes, or
  Basic credentials) gets `desktop_logout` only for a login that may
  control the desktop, so a view-only login (`r` token, a `viewers_group`
  member, a KasmPasswordFile user over Basic) sees Disconnect alone; the
  web client asks again with its token after sign-in. After a confirmation that names the desktop session and warns
  about unsaved work, it ends the web login and posts
  `{"desktop": true}` to `/api/auth/logout`, which ends every web login of
  the user in every browser (each is closed with code 4001 and forgets its
  credentials); the worker signs the account out
  of Windows (`WTSLogoffSession`) if it is the one signed in to the console,
  and the login may control the desktop (not view-only). Event 2062. The
  answer says whether the sign-out happened and why not. The sign-out ends
  the worker, so the worker first waits, up to 2.5 s, for the user's other
  websockets to send that close. A browser that only saw its connection drop
  would reconnect: with Basic its credentials still work, and single sign-on
  would sign Windows straight back in.
- **Idle lock.** When the last web connection to a signed-in, unlocked
  session closes, the worker locks it after 10 s (a page reload reconnects
  in time). Only a session a web connection used is locked, so someone
  working at the PC is left alone. Single sign-on unlocks it at the next web
  login. `LockWorkStation`, or disconnecting the session if Windows refuses
  that. Event 2063.
- **Switch user.** While the owner's session is locked and none of the
  owner's web connections is open, any Windows account may connect, as
  anyone at a locked PC may. A web login of another account that may control
  the desktop asks to switch; once its connection is in, the worker
  disconnects the locked session (its programs keep running) and the console
  moves to a new session, the browser reconnects and single sign-on signs
  the account in. Event 2064. The new session has a new worker, and the
  browser reconnects to it with its login token, never the password: so
  the worker that switched writes the ticket to an anonymous pipe that only
  the service reads, the service keeps it encrypted in memory and passes it
  through another anonymous pipe to the worker it starts next, which offers
  it to LogonUI if nobody is signed in to that session yet
  (`SsoHandoff.h`). Before 2026-12-15 the ticket stayed in the old worker
  and the new sign-in screen waited for a password. Without single sign-on, or while the session is
  unlocked or the owner is connected, other accounts are refused as before
  (11.2).

Linux: the server has no desktop sign-out hook, so the client shows only
Disconnect; there is no idle lock or switch user.

So several KasmVNC users with different roles can share one desktop with
`kasmpasswd`, on both platforms. That covers the training case: the teacher
logs in as an owner, the students as viewers.

With OS logins, identities are OS accounts, and a desktop belongs to its
account. Letting a different OS account join someone else's desktop (for
example students with their own Windows accounts watching the teacher) is
**not supported, by decision**. It needs planning with stakeholders before
any setting is added, so there is no configuration for it.

**Eventual behaviour (not built).** When KasmVNC can host several desktops
(Windows sessions per user; on Linux one Xvnc per Unix user):

- A setting limits the number of concurrent **desktops**, default 1. It
  counts desktops, not connections or web users: any number of web users that
  map to one desktop account share that desktop, so a limit of 1 still allows
  the `kasmpasswd` shared case above.
- A login goes to its own account's desktop if one exists. Otherwise it gets a
  new desktop while the limit allows one, and is refused with "No desktop
  session is available" when it does not.
- The session settings and the prompt apply per desktop; only the users of a
  desktop answer its prompts.
- Whether, and how, one OS account may join another account's desktop is
  decided then (see above).

## 12. Phased plan

| Phase | Scope | Exit criteria |
|---|---|---|
| 0 | **Done:** POST-only account endpoints. Dropped: Origin check (implementer's proxy). Kept: `GET` for `clear_clipboard`/`send_full_frame`. Open: `trusted_proxies` | Unit tests (done); the Linux spec suite; Workspaces compatibility confirmed |
| 1 | **Done (first part):** `jwt` with key file and JWKS URL, both workflows (issuer token; KasmVNC login and issuing), token permissions to RFB, Linux parity. **Later:** Workspaces claim profile, session layer if needed, events 2010–2014 / 1051–1052, policies | Unit tests for every validation rule (done: alg confusion, `none`, `crit`, expiry, skew, issuer binding, audience, subject, permissions, JWKS parsing, handshake and login); Windows build in CI; a Workspaces-style test issuer in the functional tests |
| 2 | `windows` method, login page, groups, throttle; the credential provider with SSO `password` (logon + unlock), pipes, events 2050–2055, 1050; MSI pieces. **Done (first part):** SSO `password` with logon, events 2050-2052, 2054, 2055 (section 11.1) | The PoC passed (done, section 11); laptop tests for logon (done), unlock, other user, disconnect lock, expired password; a domain lab test before release |
| 3 | `managed_account`; `oidc` | An Entra or Keycloak test tenant |
| 4 | WebAuthn second factor | Required for owners when enabled |
| 5 | `certificate` SSO (enrollment component, KSP or virtual smart card) | Domain lab with AD CS; review against the True SSO / FAS designs |

## 13. Open questions for you

1. **Default posture change.** *Answered 2026-12-11:* no Origin check
   (implementer's job); `GET` on the account endpoints is refused (done).
   `/api/clear_clipboard` and `/api/send_full_frame` keep `GET` for now
   (decided 2026-12-11).
2. **Workspaces.** *Answered:* Workspaces is the first external issuer, keys
   from a file or a JWKS URL, integration details in a later phase. Still
   open: the claim names (`kasmvnc_perms`), issuer and audience values, and
   whether Workspaces passes the token by `Authorization` header from NGINX
   or by the `#jwt=` page fragment.
3. **Order.** *Answered:* `jwt` first.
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
