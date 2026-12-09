# IddCx virtual display drivers: VDD, IddSampleDriver forks, virtual-display-rs, others

Observed 2026-12-09. The `gh` CLI is not installed on this machine, so metadata came from the unauthenticated GitHub REST API via curl until the 60/hr rate limit ran out, then from GitHub Atom feeds, raw.githubusercontent.com and WebFetch. "Open issues" from the REST API (`open_issues_count`) counts issues plus PRs. Nothing was installed, and no release binary was downloaded, so signing status comes from CI configs and docs, not from inspecting signatures.

**Licensing notes are for legal review, not legal advice.** Every driver here derives from, or follows, Microsoft's IndirectDisplay sample. That sample is under **MS-PL**: https://raw.githubusercontent.com/microsoft/Windows-driver-samples/main/LICENSE. The FSF lists MS-PL as GPL-incompatible. Whether a separately installed UMDF driver package counts as "mere aggregation" with GPLv2 KasmVNC is a question for Kasm legal/compliance.

---

## A. Virtual Display Driver (VDD / "MttVDD"), VirtualDrivers/Virtual-Display-Driver

Repo: https://github.com/VirtualDrivers/Virtual-Display-Driver. GitHub marks it a fork of ge9/IddSampleDriver. Created 2023-10-14. 10,828 stars.

**License**
- MIT, "Copyright (c) 2024 Virtual Display": https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/LICENSE
- The LICENSE file was first added 2024-12-10 ("Create LICENSE", 9f90a29): https://github.com/VirtualDrivers/Virtual-Display-Driver/commits/master/LICENSE. Earlier releases (≤24.10.x) apparently shipped with no license file. That is an inference from the file history, which GitHub showed as possibly incomplete.
- `Driver.cpp` still starts with "Copyright (c) Microsoft Corporation": https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/26.12.3/Virtual%20Display%20Driver%20(HDR)/MttVDD/Driver.cpp. The project is MIT on top of MS-PL-derived code. No CLA was seen. The companion app is a separate repo: https://github.com/VirtualDrivers/Virtual-Driver-Control. Its LICENSE was not found at main/master via raw (404), so its license is **unverified**.
- *For legal review:* MIT is permissive for the new code. MS-PL requires that source distributions of MS-PL portions stay under MS-PL and that notices be kept. Shipping the unmodified signed package next to KasmVNC as a separate program is likely the lowest-risk path. Linking any of its code into KasmVNC binaries raises the MS-PL/GPLv2 question.

**Maintenance**
- Last commit 2026-12-03 ("Report completion statistics for indirect display frames", Mike Rodriguez). Last release **26.12.3** on 2026-12-03, with 26.12.2 the same day and 25.7.23 on 2025-07-23: https://github.com/VirtualDrivers/Virtual-Display-Driver/releases
- 206 open issues and 7 open PRs: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues
- Not archived. Effectively one active maintainer (itsmikethetech, 269 commits), plus bud3699 (82) and zjoasan (29) historically: https://github.com/VirtualDrivers/Virtual-Display-Driver/graphs/contributors
- No SECURITY.md and no published advisories: https://github.com/VirtualDrivers/Virtual-Display-Driver/security

