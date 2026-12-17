/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// The device creation and the layout follow kvdctl's device-create and
// layout commands in the driver repository, where they were measured on
// Windows 11 build 26300 (see that repository's docs/poc-results.md).

#include "VirtualDisplay.h"

#include <cfgmgr32.h>
#include <swdevice.h>
#include <winternl.h>     // NTSTATUS, for d3dkmthk.h
#include <d3dkmthk.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cwctype>

#include <rfb/LogWriter.h>

using Microsoft::WRL::ComPtr;
using namespace kasmwin;

static rfb::LogWriter vlog("VirtualDisplay");

namespace {

  std::string format(const char* fmt, ...)
  {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return buf;
  }

  std::string narrow(const wchar_t* s)
  {
    char buf[256];
    if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, buf, sizeof(buf), nullptr, nullptr))
      return std::string();
    return buf;
  }

  bool luidEqual(LUID a, LUID b)
  {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
  }

  bool queryPaths(UINT32 flags, std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                  std::vector<DISPLAYCONFIG_MODE_INFO>& modes)
  {
    for (int attempt = 0; attempt < 4; attempt++) {
      UINT32 numPaths = 0, numModes = 0;
      if (GetDisplayConfigBufferSizes(flags, &numPaths, &numModes) != ERROR_SUCCESS)
        return false;
      paths.resize(numPaths);
      modes.resize(numModes);
      LONG rc = QueryDisplayConfig(flags, &numPaths, paths.data(), &numModes,
                                   modes.data(), nullptr);
      if (rc == ERROR_SUCCESS) {
        paths.resize(numPaths);
        modes.resize(numModes);
        return true;
      }
      if (rc != ERROR_INSUFFICIENT_BUFFER)
        return false;
    }
    return false;
  }

  bool pathMatches(const DISPLAYCONFIG_PATH_INFO& p, const KVD_MONITOR_INFO& m)
  {
    return luidEqual(p.targetInfo.adapterId, m.osAdapterLuid) &&
           p.targetInfo.id == m.osTargetId;
  }

  // DXGI lists the IddCx adapter with its render GPU's name and ids, so a
  // name match alone can pick it; the kernel adapter type tells them apart.
  bool isIndirectDisplayAdapter(LUID luid)
  {
    D3DKMT_OPENADAPTERFROMLUID open = {};
    open.AdapterLuid = luid;
    if (D3DKMTOpenAdapterFromLuid(&open) != 0)
      return false;
    D3DKMT_ADAPTERTYPE type = {};
    D3DKMT_QUERYADAPTERINFO query = {};
    query.hAdapter = open.hAdapter;
    query.Type = KMTQAITYPE_ADAPTERTYPE;
    query.pPrivateDriverData = &type;
    query.PrivateDriverDataSize = sizeof(type);
    bool indirect = D3DKMTQueryAdapterInfo(&query) == 0 && type.IndirectDisplayDevice;
    D3DKMT_CLOSEADAPTER close = {};
    close.hAdapter = open.hAdapter;
    (void)D3DKMTCloseAdapter(&close);
    return indirect;
  }

  struct CreateContext {
    HANDLE event;
    HRESULT result;
  };

  VOID WINAPI creationCallback(HSWDEVICE, HRESULT hr, PVOID ctx, PCWSTR)
  {
    CreateContext* c = static_cast<CreateContext*>(ctx);
    c->result = hr;
    SetEvent(c->event);
  }

  unsigned long long now()
  {
    return GetTickCount64();
  }
}

VirtualDisplay::VirtualDisplay()
  : handle(INVALID_HANDLE_VALUE), watchdog(KVD_DEFAULT_WATCHDOG_MS),
    keep(false), pingStop(false)
{
}

VirtualDisplay::~VirtualDisplay()
{
  close();
}

