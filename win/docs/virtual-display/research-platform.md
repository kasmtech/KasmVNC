# IddCx virtual display: Microsoft platform facts (researched 2026-12-09)

Labels: **[verified]** = stated by the cited source; **[inferred]** = my reasoning from cited facts; **[unverified]** = not found in a primary source.

## 1. Microsoft IddCx sample (`video/IndirectDisplay`)

- **License: MS-PL.** The GitHub API reports the repo license as `MS-PL` (root `LICENSE`). There is no per-sample LICENSE file: the directory holds only `IddSampleApp/`, `IddSampleDriver/`, `IddSampleDriver.sln`, and `README.md`. [verified] https://api.github.com/repos/microsoft/Windows-driver-samples/license , https://github.com/microsoft/Windows-driver-samples/tree/main/video/IndirectDisplay
  - [inferred, needs legal review] MS-PL is generally treated as GPL-incompatible. Copying sample code into GPLv2 KasmVNC sources is a licensing question for Kasm legal/compliance. Keeping the driver a separate work, or clean-room writing it, avoids the question.
- **Last changes (commit history for the path):**
  - 2024-07-02: INF encoding normalization (UTF-16 LE BOM).
  - 2024-02-26: removed x86/ARM32 configurations.
  - 2024-02-12/19: IDD project-setting fixes and ARM64 flags.
  - 2023-07: INF now `Include/Needs wudfrd.inf`.
  - Last functional code change: 2020-06 ("Add multimon support", SwapChainProcessor comments).
  - [verified] https://github.com/microsoft/Windows-driver-samples/commits/main/video/IndirectDisplay
- **What it demonstrates:**
  - README: "Implements a sample IddCx 1.4 driver and a sample application that instantiates a software device." The vcxproj sets `IDDCX_VERSION_MAJOR=1`, `MINOR=4`, and the INF has `UmdfExtensions = IddCx0102` and `Class=Display`. [verified] README/vcxproj/INF in the repo above.
  - Fixed modes, no runtime mode changes. Hard-coded EDIDs ("Modified EDID from Dell S2719DGF", "Lenovo Y27fA") plus EDID-less monitors. `IDD_SAMPLE_MONITOR_COUNT = 3` is reported as `AdapterCaps.MaxMonitorsSupported`. A fixed target-mode list runs from 3840x2160@60 to 1024x768@60. [verified] `IddSampleDriver/Driver.cpp`
  - Swapchain processing thread: `SwapChainProcessor` runs a dedicated thread, sets `AvSetMmThreadCharacteristicsW(L"Distribution")`, calls `IddCxSwapChainSetDevice`, then loops on `IddCxSwapChainReleaseAndAcquireBuffer` / `IddCxSwapChainFinishedProcessingFrame`. It creates the D3D device via `EnumAdapterByLuid(RenderAdapterLuid)` from `EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN`. The sample does nothing with the frames. [verified] Driver.cpp; README (same URL).
  - The sample does not call `IddCxAdapterSetRenderAdapter`, `IddCxMonitorSetupHardwareCursor`, or `IddCxMonitorUpdateModes`. [verified by grep of Driver.cpp]
- **ARM64:** The vcxproj has Debug/Release x64 and ARM64 configurations (`DriverTargetPlatform=Universal`). [verified] `IddSampleDriver.vcxproj`

## 2. IddCx versions and features

Source unless noted: https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-versions (updated 2026-04-02)

