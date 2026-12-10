/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// InputDesktop - keeps the calling thread on the desktop that has the
// input. Windows switches the input desktop of WinSta0 between Default
// (the user's), Winlogon (sign-in, lock screen, Ctrl+Alt+Del, the UAC
// prompt) and Screen-saver. Desktop duplication, GDI capture and SendInput
// only reach the desktop the calling thread is attached to, so the thread
// that does all three must follow every switch.
//
// Only a SYSTEM process can open Winlogon. A server running as the user
// stays on Default and gets access-denied errors while a secure desktop
// is up.

#ifndef KASMWIN_INPUTDESKTOP_H
#define KASMWIN_INPUTDESKTOP_H

#include <windows.h>

#include <string>

namespace kasmwin {

  class InputDesktop {
  public:
    InputDesktop();
    ~InputDesktop();
    InputDesktop(const InputDesktop&) = delete;
    InputDesktop& operator=(const InputDesktop&) = delete;

    // Attaches the calling thread to the input desktop if it is not there
    // yet. Returns true when the thread moved to another desktop (the
    // caller must recreate what belongs to the old one, e.g. duplications).
    // Always called from the same thread.
    bool sync();

    // Name of the desktop the thread is attached to ("Default",
    // "Winlogon", ...), or empty before the first sync().
    const std::string& name() const { return current; }
    // Whether the last sync() could open the input desktop at all.
    bool accessible() const { return canOpen; }

  private:
    HDESK attached;   // owned, if we switched the thread to it
    std::string current;
    bool canOpen;
    bool warned;
  };

  std::string desktopName(HDESK desk);

}

#endif