bool VirtualDisplay::ioctl(DWORD code, const void* in, DWORD inSize,
                           void* out, DWORD outSize, const char* what)
{
  std::lock_guard<std::mutex> lock(ioLock);
  if (handle == INVALID_HANDLE_VALUE) {
    error = format("%s: the driver is not open", what);
    return false;
  }
  DWORD returned = 0;
  if (!DeviceIoControl(handle, code, const_cast<void*>(in), inSize, out,
                       outSize, &returned, nullptr)) {
    DWORD e = GetLastError();
    error = format("%s failed: error %lu", what, e);
    if (e == ERROR_REVISION_MISMATCH)
      error += format(" (the driver does not speak protocol %u; install the "
                      "matching driver package)", KVD_PROTOCOL_VERSION);
    return false;
  }
  if (out && returned != outSize) {
    error = format("%s returned %lu bytes, expected %lu", what, returned,
                   outSize);
    return false;
  }
  return true;
}

bool VirtualDisplay::status(KVD_STATUS& s)
{
  KVD_HEADER in = { KVD_PROTOCOL_VERSION };
  return ioctl(IOCTL_KVD_GET_STATUS, &in, sizeof(in), &s, sizeof(s),
               "GET_STATUS");
}

bool VirtualDisplay::openInterface()
{
  ULONG size = 0;
  GUID guid = GUID_DEVINTERFACE_KASM_VIRTUAL_DISPLAY;
  CONFIGRET cr = CM_Get_Device_Interface_List_SizeW(
    &size, &guid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
  if (cr != CR_SUCCESS || size <= 1) {
    error = "the Kasm Virtual Display control interface is not present";
    return false;
  }
  std::vector<wchar_t> list(size);
  cr = CM_Get_Device_Interface_ListW(&guid, nullptr, list.data(), size,
                                     CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
  if (cr != CR_SUCCESS || list[0] == L'\0') {
    error = format("CM_Get_Device_Interface_List failed (%lu)", cr);
    return false;
  }
  // Shared: under the Windows service, the service and its worker each
  // hold a handle.
  HANDLE h = CreateFileW(list.data(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    DWORD e = GetLastError();
    error = format("cannot open the Kasm Virtual Display control interface: "
                   "error %lu", e);
    if (e == ERROR_ACCESS_DENIED)
      error += " (only SYSTEM and administrators may open it)";
    return false;
  }
  std::lock_guard<std::mutex> lock(ioLock);
  handle = h;
  return true;
}

bool VirtualDisplay::createDevice()
{
  CreateContext ctx = { CreateEventW(nullptr, FALSE, FALSE, nullptr), E_FAIL };
  if (!ctx.event) {
    error = format("CreateEvent failed: %lu", GetLastError());
    return false;
  }

  // Must match the hardware ID in the driver's INF so PnP binds the driver.
  static const wchar_t hardwareIds[] = KVD_HARDWARE_ID L"\0";
  SW_DEVICE_CREATE_INFO info = {};
  info.cbSize = sizeof(info);
  info.pszInstanceId = KVD_SWDEVICE_INSTANCE;
  info.pszzHardwareIds = hardwareIds;
  info.pszzCompatibleIds = hardwareIds;
  info.pszDeviceDescription = L"Kasm Virtual Display";
  info.CapabilityFlags = SWDeviceCapabilitiesRemovable |
                         SWDeviceCapabilitiesSilentInstall |
                         SWDeviceCapabilitiesDriverRequired;

  HSWDEVICE dev = nullptr;
  HRESULT hr = SwDeviceCreate(KVD_SWDEVICE_ENUMERATOR, L"HTREE\\ROOT\\0",
                              &info, 0, nullptr, creationCallback, &ctx, &dev);
  if (SUCCEEDED(hr)) {
    if (WaitForSingleObject(ctx.event, 15000) != WAIT_OBJECT_0)
      hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    else
      hr = ctx.result;
    if (SUCCEEDED(hr)) {
      // Keep the device when this process exits; it is gone after a
      // reboot anyway, which is why the server creates it at every start.
      hr = SwDeviceSetLifetime(dev, SWDeviceLifetimeParentPresent);
    }
    SwDeviceClose(dev);
  }
  CloseHandle(ctx.event);

  if (FAILED(hr)) {
    error = format("SwDeviceCreate failed: HRESULT 0x%08lx",
                   static_cast<unsigned long>(hr));
    return false;
  }
  return true;
}

bool VirtualDisplay::open(unsigned watchdogMs, bool adopt)
{
  close();
  keep = adopt;
  watchdog = std::clamp(watchdogMs, (unsigned)KVD_MIN_WATCHDOG_MS,
                        (unsigned)KVD_MAX_WATCHDOG_MS);

  if (!openInterface()) {
    vlog.info("%s; creating the driver's device", error.c_str());
    if (!createDevice())
      return false;
    unsigned long long deadline = now() + 10000;
    while (!openInterface()) {
      if (now() > deadline) {
        error = "the Kasm Virtual Display driver did not start (is the "
                "driver package installed?)";
        return false;
      }
      Sleep(200);
    }
  }

  KVD_STATUS s;
  if (!waitReady(s, 10000)) {
    // The driver can lose its adapter for good, e.g. across sleep and
    // resume; only a restart of its device brings it back. The worker of
    // the service (adopt) leaves that to the service, which owns the
    // device and stops the worker first.
    if (adopt)
      return false;
    vlog.error("%s; restarting the driver's device", error.c_str());
    {
      std::lock_guard<std::mutex> lock(ioLock);
      CloseHandle(handle);
      handle = INVALID_HANDLE_VALUE;
    }
    if (!restartDevice())
      return false;
    unsigned long long deadline = now() + 10000;
    while (!openInterface()) {
      if (now() > deadline) {
        error = "the Kasm Virtual Display driver did not start again after "
                "its device restarted";
        return false;
      }
      Sleep(200);
    }
    if (!waitReady(s, 10000))
      return false;
    vlog.info("The Kasm Virtual Display device restarted and its adapter is ready");
  }
  if (s.driverVersion != KVD_PROTOCOL_VERSION) {
    error = format("the driver speaks protocol %u, this server %u",
                   s.driverVersion, KVD_PROTOCOL_VERSION);
    return false;
  }
  if (s.monitorCount && adopt) {
    vlog.info("Using the %u monitor(s) the service keeps", s.monitorCount);
  } else if (s.monitorCount) {
    vlog.info("Removing %u monitor(s) left by a previous server",
              s.monitorCount);
    removeAll();
  }

  pingStop = false;
  pinger = std::thread(&VirtualDisplay::pingLoop, this);
  vlog.info("Kasm Virtual Display driver ready (watchdog %u ms)", watchdog);
  return true;
}

bool VirtualDisplay::waitReady(KVD_STATUS& s, unsigned ms)
{
  unsigned long long deadline = now() + ms;
  for (;;) {
    if (!status(s))
      return false;
    if (s.adapterReady)
      return true;
    if (now() > deadline) {
      error = "the Kasm Virtual Display adapter did not become ready";
      return false;
    }
    Sleep(100);
  }
}

bool VirtualDisplay::restartDevice()
{
  static const wchar_t id[] = L"SWD\\" KVD_SWDEVICE_ENUMERATOR L"\\" KVD_SWDEVICE_INSTANCE;
  DEVINST dn = 0;
  CONFIGRET cr = CM_Locate_DevNodeW(&dn, const_cast<wchar_t*>(id), CM_LOCATE_DEVNODE_NORMAL);
  if (cr != CR_SUCCESS) {
    error = format("cannot find the Kasm Virtual Display device (CM_Locate_DevNode %lu)", cr);
    return false;
  }
  PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
  wchar_t vetoName[MAX_PATH] = L"";
  cr = CM_Query_And_Remove_SubTreeW(dn, &veto, vetoName, MAX_PATH, CM_REMOVE_NO_RESTART);
  if (cr != CR_SUCCESS) {
    char name[MAX_PATH * 3] = "";
    WideCharToMultiByte(CP_UTF8, 0, vetoName, -1, name, sizeof(name), nullptr, nullptr);
    error = format("Windows refused to stop the Kasm Virtual Display device "
                   "(CM_Query_And_Remove_SubTree %lu, veto %d %s)", cr, (int)veto, name);
    return false;
  }
  cr = CM_Setup_DevNode(dn, CM_SETUP_DEVNODE_READY);
  if (cr != CR_SUCCESS) {
    error = format("cannot start the Kasm Virtual Display device again (CM_Setup_DevNode %lu)", cr);
    return false;
  }
  return true;
}

bool VirtualDisplay::healthy(bool expectMonitors)
{
  KVD_STATUS s;
  if (!status(s))
    return false;
  if (!s.adapterReady) {
    error = "the Kasm Virtual Display adapter is no longer ready";
    return false;
  }
  if (expectMonitors && s.monitorCount == 0) {
    error = "the Kasm Virtual Display driver has no monitors any more";
    return false;
  }
  return true;
}

void VirtualDisplay::close()
{
  if (pinger.joinable()) {
    {
      std::lock_guard<std::mutex> lock(pingLock);
      pingStop = true;
    }
    pingWake.notify_all();
    pinger.join();
  }
  if (handle != INVALID_HANDLE_VALUE) {
    // The service's monitors outlive its worker: the next worker adopts
    // them, and the service removes them when it stops.
    if (!keep)
      removeAll();
    std::lock_guard<std::mutex> lock(ioLock);
    CloseHandle(handle);
    handle = INVALID_HANDLE_VALUE;
  }
}

void VirtualDisplay::pingLoop()
{
  // The driver removes every monitor if it hears nothing for the watchdog
  // timeout, so a hung or crashed server leaves no invisible monitors.
  std::unique_lock<std::mutex> lock(pingLock);
  while (!pingStop) {
    pingWake.wait_for(lock, std::chrono::milliseconds(watchdog / 4));
    if (pingStop)
      break;
    lock.unlock();
    {
      // Not through ioctl(): that sets 'error', which belongs to the
      // event loop's thread.
      std::lock_guard<std::mutex> io(ioLock);
      KVD_HEADER in = { KVD_PROTOCOL_VERSION };
      DWORD returned = 0;
      if (handle != INVALID_HANDLE_VALUE &&
          !DeviceIoControl(handle, IOCTL_KVD_PING, &in, sizeof(in), nullptr,
                           0, &returned, nullptr))
        vlog.error("PING failed: error %lu", GetLastError());
    }
    lock.lock();
  }
}

void VirtualDisplay::removeAll()
{
  KVD_MONITOR_ID_IN in = { KVD_PROTOCOL_VERSION, KVD_MONITOR_ID_ALL };
  if (!ioctl(IOCTL_KVD_REMOVE_MONITOR, &in, sizeof(in), nullptr, 0,
             "REMOVE_MONITOR(all)"))
    vlog.error("%s", error.c_str());
}

bool VirtualDisplay::ensureMonitor(unsigned id, int width, int height)
{
  KVD_STATUS s;
  if (!status(s))
    return false;
  if (id >= KVD_MAX_MONITORS) {
    error = format("invalid monitor id %u", id);
    return false;
  }
  if (s.monitors[id].present)
    return true;
  KVD_ADD_MONITOR_IN in = { KVD_PROTOCOL_VERSION, id, (UINT32)width,
                            (UINT32)height, KVD_DEFAULT_REFRESH_HZ, watchdog };
  KVD_MONITOR_INFO out;
  if (!ioctl(IOCTL_KVD_ADD_MONITOR, &in, sizeof(in), &out, sizeof(out),
             "ADD_MONITOR"))
    return false;
  vlog.info("Added monitor %u (%dx%d)", id, width, height);
  return true;
}

bool VirtualDisplay::setRenderAdapter(const std::string& spec)
{
  LUID luid = {};
  unsigned long high = 0, low = 0;
  char tail = 0;
  if (sscanf(spec.c_str(), "%lx:%lx%c", &high, &low, &tail) == 2) {
    luid.HighPart = static_cast<LONG>(high);
    luid.LowPart = low;
  } else {
    // Part of an adapter's name, case-insensitive; never the IddCx adapter.
    std::wstring needle(spec.begin(), spec.end());
    for (auto& c : needle)
      c = towlower(c);
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      error = "CreateDXGIFactory1 failed";
      return false;
    }
    bool found = false;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; !found && SUCCEEDED(factory->EnumAdapters1(a, &adapter)); a++) {
      DXGI_ADAPTER_DESC1 d = {};
      adapter->GetDesc1(&d);
      std::wstring name = d.Description;
      for (auto& c : name)
        c = towlower(c);
      if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
          name.find(needle) != std::wstring::npos &&
          !isIndirectDisplayAdapter(d.AdapterLuid)) {
        luid = d.AdapterLuid;
        found = true;
        vlog.info("Render adapter: %s", narrow(d.Description).c_str());
      }
    }
    if (!found) {
      error = format("no hardware adapter matches \"%s\"", spec.c_str());
      return false;
    }
  }

  KVD_SET_RENDER_ADAPTER_IN in = {};
  in.version = KVD_PROTOCOL_VERSION;
  in.adapterLuid = luid;
  return ioctl(IOCTL_KVD_SET_RENDER_ADAPTER, &in, sizeof(in), nullptr, 0,
               "SET_RENDER_ADAPTER");
}

