# Windows virtual display driver for KasmVNC `virtual_display` mode — research and recommendation

Date: 2026-12-09. Branch context: `feature/FOUND-24_windows_support` (`win/kasmvncserver/`).
Status: research only. Nothing in the repository was changed, built or installed, and no driver was installed on this machine.

Evidence labels: **[V]** verified from the project's own repo/site or Microsoft docs; **[S]** second-hand source;
**[I]** my inference; **[U]** unverified / could not confirm. Raw research notes, with more URLs per claim:
`research-platform.md`, `research-vdd-forks.md`, `research-sudovda-parsec-rustdesk-amyuni.md` (in this folder).

> **Licensing statements in this report are input for Kasm legal/compliance, not legal advice.**

---

## 0. Launch scope decided by the user (2026-12-09) and what it changes

- **Windows 11 only; no Windows Server, no ARM64 at launch.**
  - The Server rule ("only loads dashboard signed drivers that pass the HLK tests") no longer gates launch, so phase 4
    (HLK/WHQL) drops out of the launch estimate unless Microsoft's client policy also ends up requiring it.
  - Remaining signing question: is attestation signing (now labelled "for testing scenarios"), or a Kasm Authenticode
    signature on a user-mode package, enough for a production install with Secure Boot on Win11? The PoC tests this.
  - Target IddCx 1.8+ (Win11 21H2) as the baseline API; HDR (1.10) is optional. Test on the Win11 releases Microsoft
    still services (verify the list at release time).
  - x64 only: NVENC is available; no ARM64 build or signing.
- **Login screen and/or SSO are required.** This adds work outside the driver:
  - *Login screen:* a SYSTEM service that creates the virtual monitor before anyone logs on and launches a capture/input
    process as SYSTEM in the console session, following the desktop switch to Winlogon (DXGI: only LOCAL_SYSTEM can see
    the secure desktop [V]). Same mechanism also covers UAC prompts and the lock screen.
  - *SSO:* a custom Windows **credential provider** (a COM DLL that LogonUI loads) that logs the user in with
    credentials handed over by the KasmVNC service after KasmVNC authentication. Two designs:
    password hand-off (simple, but Kasm must hold Windows passwords) or certificate logon with short-lived smart-card
    certificates from an enterprise CA, the approach Citrix's Federated Authentication Service takes [I, from general
    knowledge; verify]. Entra-ID-only machines need a different path [U].
  - Rough extra effort [I]: login-screen support 3–4 weeks; SSO credential provider 6–10 weeks (more for the
    certificate design), plus a security review, since a credential provider is part of Windows logon.
- Revised rough total for Windows 11 x64 with login-screen support: ~4–5 engineer-months; SSO adds ~1.5–2.5 months.
- **Follow-up decisions (2026-12-09):** no HDR at launch; login screen at launch, **no SSO** (SSO is post-launch).
  Kasm already has an EV code-signing certificate (used for MSIs) registered with a Microsoft developer account.
  - Check that the account is enrolled in the **Windows Hardware Developer Program** in Partner Center (the
    hardware dashboard), not only the app/Store side; attestation and HLK submissions go through the hardware
    dashboard, and the EV certificate signs the submitted CAB [V for the requirement; Kasm's enrolment U].
  - Then signing needs no new procurement: the PoC can submit a test build for attestation early and check whether
    the Microsoft-signed package installs on Win11 with Secure Boot on and no test mode.
  - Launch estimate: ~4–5 engineer-months (driver, server integration, SYSTEM service for login screen, MSI + signing).

---

## 1. Executive summary

**Recommendation: write our own small IddCx driver (path 1), starting from Microsoft's `IndirectDisplay` sample, with
a control API modelled on SudoVDA's IOCTL design and a resize technique borrowed (as design, not code, until legal
clears it) from the Looking Glass IDD. Ship it as a separate, separately licensed driver package that the server
talks to only over an IOCTL protocol.**

Why not fork or bundle:

- **Every open-source candidate is the Microsoft sample plus a few hundred lines.** VDD, SudoVDA, RustDeskIddDriver,
  ZakoDisplay, roshkins/ge9 all keep Microsoft's copyright header (MS-PL) [V]. A fork buys us little code, but inherits
  designs that don't fit us: VDD resizes by editing an XML file and reloading the whole adapter [V]; VDD and
  virtual-display-rs expose a control pipe that **any local user** can drive (`D:(A;;GA;;;WD)` / NULL DACL) [V, source
  reading, no advisory exists].
