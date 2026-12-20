/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "PolicyRegistry.h"

#include <vector>

using namespace kasmwin;

namespace {

  std::wstring widen(const std::string& s)
  {
    if (s.empty())
      return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
  }

  std::string narrow(const wchar_t* w, size_t len)
  {
    if (!len)
      return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, (int)len, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, (int)len, &s[0], n, nullptr, nullptr);
    return s;
  }

  const REGSAM view = KEY_WOW64_64KEY;
}

std::optional<PolicyValue> RegistryPolicySource::read(const std::string& name) const
{
  const std::wstring sub = widen(policyKey);
  const std::wstring value = widen(name);
  DWORD type = 0, size = 0;
  LSTATUS rc = RegGetValueW(HKEY_LOCAL_MACHINE, sub.c_str(), value.c_str(),
                            RRF_RT_ANY | RRF_SUBKEY_WOW6464KEY, &type, nullptr, &size);
  if (rc == ERROR_FILE_NOT_FOUND || rc == ERROR_PATH_NOT_FOUND)
    return std::nullopt;

  PolicyValue out;
  if (rc != ERROR_SUCCESS) {
    out.type = PolicyValue::Type::Other;
    return out;
  }
  if (type == REG_DWORD) {
    DWORD v = 0, n = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, sub.c_str(), value.c_str(),
                     RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &v, &n) == ERROR_SUCCESS) {
      out.type = PolicyValue::Type::Dword;
      out.number = v;
    }
    return out;
  }
  if (type == REG_SZ || type == REG_EXPAND_SZ) {
    // RRF_RT_REG_SZ also accepts REG_EXPAND_SZ and expands it (paths such
    // as %ProgramData%\KasmVNC\server.pem).
    for (int attempt = 0; attempt < 3; attempt++) {
      DWORD bytes = 0;
      if (RegGetValueW(HKEY_LOCAL_MACHINE, sub.c_str(), value.c_str(),
                       RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, nullptr, &bytes) != ERROR_SUCCESS)
        return out;
      std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1);
      bytes = (DWORD)(buf.size() * sizeof(wchar_t));
      rc = RegGetValueW(HKEY_LOCAL_MACHINE, sub.c_str(), value.c_str(),
                        RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf.data(), &bytes);
      if (rc == ERROR_MORE_DATA)
        continue;  // changed between the calls
      if (rc != ERROR_SUCCESS)
        return out;
      out.type = PolicyValue::Type::String;
      out.text = narrow(buf.data(), wcsnlen(buf.data(), buf.size()));
      return out;
    }
    return out;
  }
  out.type = PolicyValue::Type::Other;
  return out;
}

PolicyWatcher::PolicyWatcher()
{
  changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

PolicyWatcher::~PolicyWatcher()
{
  if (key)
    RegCloseKey(key);
  if (changed)
    CloseHandle(changed);
}

bool PolicyWatcher::arm()
{
  if (!changed)
    return false;
  // Once the policy key appears, move from SOFTWARE\Policies to it.
  if (!key || watchingParent) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, widen(policyKey).c_str(), 0,
                      KEY_NOTIFY | view, &k) == ERROR_SUCCESS) {
      if (key)
        RegCloseKey(key);
      key = k;
      watchingParent = false;
    } else if (!key) {
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies", 0, KEY_NOTIFY | view, &k) != ERROR_SUCCESS)
        return false;
      key = k;
      watchingParent = true;
    }
  }
  // The policy key may be deleted when every policy is removed: the
  // notification fires and the next arm() falls back to the parent.
  LSTATUS rc = RegNotifyChangeKeyValue(key, TRUE,
                                       REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET |
                                         REG_NOTIFY_THREAD_AGNOSTIC,
                                       changed, TRUE);
  if (rc == ERROR_KEY_DELETED) {
    RegCloseKey(key);
    key = nullptr;
    watchingParent = false;
    return arm();
  }
  return rc == ERROR_SUCCESS;
}
