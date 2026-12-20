/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#define XK_MISCELLANY
#define XK_LATIN1
#define XK_CURRENCY
#define XK_XKB_KEYS
#include <rfb/keysymdef.h>

#include "WinInput.h"
#include "keysym2ucs.h"

#include <algorithm>
#include <string.h>

#include <rdr/types.h>
#include <rfb/LogWriter.h>
#include <rfb/ledStates.h>
#include <rfb/touchTypes.h>

// The TigerVNC-era Windows keysym->VK table.
#include "../rfb_win32/keymap.h"

using namespace kasmwin;

static rfb::LogWriter vlog("WinInput");

// Xvnc delivers browser scroll deltas as valuator units where 50 units is one
// wheel notch; Windows uses WHEEL_DELTA (120) per notch.
static const int SCROLL_UNITS_PER_NOTCH = 50;

namespace {
  struct ExtraKey { uint32_t keysym; uint8_t vk; bool extended; };

  // Keys missing from (or wrong in) the legacy table. Checked first.
  const ExtraKey extraKeys[] = {
    { XK_Shift_L,           VK_LSHIFT,   false },
    { XK_Shift_R,           VK_RSHIFT,   false },
    { XK_Control_L,         VK_LCONTROL, false },
    { XK_Control_R,         VK_RCONTROL, true  },
    { XK_Alt_L,             VK_LMENU,    false },
    { XK_Alt_R,             VK_RMENU,    true  },
    { XK_Meta_L,            VK_LWIN,     true  },
    { XK_Meta_R,            VK_RWIN,     true  },
    { XK_Super_L,           VK_LWIN,     true  },
    { XK_Super_R,           VK_RWIN,     true  },
    { XK_Menu,              VK_APPS,     true  },
    { XK_ISO_Level3_Shift,  VK_RMENU,    true  },  // AltGr
    { XK_Mode_switch,       VK_RMENU,    true  },
    { XK_Caps_Lock,         VK_CAPITAL,  false },
    { XK_Num_Lock,          VK_NUMLOCK,  true  },
    { XK_Scroll_Lock,       VK_SCROLL,   false },
    { XK_Insert,            VK_INSERT,   true  },
    { XK_Print,             VK_SNAPSHOT, true  },
    { XK_Pause,             VK_PAUSE,    false },
    { XK_KP_Enter,          VK_RETURN,   true  },
    { XK_KP_Divide,         VK_DIVIDE,   true  },
    { 0x1008ff11 /* XF86AudioLowerVolume */, VK_VOLUME_DOWN, true },
    { 0x1008ff12 /* XF86AudioMute */,        VK_VOLUME_MUTE, true },
    { 0x1008ff13 /* XF86AudioRaiseVolume */, VK_VOLUME_UP,   true },
    { 0x1008ff14 /* XF86AudioPlay */,        VK_MEDIA_PLAY_PAUSE, true },
    { 0x1008ff15 /* XF86AudioStop */,        VK_MEDIA_STOP,  true },
    { 0x1008ff16 /* XF86AudioPrev */,        VK_MEDIA_PREV_TRACK, true },
    { 0x1008ff17 /* XF86AudioNext */,        VK_MEDIA_NEXT_TRACK, true },
    { 0x1008ff26 /* XF86Back */,             VK_BROWSER_BACK, true },
    { 0x1008ff27 /* XF86Forward */,          VK_BROWSER_FORWARD, true },
  };

  bool lookupVk(uint32_t keysym, uint8_t* vk, bool* extended)
  {
    for (const ExtraKey& k : extraKeys) {
      if (k.keysym == keysym) {
        *vk = k.vk;
        *extended = k.extended;
        return true;
      }
    }
    for (const keymap_t& k : keymap) {
      if (k.keysym == keysym) {
        *vk = k.vk;
        *extended = k.extended;
        return true;
      }
    }
    return false;
  }