bool VirtualDisplay::apply(const std::vector<Request>& want, unsigned primary,
                           std::vector<Placed>& placed)
{
  placed.clear();
  if (want.empty()) {
    error = "no monitors requested";
    return false;
  }
  bool wanted[KVD_MAX_MONITORS] = {};
  bool primaryWanted = false;
  for (const Request& r : want) {
    if (r.id >= KVD_MAX_MONITORS || wanted[r.id]) {
      error = format("invalid or repeated monitor id %u", r.id);
      return false;
    }
    if (r.width < (int)KVD_MIN_WIDTH || r.width > (int)KVD_MAX_WIDTH ||
        r.height < (int)KVD_MIN_HEIGHT || r.height > (int)KVD_MAX_HEIGHT) {
      error = format("monitor %u: %dx%d is outside %ux%u..%ux%u", r.id,
                     r.width, r.height, KVD_MIN_WIDTH, KVD_MIN_HEIGHT,
                     KVD_MAX_WIDTH, KVD_MAX_HEIGHT);
      return false;
    }
    wanted[r.id] = true;
    primaryWanted = primaryWanted || r.id == primary;
  }
  if (!primaryWanted) {
    error = format("primary monitor %u is not in the layout", primary);
    return false;
  }

  KVD_STATUS s;
  if (!status(s))
    return false;

  // Monitors first: remove, resize, add.
  for (unsigned id = 0; id < KVD_MAX_MONITORS; id++) {
    if (s.monitors[id].present && !wanted[id]) {
      KVD_MONITOR_ID_IN in = { KVD_PROTOCOL_VERSION, id };
      if (!ioctl(IOCTL_KVD_REMOVE_MONITOR, &in, sizeof(in), nullptr, 0,
                 "REMOVE_MONITOR"))
        return false;
      vlog.info("Removed monitor %u", id);
    }
  }
  for (const Request& r : want) {
    const KVD_MONITOR_INFO& m = s.monitors[r.id];
    KVD_MONITOR_INFO out;
    if (!m.present) {
      KVD_ADD_MONITOR_IN in = { KVD_PROTOCOL_VERSION, r.id, (UINT32)r.width,
                                (UINT32)r.height, KVD_DEFAULT_REFRESH_HZ,
                                watchdog };
      if (!ioctl(IOCTL_KVD_ADD_MONITOR, &in, sizeof(in), &out, sizeof(out),
                 "ADD_MONITOR"))
        return false;
      vlog.info("Added monitor %u (%dx%d)", r.id, r.width, r.height);
    } else if ((int)m.width != r.width || (int)m.height != r.height) {
      KVD_SET_MODE_IN in = { KVD_PROTOCOL_VERSION, r.id, (UINT32)r.width,
                             (UINT32)r.height, 0 };
      if (!ioctl(IOCTL_KVD_SET_MODE, &in, sizeof(in), &out, sizeof(out),
                 "SET_MODE"))
        return false;
      vlog.info("Monitor %u: %ux%u -> %dx%d", r.id, m.width, m.height,
                r.width, r.height);
    }
  }

  // ADD and SET_MODE change target ids: wait for Windows to see every
  // monitor, then place them all at once.
  if (!waitForTargets(want, s))
    return false;
  // Windows already shows this layout (a worker adopting the service's
  // monitors): leave the display configuration alone. Reapplying it
  // while Windows attaches a session to the console can leave the
  // adapter without mode commits until a reboot.
  if (layoutMatches(want, primary, s))
    vlog.info("The virtual monitors already have this layout");
  else if (!setLayout(want, primary, s))
    return false;
  return locate(want, primary, s, placed);
}

