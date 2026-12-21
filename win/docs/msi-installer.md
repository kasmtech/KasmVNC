# Windows MSI installer

Status: **decided 2026-12-17, implementation started.** The decisions are in
[section 0](#0-decisions); where an older recommendation below differs, the
decision wins and the section says so. The questions for legal in
[section 7.1](#71-for-kasm-legalcompliance) are still open.

Evidence labels, as in the other Windows docs: **[V]** verified (repository
code read, a command run here, or a cited page), **[I]** inference,
**[U]** unverified. Sources are listed in [section 9](#9-sources).
Licensing, agreement and redistribution questions are listed for Kasm
legal/compliance in [section 7.1](#71-for-kasm-legalcompliance); nothing here
is a legal conclusion.

## 0. Decisions

Made by the product owner on 2026-12-17:

| Topic | Decision |
|---|---|
| Driver delivery | Package registry pin (section 3). The driver project gets its own pipeline to build, sign and publish the package. |
| Signing order | First a working, tested MSI (unsigned). Then sign it, and the Kasm binaries, with Kasm's EV certificate and test installing on a machine with Secure Boot on. That test also answers whether the EV-only driver signature is enough (driver `docs/signing.md` §3B). |
| Features | **Virtual Display** and **SSO** are checkboxes, **checked by default**, each with a short explanation in the feature tree. Silent install: `INSTALL_VIRTUAL_DISPLAY=0/1`, `INSTALL_SSO=0/1` (default 1). |
| Session mode default | New value `windows.session_mode: auto`, the Windows default: `virtual_display` when the driver is installed, otherwise `console`. An explicit `virtual_display` without the driver is an error that says how to fix it. |
| Authentication default | `security.authentication.identity_source: os` on Windows (web logins are Windows accounts). Owners: `BUILTIN\Administrators`; users: the local group **`KasmVNC Users`**, created by the installer (and by `-InstallService`), removed at uninstall only if empty; viewers: none. |
| SSO default | New value `windows.sso.mode: auto`, the Windows default: `password` when the credential provider is registered and `identity_source` is `os`, otherwise `none`. An explicit `password` without the provider logs Admin event 1050. |
| VC++ runtime | **Prerequisite**, not shipped with KasmVNC: Kasm does not own runtime security updates. The MSI refuses to install without a new enough Visual C++ v14 redistributable (section 4.4). |
| Third-party DLLs | Not signed with Kasm's certificate. Only Kasm's own binaries are signed: `kasmvncserver.exe`, `kasmvncpasswd.exe`, `KasmVNCCredentialProvider.dll`. |
| Supported OS | Windows 11 **25H2** and later (build 26200 [I: build number to confirm on Microsoft's release information page]); Windows Server **2019** and later. On Windows Server the Virtual Display feature is not offered (attestation-signed drivers are not accepted there [V, S11]); the server runs in `console` mode. |
| Service | Started at the end of install. |
| Firewall | Program rule, Domain and Private profiles. |
| Uninstall | Offers removing `%ProgramData%\KasmVNC` (`PURGEDATA=1`; default keeps it). |
| Version | The MSI version is the KasmVNC version (tag `v1.5.2` → `1.5.2`); branch builds use the next version (at least `.ci/base_version`), same-version upgrades allowed, the pipeline number in the ignored fourth field (section 5.6). |
| S3 | The zip and the MSI are both uploaded. |
| WiX licence | WiX 7's OSMF EULA **accepted provisionally** (2026-12-17) so development and CI can continue. The legal review and the fee are tracked in **FOUND-45**, which blocks FOUND-24 and must be resolved before the MSI is published (section 7.1 item 7). |
| Runner | `kasm-windows2022` set-up (protected runner, enabling it for KasmVNC, WiX and signing tools) is walked through with the user when the signed job is built. |

## 1. Summary

| Question | Recommendation |
|---|---|
| How the driver gets in | **Not a submodule.** The driver project publishes a built, signed driver package to its GitLab package registry, by version. KasmVNC pins version + SHA-256 in a file in the repository, and the MSI job downloads and verifies it. The copied `kvd_ioctl.h` stays copied, and a CI check compares it with the header inside the pinned package. |
| Tooling | **WiX Toolset v7** (`wix` .NET tool or SDK-style `.wixproj`, version pinned; its binary-release EULA and maintenance fee go to legal first), hand-written `.wxs` in `win/installer/`. One per-machine x64 MSI, no bootstrapper. Service, Event Log manifest, credential provider, firewall rule and folder ACLs are declarative MSI tables. Only the driver needs a custom action: new `kasmvncserver.exe -InstallDriver` / `-UninstallDriver` verbs that call SetupAPI, not `pnputil` text parsing. |
| VC++ runtime | **Prerequisite** (decided; section 0): the MSI checks for the Visual C++ v14 redistributable and refuses to install without it. The zip documents it. |
| Pipeline | Keep `windows_x64_build` on the hosted runner. Add an MSI job: unsigned on the hosted runner for every branch, signed on Kasm's own Windows runner for protected refs only (DigiCert KeyLocker, as kasm-desktop-service and the driver draft do). Add an install/upgrade/uninstall test job on a fresh hosted runner. Upload the MSI from the existing Linux upload job. |
| ADMX/ADML | In the MSI under `policy\` (as in the zip today), plus a separate `KasmVNC-policy-templates_<version>.zip` download for the domain central store. Copying into `%WINDIR%\PolicyDefinitions` is an optional feature, off by default. |

## 2. What the installer ships and sets up

From `win/CMakeLists.txt`, `win/credprov/CMakeLists.txt`, `Service.cxx`,
`EventLog.cxx`, `SsoBroker.cxx` and the driver repository [V]:

| Item | Source today | In the MSI |
|---|---|---|
| `kasmvncserver.exe`, `kasmvncpasswd.exe` | `cmake --install` | Feature **Server** (required), `[ProgramFiles64Folder]KasmVNC` |
| vcpkg DLLs (FFmpeg, OpenSSL, x264, x265, libdatachannel, …; 28 in the current install tree) | copied next to the exe by vcpkg applocal | Server |
| VC++ runtime: `VCRUNTIME140.dll`, `VCRUNTIME140_1.dll`, `MSVCP140.dll`, `MSVCP140_ATOMIC_WAIT.dll` | **missing**: the cause of 0xC0000135 on clean machines. `dumpbin /dependents` over every exe/DLL in the install tree lists exactly these four [V]. The UCRT is part of Windows 10 and later [V, S6] | Not shipped: a prerequisite the MSI checks for (section 4.4) |
| `kasmvnc_defaults.yaml`, `kasmvnc_windows.yaml` | `cmake --install` | Server. Never edited by admins; overwritten on upgrade |
| `kasmvnc-events.man` | `cmake --install`; registered by `-InstallService` with `wevtutil im` | Server; registered by the MSI (section 4.3) |
| `www\` (kasmweb `dist`) | `build_www` artifact | Server. About 100+ files, harvested at build time |
| `KasmVNCCredentialProvider.dll` | `win/credprov`, static CRT (LogonUI cannot load app-local CRT DLLs) | Feature **SSO**, on by default |
| Credential provider registration | `-InstallCredentialProvider`: two HKLM registry keys | SSO, as MSI registry rows |
| Kasm Virtual Display driver: `KasmVirtualDisplay.inf`, `.dll`, `.cat` | driver repo; installed by hand with `pnputil` | Feature **VirtualDisplay**, files under `driver\`, staged by a custom action |
| `policy\KasmVNC.admx`, `policy\en-US\KasmVNC.adml` | `cmake --install` | Server (files only). Optional feature **PolicyTemplatesLocal** copies them to `%WINDIR%\PolicyDefinitions` |
| Third-party licence notices | **not shipped today**: only `LICENSE.TXT`. vcpkg writes each port's licence to `installed\<triplet>\share\<port>\copyright` [I] | Server, `licenses\` (needs legal input, section 7.1) |
| The `KasmVNC` service (LocalSystem, auto start, failure actions, required privileges, service DACL) | `-InstallService` | Server (section 4.3) |
| `%ProgramData%\KasmVNC` with protected DACL (SY, BA full control) and `logs\` | `-InstallService`, and every service start | Server |
| Firewall rule | none | Server, on by default, property `FIREWALL` (section 4.6) |
| TLS certificate | the server creates `self.pem` on first start | Nothing in the MSI (section 4.7) |
| Web logins (`.kasmpasswd`) | `kasmvncpasswd` by hand | Nothing in the MSI: no secrets in MSI properties (section 4.7) |
| Local group `KasmVNC Users` | decided (section 0): the default `users_group` | Server: created by `kasmvncserver.exe -CreateGroups` (custom action), removed at uninstall only if empty |

Not changed by the MSI, as [authentication-and-sso.md §8](authentication-and-sso.md#8-what-the-msi-must-provision)
already says: `SoftwareSASGeneration`, `DisableCAD`, lockout policy, audit
policy, test signing and the certificate stores.

**CI gap found while reading [I, verify against the latest pipeline]:**
`.ci/windows-build.ps1` builds only the `kasmvncserver` and `kasmvncpasswd`
targets, but `cmake --install` also installs `KasmVNCCredentialProvider`
(`win/credprov/CMakeLists.txt`), which nothing built. CMake's generated
install script fails on a missing file, so the CI package job most likely
fails since credprov was merged. Fix: build the credprov target too
(plan step 0).

## 3. Question 1: how the driver gets into the MSI

### 3.1 Options

**A. Driver repository as a git submodule of KasmVNC** (the starting
assumption).

- For: one checkout; a KasmVNC commit names the exact driver source; the
  header could be included from the submodule instead of copied.
- Against:
  - A submodule gives **source**, and the MSI needs a **signed package**.
    Either KasmVNC's pipeline builds and signs the driver on every run, or
    it still downloads a signed build from somewhere. With a submodule, the
    first is tempting, and it is the wrong cadence: attestation signing is a
    manual Partner Center submission with a turnaround measured in hours to
    days [I], and Microsoft re-signs the files and regenerates the catalog
    [V, S11]. A Partner Center result cannot be produced per KasmVNC commit.
  - Building the driver needs the WDK and the Spectre-mitigated libraries,
    which the GitLab.com hosted Windows image does not have [V, driver repo
    `ci/gitlab-ci.draft.yml` and its sources]. KasmVNC's Windows build would
    move to the self-hosted runner, or grow a WDK install step on a 2-vCPU
    runner that already spends most of its budget on vcpkg.
  - Rebuilding a driver from the same source is not byte-identical, so a
    rebuilt driver no longer matches the catalog Microsoft signed. Using the
    signed artifact is the only way to ship exactly what was tested [I].
  - A private submodule in `GIT_SUBMODULE_STRATEGY: recursive` affects every
    Linux job too (they check out recursively), and the freshness check
    (`.ci/check-submodule-freshness.py`) would start flagging it.
- Reproducibility: good for source, poor for the signed binary.

**B. Pipeline artifact from the driver project** (`needs: project:` or the
jobs API).

- For: no extra storage.
- Against: artifacts expire (the draft keeps them 7 to 30 days), so an old
  KasmVNC tag can no longer rebuild its MSI. Cross-project `needs:project`
  is a GitLab Premium feature [U for this instance's tier]. Pinning a job ID
  is opaque.

**C. Versioned package in the driver project's package registry (recommended).**

- The driver pipeline (on `kasm-windows2022`, which has or will have the
  WDK) publishes a generic package `kasm-virtual-display` version
  `0.2.4.0` holding `kasm-virtual-display_0.2.4.0_x64.zip`: the INF, DLL,
  catalog, `kvdctl.exe`, the PDB, `include/kvd_ioctl.h`, `NOTICE.md` and the
  licence, and a `signing.txt` that says which signature it carries
  (`test`, `kasm-ev`, `attestation`, later `whql`).
- Attestation results come back from Partner Center as a separate upload of
  the same version with a different package file name
  (`…_attestation_x64.zip`), uploaded by the driver pipeline from the
  downloaded result. KasmVNC chooses which one it pins.
- KasmVNC pins it in `win/installer/virtual-display-driver.json`:
  `{ "version": "0.2.4.0", "file": "…_attestation_x64.zip", "sha256": "…" }`.
  The MSI job downloads it with `CI_JOB_TOKEN`, checks the SHA-256, checks
  the catalog's Authenticode signature (`Get-AuthenticodeSignature`, and
  the expected signer for `attestation`/`kasm-ev`), and refuses a `test`
  package on protected refs.
- Upgrading the driver in KasmVNC is a one-line, reviewable change, and an
  old tag rebuilds the same MSI as long as the registry keeps the package
  (packages do not expire by themselves; `vcpkg_cache_prune` only touches
  `vcpkg-*` names [V]).
- Needs: the driver project must let KasmVNC's job token read its packages
  (the job token allowlist, CI/CD settings of the driver project) [U: exact
  setting name on this GitLab instance; check when setting it up]. The
  KasmVNC repository's own package registry, already used for the vcpkg
  cache, is an alternative home if cross-project access is a problem.

### 3.2 Keeping `kvd_ioctl.h` in step

Today `win/kasmvncserver/kvd_ioctl.h` is a copy of the driver's
`include/kvd_ioctl.h` from driver commit `ae7463c` with a five-line preface;
`git diff --no-index` against driver `main` (`0c8c336`) shows only comment
changes (the SET_MODE description) [V]. The server checks the protocol
version at run time [V, header text].

Recommendation:

1. Keep the copy (KasmVNC must build without the driver package, for
   example on a developer machine and in the unit tests).
2. The driver package carries its header. A CI check in the MSI job (and a
   small script developers can run) strips KasmVNC's preface and compares
   the rest byte for byte with the header in the pinned package. A mismatch
   fails the job, so bumping the driver pin forces updating the copy in the
   same MR, comments included.
3. Licensing of the copied header stays with Kasm legal (section 7.1); this
   mechanism does not depend on the answer, but if legal wants the header
   under a specific licence, the preface is where that goes.

### 3.3 Recommendation

**C.** It matches the different cadences (the driver is built rarely and
signed by a slow external process; KasmVNC builds on every push), keeps the
WDK off KasmVNC's runners, makes every MSI name the exact signed driver it
contains, and costs one JSON file plus a check. A submodule would be worth
revisiting only if KasmVNC and the driver were merged into one repository
with one release cycle, which nobody has proposed.

## 4. Question 2: installer tooling

### 4.1 Options

| Tool | Output | Fits | Does not fit |
|---|---|---|---|
| **WiX Toolset** (v4 and later: `wix` .NET tool, or SDK-style `.wixproj` built with `dotnet build` [V, S4]) | MSI (and Burn EXE bundles) | Text source in git, CI-friendly, Util and Firewall extensions [V, S4], full control of tables and custom actions, signs with signtool | Learning curve; v6 and later binaries come with the OSMF EULA (below) |
| CPack WIX generator (CMake) | MSI via WiX | Already CMake | Custom actions, services, permissions and features need WiX fragments anyway; less control for little gain |
| Advanced Installer / InstallShield | MSI | GUI authoring, built-in driver support | Commercial per-seat/CI licences; project files less reviewable |
| Inno Setup / NSIS | EXE | Simple | Not an MSI: Group Policy Software Installation and many management tools want MSI [I] |
| MSIX | MSIX | Modern | Cannot install a kernel/user-mode driver package or a credential provider as needed here [U: check Microsoft's MSIX limits page before quoting] |

**Recommendation: WiX v7**, pinned with a .NET tool manifest
(`.config/dotnet-tools.json`) or a pinned `WixToolset.Sdk` in the `.wixproj`,
so local and CI builds use the same version. Facts behind the version choice:

- v7.0.1 is the latest release; v7.0.0 came out in April 2026, v6.0.0 in
  April 2025 [V, S1].
- The WiX project says v3, v4 and v5 are out of community support [V, S3].
  When v6 support ends is [U] (a lifecycle table seen only in a search
  summary gave 2027-02-05). Starting on v7 avoids a migration soon after
  shipping.
- **Open Source Maintenance Fee (OSMF):** since v6, the binary releases come
  under the OSMF EULA ("Use of this binary release requires adherence to the
  OSMF EULA") [V, S2]. The EULA asks a fee of organisations above a revenue
  threshold that use it for revenue-generating purposes, and v7 requires
  accepting the EULA before building, also in CI (`-acceptEula wix7` or
  `<AcceptEula>wix7</AcceptEula>`) [V, S2]. Whether Kasm owes the fee and
  may accept that EULA in CI is for legal (section 7.1); the EULA's effect
  on the MSIs built with it is not stated there [U]. If legal objects, the
  alternatives are building WiX from source (the source stays under its
  own licence [V, S2]) or a commercial tool from the table.
- WiX v5 removed the DifxApp extension [V, S4], consistent with DIFx being
  deprecated (section 4.5).

### 4.2 Package shape

- Per-machine (`Scope="perMachine"`), x64 only, `[ProgramFiles64Folder]KasmVNC`.
- Launch conditions (decided, section 0): 64-bit Windows; on client
  editions build 26200 (Windows 11 25H2) or later; on Windows Server build
  17763 (Server 2019) or later; elevated; the VC++ redistributable
  (section 4.4). The **VirtualDisplay** feature is not offered on Windows
  Server: attestation-signed drivers are not accepted there [V, S11]. The
  driver itself catalogs for `10_CO_X64,10_NI_X64,10_GE_X64` [V, driver
  `docs/signing.md`], which covers 25H2.
- Features: **Server** (required), **VirtualDisplay** and **SSO** (both
  checked by default, each with a one-line explanation), and
  **PolicyTemplatesLocal** (off).
- A fixed `UpgradeCode`, generated once and never changed.
- **Major upgrades only** [V for the mechanism, S8] (`MajorUpgrade`, scheduled
  `afterInstallInitialize`: the old product is removed first, then the new
  one installed). Slower than `afterInstallExecute`, but immune to
  component-rule mistakes in a package that ships ~150 harvested `www`
  files. Downgrades are blocked with a message.
- No minor updates or patches (`.msp`): not worth the component-rule
  discipline for a product shipped as a whole.
- Minimal UI (WixUI_Minimal or a feature tree), but everything works with
  `/qn` (section 4.8).
- Files keep `%ProgramData%\KasmVNC` across upgrade and uninstall
  (section 4.7).

### 4.3 Service, Event Log, credential provider: tables, not custom actions

Everything `-InstallService` and `-InstallCredentialProvider` do maps to
standard MSI tables or a WiX extension element [V for what the code does;
the WiX element names are checked against the WiX docs in section 9]:

| `-InstallService` does | MSI equivalent |
|---|---|
| Refuses an install folder writable by non-admins | `PermissionEx` (SDDL) on `INSTALLFOLDER`: protected, SY + BA full, Users read/execute. An admin who passes `INSTALLFOLDER=` somewhere odd still gets a locked folder |
| `CreateService`, own process, auto start, LocalSystem | `ServiceInstall` |
| Description | `ServiceInstall/@Description` |
| Failure actions 5 s, 10 s, 30 s, reset 1 day, flag on non-crash failures | **Implemented as a custom action** `kasmvncserver.exe -ConfigureService` (see below) |
| Required privileges (SeTcb, SeAssignPrimaryToken, …) | **Custom action** `-ConfigureService` |
| Service DACL (`serviceSddl`) | **Custom action** `-ConfigureService` |
| `%ProgramData%\KasmVNC` + `logs\` with `dataDirSddl` | `CreateFolder` + `PermissionEx` with the same SDDL (the service re-applies it at every start anyway [V]) |
| `wevtutil im` with `/rf` `/mf` pointing at the exe | WiX Util `EventManifest` element under the manifest's `File`, with `MessageFile` and `ResourceFile` set to the exe [V that the element and attributes exist, S4; that it reproduces `wevtutil im /rf /mf` exactly is U until prototyped] |
| Credential provider CLSID + `Credential Providers\{CLSID}` keys (the layout of Microsoft's sample `register.reg` [V, S13]) | `RegistryValue` rows in the SSO feature. Standard sequencing removes registry values before files at uninstall [I, standard InstallExecuteSequence order], which is the order `authentication-and-sso.md §8` asks for |

Why tables instead of running `kasmvncserver.exe -InstallService` as a
custom action: Windows Installer then rolls back a failed install, repairs a
deleted service, stops it before replacing files (`ServiceControl
Stop="both"`), and removes it at uninstall without our code having to get
every path right. The cost is two descriptions of the same configuration.
To keep them equal, the MSI test job (section 5.4) compares `sc qc`,
`sc qprivs`, `sc qfailure` and `sc sdshow` after an MSI install with the
values `-InstallService` sets, and the verbs stay for zip installs.

**Changed during implementation:** WiX warns (WIX1149) that the
MsiServiceConfig and MsiServiceConfigFailureActions tables, which
`ServiceConfig` and `util:ServiceConfig` write, are unreliable [V, the
warning text of WiX 5.0.2]. So `ServiceInstall` creates the service, and a
deferred custom action (`WixQuietExec`, LocalSystem, after `InstallServices`)
runs `kasmvncserver.exe -ConfigureService`. That verb applies the
description, failure actions, required privileges and service DACL through
the same code `-InstallService` uses (`configureServiceObject` in
`Service.cxx`) and locks `%ProgramData%\KasmVNC`. One code path for both
install methods also removes the "two descriptions" cost above.

**Existing zip installs.** A machine where someone ran `-InstallService`
from the zip already has a `KasmVNC` service that the MSI does not own;
`ServiceInstall` would fail. A launch condition (registry search for the
service key plus no installed product with our UpgradeCode) stops with
"Run `kasmvncserver.exe -UninstallService` from the old folder first."
Deleting a service the MSI did not create, silently, is not worth the risk.

### 4.4 VC++ runtime

**Decision: prerequisite** (section 0). The comparison below led to it;
app-local was the earlier recommendation and was rejected because Kasm
would own runtime security updates. Microsoft says central deployment lets
it update the libraries through Windows Update [V, S14]; whether that
reaches every machine automatically or only with Microsoft Update for other
products, WSUS or Configuration Manager is [U].

Implementation:

- The MSI reads `HKLM\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64`
  (`Installed`, `Major`, `Minor`, `Bld`) [V that this is the key to check,
  S5] and refuses to install, with a message and the download link, when
  it is missing or older than the toolset the build used. The minimum is
  written into the MSI at build time from the build's MSVC version, so a
  build with a newer compiler cannot pass the check with an older runtime.
- CI pins one toolset for release builds (the hosted runner has VS 2022
  Build Tools; local builds use VS 2026), so the minimum is predictable.
- A WiX Burn `setup.exe` that runs `vc_redist.x64.exe` first remains
  possible later for hand installs; Group Policy still needs the plain MSI.

Options considered:

| Option | For | Against |
|---|---|---|
| **App-local** copy of the four DLLs from Visual Studio's `VC\Redist\MSVC\<ver>\x64\Microsoft.VC14x.CRT` (rejected) | One plain MSI; works for the zip too; the build pins the exact runtime it was tested with | Microsoft allows app-local copies but says "For servicing reasons, we don't recommend" them [V, S5]: Kasm, not Windows Update, has to ship runtime security fixes by rebuilding with a current VS. App-local DLLs load before a newer system-wide copy [I, normal DLL search order]. The UCRT is not affected: Windows 10+ always uses the system UCRT [V, S6] |
| Central `vc_redist.x64.exe` in a WiX Burn bundle (`setup.exe`) | Microsoft's recommended option, "because they enable automatic updating" [V, S5] | The deliverable becomes an EXE: Group Policy Software Installation deploys MSIs only [I]; two products to manage |
| Merge modules | MSI-native | Microsoft marks the VC++ merge modules deprecated [V, S5] |
| Require the redistributable (launch condition on the `VC\Runtimes\x64` registry key) | Smallest MSI | Pushes a prerequisite onto every admin; the zip still fails |
| Static CRT (`/MT`) everywhere, including vcpkg (`x64-windows-static` triplet) | No runtime DLLs at all | A rebuild of every dependency and different DLL/static-link boundaries for FFmpeg and OpenSSL; the credential provider already does this because it must [V] |

Earlier recommendation (rejected, kept for the record): **app-local**, knowingly against Microsoft's general
preference, because the deliverable must stay one MSI that Group Policy can
assign and the zip must run too. That makes a VC++ runtime update part of
Kasm's release checklist (rebuild on a current VS when Microsoft ships a
runtime security fix). If the user prefers Microsoft's servicing, the
alternative is the launch-condition prerequisite, with admins deploying
`vc_redist.x64.exe` themselves (decision 7.2). Done in the CMake install step (copy the
runtime files the toolset reports, for example through
`InstallRequiredSystemLibraries` with `CMAKE_INSTALL_UCRT_LIBRARIES` off),
so the zip and the MSI both get it. Add a CI check that runs `dumpbin
/dependents` over the install tree and fails if a DLL is neither in the tree
nor a Windows system DLL; that would have caught 0xC0000135.
Redistribution terms go to legal (section 7.1).

### 4.5 Driver install: custom action

DIFx (Difxapi, DIFxApp, DPInst) is deprecated since Windows 10 1607 and no
longer in the WDK. Microsoft points to PnPUtil or a custom installer calling
the driver installation functions: `DiInstallDriver`, and `DiUninstallDriver`
or `SetupUninstallOEMInf` for removal [V, S7]. PnPUtil's `/add-driver
/install` and `/delete-driver /uninstall /force` exist from 1607, with exit
codes 0, 259 (no device or a better driver already), 3010 (reboot needed)
[V, S12]. Two ways:

| Way | For | Against |
|---|---|---|
| `pnputil /add-driver …\KasmVirtualDisplay.inf /install` via WiX Util quiet exec | No code | Uninstall needs the `oemNN.inf` name, which only appears in pnputil's localised text output (the test scripts parse `Published Name:` [V], which breaks on non-English Windows [I]) |
| **New verbs `kasmvncserver.exe -InstallDriver` / `-UninstallDriver`** (recommended) | Same pattern as the other verbs; zip users get them too; testable; exact error codes into the MSI log and Event Log | Some C++ (SetupAPI) |

`-InstallDriver <dir>`: `DiInstallDriver` [V, S7], plus a way to learn the
`oemNN.inf` name for removal (for example `SetupCopyOEMInf`, which returns
it; store it under `HKLM\SOFTWARE\KasmVNC\Installer`) [I],
then nothing else: the **service** already creates the software device
(`SwDeviceCreate`, lifetime `ParentPresent`) when it starts in
`virtual_display` mode [V, `VirtualDisplay.cxx`]. So the MSI never needs to
create a device.

`-UninstallDriver`: remove the `SWD\KasmVirtualDisplay\…` device if present,
then `DiUninstallDriver` or `SetupUninstallOEMInf` with the stored name
[V that these are the recommended removal functions, S7; their exact
minimum Windows versions to check during implementation, U].

Sequencing: deferred, `Impersonate="no"`, after `InstallFiles` and before
`StartServices`; a rollback action that runs `-UninstallDriver`; uninstall
runs after `StopServices` and before `RemoveFiles`.

**As implemented:** the verbs store nothing. `-UninstallDriver` finds the
driver's `oem*.inf` names through SetupAPI (`SetupDiBuildDriverInfoList`
with `SPDIT_COMPATDRIVER` for the `KasmVirtualDisplay` hardware ID),
removes the `SWD\KasmVirtualDisplay\KVD0` device with `DiUninstallDevice`,
then calls `DiUninstallDriver` for each one. (`SetupUninstallOEMInf` with
`SUOI_FORCEDELETE` was tried first and failed on the test laptop with
`ERROR_INF_IN_USE_BY_DEVICES` [V, 2026-12-17].) `-InstallDriver` stages the
package with `SetupCopyOEMInf`, then calls `DiInstallDriver` only to update
a device that already exists; with no device (the normal case, because the
service creates it later) `DiInstallDriver` returns `ERROR_NO_MORE_ITEMS`,
which is not an error [V, 2026-12-17]. The same search tells the server
whether the driver is installed (session mode `auto`). Both verbs return 0
on success and print when Windows asks for a restart: `WixQuietExec` fails
the install on a non-zero exit code [V for exit code 1, 2026-12-17; I for
3010], so a 3010 cannot reach the MSI's reboot flag that way.
Setting `REBOOT` from the result is left as an open question (section 8).

Upgrading the driver: `-InstallDriver` with a newer `DriverVer` adds it to
the store and Windows picks the newest. **Not implemented yet:** removing the
older package afterwards; until then a major upgrade leaves it in the store
(uninstall removes all of them). The service
restarts after the upgrade and re-creates its monitors.

### 4.6 Firewall

One inbound rule, **program-scoped** to `[INSTALLFOLDER]kasmvncserver.exe`,
TCP and UDP (the WebSocket port and the WebRTC/UDP port are both set in
YAML or Group Policy and default to `auto` [V, `kasmvnc_defaults.yaml`]; a
port rule would go stale when an admin changes them). WiX Firewall extension.
Profiles Domain and Private by default, not Public (deny by default);
`FIREWALL=0` skips the rule, `FIREWALL_PUBLIC=1` adds a rule for the Public
profile. (The design had `FIREWALL_PROFILES=domain,private,public`; WiX
firewall profiles are fixed per rule, so the implementation uses one rule
for Domain and Private and a second, optional one for Public.) Removed at
uninstall.

### 4.7 Certificate, logins, configuration and uninstall

- **Certificate:** the MSI does nothing; the server's first start creates
  `%ProgramData%\KasmVNC\self.pem` as today. Admins replace it through YAML
  or Group Policy (`network.ssl` paths). The pending "certificate by
  thumbprint from `LocalMachine\My`" follow-up
  (authentication-and-sso.md §8) is the right enterprise answer; when it
  exists, add a `CERT_THUMBPRINT` property. Never a key or password property.
- **Web logins:** no property. MSI properties end up in verbose logs and in
  `.mst` transforms on file shares; Group Policy objects are readable by all
  domain users ([group-policy.md](group-policy.md) already forbids secrets
  in policies). Since the decisions of 2026-12-17 the shipped
  `kasmvnc_windows.yaml` uses **OS identity**: local Administrators are
  owners, members of the local group **KasmVNC Users** are users, and there
  are no viewers. A fresh install therefore accepts Windows accounts in
  those groups and nobody else; `.kasmpasswd` logins work only after an
  admin switches `identity_source` back.
- **Configuration:** Group Policy is the enterprise path. For scripted
  installs, `CONFIGFILE=<path>` copies a `kasmvnc.yaml` to
  `%ProgramData%\KasmVNC\kasmvnc.yaml` only if none exists (never overwrites
  an admin's file on upgrade or repair).
- **Uninstall:** removes the service, Event Log registration, credential
  provider keys, driver, firewall rule and the install folder.
  `%ProgramData%\KasmVNC` (config, logins, certificate, logs, dumps) stays,
  as `-UninstallService` does today [V]. `PURGEDATA=1` removes it
  (decided, section 0). **Not yet implemented:** the checkbox in the
  maintenance UI; today it is the property only
  (`msiexec /x … PURGEDATA=1`). An uninstall from Settings > Apps runs
  without that UI, so it keeps the data unless the property is passed [I].
- **Credential provider in use:** LogonUI may hold the DLL; Windows Installer
  then replaces or deletes it at the next reboot (the files-in-use path),
  after the registry keys are already gone, so nothing tries to load it [I].

### 4.8 Silent install and enterprise deployment

```powershell
msiexec /i kasmvncserver_windows_<version>_x64.msi /qn /l*v kasmvnc-install.log INSTALL_SSO=0
```

| Property | Default | Meaning |
|---|---|---|
| `INSTALLFOLDER` | `[ProgramFiles64Folder]KasmVNC` | Locked down by the MSI wherever it is |
| `INSTALL_VIRTUAL_DISPLAY` | `1` | Feature VirtualDisplay (ignored on Windows Server) |
| `INSTALL_SSO` | `1` | Feature SSO (credential provider) |
| `ADDLOCAL` | | Alternative to the two above: `Server`, `VirtualDisplay`, `SSO`, `PolicyTemplatesLocal` |
| `START_SERVICE` | `1` | Start the service at the end of install |
| `FIREWALL` | `1` | Program rule for Domain and Private (section 4.6) |
| `FIREWALL_PUBLIC` | `0` | Also allow the Public profile |
| `CONFIGFILE` | empty | Section 4.7 |
| `PURGEDATA` | `0` | At uninstall: also remove `%ProgramData%\KasmVNC` |

Group Policy Software Installation assigns MSIs per computer and takes
properties only through a transform (`.mst`) [I, standard GPSI behaviour];
document making one with Orca or `wix` and ship an example. Intune can take
the MSI as a line-of-business app or wrapped as a Win32 app [I]. The
ADMX/ADML go to the central store separately (section 1); the
[group-policy.md](group-policy.md) Intune ADMX-ingestion notes still apply.

## 5. Question 3: the pipeline

### 5.1 Jobs

```
www          build_www (exists)
build        windows_x64_build (exists, hosted)   ── install tree + PDBs
             └─ fix: build credprov; dependency check; licences
package      windows_x64_msi        hosted runner, all refs, UNSIGNED
             windows_x64_msi_signed kasm-windows2022, protected refs only
               1. fetch + verify pinned driver package (sha256, signature)
               2. check kvd_ioctl.h against the package's copy
               3. sign Kasm binaries (signed job only)
               4. wix build
               5. sign the MSI (signed job only), sha256
test         windows_x64_msi_test   hosted runner, fresh VM (section 5.4)
run_test     windows_x64_upload (exists, Linux) ── + MSI, + policy zip
```

The two MSI jobs share one script, `.ci/windows-msi.ps1 [-Sign]`, and have
mutually exclusive `rules:` on `$CI_COMMIT_REF_PROTECTED`. The existing
`stages:` list has no `package` stage; the MSI jobs can sit in `build` with
`needs: [windows_x64_build]`, which avoids changing the stage list for the
Linux jobs.

Order matters: Authenticode-sign `kasmvncserver.exe`, `kasmvncpasswd.exe`,
`KasmVNCCredentialProvider.dll` (LogonUI loads it as SYSTEM) and the
vcpkg-built DLLs **before** `wix build`, because WiX compresses them into
the MSI's cabinet; then sign the MSI itself [V that signtool signs MSI files,
S9]. The driver package arrives already signed and is not re-signed.
Third-party DLLs are not signed with Kasm's certificate (decided,
section 0).

### 5.2 Runner requirements

| Job | Runner | Needs |
|---|---|---|
| `windows_x64_build` | `saas-windows-medium-amd64` (exists) | unchanged. Beta; Windows Server 2022 is the only image; 2 vCPU, 7.5 GB; new VM per job; 3 h limit on GitLab.com hosted runners [V, S10] |
| `windows_x64_msi` | `saas-windows-medium-amd64` | .NET SDK for the `wix` tool (install in the job if the image lacks the needed version [U]); no WDK; no secrets |
| `windows_x64_msi_signed` | `kasm-windows2022` (self-hosted, already signs kasm-desktop-service [V, driver `docs/signing.md`]) | .NET SDK + WiX (pinned), DigiCert Signing Manager tools, signtool; **must be enabled for the KasmVNC project** [U]; mark it a protected runner so unprotected branches cannot run jobs on it |
| `windows_x64_msi_test` | `saas-windows-medium-amd64` | nothing; a fresh VM per job, jobs run as elevated admin [V, S10] |
| driver build/sign | driver project, `kasm-windows2022` | WDK + Spectre libraries (driver repo `ci/gitlab-ci.draft.yml`, not active yet [V]) |

### 5.3 Signing without secrets in the repository or the logs

Same mechanism as kasm-desktop-service and the driver draft [V, driver
`docs/signing.md`]:

- The EV key stays in DigiCert KeyLocker; the runner never holds it.
- CI/CD variables (masked, protected, at group or project level, never in
  the repository): `SM_CLIENT_CERT_FILE_B64`, `SM_CLIENT_CERT_PASSWORD`,
  `SM_API_KEY`, `SM_HOST`, `SM_CODE_SIGNING_HASH`.
- The job decodes the client certificate to a file, runs `smctl windows
  certsync`, then `signtool sign /sha1 <thumbprint> /fd SHA256 /tr <RFC 3161
  URL> /td SHA256`. The certificate is chosen by thumbprint; no secret is
  on a command line. `after_script` deletes the decoded file (the
  kasm-desktop-service job does not; the driver draft does).
- `kasm-windows2022` is persistent, not ephemeral: run the signing jobs with
  a per-job working directory and clean it in `after_script`; do not cache
  anything from the signing job.
- Unprotected branches produce unsigned MSIs, named `…_unsigned_x64.msi`
  so nobody mistakes one for a release.
- Never enable `set -x`/`Set-PSDebug` in these jobs.

### 5.4 Testing the MSI

`windows_x64_msi_test`, on a fresh hosted VM (Windows Server 2022), run as
elevated admin [V, S10]:

1. `msiexec /i … /qn /l*v` with `ADDLOCAL=Server,SSO`; exit code 0.
2. Service: `sc qc`, `sc qprivs`, `sc qfailure`, `sc sdshow` equal the
   values `-InstallService` sets (section 4.3).
3. `wevtutil gp KasmVNC` and the two channels exist.
4. Credential provider keys exist and point at the installed DLL.
5. Folder ACLs on `INSTALLFOLDER` and `%ProgramData%\KasmVNC`.
6. Firewall rule exists for the right profiles.
7. Start the service; `curl.exe -k https://127.0.0.1:<port>/` returns 401
   (BasicAuth, no logins), and `logs\service.log` shows a worker. Whether a
   hosted VM has a console session for the worker is [U]; if not, check
   only that the service runs and logs that no console session exists.
8. Upgrade: install the previous release's MSI from S3 first, then this
   one; the service survives with `%ProgramData%\KasmVNC\kasmvnc.yaml`
   untouched.
9. Uninstall: service, keys, channels, rule and folder gone;
   `%ProgramData%\KasmVNC` still there.
10. Upload the verbose logs as artifacts.

What it cannot cover: the driver. The hosted VM is Windows Server, which
does not accept attestation-signed drivers [V, S11], and a test-signed
driver needs `testsigning on` plus a reboot. Driver install/upgrade/uninstall
is tested by hand on the test laptop (with the user's OK each time) until a
Windows 11 test machine or VM is available to CI. The VirtualDisplay feature
on Server should be blocked by its condition anyway.

### 5.5 Upload

Extend `upload_windows_package` in `.ci/helpers.sh` with
`kasmvncserver_windows_x64.msi` (+ `.sha256`) and the policy-template zip,
renamed with the same suffix rule as the zip
(`kasmvncserver_windows_<version>[_<branch>_<sha>]_x64.msi`). It keeps
running on the Linux runner, so S3 credentials stay off Windows runners as
today [V]. The upload job takes the signed MSI when it exists, otherwise
the unsigned one.

### 5.6 Version numbers

Windows Installer uses only the first three fields of `ProductVersion` for
major upgrades [V, S8] (the fields are limited to 255.255.65535 [I, to
cite in implementation]). Proposal:

- release branches: the release version from `.ci/next_release_version`
  (for example `1.4.0`);
- other branches: the next release version, with `AllowSameVersionUpgrades`
  so a newer branch MSI of the same `x.y.z` replaces an older one, and the
  pipeline IID in the fourth field for diagnosis only.

As implemented: `.ci/windows-version.ps1` computes the version once.
`.ci/windows-build.ps1` stamps it, with the commit, into the version
resources of `kasmvncserver.exe`, `kasmvncpasswd.exe` and
`KasmVNCCredentialProvider.dll` (`win/version.rc.in`), and fails if a file
does not carry it. `.ci/windows-msi.ps1` then takes the MSI version from
`kasmvncserver.exe`, so the files and the MSI always agree. Windows
Installer compares file versions when it replaces a file during an upgrade;
before this, the programs had no version resource. A local CMake build is
`0.0.0.0` ("development build"); an MSI built from it takes its version from
git instead.

Decided (section 0).

## 6. Proposed implementation plan

Each step is its own MR (or thread), in this order:

0. **CI fixes that help today's zip** (small): build the credprov target in
   `.ci/windows-build.ps1`; add the `dumpbin` dependency check (the four
   VC++ runtime DLLs are allowed as the documented prerequisite); ship vcpkg copyright files under
   `licenses\`. Verify on a clean VM or the laptop (with OK) that the zip
   starts without 0xC0000135.
1. **Driver publishing** (driver repository): activate CI on
   `kasm-windows2022` with the WDK; publish `kasm-virtual-display`
   packages to the registry with the header, notices and `signing.txt`;
   allow KasmVNC's job token to read them.
2. **KasmVNC pin and check**: `win/installer/virtual-display-driver.json`,
   fetch-and-verify script, header comparison.
3. **Driver verbs**: `-InstallDriver` / `-UninstallDriver` in
   `kasmvncserver.exe`, unit tests for the parts that do not touch the
   device (argument handling, stored oem name), laptop test.
4. **WiX source** in `win/installer/`: features, service tables, folder
   ACLs, Event Log, credential provider keys, firewall, launch conditions,
   major upgrade, driver custom actions, properties. `.ci/windows-msi.ps1`
   builds it locally from a `cmake --install` tree.
5. **CI jobs**: unsigned MSI, signed MSI on protected refs, test job,
   upload. Unsigned first; signing once the runner and variables are
   available to the project.
6. **Manual matrix on the laptop** (with the user's OK): clean install,
   zip-to-MSI migration, MSI-to-MSI upgrade, each feature, repair,
   uninstall, `/qn` with properties; a domain-lab test of GPSI with a
   transform.
7. **Docs**: an admin deployment guide (`win/docs/deployment.md`:
   properties, GPO, Intune, uninstall, what stays behind); update
   BUILDING-windows.md, event-log.md ("the MSI should run …" becomes "the
   MSI registers …") and authentication-and-sso.md §8.
8. **Production signing switch** once decision 7.2 on the driver signature
   level is made: pin the attestation (or WHQL) package; refuse `test` and
   `kasm-ev` packages on release branches.

## 7. Decisions needed before implementing

### 7.1 For Kasm legal/compliance

Listed only; no conclusions here.

1. **Licence of the copied `kvd_ioctl.h`** in GPL KasmVNC (already pending
   with legal; the header says "Licence to be decided by Kasm legal").
2. **Shipping the MS-PL-derived driver in the same MSI as GPL-2.0-or-later
   KasmVNC** (driver `NOTICE.md` question 2), and what notices the MSI must
   carry for it.
3. ~~**Redistribution of the VC++ runtime DLLs** app-local~~ No longer needed: the runtime is a prerequisite (section 0). Was: under the terms of
   the Visual Studio edition the CI and signing runners use (Build Tools
   on the hosted runner, VS 2026 locally).
4. **Third-party notices and source obligations** for the vcpkg
   dependencies in the binary package, in particular FFmpeg built with
   `x264` and `x265` (GPL) and `nvcodec`, OpenSSL 3, and the rest of
   `win/vcpkg.json`: what the MSI must include and whether a written offer
   or source download is needed.
5. **Microsoft Hardware Developer Program / attestation terms**: Microsoft
   describes attestation signing as "for testing purposes only" [V, S11].
   Whether shipping an attestation-signed driver to customers outside
   Windows Update is acceptable, or WHQL/HLK is required.
6. **Signing identity**: using Kasm's EV certificate (DigiCert KeyLocker)
   for the KasmVNC binaries, the MSI, and the Partner Center account.
7. **WiX OSMF EULA** (WiX v6 and later binaries): whether Kasm owes the
   Open Source Maintenance Fee, and may accept the EULA in CI
   (`-acceptEula wix7`) [V that the EULA exists and must be accepted, S2].
   **Accepted provisionally on 2026-12-17** by the product owner; legal
   review, fee and the MS-RL notice for WiX code embedded in the MSI are
   tracked in FOUND-45 (before publishing).
8. **End-user licence text** shown (or not) by the MSI UI and accepted on
   silent installs.

### 7.2 For the user / product

**Decided on 2026-12-17; see [section 0](#0-decisions).** The list as it was
put to the user:

1. Driver delivery: package registry pin (recommended) vs submodule.
2. Required driver signature level for the first customer release: Kasm EV
   only, attestation, or WHQL. This depends on PoC risk 2 (does a Kasm-EV
   signed UMDF package install with Secure Boot on and nothing extra
   trusted) [U, driver `docs/signing.md` §3B], which has not been run.
3. VirtualDisplay feature default: on (Windows 11 only) or off until 2 is
   settled. SSO feature default: off (recommended).
4. VC++ runtime: app-local (recommended) or a prerequisite.
5. Start the service at the end of install (`START_SERVICE` default), given
   that it then listens before any login exists.
6. Firewall default profiles (recommended Domain + Private).
7. `PURGEDATA` on uninstall: offer it or not.
8. Version scheme for branch MSIs (section 5.6).
9. Whether third-party DLLs compiled by Kasm get Kasm's signature.
10. Supported OS floor for the MSI: the server works on Windows 10 1803+;
    Windows Server support for the server without the driver.
11. Runner: enabling `kasm-windows2022` for KasmVNC and making it a
    protected runner; whether the Beta hosted runner is acceptable for the
    unsigned MSI and the test job.
12. Whether the zip stays a supported deliverable next to the MSI
    (recommended: yes, for portable/manual installs, with the same
    app-local runtime).

## 8. Open questions (technical, to settle during implementation)

- Whether WiX Util's `EventManifest` element registers exactly what
  `wevtutil im /rf /mf` does in `events::installManifest` [U].
- (Settled: no stored name, section 4.5.) The minimum Windows
  versions of `DiUninstallDriver` / `SetupUninstallOEMInf` [U].
- The WiX Firewall extension package is `WixToolset.Firewall.wixext` [V, it built; the schema is
  documented, S4].
- Whether hosted Windows runners have a console session for the worker
  (section 5.4) [U].
- Whether the hosted image has a .NET SDK new enough for the chosen WiX
  version [U].
- The GitLab job token allowlist setting for reading the driver project's
  packages [U].
- Code integrity: whether the credential provider DLL needs anything beyond
  Authenticode for LogonUI on machines with LSA protection or Smart App
  Control [U].

## 9. Sources

Repository files read for this document [V]: `CLAUDE.md`,
`win/BUILDING-windows.md`, `.ci/build-pipeline.yml` (included from
`.gitlab-ci.yml`), `.ci/windows-build.ps1`, `.ci/helpers.sh`,
`win/CMakeLists.txt`, `win/credprov/CMakeLists.txt`, `win/vcpkg.json`,
`win/kasmvnc_windows.yaml`, `unix/kasmvnc_defaults.yaml`,
`win/kasmvncserver/Service.cxx`, `EventLog.cxx`, `SsoBroker.cxx`,
`VirtualDisplay.cxx`, `main.cxx`, `win/docs/*`, `win/admx/`; driver
repository `main` at `0c8c336`: `NOTICE.md`, `docs/signing.md`,
`ci/gitlab-ci.draft.yml`, `driver/KasmVirtualDisplay.inf`,
`include/kvd_ioctl.h`, `scripts/vm/Install-Driver.ps1`.

Command run here [V]: `dumpbin /dependents` over every `.exe`/`.dll` in a
local `cmake --install` tree (section 2).

External sources:

- [S1] WiX releases: https://github.com/wixtoolset/wix/releases
- [S2] WiX v7.0.0 release notes and OSMF EULA:
  https://github.com/wixtoolset/wix/releases/tag/v7.0.0 ,
  https://github.com/wixtoolset/wix/blob/v7.0.0/OSMFEULA.txt ,
  https://docs.firegiant.com/wix/osmf/
- [S3] FireGiant, community support status (post 2025-02-06):
  https://www.firegiant.com/blog/2025/2/6/wix-v3-and-wix-v4-are-no-longer-in-community-support/
- [S4] WiX docs: what's new https://docs.firegiant.com/wix/whatsnew/ ,
  Firewall schema https://docs.firegiant.com/wix/schema/firewall/ ,
  Util extension https://docs.firegiant.com/wix/tools/wixext/util/ ,
  `util:EventManifest` https://docs.firegiant.com/wix/schema/util/eventmanifest/
- [S5] Redistributing Visual C++ files (updated 2026-04-15):
  https://learn.microsoft.com/en-us/cpp/windows/redistributing-visual-cpp-files
- [S6] Universal CRT deployment (updated 2022-02-08):
  https://learn.microsoft.com/en-us/cpp/windows/universal-crt-deployment
- [S7] DIFx guidelines (updated 2025-06-20):
  https://learn.microsoft.com/en-us/previous-versions/windows/drivers/install/difx-guidelines
- [S8] Major upgrades (updated 2025-03-11):
  https://learn.microsoft.com/en-us/windows/win32/msi/major-upgrades
- [S9] Digital signatures and Windows Installer (updated 2025-04-15):
  https://learn.microsoft.com/en-us/windows/win32/msi/digital-signatures-and-windows-installer ;
  SignTool (updated 2026-11-20): https://learn.microsoft.com/en-us/windows/win32/seccrypto/signtool
- [S10] GitLab.com hosted Windows runners:
  https://docs.gitlab.com/ci/runners/hosted_runners/windows/ ; job time limit:
  https://docs.gitlab.com/ci/runners/hosted_runners/
- [S11] Attestation signing (updated 2026-04-14):
  https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-attestation ,
  https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings
- [S12] PnPUtil syntax (updated 2025-11-12) and return values (updated 2025-07-18):
  https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/pnputil-command-syntax ,
  https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/pnputil-return-values
- [S14] Determining which DLLs to redistribute (updated 2023-10-26):
  https://learn.microsoft.com/en-us/cpp/windows/determining-which-dlls-to-redistribute
- [S15] Windows 11 and Windows Server lifecycle (read 2026-12-17):
  https://learn.microsoft.com/en-us/lifecycle/products/windows-11-enterprise-and-education ,
  https://learn.microsoft.com/en-us/lifecycle/products/windows-11-home-and-pro ,
  https://learn.microsoft.com/en-us/lifecycle/products/windows-server-2019 (and -2022, -2025)
- [S13] Credential providers: overview (updated 2025-07-10)
  https://learn.microsoft.com/en-us/windows/win32/secauthn/credential-providers-in-windows ;
  Microsoft's sample registration
  https://github.com/microsoft/Windows-classic-samples/blob/main/Samples/CredentialProvider/cpp/register.reg

Pages were read on 2026-12-17; dates are the pages' own update dates.


## 10. Implementation status (2026-12-17)

Branch `claude/win-msi-c92610`. Nothing below has been installed anywhere
yet; the first install test needs the user's go-ahead (test laptop) or the
CI job.

| Piece | State |
|---|---|
| `win/installer/Package.wxs` | Written. Builds without warnings with the pinned WiX 7.0.1 (EULA accepted provisionally, FOUND-45) and with WiX 5.0.2. WiX 7 needs the acceptance on `wix extension add` as well as `wix build` (error WIX7015 otherwise) [V, 2026-12-17]. Features Server, VirtualDisplay (only when built with `-d DriverDir=…`; off on Windows Server), SSO, PolicyTemplatesLocal. Properties in section 4.8. EULA dialog skipped until legal provides the text |
| Session mode `auto` (default) | `windows.session_mode: auto` uses `virtual_display` when the driver is in the driver store, else `console`. An explicit `virtual_display` without the driver stops with a clear error instead of retrying |
| SSO mode `auto` (default) | `windows.sso.mode: auto` turns on password SSO when identity is `os`, TLS is required and the credential provider is registered; otherwise off with a log line. Explicit `password` without the provider logs event 1050 |
| Identity default | `os`; owners `S-1-5-32-544` (Administrators), users `KasmVNC Users`, no viewers |
| New verbs | `-ConfigureService`, `-InstallDriver [folder]`, `-UninstallDriver`, `-CreateGroups`, `-RemoveGroups`. `-InstallService` also creates the group |
| `.ci/windows-msi.ps1` | Builds the MSI from an install tree with the pinned WiX (`win/installer/.config/dotnet-tools.json`, installed with `dotnet tool install --tool-path`), or `-WixExe`. Minimum VC++ runtime read from the exe's linker version. Refuses WiX 7 unless `WIX_OSMF_EULA=wix7` |
| `.ci/windows-msi-test.ps1` | Install, check, uninstall with `PURGEDATA=1`, for the hosted runner only. Never run yet |
| CI jobs | `windows_x64_msi` (sets `WIX_OSMF_EULA: "wix7"`, FOUND-45), `windows_x64_msi_test`; `windows_x64_upload` also uploads the MSI when there is one |
| Build checks | `.ci/windows-build.ps1` builds the credential provider, ships vcpkg licences under `licenses\`, and fails when a binary imports a DLL that is neither shipped, the VC++ runtime nor part of Windows |

Not done yet:

- The driver: a pipeline in the driver project that builds, signs and
  publishes to the GitLab package registry, a pin file here, and the
  `kvd_ioctl.h` check (section 3). Needs the runner walkthrough.
- Signing (section 5.3) and the protected Windows runner (section 5.2),
  then the EV-signed MSI test on a Secure Boot machine (decision 2).
- The PURGEDATA checkbox in the maintenance UI; the EULA dialog.
- Turning a restart request from the driver verbs into the MSI's reboot
  flag (section 4.5).
- Removing the previous driver package on upgrade (section 4.5).

### 10.1 Test laptop, 2026-12-17

On windows-dev-002 (Windows 11 Home, build 26300, test-signing on), with
the user's go-ahead. Unsigned MSI built with WiX 5.0.2 and the test-signed
driver 0.2.4.0; `.ci/windows-msi-test.ps1` plus a browser check.

- **VC++ prerequisite.** The machine had no system-wide runtime (the zip
  deploy carried app-local copies), so the redistributable was installed
  first. `https://aka.ms/vs/17/release/vc_redist.x64.exe` gave 14.44, older
  than the 14.52 this build needs (VS 2026 toolset);
  `https://aka.ms/vc14/vc_redist.x64.exe` gave 14.52.37025, signed by
  Microsoft [V, downloaded 2026-12-17]. The launch-condition message now
  points at the second link. CI builds with VS 2022 need less.
- **Found and fixed:** `-ConfigureService` lacked `SERVICE_START`, which
  restart failure actions need (error 5, install rolled back);
  `-InstallDriver` failed on `ERROR_NO_MORE_ITEMS` (rolled back);
  `-UninstallDriver` could not remove the package (see 4.5); `PURGEDATA`
  set its folder property after WiX's `RemoveFoldersEx` had run.
- **Result:** install, service (automatic, running, LocalSystem, restart
  on failure), group, event provider, firewall rules on Domain and Private
  only, folder ACLs, credential provider, driver in the store, then
  uninstall with `PURGEDATA=1` removing all of them: 22 of 22 checks.
- **Upgrade** 1.5.3.4 → 1.5.3.5 (same three-field version,
  `AllowSameVersionUpgrades`): one product afterwards, `kasmvnc.yaml`
  unchanged, driver and group membership kept, service back in
  `virtual_display`.
- **Browser:** `kasmid-user` (member of `KasmVNC Users`) signed in with its
  Windows password and saw the desktop on the virtual display; another
  account was refused while it was signed in.
- **Rollback** after the first two failures left no service, folder or
  product behind.
- WiX logs `RemoveFoldersEx` "Missing folder property" on every install
  (the property is set only for a purge); it continues and is harmless.
