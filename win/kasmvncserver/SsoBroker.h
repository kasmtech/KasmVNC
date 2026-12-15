/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// SsoBroker - single sign-on from a web login into the Windows console
// (SsoMode password, YAML windows.sso.mode).
//
// When Windows accepts a web login's password (IdentitySource os) and the
// console shows the sign-in screen, or the same account's lock screen, the
// worker holds that password for kasmsso::kTicketLifetimeMs, encrypted in
// memory, and offers it once on \\.\pipe\KasmVNC.sso.<session> to the
// KasmVNC credential provider in LogonUI, which signs the account in or
// unlocks it. Protocol and trust checks: win/credprov/SsoProtocol.h.
//
// Nothing is offered when another account is signed in on the console, for
// a view-only login, or when the console already shows a user's desktop.
// The password is never stored on disk or logged. Events 2050-2055.

#ifndef KASMWIN_SSOBROKER_H
#define KASMWIN_SSOBROKER_H

#include <string>

namespace kasmwin {
namespace sso {

  // Reads SsoMode. Only the service worker issues tickets (the provider
  // trusts only a SYSTEM server); elsewhere password mode is logged and
  // ignored. Returns false with error for a configuration that cannot be
  // honoured (unknown mode, password mode without IdentitySource os or
  // without required TLS).
  bool configure(bool serviceWorker, bool tlsRequired, std::string& error);

  // Drops any waiting ticket and stops the pipe. Call before exit.
  void shutdown();

  // Whether this worker does single sign-on (password mode, as the
  // service worker). It then also locks a session its browsers left
  // (WinDesktop, ServicePolicy.h IdleLock), lets another account switch
  // user away from a locked session, and signs users out of Windows on a
  // web Log out (identity.h setDesktopSignOut).
  bool active();

  // A web login of another account found the console session locked and
  // asked to switch user (onLogin). WinDesktop disconnects the locked
  // session once that account's connection is in and the owner has none;
  // single sign-on then signs the account in at the sign-in screen that
  // follows. Returns the account's canonical user name while the request is
  // fresh (kTicketLifetimeMs), else empty.
  std::string switchRequest();
  void clearSwitchRequest();

  // Service worker: the write end of an anonymous pipe that only the
  // service reads (-ServiceWorker, SsoHandoff.h).
  void setHandoffPipe(void* out);

  // After WinDesktop disconnected the locked session for the switch: the
  // ticket of the login that asked for it goes to the service, which hands
  // it to the worker it starts in the session with the sign-in screen. The
  // browser reconnects there with its token, never the password.
  void handOffSwitchTicket();

  // At worker start, after configure(): reads the ticket the previous
  // worker handed off, if the service passed one (the read end of an
  // anonymous pipe, closed here), and offers it to LogonUI when nobody is
  // signed in to this console session yet.
  void adoptHandoff(void* in);

  // -InstallCredentialProvider / -UninstallCredentialProvider (elevated):
  // registers KasmVNCCredentialProvider.dll from the executable's folder
  // with COM and as a credential provider, or removes both registrations
  // (the provider key first, so LogonUI stops loading it). Return an exit
  // code and print what they did.
  int installProvider();
  int uninstallProvider();

}
}

#endif
