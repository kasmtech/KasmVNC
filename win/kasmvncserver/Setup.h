/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Installation pieces that are not the service itself: the Kasm Virtual
// Display driver package and the local "KasmVNC Users" group. Used by the
// command line verbs (-InstallDriver, -UninstallDriver, -CreateGroups,
// -RemoveGroups), which the MSI runs as custom actions, and by
// windows.session_mode: auto.

#ifndef __KASMWIN_SETUP_H__
#define __KASMWIN_SETUP_H__

#include <string>
#include <vector>

namespace kasmwin {
namespace setup {

  // The local group the default configuration admits as users.
  extern const wchar_t* const usersGroup;

  // Driver packages for the Kasm Virtual Display hardware ID that are in
  // the driver store (their published oemNN.inf paths). Empty: the driver
  // is not installed. Needs no privileges.
  std::vector<std::wstring> installedDriverInfs();
  inline bool driverInstalled() { return !installedDriverInfs().empty(); }

  // Exit codes of the verbs: 0 done, 1 failed (message on stderr). When
  // Windows wants a restart to finish, the verb says so and still returns
  // 0: the MSI runs the verbs through WixQuietExec, which treats any other
  // code as a failure and would roll the install back.
  enum { ExitOk = 0, ExitFailed = 1 };

  // -InstallDriver [folder]: puts KasmVirtualDisplay.inf from folder
  // (default: the driver folder next to the exe) into the driver store.
  // The service creates the device itself when it runs in virtual_display.
  int installDriver(const std::wstring& folder);
  // -UninstallDriver: removes the software device and every Kasm Virtual
  // Display package from the driver store. Stop the service first.
  int uninstallDriver();

  // -CreateGroups: creates "KasmVNC Users" if it does not exist.
  int createGroups();
  // -RemoveGroups: deletes "KasmVNC Users" only if it has no members.
  int removeGroups();

  // For -InstallService: create the group, report failure as a warning.
  bool ensureGroups(std::string& error);

} // namespace setup
} // namespace kasmwin

#endif
