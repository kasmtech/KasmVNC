/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "InputDesktop.h"
#include "EventLog.h"

#include <rfb/LogWriter.h>

using namespace kasmwin;

static rfb::LogWriter vlog("InputDesktop");

std::string kasmwin::desktopName(HDESK desk)
{
  wchar_t wide[256];
  DWORD needed = 0;
  if (!desk || !GetUserObjectInformationW(desk, UOI_NAME, wide, sizeof(wide), &needed))
    return std::string();
  char buf[256];
  if (!WideCharToMultiByte(CP_UTF8, 0, wide, -1, buf, sizeof(buf), nullptr, nullptr))
    return std::string();
  return buf;
}

InputDesktop::InputDesktop()
  : attached(nullptr), canOpen(true), warned(false)
{
}

InputDesktop::~InputDesktop()
{
  // The thread may still be attached to it; the handle is closed when the
  // process exits.
}

bool InputDesktop::sync()
{
  // GENERIC_ALL, not just what duplication, GDI and SendInput need:
  // GetAsyncKeyState (WinInput's modifier checks, e.g. for Ctrl+Alt+Del)
  // returns 0 for keys pressed in other processes unless the thread's
  // desktop handle grants DESKTOP_JOURNALRECORD and DESKTOP_HOOKCONTROL.
  HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (!input) {
    // A user-level server cannot open Winlogon: it stays where it is.
    if (canOpen) {
      vlog.info("Cannot open the input desktop (error %lu); a secure desktop "
                "is probably up and this process is not SYSTEM",
                GetLastError());
    }
    canOpen = false;
    return false;
  }
  if (!canOpen)
    vlog.info("The input desktop is accessible again");
  canOpen = true;

  std::string name = desktopName(input);
  if (!current.empty() && name == current) {
    CloseDesktop(input);
    return false;
  }

  if (!SetThreadDesktop(input)) {
    // Fails while the thread owns windows or hooks on its desktop.
    if (!warned)
      vlog.error("Cannot switch to desktop %s (error %lu)", name.c_str(),
                 GetLastError());
    warned = true;
    CloseDesktop(input);
    return false;
  }
  warned = false;

  const bool first = current.empty();
  if (!first) {
    vlog.info("Input desktop changed from %s to %s", current.c_str(), name.c_str());
    kasmwin::events::inputDesktopChanged(current, name);
  } else {
    vlog.info("Attached to input desktop %s", name.c_str());
  }

  // The previous handle is no longer the thread's desktop.
  if (attached)
    CloseDesktop(attached);
  attached = input;
  current = name;
  return !first;
}
