# Building KasmVNC for Windows

The Windows build produces `kasmvncserver.exe`, a KasmVNC server that shares
the interactive Windows desktop with the same browser client (`kasmweb`) the
Linux server uses. It is a separate server program, not Xvnc: capture, input
and clipboard are Windows-native, and everything else (RFB core, encoders,
websocket/HTTPS server, WebRTC/UDP, DLP, watermarking, statistics API) is the
shared `common/` code.

| Linux (Xvnc)                       | Windows (kasmvncserver)                                  |
|------------------------------------|----------------------------------------------------------|
| X server framebuffer + damage      | DXGI Desktop Duplication: dirty rects, move rects become CopyRect; GDI polling fallback |
| XTest / XInput injection           | `SendInput` (keyboard, mouse, wheel), `InjectTouchInput` |
| X11 CLIPBOARD selection            | Win32 clipboard: text, HTML (`HTML Format`), PNG + DIB   |
| RandR resize                       | None in `console` session mode (the monitor keeps its resolution) |
| `vncserver` (native launcher) YAML | Same `config.cxx`, linked into the server                |
| `/dev/dri` VAAPI                   | Not available; NVENC and x264/x265 software encoders     |

## Requirements

- Windows 10 1803 or newer (AF_UNIX sockets), x64.
- Visual Studio 2026 (18.x) with the **Desktop development with C++**
  workload. Its bundled CMake, Ninja and vcpkg are used; no separate installs
  are needed.
- Network access on the first build: vcpkg downloads and compiles the
  dependencies listed in `win/vcpkg.json` (about 30 to 60 minutes the first
  time, cached afterwards).
- The web client is built on Linux (or WSL) with `npm run build` in `kasmweb/`.
  `cmake --install` copies `kasmweb/dist`, or the folder named by
  `-DKASMVNC_WWW_DIR=...`, to `www` next to the executable. The server looks
  for it there by default.

## Configure and build

From a **x64 Native Tools Command Prompt for VS** (or after running
`VsDevCmd.bat -arch=amd64`), in the repository root:

```powershell
cmake -S . -B build-win -G Ninja `
  -DCMAKE_BUILD_TYPE=RelWithDebInfo `
  -DCMAKE_TOOLCHAIN_FILE="$env:VSINSTALLDIR\VC\vcpkg\scripts\buildsystems\vcpkg.cmake" `
  -DVCPKG_MANIFEST_DIR="$PWD\win" -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5
```

`CMAKE_POLICY_VERSION_MINIMUM` is needed because VS 2026 ships CMake 4, which
rejects the project's `cmake_minimum_required(VERSION 2.8)`.

```powershell
cmake --build build-win --target kasmvncserver kasmvncpasswd
```

```powershell
cmake --install build-win --prefix dist-win
```

`dist-win` then holds the executables, the vcpkg DLLs they load, the YAML
defaults and `www`. Copy that folder to the target machine. `build-win/` is
git-ignored. The legacy TigerVNC `winvnc4` server is no longer
built; pass `-DBUILD_WINVNC=ON` only to check that it still compiles.

### Scripted build (same as CI)

`.ci/windows-build.ps1` does all of the above in one step. It enters the
newest Visual Studio (2022 or later) developer environment, fetches vcpkg at the
`builtin-baseline` pinned in `win/vcpkg.json` into `.vcpkg/`, and builds into
`build-win-ci/`. It stamps the version from `.ci/windows-version.ps1` (or
`-Version`) and the commit into the programs' version resources; a plain CMake
build is `0.0.0.0`, unless you pass `-DKASMVNC_WIN_VERSION=a.b.c.d` (quote the
argument in PowerShell). It then smoke-checks the install (`kasmvncserver.exe -version`,
which prints that version) and writes `output/windows_x64/kasmvncserver_windows_x64.zip`, plus a `.pdb.zip`
of the symbols and SHA-256 files:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .ci/windows-build.ps1 -WwwDir path\to\kasmweb\dist
```

The script builds the dependencies with the release-only `x64-windows-release`
triplet from `win/triplets/` (`-Triplet` overrides it). The server is
RelWithDebInfo, so the debug builds the default `x64-windows` triplet adds are
never used, and skipping them roughly halves a cold dependency build. Locally,
compiled dependencies are cached in `.vcpkg-cache/`.

In GitLab CI, `windows_x64_build` runs this on the GitLab.com hosted Windows
runners (`saas-windows-medium-amd64`: 2 vCPUs, 2-hour limit), with the web
client taken from the `build_www` artifact. There the script caches in the
project's package registry (Deploy > Package registry), authenticated with
`CI_JOB_TOKEN`:

- `vcpkg-bin-<port>`, version = vcpkg's ABI hash: one compiled port. The hash
  covers the port, its version, triplet, compiler and dependencies, so every
  branch reuses identical builds and adds only what differs.
- `vcpkg-assets`, version = the first 12 characters of the vcpkg baseline:
  source and tool downloads, so slow upstream mirrors are hit once.

vcpkg uploads each port as soon as it is built, so a job that hits the time
limit still saves its progress: with an empty cache (new dependency, vcpkg
baseline or runner compiler) the job's timeout retries resume where the last
attempt stopped. `vcpkg_cache_prune` (`.ci/prune-vcpkg-cache.py`) deletes cache
packages that were neither created nor downloaded within
`VCPKG_CACHE_MAX_AGE_DAYS` (30). It runs on default-branch pipelines, including
scheduled ones, with `CI_JOB_TOKEN`, which acts with the role of the user who
started the pipeline. If that role cannot delete packages, the deletes are
logged as failed and the job still passes.

`windows_x64_upload` then publishes the zips to S3 from a Linux runner, named
like the Linux branch packages:
`kasmvncserver_windows_<version>_<branch>_<sha>_x64.zip`. Both jobs are
non-blocking while the hosted Windows runners are in beta.

`windows_x64_msi` builds the unsigned MSI from that zip with
`.ci/windows-msi.ps1`, and `windows_x64_msi_test` installs, checks and
uninstalls it on a fresh hosted VM (`.ci/windows-msi-test.ps1`); the upload
job then publishes the MSI too. WiX 7 needs its OSMF EULA accepted:
`windows_x64_msi` sets `WIX_OSMF_EULA: "wix7"`, a provisional acceptance
whose legal review is tracked in FOUND-45 and must be resolved before the
MSI is published ([docs/msi-installer.md](docs/msi-installer.md), section
7.1). Locally, after `cmake --install`, with `$env:WIX_OSMF_EULA = 'wix7'`:

```powershell
.\.ci\windows-msi.ps1 -InstallDir build-win\install -OutDir build-win\msi -WorkDir build-win\msiwork
```

(`-WixExe <wix.exe> -WixExtensionVersion <version>` uses another WiX build.)

## Running

1. Web logins: `kasmvnc_windows.yaml` sets
   `security.authentication.identity_source: os`, so the browser asks for a
   Windows account. Local Administrators are owners and members of the
   local group `KasmVNC Users` are users (`kasmvncserver.exe -CreateGroups`
   or `-InstallService` creates the group). To use `.kasmpasswd` logins
   instead, set `identity_source: kasmpasswd` in a `kasmvnc.yaml` and create
   a login (stored in `%USERPROFILE%\.kasmpasswd`):

   ```powershell
   .\kasmvncpasswd.exe -u myuser -w
   ```

   Type the password at the prompt. Do not pipe it in from Windows
   PowerShell 5.1, which prepends a UTF-8 byte order mark that then becomes
   part of the password.

2. Start the server in the user's session (it shares the desktop it runs in):

   ```powershell
   .\kasmvncserver.exe -websocketPort 6901
   ```

3. Browse to `https://<host>:6901`.

Configuration is read from these files, in order, when present:

1. `kasmvnc_defaults.yaml` and `kasmvnc_windows.yaml` next to the executable
2. `%ProgramData%\KasmVNC\kasmvnc.yaml` (machine-wide)
3. `%USERPROFILE%\.vnc\kasmvnc.yaml` (per user)

Command line parameters use Xvnc syntax and override the YAML
(`kasmvncserver.exe -help` lists them). `-config a.yaml,b.yaml` replaces the
file list and `-noconfig` skips YAML entirely. `-Output N` selects the
monitor to share.

### Session mode

`windows.session_mode` in the YAML (`-SessionMode` on the command line)
selects how the server provides the desktop:

