/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// WinInput - injects browser keyboard, pointer, wheel and touch events into
// the interactive Windows desktop with SendInput / InjectTouchInput.

#ifndef KASMWIN_WININPUT_H
#define KASMWIN_WININPUT_H

#include <map>
#include <vector>
#include <stdint.h>
#include <windows.h>

#include <rfb/Rect.h>

namespace kasmwin {

  class WinInput {
  public:
    WinInput();
    ~WinInput();

    // Position of the captured output on the virtual desktop. Pointer
    // coordinates from clients are relative to this rectangle.
    void setOutputRect(const rfb::Rect& r) { output = r; }

    void pointerEvent(const rfb::Point& pos, int buttonMask,
                      bool skipClick, bool skipRelease,
                      int scrollX, int scrollY);
    // Relative motion (pointer lock). Returns the new position relative
    // to the output.
    rfb::Point relativePointerEvent(int dx, int dy, int buttonMask,
                                    bool skipClick, bool skipRelease,
                                    int scrollX, int scrollY);
    void keyEvent(uint32_t keysym, uint32_t keycode, bool down);
    void touchEvent(int x, int y, int type, uint32_t id);

    // Release everything this object pressed (client disconnect).
    void releaseAll();

    // Keyboard LED state in the rfb ledXXX bit layout.
    static unsigned ledState();

  private:
    void moveAbsolute(int vx, int vy);
    void buttons(int buttonMask, bool skipClick, bool skipRelease);
    void scroll(int scrollX, int scrollY);
    static INPUT scanInput(uint16_t scan, bool extended, bool down);
    static INPUT vkInput(uint8_t vk, bool extended, bool down);
    static INPUT unicodeInput(uint16_t unit, bool down);
    static bool send(std::vector<INPUT>& in);

    rfb::Rect output;
    int lastButtons;
    // Keys currently held, keyed by (keycode or keysym). The value lists
    // the INPUTs that release it again.
    std::map<uint64_t, std::vector<INPUT> > held;

    bool touchReady;
    struct Contact { uint32_t clientId; int x, y; bool active; };
    std::vector<Contact> contacts;
  };

}

#endif