- **None of them is signed by Microsoft.** VDD is signed with a SignPath Foundation Authenticode certificate; SudoVDA,
  virtual-display-rs, roshkins, ge9 and Zako ask users to add a self-signed cert to the machine **Root** store [V]. We
  have to sign whatever we ship under Kasm's own identity regardless of path, so the signing work is the same for a
  fork and for our own driver.
- **The two drivers that are signed by their vendor are proprietary and not ours to redistribute**: Parsec VDD (Unity
  Terms of Service bar distribution to third parties [V]) and Amyuni usbmmidd (ad-supported free licence, paid
  commercial edition, package last updated 2021 [S]). RustDesk bundles Amyuni; we found no published permission [V].
- **The driver is small and the hard parts are ours anyway**: signing, install/rollback, the lease/watchdog, privacy
  mode, GPU pinning and mapping resize onto `setScreenLayout` live mostly in KasmVNC, not in the driver.

**Fallback if the first choice fails:**

- *If building/maintaining our own driver slips:* fork **SudoVDA** (MIT/CC0 on top of MS-PL; its IOCTL API is already
  add-display(W,H,Hz) / remove / set-render-adapter-LUID / ping-watchdog — almost exactly our design [V]); harden its
  device ACL and re-sign it as Kasm. Dormant upstream (last push 2025-04-14) means little divergence cost.
- *If signing is the blocker (no Microsoft signature obtainable for our target OSes):* `virtual_display` stays an
  opt-in, documented "bring your own IDD" mode that drives VDD (MIT, active, signed, x64+ARM64) through its pipe with a
  fixed mode list, while `console` remains the supported mode. Not shippable as an enterprise default because of VDD's
  world-writable pipe and whole-adapter reloads.

**Biggest risks to retire first (proof of concept):**

1. Does DXGI Desktop Duplication work on an IddCx output whose render adapter is the NVIDIA GPU, feeding NVENC? Strongly
   inferred yes, not documented by Microsoft [I].
2. Signing: Microsoft re-labelled attestation signing in April 2026 as "for testing scenarios" [V], and Windows Server
   2016+ "only loads dashboard signed drivers that successfully pass the HLK tests" [V]. Whether that applies to a UMDF
   (user-mode) display driver, and whether a software-only virtual display can pass the IDD HLK requirement, is
   unverified. This decides whether Server 2022/2025 is reachable at all.

---

## 2. What KasmVNC needs from the driver (from the current code)

- `WinDesktop::setScreenLayout` (`win/kasmvncserver/WinDesktop.cxx:349`) already handles a non-console mode by finding
  an exact `EnumDisplaySettingsW` match (32 bpp), calling `ChangeDisplaySettingsExW`, then re-opening DXGI duplication.
  It refuses layouts with more than one screen. So the driver only has to **make the requested W×H appear in the mode
  list on demand**; the commit path exists.
- `DxgiCapture::initDxgi` picks an output by a global index across adapters (`DxgiCapture.cxx:356`). A virtual monitor
  that is removed and re-added on resize can change that ordering, so the server must select the output by the IDD's
  target ID / adapter LUID (via `QueryDisplayConfig`), not by index.
- Hardware encoding is NVENC-only (`win/BUILDING-windows.md`), so the virtual monitor must be rendered on the NVIDIA
  adapter or duplication lands on the wrong GPU (the same failure the hybrid-laptop note already describes).
- The server runs as the logged-in user and cannot see the secure desktop; a SYSTEM service is "future work"
  (`win/BUILDING-windows.md` Limitations).

---

## 3. Candidate comparison