  // Returns the Unicode code point for a printable keysym, or 0.
  uint32_t keysymToUcs(uint32_t keysym)
  {
    if ((keysym >= 0x20 && keysym <= 0x7e) ||
        (keysym >= 0xa0 && keysym <= 0xff))
      return keysym;

    const KeysymUcs* begin = keysymUcsTable;
    const KeysymUcs* end = keysymUcsTable +
      sizeof(keysymUcsTable) / sizeof(keysymUcsTable[0]);
    const KeysymUcs* it = std::lower_bound(begin, end, keysym,
      [](const KeysymUcs& e, uint32_t k) { return e.keysym < k; });
    if (it != end && it->keysym == keysym)
      return it->ucs;

    if ((keysym & 0xff000000) == 0x01000000) {
      uint32_t cp = keysym & 0x00ffffff;
      if (cp >= 0x20 && cp <= 0x10ffff && !(cp >= 0xd800 && cp <= 0xdfff))
        return cp;
    }
    return 0;
  }

  bool isModifierKeysym(uint32_t keysym)
  {
    return (keysym >= XK_Shift_L && keysym <= XK_Hyper_R) ||
           keysym == XK_ISO_Level3_Shift || keysym == XK_Mode_switch;
  }

  bool keyIsDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

  // Whether vk with the given Shift and CapsLock state types exactly ucs
  // on this layout. Flag 4 keeps ToUnicodeEx from touching the system
  // keyboard state (dead keys).
  bool typesChar(BYTE vk, bool shift, bool caps, uint32_t ucs, HKL layout)
  {
    BYTE state[256] = {};
    if (shift)
      state[VK_SHIFT] = state[VK_LSHIFT] = 0x80;
    if (caps)
      state[VK_CAPITAL] = 0x01;
    WCHAR out[4];
    UINT scan = MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, layout);
    int n = ToUnicodeEx(vk, scan, state, out, 4, 4, layout);
    return n == 1 && out[0] == ucs;
  }

  // The Shift state that types ucs with vk while the host's CapsLock is
  // on. VkKeyScanEx assumes CapsLock off; with it on, letters (and other
  // keys the layout marks as CapsLock-affected) need the opposite Shift.
  bool shiftForCapsLock(BYTE vk, bool wantShift, uint32_t ucs, HKL layout)
  {
    if (!typesChar(vk, wantShift, true, ucs, layout) &&
        typesChar(vk, !wantShift, true, ucs, layout))
      return !wantShift;
    return wantShift;
  }
}

WinInput::WinInput()
  : lastButtons(0), touchReady(false)
{
}

WinInput::~WinInput()
{
  releaseAll();
}

INPUT WinInput::scanInput(uint16_t scan, bool extended, bool down)
{
  INPUT in;
  memset(&in, 0, sizeof(in));
  in.type = INPUT_KEYBOARD;
  in.ki.wScan = scan;
  in.ki.dwFlags = KEYEVENTF_SCANCODE;
  if (extended)
    in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
  if (!down)
    in.ki.dwFlags |= KEYEVENTF_KEYUP;
  return in;
}

INPUT WinInput::vkInput(uint8_t vk, bool extended, bool down)
{
  INPUT in;
  memset(&in, 0, sizeof(in));
  in.type = INPUT_KEYBOARD;
  in.ki.wVk = vk;
  // Provide the scan code too: many applications (and games) look at it.
  HKL layout = GetKeyboardLayout(
    GetWindowThreadProcessId(GetForegroundWindow(), NULL));
  in.ki.wScan = (WORD)(MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC_EX, layout) & 0xff);
  if (extended)
    in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
  if (!down)
    in.ki.dwFlags |= KEYEVENTF_KEYUP;
  return in;
}

INPUT WinInput::unicodeInput(uint16_t unit, bool down)
{
  INPUT in;
  memset(&in, 0, sizeof(in));
  in.type = INPUT_KEYBOARD;
  in.ki.wScan = unit;
  in.ki.dwFlags = KEYEVENTF_UNICODE;
  if (!down)
    in.ki.dwFlags |= KEYEVENTF_KEYUP;
  return in;
}

bool WinInput::send(std::vector<INPUT>& in)
{
  if (in.empty())
    return true;
  UINT n = SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
  if (n != in.size()) {
    // Typically UIPI: the foreground window belongs to an elevated process
    // or the secure desktop is active.
    vlog.debug("SendInput injected %u of %u events (error %lu)",
               n, (unsigned)in.size(), GetLastError());
    return false;
  }
  return true;
}