bool VirtualDisplay::waitForTargets(const std::vector<Request>& want,
                                    KVD_STATUS& s)
{
  unsigned long long deadline = now() + 10000;
  for (;;) {
    if (!status(s))
      return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool all = queryPaths(QDC_ALL_PATHS, paths, modes);
    for (const Request& r : want) {
      const KVD_MONITOR_INFO& m = s.monitors[r.id];
      bool seen = false;
      if (m.present && (int)m.width == r.width && (int)m.height == r.height)
        for (const auto& p : paths)
          seen = seen || pathMatches(p, m);
      all = all && seen;
    }
    if (all)
      return true;
    if (now() > deadline) {
      error = "timed out waiting for Windows to see the virtual monitors";
      return false;
    }
    Sleep(100);
  }
}

// Every virtual monitor active at the client's position, shifted so the
// primary sits at 0,0 (Windows requires it); every other display path off.
// Saved to the database: Windows otherwise restores the arrangement it last
// saved for this set of monitors, so positions are always passed.
bool VirtualDisplay::setLayout(const std::vector<Request>& want,
                               unsigned primary, const KVD_STATUS& s)
{
  POINT origin = {};
  for (const Request& r : want)
    if (r.id == primary)
      origin = { r.x, r.y };

  for (int attempt = 0; ; attempt++) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!queryPaths(QDC_ALL_PATHS, paths, modes)) {
      error = "QueryDisplayConfig failed";
      return false;
    }

    // One path per monitor: its active path if it has one, else a path
    // with a source nobody else uses.
    std::vector<int> chosen(want.size(), -1);
    std::vector<bool> active(want.size(), false);
    std::vector<std::pair<UINT64, UINT32>> usedSources;
    auto sourceKey = [](const DISPLAYCONFIG_PATH_INFO& p) {
      return std::make_pair(
        (static_cast<UINT64>(static_cast<UINT32>(p.sourceInfo.adapterId.HighPart)) << 32) |
          p.sourceInfo.adapterId.LowPart,
        p.sourceInfo.id);
    };
    for (size_t p = 0; p < paths.size(); p++) {
      if (!(paths[p].flags & DISPLAYCONFIG_PATH_ACTIVE))
        continue;
      for (size_t i = 0; i < want.size(); i++) {
        if (chosen[i] < 0 && pathMatches(paths[p], s.monitors[want[i].id])) {
          chosen[i] = (int)p;
          active[i] = true;
          usedSources.push_back(sourceKey(paths[p]));
          break;
        }
      }
    }
    bool missing = false;
    for (size_t i = 0; i < want.size(); i++) {
      for (size_t p = 0; p < paths.size() && chosen[i] < 0; p++) {
        if (!pathMatches(paths[p], s.monitors[want[i].id]))
          continue;
        auto key = sourceKey(paths[p]);
        if (std::find(usedSources.begin(), usedSources.end(), key) == usedSources.end()) {
          chosen[i] = (int)p;
          usedSources.push_back(key);
        }
      }
      missing = missing || chosen[i] < 0;
    }
    if (missing) {
      if (attempt == 0) {
        // A monitor that arrives while another is up can come up cloned
        // with it, reachable only through a clone alias target that shares
        // the other's source. Extending gives each display its own source.
        vlog.info("A virtual monitor has no display path of its own; "
                  "extending the desktop and retrying");
        SetDisplayConfig(0, nullptr, 0, nullptr,
                         SDC_APPLY | SDC_TOPOLOGY_EXTEND);
        Sleep(1500);
        continue;
      }
      error = "a virtual monitor has no display path";
      return false;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> newPaths;
    std::vector<DISPLAYCONFIG_MODE_INFO> newModes;
    for (size_t i = 0; i < want.size(); i++) {
      const Request& r = want[i];
      DISPLAYCONFIG_PATH_INFO p = paths[chosen[i]];
      p.flags = DISPLAYCONFIG_PATH_ACTIVE;

      DISPLAYCONFIG_MODE_INFO sm = {};
      sm.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
      sm.id = p.sourceInfo.id;
      sm.adapterId = p.sourceInfo.adapterId;
      sm.sourceMode.width = r.width;
      sm.sourceMode.height = r.height;
      sm.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
      sm.sourceMode.position.x = r.x - origin.x;
      sm.sourceMode.position.y = r.y - origin.y;
      newModes.push_back(sm);
      p.sourceInfo.modeInfoIdx = (UINT32)(newModes.size() - 1);

      // The driver offers exactly one mode: keep a matching target mode,
      // else let Windows pick it (SDC_ALLOW_CHANGES).
      UINT32 ti = p.targetInfo.modeInfoIdx;
      if (active[i] && ti < modes.size() &&
          modes[ti].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET &&
          (int)modes[ti].targetMode.targetVideoSignalInfo.activeSize.cx == r.width &&
          (int)modes[ti].targetMode.targetVideoSignalInfo.activeSize.cy == r.height) {
        newModes.push_back(modes[ti]);
        p.targetInfo.modeInfoIdx = (UINT32)(newModes.size() - 1);
      } else {
        p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
      }
      if (!active[i]) {
        p.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
        p.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
        p.targetInfo.refreshRate = { s.monitors[r.id].refreshHz, 1 };
        p.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
      }
      newPaths.push_back(p);
    }

    LONG rc = SetDisplayConfig((UINT32)newPaths.size(), newPaths.data(),
                               (UINT32)newModes.size(), newModes.data(),
                               SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG |
                               SDC_SAVE_TO_DATABASE | SDC_ALLOW_CHANGES);
    if (rc == ERROR_SUCCESS)
      return true;
    if (attempt < 2) {
      vlog.info("SetDisplayConfig failed (%ld); extending and retrying", rc);
      SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
      Sleep(1500);
      continue;
    }
    error = format("SetDisplayConfig failed: %ld%s", rc,
                   rc == ERROR_ACCESS_DENIED ?
                     " (the server must run in the console session)" : "");
    return false;
  }
}