| Candidate | License (for legal review) | Activity (as of 2026-12-09) | Signing / install | Windows / Server / ARM64 | Arbitrary size on the fly? Control channel | Monitors | HDR | HW cursor | GPU render-adapter pick | Notable issues |
|---|---|---|---|---|---|---|---|---|---|---|
| **Microsoft `IndirectDisplay` sample** | MS-PL (repo-wide) [V] | Last code change 2020-06 (multi-monitor); build/INF tweaks 2024 [V] | Unsigned; build yourself. Sample app creates device with `SwDeviceCreate` [V] | Win10+; x64 + ARM64 configs [V]; Server: IddCx table lists 2019/2022 [V] | No: fixed EDIDs + fixed mode list 4K→1024×768; no control channel [V] | 3 [V] | No | Not set up [V] | Uses LUID from `AssignSwapChain`; never calls `SetRenderAdapter` [V] | — (reference code) |
| **VDD** (VirtualDrivers/Virtual-Display-Driver, ex-itsmikethetech) | MIT, LICENSE added 2024-12-10, over MS-PL sample code [V] | Very active: 26.12.3 on 2026-12-03; ~1 main maintainer; 206 open issues+PRs [V] | SignPath Foundation Authenticode via CI; not attestation/WHQL [V]. Install via its Control app (devcon), Device Manager, WinGet [V] | Win10/11; HDR needs 11 23H2+; ARM64 packages [V]; Server unofficial, mixed reports [V] | Partly: modes from `C:\VirtualDisplayDriver\vdd_settings.xml`; text pipe `\\.\pipe\MTTVirtualDisplayPipe`; new size = edit XML + `RELOAD_DRIVER` (whole adapter) [V] | Configurable [V] | 10/12-bit HDR [V] | Yes [V] | Yes, friendly name → LUID → `IddCxAdapterSetRenderAdapter` [V] | Pipe grants Everyone full access [V, source]; #173 black login screen on 24H2+NVIDIA; #531 IddCx watchdog kills driver during swapchain assign (fix on master) [V] |
| **SudoVDA** (Apollo) | README only: "MIT and CC0 or Public Domain" for author's changes; no LICENSE file; MS-PL lineage [V] | Dormant: last push 2025-04-14, no releases [V]; Apollo (GPL-3.0) active | Self-signed; Apollo installer adds cert to Root + TrustedPublisher [V] | Server/ARM64 undocumented [U] | **Yes**: IOCTL add display with W/H/Hz (640×480–7680×4320, ≤500 Hz), remove by GUID, set render adapter, ping [V] | Default max 10 (registry) [V] | Yes (full on 11 24H2) [V] | [U] | Yes, IOCTL with LUID [V] | Displays removed after 3 s without ping (watchdog) [V]; IOCTLs `FILE_ANY_ACCESS` [V]; Apollo #940 BSOD with GPU partitioning [V] |
| **RustDeskIddDriver** | MS-PL [V] | Tag v0.4 (2023) but commits to 2026-11-25 incl. "HLK display lifecycle" [V] | [U] | [U] | **Yes**: IOCTL plug-in/out + `UPDATE_MONITOR_MODE` with arbitrary list [V] | [U] | [U] | [U] | [U] | RustDesk master actually ships Amyuni, not this [V] |
| **Parsec VDD** (+ nomi-san/parsec-vdd wrapper) | Driver proprietary, Unity ToS: non-transferable, no distribution to third parties (§17.2(b)), no reverse engineering [V]; wrapper MIT [V] | Wrapper last push 2026-05-15 [V] | Signed per wrapper; WHQL [U] | Win10, Server 2019+ [S]; ARM64 [U] | No: presets ≤4K@240 + ≤5 registry custom modes read at connect [V] | 8/16 conflicting (product: 3) [V] | No [V] | Yes [V] | Yes, IOCTL LUID [V] | Displays drop after ~1 s without ping; conflicts with Parsec privacy mode [V] |
| **Amyuni usbmmidd_v2** | Proprietary: free ad-supported with acknowledgement, paid commercial edition [S] — get text from Amyuni | Zip last modified 2021-09-09 [V, HTTP header] | Signed by Amyuni; WHQL [U]. `deviceinstaller64 install`, `enableidd 1/0` [S] | "Windows 10" [S]; Server/ARM64 [U] | No, limited modes [S] | 4 [S] | [U] | [U] | [U] | Used by RustDesk, which re-hosts the zip [V] |
| **virtual-display-rs** (MolotovCherry) | MIT, Rust [V] | Unmaintained: v0.3.1 2023-10-22; only Dependabot since [V] | Self-signed, cert into Root + TrustedPublisher; MSI/nefconc [V] | Win10 2004+, x64 only [V] | Yes: JSON pipe `\\.\pipe\virtualdisplaydriver`, re-adds one monitor per change; integer Hz [V] | 16 in code [V] | No | Yes (source) [V] | No [V] | Pipe NULL DACL [V]; #237 DXGI reference leak (2026-11-19) [V] |
| **Looking Glass IDD** (gnif/LookingGlass `idd/`) | GPL-2.0-or-later headers [V]; MS-PL lineage to check | Active: B8-rc1 2026-11-06 [V] | "Code signed" per author post; signer [U] | Win10 1903+ [V] | Yes: on client resize, removes and re-adds the monitor because `UpdateModes` doesn't clear Windows' cached mode list (source comment) [V] | 1 [V] | [U] | [U] | Yes [V] | Pipe locked down (SYSTEM/services full, interactive RW, remote denied) [V]; tied to LG shared-memory transport |
| **ZakoDisplay** (qiin2333/zako-vdd) | MIT, VDD-derived [V] | [U] | Test cert in Root [V, VDD comparison table] | x64, Win10 22H2+ [V] | Yes, runtime create/destroy, custom sizes; XML/registry/IOCTL [V] | [U] | [U] | [U] | [U] | — |
| roshkins / ge9 IddSampleDriver forks | README "MIT and CC0…", no LICENSE; MS-PL lineage [V] | Dormant (2023/2024) [V] | Self-signed / test cert [V] | ge9 x64 only [V] | No (hard-coded / `option.txt` at start) [V] | 1 / file | No | No | No | — |

