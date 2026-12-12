# Credential provider proof of concept

**Not for production.** A throw-away test of whether a KasmVNC credential
provider can sign a user in to Windows, and unlock their session, after they
sign in to KasmVNC. Results and findings are in
[`win/docs/authentication-and-sso.md`, section 11](../docs/authentication-and-sso.md#11-proof-of-concept-run-2026-12-12).
It is not part of the CMake build.

| File | What it is |
|---|---|
| `KasmCredProvPoc.cpp`, `.def` | The credential provider DLL, CLSID `{E6EA68DB-366A-4B50-9935-AE133F53269A}` |
| `kasmsso-poc-server.cpp` | One-shot ticket server; stands in for the KasmVNC service |
| `poc-protocol.h` | Pipe name, message format, paths, timeouts |
| `build.cmd` | Builds both into `out\` with the static CRT (`/MT`) |
| `install-poc.ps1`, `uninstall-poc.ps1` | Run elevated on the test machine |

## How it works

- LogonUI loads the provider for the sign-in and lock screens. It enumerates
  **zero** credentials, so the normal screen is unchanged. A background thread
  tries `\\.\pipe\kasmsso-poc` once a second.
- `kasmsso-poc-server.exe [timeout-seconds]` reads three lines from stdin
  (user, domain or `.` for local, password), creates the pipe, and waits:
  - DACL `D:P(A;;GA;;;SY)`, with `FILE_FLAG_FIRST_PIPE_INSTANCE` and
    `PIPE_REJECT_REMOTE_CLIENTS`.
  - The password is never accepted as an argument or printed.
- **The server trusts the client only if** it is SYSTEM (checked by
  impersonation at identification level), the image is
  `%SystemRoot%\System32\LogonUI.exe`, and it is in the active console
  session.
- **The provider trusts the server only if** its image is
  `kasmsso-poc-server.exe` in the DLL's own (admin-only) folder and it is
  elevated. This stops a non-admin from squatting the pipe name.
- When a ticket arrives, the provider reports one credential with auto-logon:
  - It serializes a `KERB_INTERACTIVE_UNLOCK_LOGON` for Negotiate.
  - It wipes the password.
  - It goes back to zero credentials.
- All pipe I/O is overlapped with a 3 s timeout, so LogonUI never waits on a
  stuck server.
- The provider logs to `C:\ProgramData\KasmVNC\cp-poc.log`: scenario, account
  name and NTSTATUS, never the password.

## Build, install, test

```powershell
win\credprov-poc\build.cmd
```

Copy `out\KasmCredProvPoc.dll`, `out\kasmsso-poc-server.exe` and the two
scripts to the test machine, then run elevated:

```powershell
powershell -ExecutionPolicy Bypass -File install-poc.ps1
```

To test, feed a ticket from a password file so the password never appears on
a command line. Start this before bringing up the sign-in or lock screen:

```bash
{ printf 'kasmid-user\n.\n'; head -n1 kasmid-user.pw; } | ssh admin@host '"C:\Program Files\KasmVNC\poc\kasmsso-poc-server.exe" 120'
```

## Turning it off and removing it

- **Disable without uninstalling:** create `C:\ProgramData\KasmVNC\cp-poc-disable`.
  `SetUsageScenario` then fails and the poller stops collecting tickets.
- **Remove:** `uninstall-poc.ps1`, run elevated. It deletes both registry keys
  and `C:\Program Files\KasmVNC\poc`. If LogonUI still holds the DLL, the
  folder is deleted at the next reboot.
- **If LogonUI misbehaves:** sshd is a separate service, so SSH in and run the
  uninstall script. Safe Mode loads only the inbox providers (not tested).
