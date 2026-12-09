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
`build-win-ci/`. It then smoke-checks the install (`kasmvncserver.exe -version`)
and writes `output/windows_x64/kasmvncserver_windows_x64.zip`, plus a `.pdb.zip`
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

## Running

1. Create a web login (stored in `%USERPROFILE%\.kasmpasswd`):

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
| `console`         | Default. Shares the physical console session: the real monitor and the desktop of whoever is logged in locally. |
| `virtual_display` | A virtual display driver for headless use and any size. Not implemented yet; see [the driver research](docs/virtual-display/README.md). |
| `multi_session`   | RDS-style per-user sessions. Not implemented yet. |

The two future values pass validation but stop the server at startup with a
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
to `%LOCALAPPDATA%\KasmVNC\crash-<pid>.dmp`. Builds are `RelWithDebInfo`, so
keep the `.pdb` files from `build-win\win` to read the dumps.

## Limitations

- One monitor per server (pick it with `-Output`).
- The server runs as the logged-in user. It cannot see the secure desktop
  (UAC prompts, lock screen), and Windows blocks input into elevated windows
  (UIPI). Ctrl+Alt+Del is sent through `SendSAS`, which only works when the
  server runs as SYSTEM or the *Software Secure Attention Sequence* policy
  allows it. A Windows service that launches the server into the active
  session is future work.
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
