# CLAUDE.md — KasmVNC Windows server

Read this file, in addition to the root [`CLAUDE.md`](../CLAUDE.md), before
any work on the Windows server, the MSI, the Windows CI jobs or the virtual
display driver integration. `AGENTS.md` in this directory is a symlink to this
file. The root file's Windows sections (parity rule, Group Policy, Event Log)
still apply. This file adds the Windows-specific map, workflow and pitfalls.

The `master` branch is mirrored publicly. Don't put test-machine names,
addresses, accounts or other lab details in this repository; they belong in
the developer's own environment notes.

## What runs where

`kasmvncserver.exe` is the Windows counterpart of Xvnc. It links the shared
`common/` libraries and the YAML launcher code, and replaces only the
platform layer.

| Path | What it is |
|---|---|
| `kasmvncserver/main.cxx` | Entry point: YAML layers, CLI, cert, passwd, and the setup verbs (`-InstallService`, `-UninstallService`, `-StartService`, `-StopService`, `-ConfigureService`, `-InstallDriver`, `-UninstallDriver`, `-CreateGroups`, `-RemoveGroups`) |
| `kasmvncserver/Service.*`, `ServicePolicy.h` | The SYSTEM service. It starts one worker per console session (each in its own job object), follows session changes, and restarts with back-off. `ServicePolicy.h` holds the pure decision logic, which is unit-tested on Linux |
| `kasmvncserver/WinDesktop.*`, `InputDesktop.*` | The desktop: capture and input follow the input desktop (sign-in screen, UAC, Ctrl+Alt+Del) |
| `kasmvncserver/DxgiCapture.*` | DXGI Desktop Duplication, with a GDI polling fallback and recovery after a stalled capture |
| `kasmvncserver/WinInput.*`, `WinClipboard.*` | `SendInput`/`InjectTouchInput`; clipboard (text, HTML, PNG/DIB) |
| `kasmvncserver/SessionMode.h`, `VirtualDisplay.*`, `kvd_ioctl.h` | `windows.session_mode` is `auto`, `console` or `virtual_display`. Virtual display drives the Kasm Virtual Display driver through IOCTLs. `kvd_ioctl.h` is a copy of the driver repository's `include/kvd_ioctl.h` and must match it |
| `kasmvncserver/Policy*.{h,cxx}` | Group Policy (`HKLM\SOFTWARE\Policies\KasmVNC`), `linuxOnlyOptions()`, `clientAdjustable()` |
| `kasmvncserver/EventLog.*`, `events/kasmvnc-events.man` | Event Log provider `KasmVNC`. Event IDs are a stable interface |
| `kasmvncserver/SsoBroker.*`, `SsoHandoff.h` | SSO broker: hands a web login to the credential provider through a SYSTEM-only pipe with one-time tickets |
| `kasmvncserver/Setup.*` | The installer's setup verbs: driver install and removal through `DiInstallDriver`, and the `KasmVNC Users` group |
| `credprov/` | `KasmVNCCredentialProvider.dll`, which signs the web user in to Windows or unlocks the session. Protocol in `SsoProtocol.h` |
| `credprov-poc/` | Throwaway proof of concept; not built. To be removed (FOUND-55) |
| `installer/Package.wxs` | The MSI (WiX 7). Design and decisions: `docs/msi-installer.md` |
| `admx/` | ADMX/ADML templates and `policy-coverage.yaml` |
| `kasmvnc_windows.yaml` | Windows defaults layered over `unix/kasmvnc_defaults.yaml` |
| `triplets/`, `vcpkg.json` | Release-only vcpkg triplet and the dependency manifest |
| `compat/` | Shims that let shared code build on Windows |
| `rfb_win32/`, `winvnc/`, `vncconfig/`, `wm_hooks/` | TigerVNC-era legacy (winvnc4). Don't extend it |

Shared code the Windows server relies on:

- `common/network/websocket.c`: HTTP, auth, JWT, Log out.
- `JwtCore`, `IdentityCore` and `OsIdentity`: web sign-in.
- `audit.h`: the platform-neutral audit hook.
- `common/rfb/ConnectionQuery`: the connection prompt, RFB message 197.
- `VNCServerST` and `VNCSConnectionST`.

Changes there need both the Linux and the Windows build.

## Documents

| Document | Covers |
|---|---|
| [`BUILDING-windows.md`](BUILDING-windows.md) | Build, run, the service, session modes and limitations (its Limitations section is out of date: FOUND-55) |
| [`docs/authentication-and-sso.md`](docs/authentication-and-sso.md) | Web auth methods, identity sources, JWT rules, SSO design and its open questions |
| [`docs/msi-installer.md`](docs/msi-installer.md) | MSI design, decisions of 2026-12-17, pipeline, signing plan, legal list |
| [`docs/group-policy.md`](docs/group-policy.md), [`docs/event-log.md`](docs/event-log.md) | Admin references for Group Policy and the event IDs |
| [`docs/virtual-display/`](docs/virtual-display/) | Research behind the virtual display driver |