///////////////////////////////////////////////////////////////////////////
// Keyboard

void WinInput::keyEvent(uint32_t keysym, uint32_t keycode, bool down)
{
  const uint64_t id = keycode ? keycode : (0x100000000ull | keysym);

  if (!down) {
    auto it = held.find(id);
    if (it == held.end())
      return;
    send(it->second);
    held.erase(it);
    return;
  }

  if (held.count(id)) {
    // Auto-repeat: resend the press part.
    std::vector<INPUT> again = held[id];
    for (INPUT& in : again)
      in.ki.dwFlags &= ~KEYEVENTF_KEYUP;
    send(again);
    return;
  }

  std::vector<INPUT> press, release;

  uint8_t vk;
  bool extended;
  uint32_t ucs = isModifierKeysym(keysym) ? 0 : keysymToUcs(keysym);

  if (ucs) {
    // Printable character. Prefer a real virtual key in the current
    // layout (games and shortcuts need it); fall back to injecting the
    // character itself, which is layout independent.
    HKL layout = GetKeyboardLayout(
      GetWindowThreadProcessId(GetForegroundWindow(), NULL));
    bool shortcut = keyIsDown(VK_CONTROL) || keyIsDown(VK_LWIN) ||
                    keyIsDown(VK_RWIN) ||
                    (keyIsDown(VK_LMENU) && !keyIsDown(VK_RMENU));
    SHORT s = ucs <= 0xffff ? VkKeyScanExW((WCHAR)ucs, layout) : -1;
    bool haveVk = s != -1 && LOBYTE(s) != 0xff;
    BYTE mods = haveVk ? HIBYTE(s) : 0;
    // Bits: 1 shift, 2 ctrl, 4 alt. Ctrl+Alt is AltGr.
    bool needsAltGr = (mods & 6) == 6;
    bool simple = haveVk && !(mods & ~1) ;

    if (haveVk && (simple || shortcut) && !(needsAltGr && !shortcut)) {
      BYTE vkc = LOBYTE(s);
      bool wantShift = (mods & 1) != 0;
      // The client sends the final character: type it as is, whatever
      // the host's CapsLock says, rather than toggling CapsLock.
      if (!shortcut && (GetKeyState(VK_CAPITAL) & 1))
        wantShift = shiftForCapsLock(vkc, wantShift, ucs, layout);
      bool shiftDown = keyIsDown(VK_SHIFT);
      std::vector<INPUT> seq;
      if (!shortcut && wantShift != shiftDown) {
        // Temporarily flip shift around the key press.
        if (wantShift) {
          seq.push_back(vkInput(VK_LSHIFT, false, true));
          seq.push_back(vkInput(vkc, false, true));
          seq.push_back(vkInput(VK_LSHIFT, false, false));
        } else {
          bool l = keyIsDown(VK_LSHIFT), r = keyIsDown(VK_RSHIFT);
          if (l) seq.push_back(vkInput(VK_LSHIFT, false, false));
          if (r) seq.push_back(vkInput(VK_RSHIFT, false, false));
          seq.push_back(vkInput(vkc, false, true));
          if (l) seq.push_back(vkInput(VK_LSHIFT, false, true));
          if (r) seq.push_back(vkInput(VK_RSHIFT, false, true));
        }
      } else {
        seq.push_back(vkInput(vkc, false, true));
      }
      press = seq;
      release.push_back(vkInput(vkc, false, false));
    } else {
      // Unicode injection, including surrogate pairs.
      WCHAR units[2];
      int n = 0;
      if (ucs > 0xffff) {
        uint32_t v = ucs - 0x10000;
        units[n++] = (WCHAR)(0xd800 + (v >> 10));
        units[n++] = (WCHAR)(0xdc00 + (v & 0x3ff));
      } else {
        units[n++] = (WCHAR)ucs;
      }
      for (int i = 0; i < n; i++)
        press.push_back(unicodeInput(units[i], true));
      for (int i = 0; i < n; i++)
        release.push_back(unicodeInput(units[i], false));
    }
  } else if (lookupVk(keysym, &vk, &extended)) {
    press.push_back(vkInput(vk, extended, true));
    release.push_back(vkInput(vk, extended, false));
  } else if (keycode && keycode < 0x100) {
    // Unknown keysym, but the browser told us the physical key (XT scan
    // code, bit 7 = 0xE0 prefix).
    bool ext = (keycode & 0x80) != 0;
    uint16_t scan = keycode & 0x7f;
    press.push_back(scanInput(scan, ext, true));
    release.push_back(scanInput(scan, ext, false));
  } else {
    vlog.debug("Ignoring unmapped keysym 0x%x keycode 0x%x", keysym, keycode);
    return;
  }

  // Ctrl+Alt+Del cannot be injected with SendInput: Windows only reacts
  // to a secure attention sequence from the keyboard driver or SendSAS.
  // The modifiers are checked both ways: GetAsyncKeyState can miss keys
  // on the secure desktop, and the client may hold them through us.
  if ((keysym == XK_Delete || keysym == XK_KP_Delete) &&
      (keyIsDown(VK_CONTROL) || holding(VK_CONTROL)) &&
      (keyIsDown(VK_MENU) || holding(VK_MENU))) {
    if (requestSas()) {
      held[id] = std::vector<INPUT>();
      return;
    }
  }

  send(press);
  held[id] = release;
}

