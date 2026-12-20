# KasmVNC Windows Event Log

`kasmvncserver.exe` writes to the Windows Event Log through a manifest-based
provider. File logging (`logs\service.log`, `logs\kasmvncserver.log`) stays as
it is, for verbose and debug output. The Event Log gets the events an
administrator or a SIEM needs.

| | |
|---|---|
| Provider | `KasmVNC`, `{ECAC82DB-5037-4444-921B-C1C30080B361}` |
| Manifest | `kasmvnc-events.man`, next to `kasmvncserver.exe` |
| Message and resource file | `kasmvncserver.exe` |
| Channels | `KasmVNC/Admin` (10 MB) and `KasmVNC/Operational` (50 MB), both enabled, overwrite oldest |
| Event Viewer | Applications and Services Logs > KasmVNC > Admin / Operational |

## Registration

`-InstallService` registers the manifest, and `-UninstallService` unregisters it.
The MSI should run the same two commands from the install folder:

```powershell
wevtutil im "C:\Program Files\KasmVNC\kasmvnc-events.man" /rf:"C:\Program Files\KasmVNC\kasmvncserver.exe" /mf:"C:\Program Files\KasmVNC\kasmvncserver.exe"
```

```powershell
wevtutil um "C:\Program Files\KasmVNC\kasmvnc-events.man"
```

Registration needs an elevated prompt. Register from the final install
folder: the registry records the exe's path, and Event Viewer cannot show
the messages if the exe moves. An interactive server run without a
registered manifest still works. Its events are then dropped, because no
channel exists for them.

## Access

Both channels use the SDDL `O:BAG:SYD:(A;;0xf0007;;;SY)(A;;0x7;;;BA)(A;;0x1;;;S-1-5-32-573)`:

- SYSTEM: full control (the service writes)
- Administrators: read, write, clear
- Event Log Readers (S-1-5-32-573): read. Use this group for collectors such
  as Windows Event Forwarding and SIEM agents rather than an admin account.
- Other users: nothing. Client addresses and web user names stay private.

## Forwarding

Events can leave the host with Windows Event Forwarding or any agent that
reads Event Log channels. A source-initiated WEF subscription query for both
channels:

```xml
<QueryList>
  <Query Id="0">
    <Select Path="KasmVNC/Admin">*</Select>
    <Select Path="KasmVNC/Operational">*</Select>
  </Query>
</QueryList>
```

The collector needs the manifest registered too, or it shows the events
without their message text (the fields are still there). Add the forwarding
account (`NETWORK SERVICE` for WinRM) to Event Log Readers on each source.

Auth events carry the `Audit Success` and `Audit Failure` keywords, so
queries such as `*[System[band(Keywords,4503599627370496)]]` (Audit Failure)
work as they do for the Security log.

## What is never logged

Passwords, the Authorization header, password file contents, clipboard
contents, keystrokes and file contents. Clipboard events record only the
direction, the reason and the size. User names are the web login name the
client sent, which may be wrong for a failed login.

## Event IDs

IDs are stable. New events get new IDs, and an ID is never reused for
something else.

### KasmVNC/Admin

| ID | Level | Event | Fields |
|----|-------|-------|--------|
| 1000 | Information | Service started | SessionMode, Build |
| 1001 | Information | Service stopped | |
| 1002 | Error | Configuration could not be loaded; no server runs until it is fixed | Message |
| 1003 | Information | Group Policy applied | Policies (`Name=value, ...`), LockedParameters |
| 1004 | Error | Group Policy value invalid; no server runs until it is fixed | Message |
| 1005 | Information | Group Policy or configuration changed; the server restarts | |
| 1010 | Information | Server worker started | ProcessId, SessionId |
| 1011 | Error | Server worker failed | ProcessId, ExitCode, RunSeconds, RestartDelayMs |
| 1012 | Error | Server worker could not start | Message |
| 1013 | Information | Listening | Interface, Port, Tls |
| 1020 | Error | Certificate or key unusable | Path, Message |
| 1021 | Warning | Certificate expires soon (30 days) or has expired | Path, DaysLeft, NotAfter |
| 1022 | Warning | Self-signed certificate in use | Path |
| 1030 | Error | Virtual display driver unavailable (`virtual_display` mode) | Message |
| 1031 | Information | Virtual display ready | Size |
| 1032 | Error | A monitor stopped delivering frames | Message |
| 1040 | Warning | `SoftwareSASGeneration` blocks Ctrl+Alt+Del from the service | SoftwareSASGeneration |
| 1050 | Error | `windows.sso.mode: password`, but the KasmVNC credential provider is not registered (single sign-on stays off) | |

### KasmVNC/Operational (audit)