The driver has its own repository, `internal/windows/kasmvnc-virtual-display-driver`,
which has its own agent file and docs.

## Building

- **Windows binaries are built on Windows:** Visual Studio 2022 or later, x64.
  - Configure and build as described in `BUILDING-windows.md`.
  - From a VS developer shell, `cmake --build <build-dir>` builds everything,
    including the credential-provider DLL.
  - `.ci/windows-build.ps1` is the scripted build that CI uses. It builds
    `kasmvncserver`, `kasmvncpasswd` and `KasmVNCCredentialProvider`, installs
    them and zips the result.
  - `.ci/windows-msi.ps1` builds the MSI from that install tree.
  - `.ci/windows-msi-test.ps1` installs, checks and uninstalls it on a fresh
    VM.
- **Use your own build directory.** A developer's personal build directory
  may hold the instance they are using. Don't build or install into a
  directory you didn't create, and don't run `kasmvncserver.exe` on a
  developer's workstation.
- **The web client** is built on Linux or WSL (`builder/build-www` or
  `npm run build` in `kasmweb/`). Node isn't needed on Windows. The Windows
  build takes the client from `-DKASMVNC_WWW_DIR`.
- **Versions:** the build stamps the version resources from
  `.ci/windows-version.ps1`, and the MSI reads its version back from
  `kasmvncserver.exe`.

## Testing

- **Unit tests** (`builder/test-unit`, both plain and `sanitizers`) run on
  Linux. They cover the Windows server's pure logic: `ServicePolicy.h`,
  session-mode and SSO `auto`, Group Policy coverage, installer defaults, and
  the shared auth code.
  - A Windows checkout has CRLF line endings, so run them from an LF copy, for
    example in WSL.
  - When copying a tree, never turn symlinks into files
    (`unix/kasmxproxy/xxhash.{c,h}` breaks the build).
- **`.ci/tests`** (pipeline policy) also runs on Linux.
- **Anything that installs or runs the server** (the service, the driver, the
  credential provider, the MSI) is tested only on a dedicated Windows test
  machine, never on a developer's workstation.
  - Installing a driver, trusting a certificate, registering the credential
    provider, changing logon policy, rebooting, or signing out other users
    needs the developer's explicit approval.
  - Record how to undo each change.
- **CI:**
  - `windows_x64_msi_test` runs install/uninstall on a hosted VM.
  - `functional_test_windows_standard` (Server 2025) and
    `functional_test_windows_extended` (every other supported version, now
    Server 2022) are manual jobs. They install this pipeline's MSI on AWS
    hosts and run the `e2e_windows` suite in `kasmvnc-functional-tests`.
  - Hosted runners are Windows Server, which won't load an attestation-signed
    driver, so driver installs remain a manual test-machine step until
    FOUND-49.
- **Browser tests and functional coverage:** tracked in FOUND-47. The
  scripted harnesses used so far are kept outside this repository, with the
  developer tooling.

## Rules and pitfalls

- **Parity:** every change to shared code or Xvnc needs a Windows decision
  (root `CLAUDE.md`). Every new YAML key needs a Group Policy decision in
  `admx/policy-coverage.yaml`, or a policy.
- **Never log secrets:** passwords, tokens, headers and clipboard contents
  stay out of logs and events. Never put a secret in a Group Policy; use file
  paths instead.
- **Fail closed:** invalid configuration or policy means no worker runs
  (events 1002/1004). It never falls back to a weaker setting.
- **Signing:**
  - Commits are SSH-signed.
  - The `kasmvnc-unit-tests` remote rejects unsigned commits; check
    `git log --format=%G?` in every submodule before pushing.
  - kasmweb UI changes go on a kasmweb branch with the same name as the
    KasmVNC branch.
- **Shared code:** keep `_WIN32` branches in shared code neutral on Linux.
  Sockets aren't CRT file descriptors, `long` is 32-bit, and files need
  binary mode.
- **Driver header:** `kvd_ioctl.h` must stay in step with the driver repo; the
  driver checks the protocol version at run time.
- **Testing the virtual display:** after a capture stall or a resize,
  Windows can wedge the display until a reboot. 0.2.4.0 avoids this for
  recently used sizes only (FOUND-51). Prefer resizes between known sizes
  when testing.

## Open work

Tracked in Jira under FOUND-24, which lists every follow-up ticket:

- FOUND-39: TLS certificate from the Windows certificate store.
- FOUND-45: WiX licence review; blocks publishing the MSI.
- FOUND-46: installer gaps.
- FOUND-47: functional tests.
- FOUND-48: Workspaces JWT integration.
- FOUND-49: signing and the driver pipeline.
- FOUND-50 to FOUND-53: bugs and client fixes.
- FOUND-54: pipeline validation.
- FOUND-55: cleanup.
- FOUND-56: product decisions.
- FOUND-57: legal.