| IddCx | IddCxGetVersion | Added | Shipped in |
|---|---|---|---|
| 1.0 | n/a | initial | Win10 1607 (14393), 1703 |
| 1.2 | 0x1200 | IddCxGetVersion, ReportCriticalError, SRM list | 1709 (16299) |
| 1.3 | 0x1300/0x1380 | drivers built against 1.3+ load | 1803 (0x1300); 1809 / Server 2019 (0x1380) |
| 1.4 | 0x1400 | remote session ID drivers, EvtIddCxMonitorGetPhysicalSize, **IddCxAdapterSetRenderAdapter**, IddCxAdapterDisplayConfigUpdate | 1903/1909, Server 1909 |
| 1.5 | 0x1500 | IddCxSwapChainInSystemMemory, ReleaseAndAcquireSystemBuffer | Win10 2004-22H2, Server 20H2 |
| 1.6 | 0x1600 | IddCxSwapChainGetPhysicallyContiguousAddress | (not tied to a listed build) |
| 1.7 | 0x1700 | IddCxMonitorQueryHardwareCursor2; deprecates CAN_USE_MOVE_REGIONS | **Server 2022 (20348)** |
| 1.8 | 0x1800 | IDDCX_ADAPTER_FLAGS_PREFER_PRECISE_PRESENT_REGIONS | Win11 21H2 (22000) |
| 1.9 | 0x1900 | IddCxSetRealtimeGPUPriority; **UMDF process pooling disallowed** | Win11 22H2 (22621) |
| 1.10 | 0x1A00 | HDR10 + SDR WCG | Win11 22H2 Sept update / 23H2 (22631) |
| 1.10 | 0x1A80 | + runtime power management ("Windows 2024") | Win11 24H2 (IDDCX_VERSION_GERMANIUM) |
| 1.11 | 0x1B00 | D3D12, DisplayID-only descriptors, atomic I2C, reencode-count update, IddCxCheckOsFeatureSupport | "Windows 11" (the build is not stated; the page is marked prerelease) |

- **Server 2025 is not in the version table.** [unverified] [inferred] Server 2025 shares the 24H2/Germanium base (26100) and so likely reports 0x1A80. Verify at runtime with IddCxGetVersion.
- **Down-level builds:** One binary built against 1.9/1.10/1.11 runs on Win10 1803+ when it uses `IDD_IS_FUNCTION_AVAILABLE` / `IDD_IS_FIELD_AVAILABLE`. For 1.11, `IddCxCheckOsFeatureSupport` must be called before `IddCxAdapterInitAsync`. [verified]
  - https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.10-updates
  - https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1-dot-11-updates
- **Hardware cursor:** `IddCxMonitorSetupHardwareCursor` lists min client "Windows 10" and server "Windows Server 2016", i.e. IddCx 1.0. "By default, software cursor is enabled when a mode is committed on a path"; the driver calls it to accelerate the cursor on that path. `QueryHardwareCursor2` arrived in 1.7 and `QueryHardwareCursor3` (carries SDR white level) in 1.10. [verified]
  - https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxmonitorsetuphardwarecursor
  - the iddcx1.10-updates page above
- **HDR/WCG (1.10):**
  - Set `IDDCX_ADAPTER_FLAGS_CAN_PROCESS_FP16`.
  - Implement EVT_IDD_CX_ADAPTER_QUERY_TARGET_INFO, PARSE_MONITOR_DESCRIPTION2, MONITOR_QUERY_TARGET_MODES2, ADAPTER_COMMIT_MODES2, and MONITOR_SET_DEFAULT_HDR_METADATA.
  - Use only `IddCxMonitorUpdateModes2`, `IddCxMonitorQueryHardwareCursor3`, and `IddCxSwapChainReleaseAndAcquireBuffer2` (FP16 surfaces, `IDDCX_METADATA2`).
  - The structure names are `IDDCX_MONITOR_MODE2` / `IDDCX_TARGET_MODE2`. I found no `IDDCX_MONITOR_INFO2`. [verified] iddcx1.10-updates page.
