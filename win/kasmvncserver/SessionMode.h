/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// How the Windows server provides the desktop (YAML windows.session_mode,
// command line -SessionMode). Header-only and platform-neutral so the unit
// tests can exercise it on Linux.

#ifndef __KASMWIN_SESSIONMODE_H__
#define __KASMWIN_SESSIONMODE_H__

#include <string.h>

namespace kasmwin {

  enum class SessionMode {
    // The Windows default: VirtualDisplay when the Kasm Virtual Display
    // driver is installed, otherwise Console. Resolved once at startup
    // (resolveSessionMode); never the mode a server actually runs in.
    Auto,
    // Share the physical console session: the real monitor and the
    // desktop of whoever is logged in locally.
    Console,
    // The Kasm Virtual Display driver (IddCx): headless, resizable, one
    // virtual monitor per client screen.
    VirtualDisplay,
    // Future: RDS-style per-user sessions.
    MultiSession,
  };

  // Returns false for an unknown name.
  inline bool parseSessionMode(const char* name, SessionMode& mode)
  {
    if (!name)
      return false;
    if (!strcmp(name, "auto"))
      mode = SessionMode::Auto;
    else if (!strcmp(name, "console"))
      mode = SessionMode::Console;
    else if (!strcmp(name, "virtual_display"))
      mode = SessionMode::VirtualDisplay;
    else if (!strcmp(name, "multi_session"))
      mode = SessionMode::MultiSession;
    else
      return false;
    return true;
  }

  inline const char* sessionModeName(SessionMode mode)
  {
    switch (mode) {
    case SessionMode::Auto:           return "auto";
    case SessionMode::Console:        return "console";
    case SessionMode::VirtualDisplay: return "virtual_display";
    case SessionMode::MultiSession:   return "multi_session";
    }
    return "unknown";
  }

  inline bool sessionModeImplemented(SessionMode mode)
  {
    return mode == SessionMode::Auto || mode == SessionMode::Console ||
           mode == SessionMode::VirtualDisplay;
  }

  // Auto becomes VirtualDisplay or Console depending on whether the
  // driver is installed; every other mode stays as configured.
  inline SessionMode resolveSessionMode(SessionMode mode, bool driverInstalled)
  {
    if (mode != SessionMode::Auto)
      return mode;
    return driverInstalled ? SessionMode::VirtualDisplay : SessionMode::Console;
  }

  // Whether a client may change the display mode (ExtendedDesktopSize /
  // SetDesktopSize). The console belongs to the local user: the server
  // must never change its resolution. A virtual display exists only for
  // the remote session, so it may follow the client's size.
  inline bool sessionModeAllowsResize(SessionMode mode)
  {
    return mode != SessionMode::Console;
  }

} // namespace kasmwin

#endif
