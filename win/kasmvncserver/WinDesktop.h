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
//
// The framebuffer holds one or more outputs (monitors), each captured by its
// own DxgiCapture straight into its rectangle of the framebuffer:
//
//   console          one output, the -Output N monitor, at 0,0
//   virtual_display  one virtual monitor per client screen (Kasm Virtual
//                    Display driver). The client owns the layout: screen id =
//                    monitor id, each output sits where the client put the
//                    screen, the framebuffer is the bounding box, and the
//                    server reports exactly the layout the client asked for.

#ifndef KASMWIN_WINDESKTOP_H
#define KASMWIN_WINDESKTOP_H

#include <map>
#include <atomic>
#include <list>
#include <memory>
#include <string>
#include <vector>

#include <rfb/PixelBuffer.h>
#include <rfb/SDesktop.h>
#include <rfb/ScreenSet.h>

#include "DxgiCapture.h"
#include "InputDesktop.h"
#include "ServicePolicy.h"
#include "SessionMode.h"
#include "VirtualDisplay.h"
#include "WinClipboard.h"
#include "WinInput.h"

namespace network { class SocketListener; }
namespace rfb {
  class VNCServerST;
  namespace video_encoders { class EncoderProbe; }
}

namespace kasmwin {

  // The virtual_display parameters (-VirtualDisplaySize and friends), for
  // the Windows service, which adds the first monitor at boot.
  struct VirtualDisplaySettings {
    std::string size, gpu;
    unsigned watchdogMs;
  };
  VirtualDisplaySettings virtualDisplaySettings();
  bool parseVirtualDisplaySize(const std::string& size, int& w, int& h);

  class WinDesktop : public rfb::SDesktop {
  public:
    WinDesktop(std::list<network::SocketListener*> listeners,
               const char* name, int outputIndex, SessionMode mode,
               const rfb::video_encoders::EncoderProbe& probe,
               bool serviceWorker = false);
    virtual ~WinDesktop();

    // Runs until requestStop() (e.g. from a console control handler).
    void run();
    void requestStop() { stopRequested = true; }
    // Where Ctrl+Alt+Del goes (see WinInput::setSasHandler).
    void setSasHandler(std::function<bool()> h) { input.setSasHandler(std::move(h)); }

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
    // identity_source os: only the account signed in to this session.
    bool authorizeUser(const char* user, const char* address,
                       std::string& reason) override;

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
    // One captured monitor and where it sits in the framebuffer.
    struct Output {
      unsigned id = 0;             // screen id (virtual_display: monitor id)
      rfb::Rect rect;              // in the framebuffer
      rfb::Point desktopPos;       // virtual_display: where Windows put it
      std::string gdiName;         // virtual_display: capture by name
      std::unique_ptr<DxgiCapture> capture;
      bool open = false;
      DWORD lastRetry = 0;
      bool cursorVisible = false;  // the pointer is on this output
      CaptureStall stall;          // Windows blocking capture, no frames
    };

    // Decides, among other things, whether clients may resize.
    const SessionMode sessionMode;
    // Started by the Windows service: the service owns the virtual
    // monitors.
    const bool serviceWorker;

    bool openOutput(Output& o);
    void closeOutputs();
    void reopenOutputs();
    void resizeFramebuffer(int w, int h);
    rfb::ScreenSet computeLayout() const;
    void setInputRect();
    void pollSockets(int timeoutMs);
    void captureOnce(unsigned timeoutMs);
    void applyCursor(const CaptureUpdate& u, Output& o);
    void drainWakeup();
    void followInputDesktop();
    void updateClipboardGate();
    unsigned frameIntervalMs() const;

    // Console session access (ServicePolicy.h consoleAccessAllowed).
    void refreshSessionOwner();
    void enforceSessionOwner();
    const std::vector<unsigned char>& accountSid(const std::string& name);
    // Authenticated web connections of the session's owner and of others.
    void countClients(unsigned& owner, unsigned& other);
    // Single sign-on: another account may switch user away from the
    // owner's locked session (ServicePolicy.h userSwitchable).
    bool switchable(unsigned ownerClients) const;
    void lockSession();
    void switchUser(const std::string& user);

    // virtual_display
    void initVirtualDisplay();
    bool applyVirtualLayout(int fbWidth, int fbHeight,
                            const rfb::ScreenSet& layout);
    unsigned int setVirtualScreenLayout(int fb_width, int fb_height,
                                        const rfb::ScreenSet& layout);

    rfb::VNCServerST* server;
    std::list<network::SocketListener*> listeners;
    std::unique_ptr<rfb::ManagedPixelBuffer> pb;
    rfb::PixelFormat pf;

    std::vector<Output> outputs;
    size_t waitTurn;       // which output blocks in AcquireNextFrame
    int outputIndex;       // console: the -Output monitor
    // Windows desktop coordinates of framebuffer pixel 0,0
    rfb::Point desktopOrigin;
    std::unique_ptr<VirtualDisplay> vdisplay;
    rfb::ScreenSet vlayout;  // virtual_display: the layout in effect

    bool running;          // clients connected (between start and stop)
    // Display (and system) required while clients are connected: a
    // locked console turns its display off after a minute, and capture
    // then shows black until someone moves the mouse (E1).
    HANDLE powerRequest = nullptr;
    void holdDisplay(bool hold);
    std::atomic<bool> stopRequested;

    InputDesktop inputDesktop;
    WinInput input;
    WinClipboard clipboard;
    bool clipboardOn;      // the input desktop is the user's (Default)
    unsigned lastLeds;
    rfb::Point lastCursorPos;
    bool cursorVisible;

    DWORD ownSession = 0;                  // the session this process runs in
    std::vector<unsigned char> ownerSid;   // its account; empty: sign-in screen
    std::string ownerName;
    bool ownerLocked = false;              // the session is locked
    std::map<std::string, std::vector<unsigned char>> sidCache;  // web user -> SID
    ULONGLONG nextOwnerCheck = 0;
    IdleLock idleLock{10000};              // single sign-on: lock 10 s after the last connection
    bool switchingUser = false;            // the session was disconnected for another account
  };

}

#endif
