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

#include <functional>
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

    // One screen: a rectangle of the framebuffer and the position of its
    // top-left corner on the Windows virtual desktop. Client coordinates
    // go through the area that holds them, or the nearest one. Windows
    // may place a monitor elsewhere than the client put its screen (it
    // closes gaps and removes overlaps), so one offset is not enough.
    struct Area {
      rfb::Rect fb;
      rfb::Point desktop;
    };
    void setAreas(const std::vector<Area>& a) { areas = a; }
    // A single output at r on the virtual desktop (console mode).
    void setOutputRect(const rfb::Rect& r) {
      areas.assign(1, Area{rfb::Rect(0, 0, r.width(), r.height()), r.tl});
    }

    rfb::Point toDesktop(const rfb::Point& fb) const;
    rfb::Point toFramebuffer(const rfb::Point& desktop) const;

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

    // Ctrl+Alt+Del goes to this instead of SendSAS in this process, e.g.
    // to the service (main.cxx). Returns false if it could not be sent.
    void setSasHandler(std::function<bool()> h) { sasHandler = std::move(h); }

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
    bool requestSas();
    // Whether a key this client pressed and has not released is vk.
    bool holding(uint8_t vk) const;

    // Moves fb into the nearest area and returns that area (NULL when
    // there are none).
    const Area* nearestArea(rfb::Point& fb) const;

    std::vector<Area> areas;
    std::function<bool()> sasHandler;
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