bool WinInput::holding(uint8_t vk) const
{
  // Left/right variants count for the generic key.
  uint8_t l = vk, r = vk;
  if (vk == VK_CONTROL) { l = VK_LCONTROL; r = VK_RCONTROL; }
  if (vk == VK_MENU) { l = VK_LMENU; r = VK_RMENU; }
  if (vk == VK_SHIFT) { l = VK_LSHIFT; r = VK_RSHIFT; }
  for (const auto& kv : held)
    for (const INPUT& in : kv.second)
      if (in.type == INPUT_KEYBOARD &&
          (in.ki.wVk == vk || in.ki.wVk == l || in.ki.wVk == r))
        return true;
  return false;
}

bool WinInput::requestSas()
{
  if (sasHandler) {
    vlog.info("Ctrl+Alt+Del: asking the service for a secure attention sequence");
    return sasHandler();
  }
  // Without the service: works only for a SYSTEM process or a uiAccess
  // application, and only if the SoftwareSASGeneration policy allows it.
  typedef VOID (WINAPI *SendSASFn)(BOOL);
  static SendSASFn sendSAS = (SendSASFn)(void*)GetProcAddress(
    LoadLibraryExW(L"sas.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32), "SendSAS");
  if (!sendSAS)
    return false;
  vlog.info("Ctrl+Alt+Del: calling SendSAS");
  sendSAS(FALSE);
  return true;
}

unsigned WinInput::ledState()
{
  unsigned state = 0;
  if (GetKeyState(VK_SCROLL) & 1)
    state |= rfb::ledScrollLock;
  if (GetKeyState(VK_NUMLOCK) & 1)
    state |= rfb::ledNumLock;
  if (GetKeyState(VK_CAPITAL) & 1)
    state |= rfb::ledCapsLock;
  return state;
}

///////////////////////////////////////////////////////////////////////////
// Pointer

const WinInput::Area* WinInput::nearestArea(rfb::Point& fb) const
{
  const Area* best = NULL;
  rfb::Point bestPos;
  long long bestDist = 0;
  for (const Area& a : areas) {
    if (a.fb.is_empty())
      continue;
    rfb::Point c(std::clamp(fb.x, a.fb.tl.x, a.fb.br.x - 1),
                 std::clamp(fb.y, a.fb.tl.y, a.fb.br.y - 1));
    long long dx = c.x - fb.x, dy = c.y - fb.y;
    long long dist = dx * dx + dy * dy;
    if (!best || dist < bestDist) {
      best = &a;
      bestPos = c;
      bestDist = dist;
      if (dist == 0)
        break;
    }
  }
  if (best)
    fb = bestPos;
  return best;
}

rfb::Point WinInput::toDesktop(const rfb::Point& fb) const
{
  rfb::Point p = fb;
  const Area* a = nearestArea(p);
  if (!a)
    return fb;
  return rfb::Point(a->desktop.x + p.x - a->fb.tl.x,
                    a->desktop.y + p.y - a->fb.tl.y);
}

rfb::Point WinInput::toFramebuffer(const rfb::Point& d) const
{
  const Area* best = NULL;
  long long bestDist = 0;
  rfb::Point bestPos;
  for (const Area& a : areas) {
    if (a.fb.is_empty())
      continue;
    int w = a.fb.width(), h = a.fb.height();
    rfb::Point c(std::clamp(d.x, a.desktop.x, a.desktop.x + w - 1),
                 std::clamp(d.y, a.desktop.y, a.desktop.y + h - 1));
    long long dx = c.x - d.x, dy = c.y - d.y;
    long long dist = dx * dx + dy * dy;
    if (!best || dist < bestDist) {
      best = &a;
      bestPos = c;
      bestDist = dist;
      if (dist == 0)
        break;
    }
  }
  if (!best)
    return d;
  return rfb::Point(best->fb.tl.x + bestPos.x - best->desktop.x,
                    best->fb.tl.y + bestPos.y - best->desktop.y);
}

void WinInput::moveAbsolute(int vx, int vy)
{
  int sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  int sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (sw < 2 || sh < 2)
    return;

  std::vector<INPUT> in(1);
  memset(in.data(), 0, sizeof(INPUT));
  in[0].type = INPUT_MOUSE;
  in[0].mi.dx = MulDiv(vx - sx, 65535, sw - 1);
  in[0].mi.dy = MulDiv(vy - sy, 65535, sh - 1);
  in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE |
                     MOUSEEVENTF_VIRTUALDESK;
  send(in);
}

void WinInput::buttons(int buttonMask, bool skipClick, bool skipRelease)
{
  // Same bit layout as Xvnc: 0 left, 1 middle, 2 right, 3/4 wheel
  // up/down, 5/6 wheel left/right, 7/8 back/forward.
  static const DWORD downFlag[] = {
    MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN };
  static const DWORD upFlag[] = {
    MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP };

  // Swapped buttons are applied by Windows to physical input only, so
  // nothing to do for SendInput.
  std::vector<INPUT> out;
  for (int i = 0; i < 9; i++) {
    int bit = 1 << i;
    if (!((buttonMask ^ lastButtons) & bit))
      continue;
    bool press = (buttonMask & bit) != 0;
    if (press && skipClick) {
      buttonMask &= ~bit;
      continue;
    }
    if (!press && skipRelease) {
      buttonMask |= bit;
      continue;
    }

    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    if (i < 3) {
      in.mi.dwFlags = press ? downFlag[i] : upFlag[i];
    } else if (i < 7) {
      if (!press)
        continue;
      in.mi.dwFlags = i < 5 ? MOUSEEVENTF_WHEEL : MOUSEEVENTF_HWHEEL;
      in.mi.mouseData = (i == 3 || i == 6) ? WHEEL_DELTA : (DWORD)-WHEEL_DELTA;
    } else {
      in.mi.dwFlags = press ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
      in.mi.mouseData = i == 7 ? XBUTTON1 : XBUTTON2;
    }
    out.push_back(in);
  }
  lastButtons = buttonMask;
  send(out);
}

void WinInput::scroll(int scrollX, int scrollY)
{
  std::vector<INPUT> out;
  if (scrollY) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    // Positive scrollY scrolls down (X11 valuator); Windows wheel is
    // positive when scrolling up.
    in.mi.mouseData = (DWORD)(-scrollY * WHEEL_DELTA / SCROLL_UNITS_PER_NOTCH);
    out.push_back(in);
  }
  if (scrollX) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
    in.mi.mouseData = (DWORD)(scrollX * WHEEL_DELTA / SCROLL_UNITS_PER_NOTCH);
    out.push_back(in);
  }
  send(out);
}

