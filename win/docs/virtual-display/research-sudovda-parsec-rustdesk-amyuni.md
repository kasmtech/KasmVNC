# Windows virtual display (IddCx) candidates: SudoVDA, Parsec VDD, RustDesk, Amyuni

Researched 2026-12-09. Metadata comes from the unauthenticated GitHub REST API (`gh` is not installed here; the API rate limit ran out partway through) and from raw repository files. Labels: **[V]** verified at the cited URL, **[S]** secondhand or third-party source, **[I]** my inference, **[U]** unverified or not found. Nothing was downloaded or installed apart from text pages.

**All licensing remarks are for Kasm legal/compliance review. They are not legal advice.**

---

## A. SudoVDA (used by Apollo)

- **Repository:** https://github.com/SudoMaker/SudoVDA. GitHub marks it as a fork of VirtualDrivers/Virtual-Display-Driver [V, API]. The README says it "went a full rewrite half way" and is based on Microsoft's IddCx sample [V](https://github.com/SudoMaker/SudoVDA).
- **License:** the README says "MIT and CC0 or Public Domain (for changes I made, please consult Microsoft for their license)". There is **no LICENSE file**: `/repos/SudoMaker/SudoVDA/license` returns 404 and the API license field is null [V]. Microsoft's sample repository is MS-PL [V](https://github.com/microsoft/Windows-driver-samples/blob/main/LICENSE).
  - *For legal review:* code is mixed MIT/CC0 and MS-PL, with no formal license file. MS-PL requires that source distributed under it stays MS-PL. KasmVNC would ship the driver as a separate binary that it talks to over IOCTL. Whether that counts as "mere aggregation" next to GPLv2 KasmVNC needs counsel.