Not found: any vendor selling an IddCx SDK/OEM licence that we could verify (RealVNC/Splashtop have their own drivers;
their pages refused automated fetches) [U]. Upstream Sunshine has no driver of its own [V].

---

## 4. Platform facts that shape every path

- **IddCx versions** ([V], learn.microsoft.com `iddcx-versions`, updated 2026-04): 1.4 (Win10 1903) adds
  `IddCxAdapterSetRenderAdapter`; 1.7 = Server 2022; 1.8 = Win11 21H2; 1.9 = Win11 22H2 (no UMDF process pooling; INF
  must set `DeviceGroupId`); 1.10 = Win11 23H2/24H2 (HDR10 / wide colour via `UpdateModes2`, `QueryHardwareCursor3`,
  `ReleaseAndAcquireBuffer2`); 1.11 prerelease (D3D12, DisplayID-only). **Server 2025 is not in the table [U].**
  `IddCxMonitorSetupHardwareCursor` and `IddCxMonitorUpdateModes` exist since 1.0.
- **Render adapter:** `IddCxAdapterSetRenderAdapter` takes a preferred LUID, honoured "where possible"; the actual
  adapter is reported in `EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN`. Changing it with monitors active recreates swapchains,
  so set it before adding monitors. Microsoft's Intel+NVIDIA example shows DXGI enumerating the monitor on the
  preferred (NVIDIA) adapter [V].
- **Arbitrary modes:** `IDDCX_ADAPTER_FLAGS_ALL_TARGET_MODES_MONITOR_COMPATIBLE` (1.10) is documented for remote IDDs
  sized "based on a client window size"; applicability to a console IDD [U]. Practical technique today: report a
  mode list containing the requested size, and remove/re-add the monitor if Windows keeps the old cached list (Looking
  Glass) [V].
- **Process/security model:** the IDD runs in Session 0; `WUDFHost.exe` "usually runs in the LocalService account" [V].
  UMDF can't use `WdfDeviceInitAssignSDDLString` (KMDF-only); the device security descriptor goes in the INF [V].
- **Duplication:** `DuplicateOutput` — "only an application that runs at LOCAL_SYSTEM can access the secure desktop";
  returns `DXGI_ERROR_UNSUPPORTED` across desktop switches; 4 duplicating processes per session by default [V]. No
  Microsoft page states duplication works on IddCx outputs; DXGI enumerates them like any output, and community
  products (Apollo/Sunshine, RustDesk) capture them this way [I, strong].
- **Signing** ([V] unless marked):
  - "User-mode drivers don't require digital signing but we recommend it"; driver *packages* must be signed for
    installation to proceed. Whether a non-Microsoft Authenticode signature (Kasm EV cert or a cert in
    TrustedPublisher) is enough to install a UMDF display package with Secure Boot on, on Win11 24H2+ and Server [U] —
    community reports say it worked on x64 and failed on ARM64 [S].
  - Attestation signing (Partner Center, EV cert + Hardware Developer Program) is now titled "Attestation signed
    drivers for testing scenarios" (page updated 2026-04-14): not distributed via Windows Update for retail, not
    Windows Certified.
  - "Windows Server 2016 and greater doesn't accept attested device and filter driver signing submissions" and "only
    loads dashboard signed drivers that successfully pass the HLK tests". Whether this load rule applies to UMDF [U].
  - HLK IDD test "Indirect Display Mode Change" → requirement `Device.Graphics.IndirectDisplay.Wired.Base` (Win10
    x86/x64/Arm64, Server 2016 x64). Whether a software-only virtual display can be certified under a "Wired" IDD
    requirement [U]. Disabling the IddCx watchdog fails HLK.
  - Test signing (`bcdedit /set testsigning on`) requires Secure Boot off and shows a "Test Mode" watermark — fine for
    development, unacceptable for customers.
  - Microsoft's 2026-03-26 post removes trust in cross-signed **kernel** drivers on Win11 24H2/25H2/26H1 and Server 2025
    (evaluation mode from the April 2026 update). It does not mention UMDF or attestation.
