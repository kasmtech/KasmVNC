/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// WinDesktop - the Windows counterpart of unix/xserver/hw/vnc/XserverDesktop.
// It owns the VNCServerST, the framebuffer, DXGI capture, input injection
// and the clipboard bridge, and runs a single-threaded event loop:
//
//   sockets (WSAPoll) -> server timers -> capture (AcquireNextFrame)
//
// Everything that touches VNCServerST happens on that one thread, exactly
// like Xvnc's block handler.

#ifndef KASMWIN_WINDESKTOP_H
#define KASMWIN_WINDESKTOP_H

#include <atomic>
#include <list>
#include <memory>

#include <rfb/PixelBuffer.h>
#include <rfb/SDesktop.h>
#include <rfb/ScreenSet.h>

#include "DxgiCapture.h"
#include "SessionMode.h"
#include "WinClipboard.h"
#include "WinInput.h"

namespace network { class SocketListener; }
namespace rfb {
  class VNCServerST;
  namespace video_encoders { class EncoderProbe; }
}

namespace kasmwin {

  class WinDesktop : public rfb::SDesktop {
  public:
    WinDesktop(std::list<network::SocketListener*> listeners,
               const char* name, int outputIndex, SessionMode mode,
               const rfb::video_encoders::EncoderProbe& probe);
    virtual ~WinDesktop();

    // Runs until requestStop() (e.g. from a console control handler).
    void run();
    void requestStop() { stopRequested = true; }

    // SDesktop
    void start(rfb::VNCServer* vs) override;
    void stop() override;
    unsigned int setScreenLayout(int fb_width, int fb_height,
                                 const rfb::ScreenSet& layout) override;
    void handleClipboardAnnounceBinary(const unsigned num,
                                       const char mimes[][32]) override;
    void clearLocalClipboards() override;
    // WinInput types the client's keysym whatever the host lock state, so
    // the server must not toggle the host's CapsLock/NumLock (and LEDs).
    bool syncLockKeys() const override { return false; }

    // InputHandler
    void keyEvent(rdr::U32 keysym, rdr::U32 keycode, bool down) override;
    void pointerEvent(const rfb::Point& pos, int buttonMask,
                      const bool skipClick, const bool skipRelease,
                      int scrollX, int scrollY) override;
    void directMouseEvent(int dx, int dy, int buttonMask,
                          int scrollX, int scrollY) override;
    rfb::Point directMouseEventWithPosition(int dx, int dy, int buttonMask,
                                            int scrollX, int scrollY) override;
    void touchEvent(int x, int y, int type, uint32_t id) override;

  private:
    // Decides, among other things, whether clients may resize.
    const SessionMode sessionMode;

    bool openCapture();
    void resizeFramebuffer(int w, int h);
    rfb::ScreenSet computeLayout() const;
    void pollSockets(int timeoutMs);
    void captureOnce(unsigned timeoutMs);
    void applyCursor(const CaptureUpdate& u);
    void drainWakeup();
    unsigned frameIntervalMs() const;

    rfb::VNCServerST* server;
    std::list<network::SocketListener*> listeners;
    std::unique_ptr<rfb::ManagedPixelBuffer> pb;
    rfb::PixelFormat pf;

    DxgiCapture capture;
    int outputIndex;
    bool captureOpen;
    bool running;          // clients connected (between start and stop)
    std::atomic<bool> stopRequested;
    DWORD lastCaptureRetry;

    WinInput input;
    WinClipboard clipboard;
    unsigned lastLeds;
    rfb::Point lastCursorPos;
    bool cursorVisible;
  };

}

#endif