bool VirtualDisplay::current(std::vector<Request>& have)
{
  have.clear();
  KVD_STATUS s;
  if (!status(s))
    return false;
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!queryPaths(QDC_ONLY_ACTIVE_PATHS, paths, modes)) {
    paths.clear();
    modes.clear();
  }
  std::vector<bool> placed;
  for (unsigned id = 0; id < KVD_MAX_MONITORS; id++) {
    const KVD_MONITOR_INFO& m = s.monitors[id];
    if (!m.present)
      continue;
    Request r = { id, 0, 0, (int)m.width, (int)m.height };
    bool found = false;
    for (const auto& p : paths) {
      UINT32 mi = p.sourceInfo.modeInfoIdx;
      if (found || !pathMatches(p, m) || mi >= modes.size() ||
          modes[mi].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
          (int)modes[mi].sourceMode.width != r.width ||
          (int)modes[mi].sourceMode.height != r.height)
        continue;
      r.x = modes[mi].sourceMode.position.x;
      r.y = modes[mi].sourceMode.position.y;
      found = true;
    }
    have.push_back(r);
    placed.push_back(found);
  }
  if (have.empty())
    return true;

  // Shift the placed monitors so the layout starts at 0,0; put the others
  // in a row to the right of them.
  bool any = false;
  int minX = 0, minY = 0, right = 0;
  for (size_t i = 0; i < have.size(); i++) {
    if (!placed[i])
      continue;
    minX = any ? std::min(minX, have[i].x) : have[i].x;
    minY = any ? std::min(minY, have[i].y) : have[i].y;
    any = true;
  }
  for (size_t i = 0; i < have.size(); i++) {
    if (!placed[i])
      continue;
    have[i].x -= minX;
    have[i].y -= minY;
    right = std::max(right, have[i].x + have[i].width);
  }
  for (size_t i = 0; i < have.size(); i++) {
    if (placed[i])
      continue;
    have[i].x = right;
    have[i].y = 0;
    right += have[i].width;
  }
  return true;
}

