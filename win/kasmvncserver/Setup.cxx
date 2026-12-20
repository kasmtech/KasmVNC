/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Driver package and local group set-up. DIFx is deprecated; Microsoft
// recommends DiInstallDriver, and DiUninstallDriver or
// SetupUninstallOEMInf for removal (see win/docs/msi-installer.md).

#include "Setup.h"

#include <winsock2.h>
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <devguid.h>
#include <lm.h>

#include <cstdio>

#include "kvd_ioctl.h"

using namespace kasmwin;

const wchar_t* const setup::usersGroup = L"KasmVNC Users";

namespace {

  const wchar_t kDriverInf[] = L"KasmVirtualDisplay.inf";
  const wchar_t kDeviceInstance[] = L"SWD\\" KVD_SWDEVICE_ENUMERATOR L"\\" KVD_SWDEVICE_INSTANCE;

  std::string narrow(const std::wstring& w)
  {
    if (w.empty())
      return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
  }

  std::wstring exeDir()
  {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
      DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
      if (n < buf.size()) {
        std::wstring p(buf.data(), n);
        size_t slash = p.find_last_of(L"\\/");
        return slash == std::wstring::npos ? std::wstring(L".") : p.substr(0, slash);
      }
      buf.resize(buf.size() * 2);
    }
  }

  std::wstring fileName(const std::wstring& path)
  {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
  }

  bool isOemInf(const std::wstring& path)
  {
    std::wstring name = fileName(path);
    return name.size() > 3 && _wcsnicmp(name.c_str(), L"oem", 3) == 0;
  }

  struct DevInfo {
    HDEVINFO h;
    explicit DevInfo(HDEVINFO h_) : h(h_) {}
    ~DevInfo() { if (h != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(h); }
  };

  // Removes the software device the service creates, if it exists.
  // Returns false only on a real failure; "no such device" is fine.
  bool removeDevice(bool& reboot)
  {
    DevInfo set(SetupDiCreateDeviceInfoList(nullptr, nullptr));
    if (set.h == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "SetupDiCreateDeviceInfoList failed (error %lu)\n", GetLastError());
      return false;
    }
    SP_DEVINFO_DATA dev = { sizeof(dev) };
    if (!SetupDiOpenDeviceInfoW(set.h, kDeviceInstance, nullptr, 0, &dev)) {
      DWORD e = GetLastError();
      if (e == ERROR_NO_SUCH_DEVINST)
        return true;
      fprintf(stderr, "Cannot open the Kasm Virtual Display device (error %lu)\n", e);
      return false;
    }
    BOOL needReboot = FALSE;
    if (!DiUninstallDevice(nullptr, set.h, &dev, 0, &needReboot)) {
      fprintf(stderr, "Removing the Kasm Virtual Display device failed (error %lu)\n", GetLastError());
      return false;
    }
    if (needReboot)
      reboot = true;
    printf("Removed the Kasm Virtual Display device.\n");
    return true;
  }

  NET_API_STATUS groupMemberCount(const wchar_t* group, DWORD& total)
  {
    LOCALGROUP_MEMBERS_INFO_0* buf = nullptr;
    DWORD read = 0;
    total = 0;
    NET_API_STATUS st = NetLocalGroupGetMembers(nullptr, group, 0, (LPBYTE*)&buf,
                                                MAX_PREFERRED_LENGTH, &read, &total, nullptr);
    if (buf)
      NetApiBufferFree(buf);
    return st;
  }

} // namespace

std::vector<std::wstring> setup::installedDriverInfs()
{
  // Ask SetupAPI which INFs in %WINDIR%\INF match a device with our
  // hardware ID, the way Windows picks a driver for a new device. The
  // device is only described in memory, never registered.
  std::vector<std::wstring> infs;
  DevInfo set(SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_DISPLAY, nullptr));
  if (set.h == INVALID_HANDLE_VALUE)
    return infs;
  SP_DEVINFO_DATA dev = { sizeof(dev) };
  if (!SetupDiCreateDeviceInfoW(set.h, L"DISPLAY", &GUID_DEVCLASS_DISPLAY, nullptr, nullptr,
                                DICD_GENERATE_ID, &dev))
    return infs;
  static const wchar_t ids[] = KVD_HARDWARE_ID L"\0";
  if (!SetupDiSetDeviceRegistryPropertyW(set.h, &dev, SPDRP_HARDWAREID, (const BYTE*)ids, sizeof(ids)))
    return infs;
  if (!SetupDiBuildDriverInfoList(set.h, &dev, SPDIT_COMPATDRIVER))
    return infs;
  SP_DRVINFO_DATA_W drv = { sizeof(drv) };
  for (DWORD i = 0; SetupDiEnumDriverInfoW(set.h, &dev, SPDIT_COMPATDRIVER, i, &drv); i++) {
    DWORD size = 0;
    SetupDiGetDriverInfoDetailW(set.h, &dev, &drv, nullptr, 0, &size);
    if (size < sizeof(SP_DRVINFO_DETAIL_DATA_W))
      continue;
    std::vector<BYTE> buf(size);
    auto* detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buf.data());
    detail->cbSize = sizeof(SP_DRVINFO_DETAIL_DATA_W);
    if (!SetupDiGetDriverInfoDetailW(set.h, &dev, &drv, detail, size, nullptr))
      continue;
    // Only packages published to the driver store (oemNN.inf); an inbox
    // INF cannot match our hardware ID anyway.
    if (isOemInf(detail->InfFileName))
      infs.push_back(detail->InfFileName);
  }
  SetupDiDestroyDriverInfoList(set.h, &dev, SPDIT_COMPATDRIVER);
  return infs;
}