- **Install:** `pnputil /add-driver x.inf /install` (1607+), `/delete-driver /uninstall /force`, `/remove-device`
  (2004+). pnputil cannot create a root/software device; use `SwDeviceCreate` (admin; device disappears when the
  handle closes unless `SwDeviceSetLifetime(SWDeviceLifetimeParentPresent)`) or `devcon install`. DIFx (DPInst / MSI
  DIFxApp) deprecated since Win10 1607; use PnPUtil or `DiInstallDriver`/`UpdateDriverForPlugAndPlayDevices` from an
  MSI custom action. `DiRollbackDriver` = Device Manager rollback; one backup driver kept [V].
- **ARM64:** IddCx and the HLK test support ARM64 [V]; NVENC does not exist on Windows on ARM [I], so ARM64 would mean
  software encoding.

---

## 5. Pitfalls by path

### Path 1 — write our own (recommended)

- **Signing (shared with path 2):** needs an EV certificate and a Hardware Developer Program (Partner Center) account
  under Kasm. Attestation now being "for testing scenarios" means production may be expected to go WHQL/HLK [V]; HLK
  needs a lab (two machines, HLK controller) and must pass `Device.Graphics.IndirectDisplay.*` tests [V], with the
  "Wired" fit for a virtual display unverified. Budget the HLK effort before promising Server support.
- **Install/upgrade/removal:** root-enumerated device via `SwDeviceCreate` in a SYSTEM service or MSI custom action;
  set lifetime to parent-present; reverse it before uninstall. Upgrade: `pnputil /add-driver /install` with a higher
  `DriverVer`; the server must tolerate the monitor vanishing mid-session. Rollback is per-driver-store, one level.
  Removing the device must leave the physical displays active (restore topology first).
- **Security:** the control interface is the attack surface. Use a device interface + IOCTLs (no named pipe), set an
  INF SDDL allowing only SYSTEM and Administrators (and, if needed, a dedicated KasmVNC service SID), use buffered
  I/O, validate every field (size bounds, refresh bounds, monitor count), and cap monitor count. Anyone who can drive
  it can create a monitor that windows move onto, i.e. hide UI from the local user — treat that as a privilege.
  Do not copy VDD's/virtual-display-rs' world-writable pipes; copy Looking Glass's restrictive ACL idea.
- **Fit with our design:**
  - *Capture:* keep DXGI Desktop Duplication first — it needs no driver-side frame path. Later, consider exporting
    frames from the driver's swapchain (Looking Glass does this) because the driver sees every composed frame,
    potentially including the secure desktop and logon screen without a SYSTEM capturer [I, needs testing]; but that
    adds a Session-0→user-session shared-texture channel that needs its own ACL design.
  - *GPU pinning:* the server (or service) passes the NVENC GPU's LUID; the driver calls `SetRenderAdapter` before
    `IddCxMonitorArrival`, checks the LUID reported in `AssignSwapChain`, and the server creates its D3D11 device and
    NVENC session on the adapter that enumerates the output.
  - *Resize → `setScreenLayout`:* in `virtual_display` mode, IOCTL "set mode W×H" → driver updates the mode list (or
    departs/re-arrives the monitor with a new EDID/mode list) → existing `EnumDisplaySettings` exact-match +
    `ChangeDisplaySettingsExW` path commits it → DXGI duplication recreated. Clamp to even sizes and the driver's max;
    debounce browser resize storms (arrive/depart costs a second or more [I]). Multi-screen layouts map to N monitors
    later.
  - *Privacy mode:* `SetDisplayConfig` deactivating physical paths **without** `SDC_SAVE_TO_DATABASE`, so a reboot
    restores them [design, verify on hardware]. Note BUILDING-windows.md: when the display is "off" Windows gives
    capturers black frames — detaching paths is different from powering off, but must be tested.
  - *Watchdog:* two layers — (a) a driver-side lease like SudoVDA's ping (monitor removed if the server stops pinging),
    and (b) the separate SYSTEM service that restores the saved physical topology (`SetDisplayConfig` with
    `SDC_USE_DATABASE_CURRENT`) if the lease lapses. Removing the only active display while physical ones are detached
    must be tested: Windows' fallback behaviour there is [U].
  - *Local input wins:* the service watches local input (raw input / `GetLastInputInfo` in the console session) and ends
    privacy mode; independent of the driver.