void WinInput::pointerEvent(const rfb::Point& pos, int buttonMask,
                            bool skipClick, bool skipRelease,
                            int scrollX, int scrollY)
{
  if (scrollX == 0 && scrollY == 0) {
    rfb::Point d = toDesktop(pos);
    moveAbsolute(d.x, d.y);
    buttons(buttonMask, skipClick, skipRelease);
  } else {
    scroll(scrollX, scrollY);
  }
}

rfb::Point WinInput::relativePointerEvent(int dx, int dy, int buttonMask,
                                          bool skipClick, bool skipRelease,
                                          int scrollX, int scrollY)
{
  // Move in framebuffer space, the layout the client sees, then map the
  // result back onto the desktop.
  POINT cur;
  rfb::Point fb(0, 0);
  if (GetCursorPos(&cur))
    fb = toFramebuffer(rfb::Point(cur.x, cur.y));

  if (scrollX == 0 && scrollY == 0) {
    fb = rfb::Point(fb.x + dx, fb.y + dy);
    nearestArea(fb);
    rfb::Point d = toDesktop(fb);
    moveAbsolute(d.x, d.y);
    buttons(buttonMask, skipClick, skipRelease);
  } else {
    scroll(scrollX, scrollY);
  }

  return fb;
}

///////////////////////////////////////////////////////////////////////////
// Touch