// True when exactly the wanted monitors are active, each at its size and at
// its position relative to the primary, and no other display is active.
bool VirtualDisplay::layoutMatches(const std::vector<Request>& want,
                                   unsigned primary, const KVD_STATUS& s)
{
  POINT origin = {};
  for (const Request& r : want)
    if (r.id == primary)
      origin = { r.x, r.y };
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  if (!queryPaths(QDC_ONLY_ACTIVE_PATHS, paths, modes) ||
      paths.size() != want.size())
    return false;
  for (const Request& r : want) {
    bool ok = false;
    for (const auto& p : paths) {
      UINT32 mi = p.sourceInfo.modeInfoIdx;
      if (ok || !pathMatches(p, s.monitors[r.id]) || mi >= modes.size() ||
          modes[mi].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        continue;
      const auto& sm = modes[mi].sourceMode;
      ok = (int)sm.width == r.width && (int)sm.height == r.height &&
           sm.position.x == r.x - origin.x && sm.position.y == r.y - origin.y;
    }
    if (!ok)
      return false;
  }
  return true;
}

// Where each monitor landed and its GDI name. The layout applies
// asynchronously, so wait until the sizes match.
bool VirtualDisplay::locate(const std::vector<Request>& want, unsigned primary,
                            const KVD_STATUS& s, std::vector<Placed>& placed)
{
  POINT origin = {};
  for (const Request& r : want)
    if (r.id == primary)
      origin = { r.x, r.y };

  unsigned long long deadline = now() + 5000;
  for (;;) {
    placed.clear();
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    bool ok = queryPaths(QDC_ONLY_ACTIVE_PATHS, paths, modes);
    for (size_t i = 0; ok && i < want.size(); i++) {
      const Request& r = want[i];
      const DISPLAYCONFIG_PATH_INFO* path = nullptr;
      for (const auto& p : paths)
        if (!path && pathMatches(p, s.monitors[r.id]))
          path = &p;
      UINT32 mi = path ? path->sourceInfo.modeInfoIdx : DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
      if (!path || mi >= modes.size() ||
          modes[mi].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
        ok = false;
        break;
      }
      const auto& sm = modes[mi].sourceMode;
      DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
      src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
      src.header.size = sizeof(src);
      src.header.adapterId = path->sourceInfo.adapterId;
      src.header.id = path->sourceInfo.id;
      if (DisplayConfigGetDeviceInfo(&src.header) != ERROR_SUCCESS) {
        ok = false;
        break;
      }
      Placed p = { r.id, sm.position.x, sm.position.y, (int)sm.width,
                   (int)sm.height, narrow(src.viewGdiDeviceName) };
      ok = p.width == r.width && p.height == r.height;
      placed.push_back(p);
    }
    if (ok) {
      // Windows removes overlaps and gaps, so a monitor may sit elsewhere
      // than the client put its screen. The caller maps input per screen.
      for (size_t i = 0; i < placed.size(); i++) {
        const Placed& p = placed[i];
        long rx = want[i].x - origin.x, ry = want[i].y - origin.y;
        if (p.x != rx || p.y != ry)
          vlog.info("Monitor %u: Windows placed it at %d,%d, not %ld,%ld",
                    p.id, p.x, p.y, rx, ry);
        vlog.info("Monitor %u: %s %dx%d at %d,%d%s", p.id, p.gdiName.c_str(),
                  p.width, p.height, p.x, p.y,
                  p.id == primary ? " (primary)" : "");
      }
      return true;
    }
    if (now() > deadline) {
      error = "the virtual monitors did not reach the requested layout";
      return false;
    }
    Sleep(100);
  }
}
