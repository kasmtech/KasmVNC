/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Windows Event Log: the KasmVNC provider and its channels KasmVNC/Admin
// and KasmVNC/Operational, defined in events/kasmvnc-events.man and
// documented in win/docs/event-log.md.
//
// The file logs keep the verbose and debug output; the Event Log gets only
// the stable events below. Writing is a no-op until the manifest is
// registered (-InstallService) and the channel enabled, and never fails the
// caller. Strings are UTF-8; never pass a password, token, clipboard or
// file content.

#ifndef KASMWIN_EVENTLOG_H
#define KASMWIN_EVENTLOG_H

#include <stdint.h>

#include <string>

namespace kasmwin {
namespace events {

  // Registers the provider with ETW for this process; also routes the
  // shared code's security audit (network/audit.h) to KasmVNC/Operational.
  void open();
  void close();

  // Install and uninstall: wevtutil im/um of kasmvnc-events.man, which is
  // installed next to the executable. Return false with a message.
  bool installManifest(std::string& error);
  bool uninstallManifest(std::string& error);

  // KasmVNC/Admin
  void serviceStarted(const char* sessionMode, const char* build);   // 1000
  void serviceStopped();                                              // 1001
  void configurationError(const std::string& message);                // 1002
  void policyApplied(const std::string& policies, const std::string& locked);  // 1003
  void policyInvalid(const std::string& message);                     // 1004
  void policyChanged();                                               // 1005
  void workerStarted(uint32_t pid, uint32_t session);                 // 1010
  void workerFailed(uint32_t pid, uint32_t exitCode, uint64_t ranSeconds,
                    uint64_t restartDelayMs);                         // 1011
  void workerStartFailed(const std::string& message);                 // 1012
  void listening(const char* iface, uint32_t port, const char* tls);  // 1013
  void certificateError(const std::string& path, const std::string& message);  // 1020
  void certificateExpiring(const std::string& path, uint32_t daysLeft,
                           const std::string& notAfter);              // 1021
  void certificateSelfSigned(const std::string& path);                // 1022
  void virtualDisplayUnavailable(const std::string& message);         // 1030
  void virtualDisplayReady(const std::string& size);                  // 1031
  void virtualDisplayStalled(const std::string& message);            // 1032
  void sasPolicyBlocks(uint32_t policy);                              // 1040
  void ssoProviderMissing();                                          // 1050

  // KasmVNC/Operational
  void workerSessionChanged(uint32_t previous, uint32_t session);     // 2020
  void windowsSessionEvent(uint32_t session, const char* change);     // 2021
  void inputDesktopChanged(const std::string& from, const std::string& to);  // 2022
  void sessionModeChanged(const char* from, const char* to);          // 2023
  void ctrlAltDelRequested(uint32_t policy, const char* result);      // 2030
  // Single sign-on into the console (SsoBroker.h). scenario: logon, unlock.
  void ssoTicketIssued(const std::string& address, const std::string& user,
                       const char* scenario, uint32_t session);      // 2050
  void ssoTicketDelivered(const std::string& address, const std::string& user,
                          const char* scenario, uint32_t session);   // 2051
  void ssoTicketExpired(const std::string& address, const std::string& user,
                        const char* scenario, uint32_t session);     // 2052
  void ssoRefused(const std::string& address, const std::string& user,
                  const char* reason);                                // 2054
  // Console session access: only the account signed in to the session the
  // worker shows may connect (ServicePolicy.h consoleAccessAllowed).
  void consoleAccessRefused(const std::string& address, const std::string& user,
                            const std::string& owner, uint32_t session);
  void consoleAccessEnded(const std::string& address, const std::string& user,
                          const std::string& owner, uint32_t session);
  // Single sign-on: Log out signed the account out of Windows (2062); the
  // session was locked after its web connections closed (2063, method
  // "lock" or "disconnect"); another account switched user away from a
  // locked session (2064).
  void desktopSignedOut(const std::string& address, const std::string& user,
                        const std::string& owner, uint32_t session);
  void consoleLocked(const std::string& owner, uint32_t session, const char* method);
  void consoleUserSwitched(const std::string& address, const std::string& user,
                           const std::string& owner, uint32_t session);
  void ssoPipeClientRejected(const std::string& pipe, uint32_t pid,
                             const char* reason);                     // 2055
  // 2000, 2001, 2010, 2011, 2012 and 2040 come from network/audit.h.

}
}

#endif