- **Maintenance:** last push 2025-04-14 ("Remove built-in VR resolutions"). The repository has no GitHub releases and 257 stars [V, API]. It is effectively dormant [I]. Apollo, its consumer, is GPL-3.0; its last push was 2026-05-21 and its last release v0.4.7-alpha.1 (2025-08-12) [V](https://github.com/ClassicOldSong/Apollo).
- **Control API:** IOCTLs on device interface `{e5bcc234-1e0c-418a-a0d4-ef8b7501414d}`, hardware ID `root\sudomaker\sudovda` [V](https://github.com/SudoMaker/SudoVDA/blob/master/Common/Include/sudovda-ioctl.h):
  - `ADD_VIRTUAL_DISPLAY` takes Width, Height, RefreshRate, MonitorGuid, DeviceName and SerialNumber, and returns the adapter LUID and target ID.
  - `REMOVE_VIRTUAL_DISPLAY` takes a GUID.
  - `SET_RENDER_ADAPTER` takes a LUID.
  - The others are `GET_WATCHDOG`, `DRIVER_PING` and `GET_PROTOCOL_VERSION`.
  - All codes use `FILE_ANY_ACCESS`. Whether the INF restricts the device ACL is [U]. Check this before shipping.
- **How Apollo uses it** [V](https://github.com/ClassicOldSong/Apollo/blob/master/src/platform/windows/virtual_display.cpp):
  - It picks the render GPU by passing a DXGI adapter LUID to `SetRenderAdapter`.
  - It calls `AddVirtualDisplay(width, height, fps, guid…)`, then arranges and sets modes with `SetDisplayConfig` / `ChangeDisplaySettingsExW`.
  - It pings the driver from a thread at timeout/3.
  - Apollo creates the display when a stream starts and removes it when the stream ends. It keeps a fixed GUID per client so Windows remembers the layout [V](https://github.com/ClassicOldSong/Apollo/blob/master/README.md).
  - A mid-session resize most likely needs remove plus re-add, or a mode change within the modes the driver advertises [I].
- **Resolution and refresh:** 640×480 to 7680×4320. The listed refresh rates go up to 500 Hz [V, README]. VDD's comparison table says SudoVDA keeps millihertz precision on its HDR mode path [S](https://github.com/VirtualDrivers/Virtual-Display-Driver).
- **Registry settings** under `HKLM\SOFTWARE\SudoMaker\SudoVDA`: `gpuName`, `maxMonitors` (default 10), `watchdog` (default 3 s; 0 disables it), `sdrBits` (8/10) and `hdrBits` (10/12). Changes need a driver reload [V, README].
- **HDR:** full support only on Windows 11 24H2, no HDR on Windows 10 [V, README]. Hardware cursor is listed as supported [S, VDD table].
- **Signing and install:** Apollo's `install.bat` adds `sudovda.cer` to the LocalMachine **Root** and **TrustedPublisher** stores, then installs with `nefconc` [V](https://github.com/ClassicOldSong/Apollo/blob/master/src_assets/windows/drivers/sudovda/install.bat). VDD's table calls this a "Project cert." [S]. So the driver is self-signed, not attestation- or WHQL-signed [I].
  - Adding a machine-wide trusted root is a **security concern for an enterprise product**.
- **OS support:** Apollo says Windows 10+ [V]. Windows Server 2022/2025 and ARM64 are not documented [U]. VDD's table shows no ARM64 for SudoVDA [S].
- **Lock screen / UAC / pre-login:** not documented [U].
- **Known issues:** Apollo #940 "BSOD with GPU-Partitioning" (open) [V](https://github.com/ClassicOldSong/Apollo/issues/940); #163 "Black Screen on Connect" (closed) [V](https://github.com/ClassicOldSong/Apollo/issues/163). Apollo's last commit merged a backport of Sunshine advisory GHSA-ph75-mgxh-mv57 (CVE-2026-32253, client-certificate auth bypass). That issue is in the **streaming host, not the driver** [V](https://github.com/LizardByte/Sunshine/security/advisories/GHSA-ph75-mgxh-mv57).

### Upstream Sunshine

- The GitHub API now redirects LizardByte/Sunshine to `SunshineStream/Sunshine`. It is GPL-3.0 and still active, with release v2026.1209.32134 on 2026-12-09 [V, API].
- Its documented approach is to reconfigure *existing* displays (`dd_resolution_option`, `dd_refresh_rate_option`, `dd_hdr_option`, …). It also has an HDR-toggle workaround for "virtual display device (VDD)" use [V](https://github.com/SunshineStream/Sunshine/blob/master/docs/configuration.md).
- I found no evidence that Sunshine bundles its own IddCx driver [U]. A search hit for `github.com/lizardbyte/virtual-display-driver` returned 404.

---

## B. Parsec VDD and nomi-san/parsec-vdd

- **Wrapper:** https://github.com/nomi-san/parsec-vdd is MIT, last pushed 2026-05-15, last release v0.45.1 (2024-04-30), 5.8k stars [V, API].
- **Driver binary:** built and owned by Parsec (now Unity). The installers are downloaded from `builds.parsec.app/vdd/parsec-vdd-0.4x.0.0.exe` [V, README](https://github.com/nomi-san/parsec-vdd).
  - Unity's Terms of Service (updated 2026-11-16) grant a "non-transferable, non-sublicensable right". §17.2(b) prohibits distributing or making any Offering available to third parties, and §17.3.1 prohibits reverse engineering the Software [V](https://unity.com/legal/terms-of-service).
  - The old Parsec Additional Terms page says they were consolidated into the Unity ToS and the Unity Cloud Additional Terms [V](https://unity.com/legal/parsec-additional-terms).
  - I found **no** permission to redistribute the VDD [U].
  - *For legal review:* bundling Parsec's driver with KasmVNC looks inconsistent with these terms [I]. The wrapper's suggested EDID and mode-limit patches to `mm.dll` would break the signature and likely the anti-modification terms [I].
- **IOCTLs** on adapter GUID `{00b41627-04c4-429e-a26e-0265cf50c8fa}`, hardware ID `Root\Parsec\VDA`: add, remove, update/ping, version, and "set preferred adapter LUID" [V](https://github.com/nomi-san/parsec-vdd/blob/main/docs/PARSEC_VDD_SPECS.md).
  - Displays are removed after about 1 s without a ping.
  - Modes are changed through the Win32 display APIs [V, README].
  - Parsec's help center says GPU selection arrived in driver 0.45 [S, search snippet](https://support.parsec.app/hc/en-us/sections/32361161093780-Virtual-Display-Driver-VDD). The page itself returned 403.
- **Modes:** fixed presets up to 4K and 240 Hz. Custom modes come from `HKLM\SOFTWARE\Parsec\vdd` with a maximum of 5 entries, read "before connecting". **Arbitrary on-the-fly sizes are not supported** [V, README].
- **Display count:** sources disagree.
  - README: "up to 16 per adapter".
  - Header: `VDD_MAX_DISPLAYS = 8` [V](https://github.com/nomi-san/parsec-vdd/blob/main/core/parsec-vdd.h).
  - Parsec product: 3 displays [V, README].
- **Features:** no HDR (EDID is 8-bit SDR). Hardware cursor is supported [V, README].
- **Signing:** the comparison table says "Signed" [V, README]. Whether it is WHQL or attestation-signed is [U]. Install uses `nefconw` or `/S` silent setup.
- **OS support:** Windows 10 1607/19H2/21H2 depending on version, and "Windows Server 2019 or higher" [V, README]. ARM64 is [U].
- **Pre-login:** the wrapper's GUI needs a logged-in session. Running it as a service works around this, as the community fork ParsecVDA-Always-Connected does [V, README].
- **Known bugs:** conflicts with Parsec Privacy Mode; Windows 10 Connectivity-registry layout quirk (issue #23) [V, README].

---

## C. RustDesk

- **RustDesk:** AGPL-3.0, very active (1.5.5 released 2026-12-08) [V, API](https://github.com/rustdesk/rustdesk).
- **Which driver ships:** `src/virtual_display_manager.rs` supports two implementations, but the constant is `IDD_IMPL = IDD_IMPL_AMYUNI`. **Amyuni usbmmidd is the active driver on master** [V](https://github.com/rustdesk/rustdesk/blob/master/src/virtual_display_manager.rs).
- **How RustDesk drives Amyuni:**
  - Installs via `deviceinstaller64.exe install usbmmidd.inf usbmmidd` or SetupAPI.
  - Plugs monitors with `DeviceIoControl` code 2307084 on interface `{b5ffd75f-da40-4353-8ff8-b6daf6f1d8ca}`.
  - Allows at most 4 monitors.
  - Sets resolution afterwards through its own `change_resolution`; there is a "can't set the default resolution" workaround [V, same file].
- **CI mirrors the Amyuni zip** from `github.com/rustdesk-org/rdev/releases/download/usbmmidd_v2/usbmmidd_v2.zip`, pinned by SHA-256, and bundles it into RustDesk builds [V](https://github.com/rustdesk/rustdesk/blob/master/.github/workflows/flutter-build.yml). I found no published permission from Amyuni; the release notes do not mention a license [V](https://github.com/rustdesk-org/rdev/releases/tag/usbmmidd_v2).
- **RustDeskIddDriver:** https://github.com/rustdesk-org/RustDeskIddDriver, MS-PL [V, API]. It is based on Microsoft's IddCx 1.4 sample [V, README].
  - IOCTLs: `PLUG_IN` (connector index, EDID choice of 2 built-in Dell/Lenovo EDIDs, container GUID), `PLUG_OUT`, and `UPDATE_MONITOR_MODE`, which takes an arbitrary list of width/height/sync [V](https://github.com/rustdesk-org/RustDeskIddDriver/blob/master/RustDeskIddDriver/Public.h).
  - RustDesk's code caps it at 5 monitors.
  - Releases: last tagged v0.4 (2023-11-07), plus "build_github_ci_test_sign" (2024-02) [V, API]. Despite that, commits are recent: 2026-11-25 merged "fix/hlk-display-lifecycle" [V, API]. HLK work suggests WHQL is being pursued [I].
  - Signing, HDR, cursor, ARM64 and Server support are [U]. The parsec-vdd table lists it as unsigned, IddCx 1.2, with no HDR or H-cursor [S, possibly stale].

---

## D. Amyuni usbmmidd_v2

- **Download:** `https://www.amyuni.com/downloads/usbmmidd_v2.zip` is live, 199,309 bytes, Last-Modified 2021-09-09 [V, HTTP headers only; not downloaded]. The Amyuni forum thread cited by others (`viewtopic.php?t=3030`) now returns 404.
- **License:** I could not verify it at the primary source.
  - A third-party README quotes it as "Copyright 2014-2021 Amyuni Technologies Inc."
  - It reportedly says users "accept to be prompted with an advertisement page" and requires an acknowledgment in product documentation.
  - It says "A fully commercial version is available" without the ads [S](https://github.com/Eliot-code/Truedesk).
  - *For legal review:* obtain the license text inside the zip and Amyuni's commercial terms directly before considering it.
- **CLI:** `deviceinstaller64 install usbmmidd.inf usbmmidd`, then `deviceinstaller64 enableidd 1` (repeat for up to 4 monitors) and `enableidd 0` to remove. Do not edit the INF or the signature breaks [S, CSDN mirror of Amyuni instructions](https://download.csdn.net/download/GJZGRB/88576997). RustDesk's 4-monitor cap is consistent with this [V].
- **Signing:** reportedly "signed by Amyuni Technologies" [S]. WHQL status is [U].
- **OS support:** the mirror is titled "Windows 10 Only!" [S]. Server and ARM64 are [U].
- **Modes:** fixed list plus registry tweaks per parsec-vdd's table ("limited" tweakability, no HDR, no H-cursor) [S](https://github.com/nomi-san/parsec-vdd).
- **Maintenance:** the binary is dated 2021 [V header], so it appears unmaintained [I].

---

## E. Other options

- **VirtualDrivers/Virtual-Display-Driver (MttVDD):** this is SudoVDA's parent.
  - MIT, very active (26.12.3 released 2026-12-03), IddCx 1.11 [V](https://github.com/VirtualDrivers/Virtual-Display-Driver).
  - SignPath-signed x64 and ARM64 packages, HDR 10/12-bit on Windows 11 23H2+, hardware cursor, D3D12, and GPU selection.
  - Controlled through a **named pipe plus XML config** [V, README].
  - It may already be covered by another survey. It is the only candidate with verified ARM64 builds.
- **Commercial SDKs:** I found **no** vendor selling an IddCx virtual-display SDK or OEM license [U].
  - RealVNC ("Virtual Display Driver 1.0.0" help article) and Splashtop have in-product virtual-display drivers. Both pages returned 403, so licensing them is [U].
  - VMware Horizon ships an in-house driver, which is not offered as a product [S].
- **Ad-hoc vendors:** Amyuni's "commercial version" (D) is the only paid route I found evidence of [S].

---

## Cross-cutting notes for KasmVNC [I]

- **Arbitrary on-the-fly sizes:** SudoVDA (W/H/refresh per add IOCTL) and RustDeskIddDriver (`UPDATE_MONITOR_MODE` with an arbitrary list) support them. MttVDD does too, via its pipe (verify separately). Parsec and Amyuni have fixed or limited mode lists.
- **Watchdog pings:** SudoVDA and Parsec remove displays unless pinged. The KasmVNC process that pings them must be a SYSTEM service if displays are to survive the lock screen, logoff and pre-login.
- **Secure desktop:** capturing the secure desktop with DXGI Desktop Duplication is a capture-process concern, not a driver one. None of these projects document it.
- **NVENC:** for NVENC zero-copy, set the IDD's render adapter to the NVIDIA LUID (SudoVDA `SET_RENDER_ADAPTER`; Parsec IOCTL 0x805; MttVDD GPU setting). Duplication then happens on the same adapter.
- **Self-signed install:** a self-signed driver installed by adding a Root CA (SudoVDA via Apollo) conflicts with least-privilege expectations. Prefer attestation/WHQL or a reputable signing service.
- **Lowest licensing risk:** Parsec's driver (Unity ToS) and Amyuni (ad-supported free license) carry the highest redistribution risk. MIT/MS-PL code that Kasm builds and signs itself (a SudoVDA, RustDeskIddDriver or MttVDD derivative) gives the clearest licensing path. Confirm with legal.