| Value             | Meaning |
|-------------------|---------|
| `auto`            | Default. `virtual_display` when the Kasm Virtual Display driver is installed (the MSI's Virtual Display feature, or `kasmvncserver.exe -InstallDriver`), otherwise `console`. The log says which it chose. |
| `console`         | Shares the physical console session: the real monitor and the desktop of whoever is logged in locally. |
| `virtual_display` | The Kasm Virtual Display driver: headless and resizable, one virtual monitor per client screen (browser window), placed where the client arranges them. While the server runs, the virtual monitors are the whole desktop and physical screens are off. The server must run as SYSTEM or an administrator in the console session; the [Windows service](#windows-service) does that. Settings are under `windows.virtual_display` (`size`, `gpu`, `watchdog_ms`). There is no fallback: when the driver is not installed, the server stops at startup with an error that names the fix, and if the driver cannot be opened, it stops with an error. Background: [the driver research](docs/virtual-display/README.md). |
| `multi_session`   | RDS-style per-user sessions. Not implemented yet. |

`multi_session` passes validation but stops the server at startup with a
"not implemented yet" error.

In `console` mode the server never changes the monitor's resolution. It
refuses every client resize request with "prohibited". A browser set to
*Remote Resizing* then stops asking and shows the desktop as with scaling
*None*. Pick *Local Scaling* to fit the desktop into the browser window.

The key lives in its own `windows` section, so a `kasmvnc.yaml` shared with
Linux machines stays valid. Both Linux launchers check its value and
otherwise ignore it.

The default certificate path is `%LOCALAPPDATA%\KasmVNC\self.pem`. If it does
not exist, a self-signed certificate is created there on first start. Replace
it with a real certificate for anything beyond testing.

The RFB-level VncAuth step uses the same fixed placeholder password file that
the Linux launcher writes (`%LOCALAPPDATA%\KasmVNC\passwd`). As on Linux,
access is controlled by the web login (BasicAuth).

If the server crashes, it prints a stack trace to stderr and writes a minidump
to `%LOCALAPPDATA%\KasmVNC\crash-<pid>.dmp` (the service:
`%ProgramData%\KasmVNC`). Builds are `RelWithDebInfo`, so keep the `.pdb`
files from `build-win\win` to read the dumps.

## Windows service

Run as a service, the server starts at boot and shares the console with
everything a user at the machine sees: the sign-in screen, the lock screen,
Ctrl+Alt+Del and UAC prompts. It works in both session modes.

### Install

The MSI (`kasmvncserver_windows_<version>_x64.msi`) does all of the
following, plus the driver, the SSO credential provider and the firewall
rule; see [docs/msi-installer.md](docs/msi-installer.md) for its features
and silent-install properties. Both the MSI and the zip need the
Microsoft Visual C++ x64 redistributable (14.x, at least the version the
build used, from https://aka.ms/vc14/vc_redist.x64.exe); the MSI refuses to install without it. By hand, from the zip:

The service runs as SYSTEM, so its folder must be writable by SYSTEM and
Administrators only. Copy `dist-win` to `C:\Program Files\KasmVNC`, then from
an elevated prompt:

```powershell
& 'C:\Program Files\KasmVNC\kasmvncserver.exe' -InstallService
```

`-InstallService` refuses a folder that any other account can write to,
because whoever could replace the exe or one of its DLLs would run code as
SYSTEM. Install also creates `%ProgramData%\KasmVNC` and the local group
`KasmVNC Users`. Then add accounts to that group (or, with
`identity_source: kasmpasswd`, add a web login), write the settings, and
start the service:

```powershell
& 'C:\Program Files\KasmVNC\kasmvncpasswd.exe' -u myuser -w "$env:ProgramData\KasmVNC\.kasmpasswd"
```

```powershell
& 'C:\Program Files\KasmVNC\kasmvncserver.exe' -StartService
```

Other verbs, used by the MSI and available from the zip:
`-ConfigureService` (reapplies the service description, recovery actions,
privileges and permissions), `-InstallDriver [folder]` /
`-UninstallDriver` (the Kasm Virtual Display driver, from `driver\` next to
the exe by default), `-CreateGroups` / `-RemoveGroups` (`KasmVNC Users`,
removed only when empty).

`-StopService`, `-UninstallService` and `sc.exe` work as usual. Uninstall leaves
`%ProgramData%\KasmVNC` in place.

`-InstallService` also registers the Event Log provider from
`kasmvnc-events.man` next to the exe, and `-UninstallService` unregisters it.
Events go to Applications and Services Logs > KasmVNC > Admin and
Operational. See [docs/event-log.md](docs/event-log.md) for the event IDs and
forwarding. Group Policy (`HKLM\SOFTWARE\Policies\KasmVNC`) overrides the YAML.
A streaming setting it sets is only the starting value while browsers are
allowed to change streaming settings; everything else it sets is locked. The templates
are in the package's `policy` folder. See
[docs/group-policy.md](docs/group-policy.md).

The service takes no command line parameters. It reads the same YAML layers as
the interactive server, without the per-user one:

1. `kasmvnc_defaults.yaml` and `kasmvnc_windows.yaml` next to the executable
2. `%ProgramData%\KasmVNC\kasmvnc.yaml`
3. Group Policy, which wins over both

If the configuration or a policy value is invalid, the service keeps running
without a server and logs event 1002 or 1004. A fixed policy applies by
itself; after fixing the YAML, restart the service.

| File in `%ProgramData%\KasmVNC` | What |
|-----------------------------------|------|
| `kasmvnc.yaml` | settings, for example `windows.session_mode`, `network.websocket_port` |
| `.kasmpasswd` | web logins (`${HOME}` is this folder for the service) |
| `self.pem` | created on first start unless `network.ssl` names another certificate |
| `passwd` | the fixed VncAuth placeholder, as for the interactive server |
| `logs\service.log` | the service: start, stop, session changes, worker restarts, Ctrl+Alt+Del (the important ones also go to the Event Log) |
| `logs\kasmvncserver.log` | the worker's server log; moved to `.log.1` at 10 MB |
| `crash-<pid>.dmp` | minidumps |

The folder gets a protected DACL with full control for SYSTEM and
Administrators and nothing for other accounts. Its owner becomes
Administrators, and any explicit entries below it are removed, at install and
at every service start. This matters because `%ProgramData%` lets every user
create folders. A user-run server then cannot read
`%ProgramData%\KasmVNC\kasmvnc.yaml` and skips it.

### How it works

```
SCM -> kasmvncserver.exe -RunAsService           session 0, LocalSystem
         |  job object (kill on close)
         +-> kasmvncserver.exe -ServiceWorker     console session, SYSTEM without privileges
```

Session 0 has no interactive desktop, so the service cannot capture anything
itself. It starts a worker, the ordinary server, in the session that owns the
physical console (`WTSGetActiveConsoleSessionId`). The worker uses a copy of the
service's SYSTEM token with the session id set (`SetTokenInformation(TokenSessionId)`,
`CreateProcessAsUser`) and starts on `winsta0\default`. Alternatives
considered:

- *The service captures from session 0.* This does not work: duplication and
  `SendInput` need the console session's window station.
- *A per-user server started at logon* (Run key, scheduled task). It cannot
  see the sign-in screen or the secure desktop, and does not exist before
  sign-in. That is the interactive mode.
- *One worker per session*, as RDS does. Only the console session has a
  display to share, and multi-session is out of scope.

The worker's token keeps SYSTEM's identity, which it needs to open the
Winlogon desktop and the display driver's control interface. Its privileges
are removed (`CreateRestrictedToken(DISABLE_MAX_PRIVILEGE)`), so it has no
SeDebug, SeTcb, SeLoadDriver or SeBackup. The service process itself keeps
only SeTcb, SeAssignPrimaryToken, SeIncreaseQuota, SeImpersonate,
SeCreateGlobal and SeChangeNotify, through
`SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO`. Its command line carries only two
inherited event handles. Nothing secret goes on a command line.

**Console session changes.** The service listens for session change
notifications and checks the console session every 2 s:

| Event | What happens |
|-------|--------------|
| Boot | the worker starts in the sign-in session (session 1) |
| Sign-in, lock, unlock | same session: the worker stays and follows the input desktop |
| Sign-out | the session ends, and its worker with it; a worker starts in the new sign-in session |
| Fast user switching, console disconnect/reconnect | the worker restarts in the session now on the console; with no console session (between sessions) none runs |

A worker that exits within 10 s with an error is restarted after 2 s, then
after delays that double up to 60 s. A worker that ran longer, or ended with
its session, is restarted at once. Clients are disconnected when the worker
restarts. kasmweb reconnects by itself.

**Input desktop.** Windows switches the console's input between the
`Default` desktop and `Winlogon` (sign-in, lock screen, Ctrl+Alt+Del, and the
UAC prompt on the secure desktop). Duplication, GDI and `SendInput` only reach
the desktop the calling thread is on. The worker's main thread does all
three, and checks the input desktop before every capture round and every
input event (`InputDesktop`, `OpenInputDesktop` + `SetThreadDesktop`). On a
switch every capture is restarted through its recovery path. A server run by
a user cannot open `Winlogon`. It keeps its desktop and capture shows the
last frame until the user's desktop returns.

**Clipboard.** It is shared only while `Default` has the input. On a secure
desktop nothing is sent to clients, the client's clipboard is ignored, and
the local clipboard is not cleared. Each session has its own window station
and clipboard, and a worker only ever serves one session, so clipboards do
not cross between users.

**Ctrl+Alt+Del.** `SendInput` cannot produce a secure attention sequence.
When the worker sees Delete with Ctrl and Alt down, it signals an event, and
the service calls `SendSAS(FALSE)`. Windows accepts it only if the
`SoftwareSASGeneration` policy allows services (1) or services and Ease of
Access applications (3). The policy is "Disable or enable software Secure
Attention Sequence" under Computer Configuration > Administrative Templates >
Windows Components > Windows Logon Options. On editions without the Group
Policy editor, set the registry value from an elevated prompt:

```powershell
reg add HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System /v SoftwareSASGeneration /t REG_DWORD /d 1 /f
```

The installer does not change this policy. The service log says whether it
is set.

**virtual_display.** The service owns the virtual monitors. At start it opens
the driver (creating its software device if needed), sets the render GPU, and
adds monitor 0 at `VirtualDisplaySize`. That happens before anyone signs in, so
the sign-in screen has a display. The service sends the heartbeat. Workers
open the driver with *adopt*: they keep the monitors they find, lay them out
(`SetDisplayConfig` works only in the console session), change them to the
client's layout, and leave them when they exit. A worker restart therefore
neither removes the monitor nor adds a second one. The next worker sizes
monitor 0 back to `VirtualDisplaySize` until a client sends its layout. If the
service stops, it removes the monitors. If it dies, the driver's watchdog
removes them after `watchdog_ms`.

### Remaining risks

- The worker is SYSTEM on the user's desktop. A bug in the RFB, websocket or
  encoder code reachable before authentication runs as SYSTEM, without
  privileges but with SYSTEM's access to files and the registry.
  Authentication (BasicAuth) protects everything after the handshake. Keep
  the service off untrusted networks, use a real certificate, and give
  `.kasmpasswd` strong passwords.
- Anyone with a web login can see and use the sign-in screen and whatever
  session is on the console, as someone at the physical keyboard could. Web
  logins are not Windows accounts. Windows sign-in still needs a Windows
  password. A proposal for JWT and Windows-account authentication, and for
  signing users in to Windows automatically, is in
  [docs/authentication-and-sso.md](docs/authentication-and-sso.md).
- Enabling `SoftwareSASGeneration` lets any service send Ctrl+Alt+Del.
- The `www` folder and the YAML next to the executable are trusted. They
  must stay in the admin-only install folder.
- The service DACL is Windows' default for a new service, set explicitly:
  only Administrators can start, stop or reconfigure it.

### Recovery of lost capture

DXGI reports `DXGI_ERROR_ACCESS_LOST` after mode changes, desktop switches,
full-screen transitions and when an output moves to another adapter (for
example a virtual monitor's render GPU changes). Capture then re-enumerates
adapters and outputs with a fresh DXGI factory instead of duplicating the
cached output again. Duplicating the cached output is what made the server
loop about 60 times a second with no frames after a render GPU change. The
first retry is immediate. Each further loss without a frame in between
doubles the wait from 100 ms to at most 5 s (`RetryBackoff` in
`ServicePolicy.h`). After three failed attempts for any reason other than
access denied, capture falls back to GDI.

## Limitations

- One monitor per server (pick it with `-Output`).
- Started by a user, the server runs as that user. It cannot see the secure
  desktop (UAC prompts, lock screen), and Windows blocks input into elevated
  windows (UIPI). Ctrl+Alt+Del does nothing. Use the
  [Windows service](#windows-service) for all of these.
- Capture uses DXGI Desktop Duplication. Where that is unavailable, the server
  falls back to GDI polling, which costs more CPU, and retries duplication
  every 30 seconds. Duplication can be unavailable in RDP sessions, with some
  virtual display adapters, and on hybrid-GPU laptops where the process runs on
  a different GPU from the display. On a hybrid-GPU laptop, setting
  `kasmvncserver.exe` to *Power saving* under Settings > Display > Graphics
  usually makes duplication work.
- While the screen is locked or the display is off, Windows gives every
  capturer black frames.
- The Linux unix-socket relays (printer, FIDO2, SSH agent, smart card) are not
  available. The browser's requests to subscribe to them are refused.
- No remote resizing: `console`, the only session mode so far, keeps the
  monitor's own resolution (see [Session mode](#session-mode)).
- Hardware encoding is NVIDIA-only (NVENC). Intel QSV and AMD AMF are not
  wired up yet.