int setup::installDriver(const std::wstring& folder)
{
  std::wstring dir = folder.empty() ? exeDir() + L"\\driver" : folder;
  std::wstring inf = dir + L"\\" + kDriverInf;
  wchar_t full[MAX_PATH];
  DWORD n = GetFullPathNameW(inf.c_str(), MAX_PATH, full, nullptr);
  if (!n || n >= MAX_PATH || GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "%s not found\n", narrow(inf).c_str());
    return ExitFailed;
  }
  // Stage the package in the driver store. This is what matters: the
  // service creates the software device later and Windows then picks the
  // driver from the store. SetupCopyOEMInf returns the published name, and
  // succeeds with the existing name when the same package is there already.
  wchar_t published[MAX_PATH] = {};
  wchar_t* publishedFile = nullptr;
  if (!SetupCopyOEMInfW(full, nullptr, SPOST_PATH, 0, published, MAX_PATH, nullptr, &publishedFile)) {
    DWORD e = GetLastError();
    fprintf(stderr, "Adding the Kasm Virtual Display driver to the driver store failed (error 0x%08lx)%s\n",
            e, e == ERROR_ACCESS_DENIED ? "; run from an elevated prompt" : "");
    return ExitFailed;
  }
  printf("Added the Kasm Virtual Display driver to the driver store as %s.\n",
         narrow(publishedFile ? publishedFile : published).c_str());

  // Update a device that exists already (a running service's monitors).
  // ERROR_NO_MORE_ITEMS: no such device yet, or it has this driver.
  BOOL reboot = FALSE;
  if (!DiInstallDriverW(nullptr, full, 0, &reboot)) {
    DWORD e = GetLastError();
    if (e != ERROR_NO_MORE_ITEMS) {
      fprintf(stderr, "Installing the Kasm Virtual Display driver failed (error 0x%08lx)%s\n", e,
              e == ERROR_ACCESS_DENIED ? "; run from an elevated prompt" : "");
      return ExitFailed;
    }
  }
  if (reboot)
    printf("Windows needs a restart to finish installing the driver.\n");
  return ExitOk;
}

int setup::uninstallDriver()
{
  bool reboot = false;
  bool ok = removeDevice(reboot);
  // DiUninstallDriver, not SetupUninstallOEMInf: it first takes the package
  // off devices that still use it (a removed software device may stay
  // registered as non-present), which SetupUninstallOEMInf refuses with
  // ERROR_INF_IN_USE_BY_DEVICES even with SUOI_FORCEDELETE.
  for (const std::wstring& inf : installedDriverInfs()) {
    const std::wstring name = fileName(inf);
    BOOL needReboot = FALSE;
    if (DiUninstallDriverW(nullptr, inf.c_str(), 0, &needReboot)) {
      printf("Removed %s from the driver store.\n", narrow(name).c_str());
      if (needReboot)
        reboot = true;
    } else {
      fprintf(stderr, "Removing %s from the driver store failed (error 0x%08lx)\n", narrow(name).c_str(),
              GetLastError());
      ok = false;
    }
  }
  if (!ok)
    return ExitFailed;
  if (reboot)
    printf("Windows needs a restart to finish removing the driver.\n");
  return ExitOk;
}

bool setup::ensureGroups(std::string& error)
{
  LOCALGROUP_INFO_1 info = {};
  info.lgrpi1_name = const_cast<LPWSTR>(usersGroup);
  info.lgrpi1_comment = const_cast<LPWSTR>(
    L"Members may sign in to KasmVNC from a web browser and control this computer's desktop.");
  DWORD parm = 0;
  NET_API_STATUS st = NetLocalGroupAdd(nullptr, 1, (LPBYTE)&info, &parm);
  if (st == NERR_Success || st == NERR_GroupExists || st == ERROR_ALIAS_EXISTS)
    return true;
  char buf[96];
  snprintf(buf, sizeof(buf), "NetLocalGroupAdd failed (error %lu)", (unsigned long)st);
  error = buf;
  if (st == ERROR_ACCESS_DENIED)
    error += "; run from an elevated prompt";
  return false;
}

int setup::createGroups()
{
  std::string error;
  if (!ensureGroups(error)) {
    fprintf(stderr, "Cannot create the local group %s: %s\n", narrow(usersGroup).c_str(), error.c_str());
    return ExitFailed;
  }
  printf("The local group \"%s\" exists. Add the accounts that may use KasmVNC to it.\n",
         narrow(usersGroup).c_str());
  return ExitOk;
}

int setup::removeGroups()
{
  DWORD total = 0;
  NET_API_STATUS st = groupMemberCount(usersGroup, total);
  if (st == NERR_GroupNotFound || st == ERROR_NO_SUCH_ALIAS)
    return ExitOk;
  if (st != NERR_Success) {
    fprintf(stderr, "Cannot read the members of %s (error %lu)\n", narrow(usersGroup).c_str(),
            (unsigned long)st);
    return ExitFailed;
  }
  if (total > 0) {
    printf("Kept the local group \"%s\": it has %lu member(s).\n", narrow(usersGroup).c_str(),
           (unsigned long)total);
    return ExitOk;
  }
  st = NetLocalGroupDel(nullptr, usersGroup);
  if (st != NERR_Success && st != NERR_GroupNotFound && st != ERROR_NO_SUCH_ALIAS) {
    fprintf(stderr, "Deleting the local group %s failed (error %lu)\n", narrow(usersGroup).c_str(),
            (unsigned long)st);
    return ExitFailed;
  }
  printf("Removed the empty local group \"%s\".\n", narrow(usersGroup).c_str());
  return ExitOk;
}