- **Ongoing cost:** IddCx is a stable, versioned DDI; target **IddCx 1.4** (Win10 1903+, includes SetRenderAdapter)
  and light up 1.10 HDR features only when `IddCxGetVersion` reports them. Expect a test pass per Windows feature
  update and per NVIDIA driver branch (VDD #173 and #531 show the class of regression: IddCx watchdog, NVIDIA + 24H2
  boot) [V].
- **Upstream risk:** low — upstream is Microsoft's sample, which has barely changed since 2020.

### Path 2 — fork (SudoVDA is the best base; VDD second)

- Same signing/install/security work as path 1; we must re-sign with our own identity regardless.
- SudoVDA: undocumented licence file (README statement only) [V] — legal must decide whether that is sufficient; IOCTLs
  use `FILE_ANY_ACCESS` and installer trusts a root cert, both must change. Dormant upstream = no merge burden, but also
  no help.
- VDD: large surface (XML config, pipe, HDR, EDID parsing, auto-resolution) we would mostly delete; the resize model
  (reload adapter) is wrong for us; fast-moving upstream (monthly releases) means diverging quickly and losing fixes
  like #531 unless we track them.
- Benefit over path 1 is small: weeks saved on driver plumbing at most, against inheriting code we must audit.

### Path 3 — use as-is

- Parsec VDD and Amyuni: proprietary; distribution not permitted / unclear [V]/[S]. Legal blocker before anything else.
- VDD as-is: MIT, signed by SignPath Foundation, active, ARM64 — the only plausible open-source as-is option. But: its
  pipe lets any local user change GPU/display count/reload the driver [V]; arbitrary resize means rewriting
  `C:\VirtualDisplayDriver\vdd_settings.xml` and reloading the adapter [V]; Server is unofficial [V]; the signature is
  SignPath Foundation's, not Kasm's or Microsoft's, so trust and support depend on a third party.