| ID | Level | Keyword | Event | Fields |
|----|-------|---------|-------|--------|
| 2000 | Information | | Client connected | Address, User |
| 2001 | Information | | Client disconnected | Address, User, Reason, ConnectedSeconds |
| 2002 | Information | Audit Success | Connection approved at the connection prompt | Address, User, Decision |
| 2003 | Warning | Audit Failure | Connection that needed approval refused | Address, User, Decision |
| 2010 | Information | Audit Success | Web login succeeded | Address, User |
| 2011 | Warning | Audit Failure | Web login failed | Address, User, Reason |
| 2012 | Information | Audit Success | Web logout | Address, User, Ended |
| 2020 | Information | | Worker moved to another console session | PreviousSessionId, SessionId |
| 2021 | Information | | Windows session change (logon, lock, ...) | SessionId, Change |
| 2022 | Information | | Input desktop changed (Default / Winlogon) | Previous, Current |
| 2023 | Information | | Session mode changed | Previous, Current |
| 2030 | Information | | Ctrl+Alt+Del requested by a client | SoftwareSASGeneration, Result |
| 2040 | Warning | | Clipboard transfer blocked | Address, User, Direction, Reason, Bytes |
| 2050 | Information | | Single sign-on ticket issued (`windows.sso.mode: password`) | Address, User, Scenario (`logon` or `unlock`), SessionId |
| 2051 | Information | Audit Success | Single sign-on ticket handed to the KasmVNC credential provider in LogonUI | Address, User, Scenario, SessionId |
| 2052 | Warning | | Single sign-on ticket expired unused (30 s) | Address, User, Scenario, SessionId |
| 2054 | Warning | | Single sign-on not attempted | Address, User, Reason |
| 2055 | Warning | Audit Failure | A process other than LogonUI connected to the single sign-on pipe | Pipe, ClientPid, Reason |
| 2060 | Warning | Audit Failure | Web user refused: another Windows account is signed in to the session the server shows | Address, User, SessionOwner, SessionId |
| 2061 | Warning | | Connection closed: another Windows account signed in to the session the server shows | Address, User, SessionOwner, SessionId |
| 2062 | Information | Audit Success | A web user signed out of Windows from the browser (Log out) | Address, User, SessionOwner, SessionId |
| 2063 | Information | | The session was locked 10 s after its last web connection closed | SessionOwner, SessionId, Method (`lock` or `disconnect`) |
| 2064 | Information | | Switch user: another account's locked session was disconnected so a web user can sign in | Address, User, SessionOwner, SessionId |

Notes:

- 2010 is logged once per websocket connection, not for every static file
  the browser loads. A browser's first request without credentials (the 401
  challenge) is not a failure and is not logged.
- 2040 with Reason `disabled` is logged once per connection and direction.
  `too large` and `too soon after the last transfer` are logged each time.
  Bytes is 0 when the size is not known (a clipboard announcement without
  data).
- 2012 is logged for each `POST /api/auth/logout`. Ended says what it ended:
  for a Disconnect, `token` (that browser's token is refused until it
  expires and its connections close) or `basic login` (that browser's Basic
  login ended; a Basic password cannot be revoked by the server); for a
  Log out, `all connections` (every connection of the user closes and the
  user's earlier tokens are refused). Before 2026-12-14 a Basic logout
  logged `basic connections` and closed all of the user's Basic
  connections.
- 2051 means the credential provider received the ticket, not that Windows
  accepted it: Windows records the logon itself in the Security log (4624
  logon type 2 or 7, process `LogonUI.exe`; 4625 on failure) where audit
  policy enables it. Correlate on time and account. 2054 Reasons: `view-only
  login`, `another account is signed in on the console`, `this worker is not
  on the console session`, and errors. No event is written when the console
  already shows a desktop, because there is nothing to sign in to.
- 2050-2055 never carry the password; the ticket is held encrypted in the
  worker's memory (`CryptProtectMemory`) and wiped after one delivery or 30 s.
- 2060/2061 apply with `identity_source: os`. A worker shows one Windows
  session, and only the account signed in to it may connect; anyone who
  authenticated may see the sign-in screen. 2060 is a refused connection,
  2061 a connection closed because someone signed in to the session while it
  watched the sign-in screen. SessionOwner `(unknown)` means the worker could
  not tell who is signed in and admitted nobody. A sign-in that moves the
  console to another session (a reconnect) restarts the worker instead,
  which ends every connection (2001).
- 2062-2064 need `windows.sso.mode: password`. 2062 is Log out in the web
  client (Disconnect leaves the session running and writes only 2012).
  2063 locks only a session a web connection used, so someone working at the
  PC itself is never locked; Method `disconnect` means `LockWorkStation`
  failed and the session was disconnected instead (also behind the sign-in
  screen). 2064 is written when another account's web login finds the
  session locked with none of the owner's connections open; the console then
  moves to a new session (worker restart) where single sign-on signs that
  account in. The owner's programs keep running in the disconnected session.
- 2002/2003 need `user_session.concurrent_connections_prompt: true`. They are
  written when a connection waited for the users already connected to approve
  it: Address and User are the waiting connection, Decision says who decided
  (`accepted by user kasm_user`, `rejected by user kasm_user`) or why nobody
  did (`No user of the session answered the connection request in time`,
  `No connected user can approve the connection`, `Another connection is
  waiting for approval`). A connection made while nobody else is connected
  needs no approval and writes neither.
- 1032 comes from the worker: a monitor that KasmVNC captures has delivered
  no frames and Windows blocks each capture attempt far past its timeout.
  Seen with the Kasm virtual display after a mode change; only a restart of
  Windows recovers the display. KasmVNC keeps serving connections meanwhile,
  and writes 1032 once per stall.
- 2000-2003, 2010-2012, 2050-2055 and 2060-2064 come from the worker, which runs in the console
  session. The service events (1000-1012, 1040, 2020, 2021, 2030) come from
  the service process. Both write to the same channels.
- The interactive server (not the service) writes the same events when the
  manifest is registered.
