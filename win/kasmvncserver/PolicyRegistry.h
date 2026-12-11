/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// The registry side of Policy.h: HKLM\SOFTWARE\Policies\KasmVNC, the key
// the ADMX policies write. Only the machine hive counts; per-user policy
// (HKCU) is never read.

#ifndef KASMWIN_POLICYREGISTRY_H
#define KASMWIN_POLICYREGISTRY_H

#include <windows.h>

#include "Policy.h"

namespace kasmwin {

  class RegistryPolicySource : public PolicySource {
  public:
    std::optional<PolicyValue> read(const std::string& name) const override;
  };

  // Signals an event when anything under the policy key changes. Group
  // Policy and Intune create the key on first use, so the watcher also
  // watches for SOFTWARE\Policies itself until the key exists.
  class PolicyWatcher {
  public:
    PolicyWatcher();
    ~PolicyWatcher();
    // Arms the notification; call again after each signal.
    bool arm();
    HANDLE event() const { return changed; }

  private:
    HANDLE changed = nullptr;
    HKEY key = nullptr;
    bool watchingParent = false;
  };

}

#endif