void WinInput::touchEvent(int x, int y, int type, uint32_t id)
{
  if (!touchReady) {
    if (!InitializeTouchInjection(rfb::maxTouches, TOUCH_FEEDBACK_DEFAULT)) {
      vlog.error("InitializeTouchInjection failed: %lu", GetLastError());
      return;
    }
    touchReady = true;
    contacts.assign(rfb::maxTouches, Contact{0, 0, 0, false});
  }

  int slot = -1;
  for (size_t i = 0; i < contacts.size(); i++) {
    if (contacts[i].active && contacts[i].clientId == id) {
      slot = (int)i;
      break;
    }
  }
  if (slot < 0) {
    if (type != rfb::touchEventBegin)
      return;
    for (size_t i = 0; i < contacts.size(); i++) {
      if (!contacts[i].active) {
        slot = (int)i;
        break;
      }
    }
    if (slot < 0)
      return;
  }

  Contact& c = contacts[slot];
  c.clientId = id;
  rfb::Point d = toDesktop(rfb::Point(x, y));
  c.x = d.x;
  c.y = d.y;

  // Every injection frame must contain all contacts that are down.
  std::vector<POINTER_TOUCH_INFO> frame;
  for (size_t i = 0; i < contacts.size(); i++) {
    bool self = (int)i == slot;
    if (!self && !contacts[i].active)
      continue;

    POINTER_TOUCH_INFO t;
    memset(&t, 0, sizeof(t));
    t.pointerInfo.pointerType = PT_TOUCH;
    t.pointerInfo.pointerId = (UINT32)i;
    t.pointerInfo.ptPixelLocation.x = contacts[i].x;
    t.pointerInfo.ptPixelLocation.y = contacts[i].y;
    t.touchFlags = TOUCH_FLAG_NONE;
    t.touchMask = TOUCH_MASK_CONTACTAREA;
    t.rcContact.left = contacts[i].x - 2;
    t.rcContact.right = contacts[i].x + 2;
    t.rcContact.top = contacts[i].y - 2;
    t.rcContact.bottom = contacts[i].y + 2;

    if (self && type == rfb::touchEventBegin)
      t.pointerInfo.pointerFlags = POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE |
                                   POINTER_FLAG_INCONTACT;
    else if (self && type == rfb::touchEventEnd)
      t.pointerInfo.pointerFlags = POINTER_FLAG_UP;
    else
      t.pointerInfo.pointerFlags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE |
                                   POINTER_FLAG_INCONTACT;
    frame.push_back(t);
  }

  if (!InjectTouchInput((UINT32)frame.size(), frame.data()))
    vlog.debug("InjectTouchInput failed: %lu", GetLastError());

  c.active = type != rfb::touchEventEnd;
}

///////////////////////////////////////////////////////////////////////////

void WinInput::releaseAll()
{
  for (auto& kv : held)
    send(kv.second);
  held.clear();

  if (lastButtons)
    buttons(0, false, false);

  if (touchReady) {
    for (size_t i = 0; i < contacts.size(); i++) {
      if (contacts[i].active) {
        rfb::Point p = toFramebuffer(rfb::Point(contacts[i].x, contacts[i].y));
        touchEvent(p.x, p.y, rfb::touchEventEnd, contacts[i].clientId);
      }
    }
  }
}