**Signing and installation**
- CI submits the driver package (`MttVDD.dll`, `.inf`, `.cat`) to **SignPath** under the "release-signing" policy. It then runs `signtool verify /pa` on the catalog and DLL: https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/.github/workflows/ci-validation.yml
- The README credits a "certificate by SignPath Foundation". It does not mention Microsoft attestation or WHQL.
- So this is Authenticode signing with a SignPath Foundation code-signing certificate. Nothing seen indicates Microsoft attestation signing. Unverified, from general knowledge: whether Windows installs such a UMDF package without a "trust this publisher" prompt needs a hands-on test.
- 24.12.24 was the first release with "officially signed certificates": https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/tag/24.12.24
- Install methods:
  - Virtual Driver Control portable exe (uses devcon; see issue #529 "devcon.exe not found": https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/529).
  - Manual Device Manager "Add legacy hardware → Have Disk" with files in `C:\VirtualDisplayDriver\`: https://github.com/VirtualDrivers/Virtual-Display-Driver/wiki/Installation
  - WinGet `VirtualDrivers.Virtual-Display-Driver` (25.7.23).
  - The hardware ID is `Root\MttVDD` (INF), so pnputil/nefcon-style root-device creation is possible. That is an inference; it is not documented.

**Windows support**
- README: Windows 10 and 11. HDR needs Windows 11 23H2 or later.
- Builds target IddCx 1.11 with runtime feature checks (`IDD_IS_FUNCTION_AVAILABLE`). The INF declares `UmdfExtensions = IddCx0102`.
- **ARM64** signed driver-only zips are shipped (26.12.3 assets).
- **Windows Server** is not officially stated. Issues report:
  - Code 31 on Server 2022, fixed by a beta, with resolution reverting to the first XML mode after reboot: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/199
  - Intermittent D3D device-creation failures on headless Server 2022: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/416
  - AWS g6 Server 2022 question: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/377
  - Server 2025: "The Display driver works fine" (the audio driver signature was rejected): https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/463

**Resolution and refresh flexibility** (source at tag 26.12.3)
- The mode list comes from `C:\VirtualDisplayDriver\vdd_settings.xml` (`<resolutions>`, `<g_refresh_rate>`). Fractional rates are supported. There is also an "auto resolutions" EDID-derived list with min/max bounds of 640x480 to 15360x8640 (validation near Driver.cpp L5013-5050).
- Modes are reported through `EvtIddCxParseMonitorDescription[2]` and `MonitorQueryTargetModes[2]`. **There is no `IddCxMonitorUpdateModes` call.**
- The control pipe is `\\.\pipe\MTTVirtualDisplayPipe`, in message mode, with text commands: `RELOAD_DRIVER`, `SETDISPLAYCOUNT n`, `SETGPU "name"`, `HDRPLUS`, `SDR10`, `HARDWARECURSOR`, `GETSETTINGS`, `PING`, and others (Driver.cpp ~L2160-2380).
- There is no pipe command that adds a resolution. A new arbitrary size means editing the XML and sending `RELOAD_DRIVER`, which re-runs `InitAdapter()`, i.e. tears down and recreates the adapter and monitors.
- For a "resize to any browser size" mode this is heavy: the adapter re-initializes, monitors replug, and the swap chain resets. The alternative is pre-populating a large mode list and switching with `ChangeDisplaySettingsEx`/`SetDisplayConfig`, which is inference.
- Open feature request for runtime attach/detach: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/538

**Features**
- Monitor count comes from XML `<monitors><count>` (`MaxMonitorsSupported = numVirtualDisplays`). The 2026-12-03 commit "Keep configured modes within the IddCx monitor limit" adds a mode cap.
- HDR is 10/12-bit (HDRPlus) and SDR 8/10-bit. FP16 is enabled via `IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16`.
- Hardware cursor via `IddCxMonitorSetupHardwareCursor` is configurable (`HardwareCursor`, `CursorMaxX/Y`).
- **GPU selection:** `<gpu><friendlyname>` or `adapter.txt` resolves to a LUID. A "name,bus" form uses the PCI bus. The result is applied with `IddCxAdapterSetRenderAdapter`: https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/26.12.3/Common/Include/AdapterOption.h (L172-186). Selection by LUID is still requested: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/393

**Lock screen, UAC and pre-login**
- Not documented.
- The driver is a PnP root device, so the monitor exists before logon (inference).
- Issue #173 reports WUDFRd load failures (0xC0000365) at boot and the display dropping or staying black at the login screen on Win11 24H2 with NVIDIA. It is still open with no fix: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/173

**Known bugs and security**
- **Security observation (own source reading, not a published advisory):** the pipe DACL is `D:(A;;GA;;;WD)`, i.e. Everyone has GENERIC_ALL (Driver.cpp ~L2399). Any local user, including a non-admin in another session, can send `SETGPU`, `SETDISPLAYCOUNT` or `RELOAD_DRIVER` (local DoS of the display stack or settings tampering) and read logs if `SendLogsThroughPipe` is on.
- The settings XML lives in `C:\VirtualDisplayDriver\`. Its ACLs were not checked.
- Not a CVE, and none was found. For KasmVNC this would need hardening or a fork.
- IddCx watchdog kills during assign/unassign swap chain (Code 43, physical monitor black), with RTX 4080S. Fix e0fc5ef is on master and awaiting retest: https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/531
- Advice to uninstall VDD before GPU driver updates (README Troubleshooting).

---

## B1. roshkins/IddSampleDriver

Repo: https://github.com/roshkins/IddSampleDriver. Not a GitHub fork; it is the origin of most community IDDs. 846 stars, 657 forks.

- **License:** no LICENSE file (API returns none). The README says "License MIT and CC0 or Public Domain (for changes I made, check with Microsoft for their license)": https://github.com/roshkins/IddSampleDriver/blob/master/README.md. The base code is MS-PL. *For legal review:* the ambiguous, self-declared multi-license and the lack of a license file make it a poor redistribution basis.
- **Maintenance:** last commit 2023-12-19 (README only). Last release 0.1.1 (pre-release) on 2022-11-22. `open_issues_count` 27. Single maintainer. Not archived, but dormant: https://github.com/roshkins/IddSampleDriver/releases
- **Signing and install:** test or self-signed. Release notes tell users to run a .bat that adds the driver certificate as a **trusted root**, then use Device Manager "Add Legacy Hardware → Have Disk": https://github.com/roshkins/IddSampleDriver/releases/tag/0.0.1. Installing a third-party cert into Root is a significant trust grant and unacceptable for a commercial installer (my assessment).
- **Windows:** "windows 10" per the description. No ARM64 and no Server statements.
- **Modes:** a hard-coded `s_KnownMonitorModes[]` array and `#define NUM_VIRTUAL_DISPLAYS 1` on master (Driver.cpp L368-449). The 0.0.1 release advertised 5 monitors. Changing modes needs a recompile. No IPC, no HDR, no HW cursor, no render-adapter selection.
- **Security:** no advisories (none listed).

## B2. ge9/IddSampleDriver

Repo: https://github.com/ge9/IddSampleDriver. A fork of roshkins. 1,028 stars.

- **License:** no LICENSE file. The README carries the same roshkins MIT/CC0/PD statement: https://github.com/ge9/IddSampleDriver/blob/master/README.md. Same legal caveat.
- **Maintenance:** last commit 2024-01-08 (an upstream merge). Last functional release **0.0.1.4** on 2023-10-27, which added the `IDD_SAMPLE_DRIVER_CONFIG` env var: https://github.com/ge9/IddSampleDriver/releases. `open_issues_count` 14. Single maintainer. Dormant.
- **Signing and install:** test certificate, with the roshkins install guide. Scoop package `iddsampledriver-ge9-np`. nefcon was added as a requirement in a 2022 commit. VDD's comparison table also labels it "Test cert.": https://github.com/VirtualDrivers/Virtual-Display-Driver#comparison-with-other-idds
- **Modes:** `C:\IddSampleDriver\option.txt`. The first line is the monitor count, then `w,h,hz` lines with integer Hz: https://github.com/ge9/IddSampleDriver/blob/0.0.1.4/option.txt. It is read once at device add (`loadOptions`, Driver.cpp ~L110). Changes need a driver disable/enable.
- `stoi` with no error handling means a malformed file can throw inside WUDFHost. That is an inference from the code; behaviour was not tested.
- No IPC, HDR, HW cursor or GPU selection. `MaxMonitorsSupported = numVirtualDisplays`. INF `IddCx0102`, x64 only.
- **Lock screen and Server:** undocumented.

## B3. MolotovCherry/virtual-display-rs (Rust IddCx driver)

Repo: https://github.com/MolotovCherry/virtual-display-rs. Not a fork. 911 stars.

**License:** MIT, "Copyright (c) 2024 Cherry": https://github.com/MolotovCherry/virtual-display-rs/blob/master/LICENSE. It is a Rust implementation, so the MS-PL lineage is less direct, but the design follows the sample (not code-audited). *For legal review:* it is the cleanest permissive license of the group.

**Maintenance**
- Last commit 2024-12-11, and only Dependabot bumps for months before that. Last push 2025-03-03.
- Last release **v0.3.1** on 2023-10-22: https://github.com/MolotovCherry/virtual-display-rs/releases
- 13 open issues (21 including PRs). One maintainer. Not archived.
- Newest issue, from 2026-11-19, reports a swap-chain processor leak of the acquired surface and DXGI refs: https://github.com/MolotovCherry/virtual-display-rs/issues/237
- Effectively unmaintained.

**Signing and install**
- Signed with the **project's own self-signed cert**. Users must run `install-cert.bat`, which runs `certutil -addstore root` **and** `TrustedPublisher`. Install is then by MSI, by Device Manager, or by `nefconc --create-device-node --hardware-id Root\VirtualDisplayDriver`: https://github.com/MolotovCherry/virtual-display-rs#installing-the-certificate
- Not test-mode, but the root-store install is a trust issue (my assessment).

**Windows:** "Windows 10 2004+ (x64 only)" (README). No ARM64, no Server statement.

**Modes and control**
- Named pipe `\\.\pipe\virtualdisplaydriver` with a JSON protocol: https://github.com/MolotovCherry/virtual-display-rs/blob/master/rust/driver-ipc/src/lib.rs
- The driver applies a new monitor list by `IddCxMonitorDeparture`, then re-arrival per changed monitor (rust/virtual-display-driver/src/ipc.rs ~L320-440). This is a per-monitor replug without reloading the adapter, which suits on-the-fly arbitrary resolutions better than VDD's full reload.
- Integer Hz only. Settings are persisted in the registry (per VDD's comparison; registry code not re-checked).

**Features**
- `MAX_MONITORS: u8 = 16` in code (context.rs L35); the README says "up to 10".
- `IddCxMonitorSetupHardwareCursor` is called (context.rs ~L295). VDD's comparison table says there is no HW cursor, but the source says otherwise.
- No HDR (open issue #31). No `IddCxAdapterSetRenderAdapter`.

**Security observation (source):** the pipe uses a **NULL DACL** (`SetSecurityDescriptorDacl(..., true, None, ...)`), with a comment saying it "will allow anyone access" (ipc.rs L132-150). Any local user can add, remove or reconfigure monitors. No advisories; no SECURITY.md: https://github.com/MolotovCherry/virtual-display-rs/security

---

## C. Other actively used options found

### C1. Looking Glass IDD (gnif/LookingGlass, `idd/`)

Source: https://github.com/gnif/LookingGlass/tree/master/idd

- **License: GPL-2.0-or-later.** File headers say "either version 2 of the License, or (at your option) any later version": https://github.com/gnif/LookingGlass/blob/master/idd/LGIdd/Device.cpp
- This is the only candidate found whose license is GPL-compatible with KasmVNC. *For legal review:* code reuse into KasmVNC is plausible license-wise, but the copyright holders' terms and the MS-PL sample lineage still need checking.
- **Maintenance:** commits on 2026-11-06 (master Atom feed). **B8-rc1** released 2026-11-06, with the IDD now "the recommended Windows server". B7 came out 2025-03-06: https://github.com/gnif/LookingGlass/releases/tag/B8-rc1
- **Signing:** the author's forum post (gnif, 2026-07-25) says it is "code signed" and needs no test mode. The signing authority is **unverified**: https://forum.level1techs.com/t/idd-driver-builds-are-available/253115
- **Install:** a unified NSIS installer (IDD, input driver, helper, optional IVSHMEM) per the B8-rc1 notes. Windows 10 1903+. HDR needs Win11 IddCx.
- **Modes:** dynamic resolution follows the client window ("automatically set to the client application's window size", forum post). In source, `SetResolution` → `RequestMode` → **replug the monitor**, with the comment "IddCxMonitorUpdateModes[2] does not invalidate Windows' cached mode list, so depart and re-arrive" (display/CDeviceContext.cpp ~L480-490). This is a directly relevant design precedent for KasmVNC.
- Fractional refresh up to 1000 Hz (release notes).
- **Monitors and GPU:** `MaxMonitorsSupported = 1` (CDeviceContext.cpp L305). It uses `IddCxAdapterSetRenderAdapter` with a preferred adapter (L376-385).
- **Pipe:** `\\.\pipe\LookingGlassIDD` with a restrictive DACL `D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;NS)(A;;GA;;;UD)(A;;GRGW;;;IU)` and `PIPE_REJECT_REMOTE_CLIENTS` (ipc/CPipeServer.cpp L44-66). Its hardening is markedly better than VDD or virtual-display-rs.
- **Caveat:** it is built around LG's own capture and transport (IVSHMEM/LGMP). The driver captures its own swap chain rather than leaving capture to DXGI Desktop Duplication. Reuse would mean taking the monitor and mode logic, not the shipped binary. Bare-metal (non-VM) use is not documented.
- ARM64, Server, and the lock screen are not documented.

### C2. ZakoDisplay / zako-vdd (qiin2333/zako-vdd)

Repo: https://github.com/qiin2333/zako-vdd. Used by Foundation Sunshine. VDD-derived (same `vdd_settings.xml`, `friendlyname`).

- MIT. 62 stars. Release dates not captured (rate-limited).
- Supports runtime create and destroy of displays and arbitrary custom resolutions. HDR Plus/SDR10 and Dolby Vision opt-in. XML plus registry plus an IOCTL control channel.
- x64 only. Windows 10 22H2+.
- The README tells users to add the driver cert as a **trusted root**. VDD's table lists ZakoDisplay 0.18.2 as "Test cert.".
- Maintainer count and last commit are **unverified**.

### C3. Other forks noted, not investigated

Search turned up peacepenguin, goldli, Scorpo999, Y-GM and baloukj (8/10-bit work credited by VDD). github.com/lizardbyte/virtual-display-driver returned 404 on 2026-12-09.

---

## Summary for KasmVNC "virtual_display"

| | License | Last release | Signing | Arbitrary size on the fly | GPU select | Pipe ACL | ARM64 |
|---|---|---|---|---|---|---|---|
| VDD 26.12.3 | MIT (+MS-PL lineage) | 2026-12-03 | SignPath Foundation Authenticode (not MS attestation, per CI) | XML edit + `RELOAD_DRIVER` (adapter re-init) | Yes, friendlyname/bus → SetRenderAdapter | Everyone:GA | Yes |
| roshkins | README MIT/CC0/PD, no file | 2022-11-22 (pre) | Self-signed, root store | No (recompile) | No | n/a | No |
| ge9 0.0.1.4 | Same as roshkins | 2023-10-27 | Test cert | No (option.txt + reload) | No | n/a | No |
| virtual-display-rs 0.3.1 | MIT | 2023-10-22 | Self-signed, root store | Yes, JSON pipe, per-monitor replug | No | NULL DACL | No |
| Looking Glass IDD B8-rc1 | GPL-2.0+ | 2026-11-06 | "Code signed" (authority unverified) | Yes, replug on client resize | Yes | Restricted SDDL | Unverified |

Inference: none is attestation-signed by Microsoft as far as could be verified. For a commercially shipped, resize-to-browser IDD, the evidence points to building and attestation-signing Kasm's own driver. The Looking Glass replug pattern and VDD's SetRenderAdapter/LUID approach are the useful references; VDD's pipe security model is not one to copy.