- Dependency risk: one main maintainer; licence was added only in 2024-12 [V], so licence stability is a question;
  upgrades of a shared machine-wide driver can be done by other software (Apollo, VDD's own app) underneath us.
- Useful as a **development/PoC stand-in** on a test VM, not as the shipped component.

---

## 6. Open questions

For legal/compliance (not legal advice):

1. KasmVNC is GPLv2-or-later. Is a separately installed driver package under MS-PL (or MIT-over-MS-PL), talking to the
   server only via IOCTLs, acceptable to ship in the same installer ("mere aggregation")? The FSF lists MS-PL as
   GPL-incompatible [V, per research notes]. What licence should Kasm's own driver carry (MS-PL to match the sample?).
2. If we take design or code from Looking Glass (GPL-2.0+, also built on the MS-PL sample), what is permitted?
3. SudoVDA states its licence only in a README ("MIT and CC0 or Public Domain") — sufficient for a fork?
4. Parsec VDD (Unity ToS) and Amyuni usbmmidd: confirm we cannot redistribute without a commercial agreement; is an
   Amyuni commercial licence worth pricing as an emergency fallback?
5. Microsoft Hardware Developer Program agreement terms, EV certificate ownership, and who at Kasm owns the signing
   identity.

For the user / product:

6. Which OSes must `virtual_display` support at launch: Win10/11 client only, or Server 2022/2025 too? Server likely
   forces WHQL/HLK [V for kernel/device drivers; U for UMDF].
7. Is ARM64 in scope? (No NVENC there [I].)
8. Must the virtual display be usable at the logon screen / with nobody logged in? That needs the SYSTEM service and
   either a SYSTEM capturer or driver-side frame export.
9. HDR in v1, or later?
10. Should `virtual_display` coexist with a local user on the physical monitor (extend), or always use privacy mode?

---

## 7. Effort estimate (recommended path, rough, one experienced Windows engineer)

| Phase | Scope | Estimate |
|---|---|---|
| 0. PoC (de-risk) | On a test VM/box with an NVIDIA GPU and test signing: build the MS sample, add SetRenderAdapter + one IOCTL; confirm DXGI duplication + NVENC on the IDD output; confirm resize by mode-list update vs re-arrival | 1–2 weeks |
| 1. Driver MVP | IddCx 1.4 baseline; device interface + IOCTLs (add/remove/set-mode/set-adapter/ping); lease; INF SDDL; hardware cursor; bounds checks; ARM64/x64 builds | 4–6 weeks |
| 2. Server integration | `virtual_display` mode in `WinDesktop`/`DxgiCapture` (select output by target ID, resize path, debounce); privacy mode; SYSTEM watchdog service; local-input-wins | 3–5 weeks |
| 3. Packaging & signing | EV cert, Partner Center account, attestation for client builds; MSI with `SwDeviceCreate`/pnputil custom actions, upgrade, uninstall, rollback testing | 2–3 weeks + account/cert lead time |
| 4. HLK / WHQL (if Server or Microsoft insists for production) | HLK lab, `Device.Graphics.IndirectDisplay` tests, fixes | 3–6 weeks, feasibility unverified |
| Ongoing | Regression pass per Windows feature update and NVIDIA driver branch | ~1 week per Windows release |

Total to a signed client-Windows release: roughly **3–4 engineer-months**; add 1–1.5 months if Server/WHQL is required.
These are judgement-based estimates [I].

**First PoC step:** on a *separate* test machine or VM with an NVIDIA GPU (never the machine the user is connected
through — installing an IDD reshuffles displays), enable test signing, build Microsoft's `video/IndirectDisplay`
sample, add one `IddCxAdapterSetRenderAdapter` call with the NVIDIA LUID, install it with `SwDeviceCreate` from the
sample app, and run the current `kasmvncserver.exe -Output <idd index>` against it. Success criteria: duplication
opens on the IDD output, frames update, NVENC encodes, and a `ChangeDisplaySettingsExW` to a sample mode recreates
duplication cleanly. In parallel, test whether a Kasm-signed (non-Microsoft) UMDF package installs with Secure Boot on
Win11 24H2+ and Server 2022/2025 — that single result decides how much of phase 4 is mandatory.

---

## 8. Sources

Microsoft platform
- https://github.com/microsoft/Windows-driver-samples/tree/main/video/IndirectDisplay — sample contents, fixed modes, 3 monitors, x64/ARM64 configs
- https://github.com/microsoft/Windows-driver-samples/commits/main/video/IndirectDisplay — last code change 2020-06, 2024 build/INF changes
- https://github.com/microsoft/Windows-driver-samples/blob/main/LICENSE — MS-PL
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions — IddCx version ↔ Windows build table
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.4-updates-for-console-and-remote-idds — SetRenderAdapter, remote IDDs
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.9-updates — DeviceGroupId / no process pooling
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.10-updates — HDR, ALL_TARGET_MODES_MONITOR_COMPATIBLE
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1-dot-11-updates — 1.11 prerelease features
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxadaptersetrenderadapter — render-adapter preference semantics
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxmonitorupdatemodes — dynamic mode list
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxmonitorsetuphardwarecursor — hardware cursor since 1.0
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview — IDD runs in Session 0
- https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-debugging — IddCx watchdog
- https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/umdf-driver-host-process — WUDFHost LocalService
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdfdevice/nf-wdfdevice-wdfdevicecreatedeviceinterface — UMDF device interfaces
- https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdfdevice/nf-wdfdevice-wdfdeviceinitassignsddlstring — KMDF-only SDDL API
- https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/specifying-wdf-directives-in-inf-files — UMDF INF security defaults
- https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgioutput1-duplicateoutput — secure desktop needs LOCAL_SYSTEM, 4-process limit
- https://learn.microsoft.com/en-us/windows-hardware/drivers/install/windows-driver-signing-tutorial — user-mode drivers signing guidance
- https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-attestation — attestation "for testing scenarios"; Server only loads HLK-passed dashboard-signed drivers
- https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings — signing offerings
- https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option — test signing, Secure Boot
- https://learn.microsoft.com/en-us/windows-hardware/test/hlk/testref/3c2be2fe-06c8-4dcd-ad1e-35a42018d63b — IDD HLK test and requirement
- https://techcommunity.microsoft.com/blog/windows-itpro-blog/advancing-windows-driver-security-removing-trust-for-the-cross-signed-driver-pro/4504818 — 2026 kernel-driver trust change
- https://support.microsoft.com/en-US/Windows/Hardware/Drivers/the-windows-driver-policy — Windows driver policy
- https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/pnputil-command-syntax — pnputil commands
- https://learn.microsoft.com/en-us/windows/win32/api/swdevice/nf-swdevice-swdevicecreate and .../nf-swdevice-swdevicesetlifetime — software device creation/lifetime
- https://learn.microsoft.com/en-us/windows-hardware/drivers/install/difx-guidelines — DIFx deprecation
- https://learn.microsoft.com/en-us/windows-hardware/drivers/install/functions-that-simplify-driver-installation — DiInstallDriver, DiRollbackDriver
- https://community.osr.com/discussion/comment/301670 , https://community.osr.com/discussion/comment/303838 — community reports on self-signed UMDF / ARM64 [S]

VDD and sample forks
- https://github.com/VirtualDrivers/Virtual-Display-Driver (+ /blob/master/LICENSE, /commits/master/LICENSE, /releases, /wiki/Installation, #comparison-with-other-idds) — licence, activity, install, feature table
- https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/master/.github/workflows/ci-validation.yml — SignPath signing
- https://github.com/VirtualDrivers/Virtual-Display-Driver/blob/26.12.3/Common/Include/AdapterOption.h — GPU selection via SetRenderAdapter
- https://github.com/VirtualDrivers/Virtual-Display-Driver/issues/173 , /issues/531 (also #199, #377, #393, #416, #463, #529, #538) — known bugs, Server reports
- https://github.com/VirtualDrivers/Virtual-Driver-Control — companion app (licence unverified)
- https://github.com/roshkins/IddSampleDriver , https://github.com/ge9/IddSampleDriver (+ option.txt) — dormant forks
- https://github.com/MolotovCherry/virtual-display-rs (+ LICENSE, driver-ipc/src/lib.rs, issues/237) — Rust IDD, pipe, leak
- https://github.com/gnif/LookingGlass/tree/master/idd , .../idd/LGIdd/Device.cpp , releases/tag/B8-rc1 , https://forum.level1techs.com/t/idd-driver-builds-are-available/253115 — GPL-2.0+, replug-on-resize, signing claim
- https://github.com/qiin2333/zako-vdd — ZakoDisplay

SudoVDA / Parsec / RustDesk / Amyuni
- https://github.com/SudoMaker/SudoVDA , .../Common/Include/sudovda-ioctl.h — licence statement, IOCTL API, watchdog
- https://github.com/ClassicOldSong/Apollo/blob/master/src/platform/windows/virtual_display.cpp — how Apollo drives SudoVDA
- https://github.com/ClassicOldSong/Apollo/blob/master/src_assets/windows/drivers/sudovda/install.bat — self-signed cert into Root/TrustedPublisher
- https://github.com/ClassicOldSong/Apollo/issues/940 , /issues/163 — known issues
- https://github.com/SunshineStream/Sunshine/blob/master/docs/configuration.md — Sunshine has no own driver
- https://github.com/LizardByte/Sunshine/security/advisories/GHSA-ph75-mgxh-mv57 — Sunshine host advisory (not driver)
- https://github.com/nomi-san/parsec-vdd , .../core/parsec-vdd.h , .../docs/PARSEC_VDD_SPECS.md — Parsec VDD IOCTLs, limits
- https://unity.com/legal/terms-of-service , https://unity.com/legal/parsec-additional-terms — Parsec redistribution restrictions
- https://github.com/rustdesk/rustdesk/blob/master/src/virtual_display_manager.rs , .../.github/workflows/flutter-build.yml — RustDesk uses Amyuni, bundles it
- https://github.com/rustdesk-org/RustDeskIddDriver , .../RustDeskIddDriver/Public.h — MS-PL IDD with arbitrary-mode IOCTL
- https://github.com/rustdesk-org/rdev/releases/tag/usbmmidd_v2 — RustDesk's re-hosted Amyuni zip
- https://www.amyuni.com/downloads/usbmmidd_v2.zip — Amyuni package (HTTP headers only; not downloaded)
- https://github.com/Eliot-code/Truedesk — second-hand quote of Amyuni licence terms [S]