- **Render adapter selection (1.4, Win10 1903):**
  - Before 1.4, the POST adapter rendered the desktop, or WARP if the POST adapter was PnpStopped.
  - `IddCxAdapterSetRenderAdapter(Adapter, {PreferredRenderAdapter LUID})` can be called at any time. "The OS will use the ID driver's preferred render adapter where possible", but may pick another (e.g. if the preferred one is PnpStopped). The actual LUID comes back in `EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN`.
  - Changing it re-creates existing swapchains and may glitch, so call it before adding monitors.
  - It is supported for console and remote adapters. [verified]
    - https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxadaptersetrenderadapter
    - https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.4-updates-for-console-and-remote-idds
  - The 1.4 page has an Intel+NVIDIA (Surface Book) table. With IDD preference = NVIDIA, the swapchain GPU is NVIDIA and DXGI enumerates the IDD monitor on NVIDIA for DWM. [verified] same page.
- **Dynamic modes:** `IddCxMonitorUpdateModes` ("update the mode list previously reported", min Win10/Server 2016) exists from 1.0. `IddCxMonitorUpdateModes2` (1.10) is mandatory for HDR drivers. [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/iddcx/nf-iddcx-iddcxmonitorupdatemodes
- **Arbitrary target modes:** `IDDCX_ADAPTER_FLAGS_ALL_TARGET_MODES_MONITOR_COMPATIBLE` (1.10) lets the OS skip monitor modes and use target modes only. The docs present this as a remote-driver feature ("based on a client window size"). [verified] iddcx1.10-updates. Console-driver applicability is [unverified].
- **Max monitors:** Driver-declared via `IDDCX_ADAPTER_CAPS.MaxMonitorsSupported` (the sample uses 3). I found no documented OS cap. [unverified]
- **Monitor arrival/departure at runtime:** IddCx lets a driver "Report monitors being connected and disconnected" (IddCxMonitorCreate/Arrival/Departure). [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview

## 3. Control channel and UMDF security model

- **Host process:** "Wudfhost.exe usually runs in the LocalService account, which has minimum privileges." UMDF 2 pools device stacks by default. [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/umdf-driver-host-process
  - IddCx 1.9+ drivers must not pool and must set `HKR,"WUDF","DeviceGroupId",...` in the INF. [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx1.9-updates
- **Session 0:** "The IDD runs in Session 0 without any components running in the user session." [verified] model overview (URL above).
- **Device interface + IOCTL:**
  - `WdfDeviceCreateDeviceInterface` is supported from UMDF 2.0. Called in EvtDriverDeviceAdd, the interface is auto-enabled and disabled with device start and stop.
  - Apps locate the interface (e.g. CM_Get_Device_Interface_List) and use CreateFile + DeviceIoControl. [verified for the API] https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdfdevice/nf-wdfdevice-wdfdevicecreatedeviceinterface ; [inferred for the app-side calls]
  - INF knobs from https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/specifying-wdf-directives-in-inf-files [verified]:
    - `UmdfImpersonationLevel` (default Identification)
    - `UmdfMethodNeitherAction` (default Reject)
    - `UmdfKernelModeClientPolicy` (default Reject)
    - `UmdfFileObjectPolicy` (default RejectNullAndUnknownFileObjects)
- **Restricting callers:** `WdfDeviceInitAssignSDDLString` is KMDF-only. For UMDF, "you must modify your driver's INF file to provide an appropriate security descriptor for the stack" (registry Security property / INF AddReg). [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdfdevice/nf-wdfdevice-wdfdeviceinitassignsddlstring
  - [inferred] For KasmVNC: use an SDDL such as SYSTEM + Administrators only, and have the KasmVNC service (LocalSystem) send IOCTLs. Re-validate every IOCTL input in the driver.
- **Named pipes:** Some community drivers use named pipes for control. That is community practice, not a Microsoft-documented IddCx pattern. [unverified as MS guidance]

## 4. Session, lock screen, secure desktop, capture, Server

- **Before logon:** The IDD runs in Session 0, independent of user logon (see §3). [verified]
  - No Microsoft doc covers whether an IDD monitor is part of the console desktop at the logon/lock screen. [unverified]
  - An OSR forum post (2021, non-Microsoft) calls "not visible until logon" "regular expected Windows behavior". [weak/community] https://community.osr.com/discussion/comment/301670
- **Secure desktop (UAC/Winlogon):** `DuplicateOutput` returns E_ACCESSDENIED when the caller lacks access to the current desktop: "only an application that runs at LOCAL_SYSTEM can access the secure desktop." It returns DXGI_ERROR_UNSUPPORTED for unsupported modes/desktop switches; re-create on EVENT_SYSTEM_DESKTOPSWITCH / WM_DISPLAYCHANGE. There is a default limit of 4 duplicating processes per session. [verified] https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgioutput1-duplicateoutput
- **Desktop Duplication on an IddCx output:**
  - No Microsoft page explicitly states support. [unverified]
  - [inferred, strong] The 1.4 docs say the DX runtime enumerates the IDD monitor as an output on the render adapter ("Enum for DWM/App"), and `DuplicateOutput` requires a D3D device "created from the adapter to which the output is connected". So, with the render adapter set to the NVIDIA LUID, duplicate via the NVIDIA adapter's IDXGIOutput.
  - Community virtual-display drivers advertise working with OBS/Sunshine. https://github.com/VirtualDrivers/Virtual-Display-Driver
  - Validate on hardware.
- **Alternative capture:** The IDD itself receives every frame in its swapchain on the render adapter. In-driver capture/encode is the model Microsoft describes for remote IDDs. [verified for the frame delivery] model overview.
- **Windows Server:**
  - The IddCx version table lists Server 2019 (1.3), 1909, 20H2, and 2022 (1.7). [verified]
  - Server 2025 is not listed. Server Core / Desktop Experience requirements are not documented. Hyper-V specifics are not documented. [all unverified]
  - The HLK IDD test lists "Windows Server 2016 (x64)". [verified] (see §5 URL)

## 5. Signing

- **Kernel vs user mode:** The mandatory KMCS policy is for kernel-mode code. "User-mode drivers don't require digital signing but we recommend it… Starting with Windows 8, there might be scenarios where signing is required." Driver packages must be signed for installation to proceed (printer example). [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/install/windows-driver-signing-tutorial
  - [unverified] There is no explicit MS statement that self-signed + TrustedPublisher/Root works for a UMDF Display-class package on Win10/11 x64.
  - A community report says an x64 UMDF package installed with a self-signed catalog, while ARM64 was blocked. [community] https://community.osr.com/discussion/comment/303838
  - [inferred risk] IddCx loads Microsoft's IndirectKmd.sys, so the third-party code is user mode only.
- **Attestation (page updated 2026-04-14):** The section is now titled "Attestation signed drivers for testing scenarios" ("For testing purposes only…").
  - Not published to Windows Update for retail; only CoDev / Test Registry Key options.
  - "only works on Windows 10 Desktop and later"; supports kernel and user-mode drivers.
  - Requires an EV cert and Hardware Developer Program registration.
  - The driver is "not Windows Certified".
  - [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings , https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/code-signing-attestation
- **Windows Server:** Quoted verbatim [verified] (offerings page):
  - "Windows Server 2016 and greater doesn't accept attested device and filter driver signing submissions."
  - "Windows Server 2016 and greater only loads dashboard signed drivers that successfully pass the HLK tests."
  - The signing table shows Attestation = "No" for Server >= 2016.
- **Test signing:** `bcdedit -set TESTSIGNING ON` needs Secure Boot off ("The value is protected by Secure Boot policy"). It shows a "Test Mode" watermark, and any cert is accepted, but every image must be signed. [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/install/the-testsigning-boot-configuration-option
- **HLK:** The IDD HLK test "Indirect Display Mode Change" maps to requirement `Device.Graphics.IndirectDisplay.Wired.Base`. Listed platforms: Win10 client x86/x64/Arm64 and Server 2016 x64. [verified] https://learn.microsoft.com/en-us/windows-hardware/test/hlk/testref/3c2be2fe-06c8-4dcd-ad1e-35a42018d63b
  - Disabling the IddCx watchdog (`TerminateIndirectOnStall`) makes HLK fail. [per search summary of] https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-debugging
  - [unverified] Whether a pure-software virtual display can be WHCP-certified under a "Wired" requirement, and whether a full IDD playlist exists.
- **2026 kernel trust policy:** MS Tech Community, 2026-03-26.
  - Starting with the April 2026 update, evaluation mode runs on Win11 24H2/25H2/26H1 and Server 2025. Trust is limited to "only kernel drivers that the [WHCP] have passed and been signed" plus an allow list of cross-signed drivers. Evaluation takes 250 h + restarts.
  - "All future versions of Windows 11 and Windows Server will enforce."
  - The post addresses kernel drivers only. It does not mention attestation or UMDF. [verified] https://techcommunity.microsoft.com/blog/windows-itpro-blog/advancing-windows-driver-security-removing-trust-for-the-cross-signed-driver-pro/4504818 ; also https://support.microsoft.com/en-US/Windows/Hardware/Drivers/the-windows-driver-policy
  - [unverified] Any announcement removing attestation for specific driver classes. Besides the "testing scenarios" reframing above, I found none.

## 6. Install / upgrade / removal

- **pnputil:**
  - `pnputil /add-driver x.inf [/subdirs] [/install] [/reboot]` (1607+).
  - `/delete-driver oem#.inf [/uninstall] [/force]`.
  - `/remove-device` (2004+, `/deviceid` 21H2+).
  - `/restart-device`, `/enum-drivers`.
  - There is **no pnputil command to create a root/software device.** [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/pnputil-command-syntax
- **Creating the device:** IddSampleApp calls `SwDeviceCreate(L"IddSampleDriver", L"HTREE\\ROOT\\0", …)` with hardware ID `IddSampleDriver` and flags `Removable|SilentInstall|DriverRequired`. [verified] `IddSampleApp/main.cpp`
  - `SwDeviceCreate` needs Administrator rights. "After this handle is closed, PnP will remove the device." [verified] https://learn.microsoft.com/en-us/windows/win32/api/swdevice/nf-swdevice-swdevicecreate
  - `SwDeviceSetLifetime(SWDeviceLifetimeParentPresent)` (Win 8.1+) keeps it enumerated after the handle closes. To uninstall, set it back to `SWDeviceLifetimeHandle` first. [verified] https://learn.microsoft.com/en-us/windows/win32/api/swdevice/nf-swdevice-swdevicesetlifetime
  - Alternatives are `devcon install x.inf Root\ID` (used in MS attestation docs) or SetupDi APIs. [verified for devcon usage] code-signing-attestation URL above.
- **DIFx:** Deprecated since Win10 1607 (DPInst, DIFxApp MSI custom actions removed from the WDK). Recommended options: a standalone package, PnPUtil, or a custom installer calling driver-install functions. [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/install/difx-guidelines
- **APIs:** `DiInstallDriver` / `UpdateDriverForPlugAndPlayDevices` stage and install. `DiRollbackDriver` equals Device Manager "Roll Back Driver"; Windows keeps at most one backup driver, set only after a successful install. [verified] https://learn.microsoft.com/en-us/windows-hardware/drivers/install/functions-that-simplify-driver-installation
- **MSI:** Use a deferred custom action that runs pnputil/DiInstallDriver and the SwDevice creation in the service. [inferred]

## 7. ARM64

- The sample ships ARM64 build configurations. [verified] vcxproj.
- The HLK IDD test lists "Windows 10, client editions (Arm64)". [verified] HLK URL above.
- The IddCx model overview says to build as a universal driver for multiple platforms. [verified]
- Running on ARM64 with a non-Microsoft signature: one community report says it was blocked as an untrusted publisher. [community, unverified]
- NVENC is not available on Windows-on-ARM. [inferred]
