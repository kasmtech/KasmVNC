/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "WinDesktop.h"

#include <io.h>
#include <string.h>
#include <vector>

#include <network/TcpSocket.h>
#include <rfb/LogWriter.h>
#include <rfb/ServerCore.h>
#include <rfb/VNCServerST.h>
#include <rfb/ledStates.h>
#include <rfb/screenTypes.h>

using namespace kasmwin;
using namespace network;

static rfb::LogWriter vlog("WinDesktop");

// Read end of the wakeup pipe that websocket.c writes to (see main.cxx).
extern "C" int wakeuppipe[2];

// DXGI hands out BGRA. Same layout as Xvnc's default depth-24 framebuffer.
static const rfb::PixelFormat bgrx(32, 24, false, true, 255, 255, 255,
                                   16, 8, 0);

WinDesktop::WinDesktop(std::list<SocketListener*> listeners_,
                       const char* name, int outputIndex_,
                       SessionMode mode,
                       const rfb::video_encoders::EncoderProbe& probe)
  : sessionMode(mode), server(NULL), listeners(listeners_), pf(bgrx),
    outputIndex(outputIndex_), captureOpen(false), running(false),
    stopRequested(false), lastCaptureRetry(0),
    clipboard(rfb::Server::DLP_Clip_Types), lastLeds(rfb::ledUnknown),
    cursorVisible(true)
{
  // The framebuffer must exist before the server: clients get its size in
  // ServerInit. Capture once to learn the output geometry.
  if (!openCapture())
    throw rdr::Exception("Cannot capture the desktop: %s",
                         capture.lastError().c_str());

  pb.reset(new rfb::ManagedPixelBuffer(pf, capture.width(), capture.height()));
  input.setOutputRect(rfb::Rect(capture.origin().x, capture.origin().y,
                                capture.origin().x + capture.width(),
                                capture.origin().y + capture.height()));

  server = new rfb::VNCServerST(name, this, probe);
  server->setPixelBuffer(pb.get(), computeLayout());

  for (SocketListener* l : listeners)
    if (l->getMessager())
      server->setAPIMessager(l->getMessager());

  if (!clipboard.start())
    vlog.error("Clipboard sharing is unavailable");

  vlog.info("Capturing %s (%dx%d at %d,%d)", capture.outputName().c_str(),
            capture.width(), capture.height(),
            capture.origin().x, capture.origin().y);
}

WinDesktop::~WinDesktop()
{
  clipboard.stop();
  input.releaseAll();
  delete server;
  while (!listeners.empty()) {
    delete listeners.back();
    listeners.pop_back();
  }
  capture.shutdown();
}

bool WinDesktop::openCapture()
{
  captureOpen = capture.init(outputIndex);
  lastCaptureRetry = GetTickCount();
  return captureOpen;
}

rfb::ScreenSet WinDesktop::computeLayout() const
{
  rfb::ScreenSet layout;
  layout.add_screen(rfb::Screen(0, 0, 0, pb->width(), pb->height(), 0));
  return layout;
}

void WinDesktop::resizeFramebuffer(int w, int h)
{
  if (w == pb->width() && h == pb->height())
    return;

  vlog.info("Desktop resized to %dx%d", w, h);
  // ManagedPixelBuffer reallocates; the server must be told before the
  // old buffer goes away.
  rfb::ManagedPixelBuffer* next = new rfb::ManagedPixelBuffer(pf, w, h);
  rfb::ScreenSet layout;
  layout.add_screen(rfb::Screen(0, 0, 0, w, h, 0));
  server->setPixelBuffer(next, layout);
  pb.reset(next);
}

unsigned WinDesktop::frameIntervalMs() const
{
  int fps = rfb::Server::frameRate;
  if (fps <= 0)
    fps = 60;
  return 1000 / fps;
}

///////////////////////////////////////////////////////////////////////////
// Event loop

void WinDesktop::drainWakeup()
{
  HANDLE h = (HANDLE)_get_osfhandle(wakeuppipe[0]);
  if (h == INVALID_HANDLE_VALUE)
    return;
  DWORD avail = 0;
  if (!PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL) || !avail)
    return;
  char buf[64];
  while (avail) {
    int n = _read(wakeuppipe[0], buf,
                  avail < sizeof(buf) ? (unsigned)avail : (unsigned)sizeof(buf));
    if (n <= 0)
      break;
    avail -= n;
  }
  // Same as XserverDesktop: an API call asked for a full frame or cleared
  // the clipboard.
  server->refreshClients();
}

void WinDesktop::pollSockets(int timeoutMs)
{
  std::list<Socket*> sockets;
  server->getSockets(&sockets);

  // Reap closed clients first, as XserverDesktop::blockHandler does.
  for (auto it = sockets.begin(); it != sockets.end();) {
    if ((*it)->isShutdown()) {
      vlog.debug("client gone, sock %d", (*it)->getFd());
      server->removeSocket(*it);
      delete *it;
      it = sockets.erase(it);
    } else {
      ++it;
    }
  }

  std::vector<WSAPOLLFD> fds;
  fds.reserve(listeners.size() + sockets.size());
  for (SocketListener* l : listeners) {
    WSAPOLLFD p = {};
    p.fd = (SOCKET)l->getFd();
    p.events = POLLRDNORM;
    fds.push_back(p);
  }
  for (Socket* s : sockets) {
    WSAPOLLFD p = {};
    p.fd = (SOCKET)s->getFd();
    p.events = POLLRDNORM;
    if (s->outStream().bufferUsage() > 0)
      p.events |= POLLWRNORM;
    fds.push_back(p);
  }

  if (fds.empty()) {
    if (timeoutMs > 0)
      Sleep(timeoutMs);
    return;
  }

  int n = WSAPoll(fds.data(), (ULONG)fds.size(), timeoutMs);
  if (n <= 0) {
    if (n < 0)
      vlog.error("WSAPoll failed: %d", WSAGetLastError());
    return;
  }

  size_t i = 0;
  for (SocketListener* l : listeners) {
    WSAPOLLFD& p = fds[i++];
    if (!(p.revents & (POLLRDNORM | POLLERR | POLLHUP)))
      continue;
    try {
      Socket* sock = l->accept();
      if (sock) {
        sock->outStream().setBlocking(false);
        vlog.debug("new client, sock %d", sock->getFd());
        server->addSocket(sock);
      }
    } catch (rdr::Exception& e) {
      vlog.error("accept: %s", e.str());
    }
  }
  for (Socket* s : sockets) {
    WSAPOLLFD& p = fds[i++];
    try {
      if (p.revents & (POLLRDNORM | POLLERR | POLLHUP))
        server->processSocketReadEvent(s);
      if (p.revents & POLLWRNORM)
        server->processSocketWriteEvent(s);
    } catch (rdr::Exception& e) {
      vlog.error("socket event: %s", e.str());
    }
  }
}

void WinDesktop::applyCursor(const CaptureUpdate& u)
{
  if (u.cursorShapeChanged && u.cursor.width > 0 && u.cursor.height > 0) {
    server->setCursor(u.cursor.width, u.cursor.height,
                      rfb::Point(u.cursor.hotX, u.cursor.hotY),
                      u.cursor.rgba.data());
  }

  if (u.cursorPosChanged) {
    if (u.cursorVisible != cursorVisible) {
      cursorVisible = u.cursorVisible;
      if (!cursorVisible) {
        // Hidden cursor (e.g. a video player): send a transparent one.
        static const rdr::U8 empty[4] = { 0, 0, 0, 0 };
        server->setCursor(1, 1, rfb::Point(0, 0), empty);
      }
    }
    if (u.cursorPos.x != lastCursorPos.x || u.cursorPos.y != lastCursorPos.y) {
      lastCursorPos = u.cursorPos;
      server->setCursorPos(lastCursorPos, false);
    }
  }
}

void WinDesktop::captureOnce(unsigned timeoutMs)
{
  if (!captureOpen) {
    // Desktop switch, display off, etc. Retry once a second.
    if (GetTickCount() - lastCaptureRetry < 1000 || !openCapture()) {
      if (timeoutMs)
        Sleep(timeoutMs);
      return;
    }
    resizeFramebuffer(capture.width(), capture.height());
    server->add_changed(pb->getRect());
  }

  int stride;
  rdr::U8* fb = pb->getBufferRW(pb->getRect(), &stride);
  CaptureUpdate update;
  DxgiCapture::Result r = capture.acquire(timeoutMs, fb, stride, update);
  pb->commitBufferRW(pb->getRect());

  switch (r) {
  case DxgiCapture::Result::NoChange:
    break;
  case DxgiCapture::Result::Reinitialized:
    input.setOutputRect(rfb::Rect(capture.origin().x, capture.origin().y,
                                  capture.origin().x + capture.width(),
                                  capture.origin().y + capture.height()));
    resizeFramebuffer(capture.width(), capture.height());
    // The next acquire copies the whole screen.
    break;
  case DxgiCapture::Result::Failed:
    vlog.error("Capture failed: %s", capture.lastError().c_str());
    capture.shutdown();
    captureOpen = false;
    break;
  case DxgiCapture::Result::Updated:
    for (const CaptureUpdate::Move& m : update.moves)
      server->add_copied(rfb::Region(m.dest), m.delta);
    if (!update.changed.is_empty())
      server->add_changed(update.changed);
    applyCursor(update);
    break;
  }
}

void WinDesktop::run()
{
  vlog.info("Event loop running");
  while (!stopRequested) {
    int timeout = server->checkTimeouts();
    unsigned frame = frameIntervalMs();

    // Sockets first, without blocking when there is capture work to do.
    pollSockets(running ? 0 : (timeout > 0 && timeout < 100 ? timeout : 100));
    drainWakeup();
    clipboard.poll(server);

    unsigned leds = WinInput::ledState();
    if (leds != lastLeds) {
      lastLeds = leds;
      server->setLEDState(leds);
    }

    if (running) {
      // AcquireNextFrame is the blocking point while clients are
      // connected; keep it short so input stays responsive.
      unsigned wait = frame < 8 ? frame : 8;
      if (timeout > 0 && (unsigned)timeout < wait)
        wait = timeout;
      captureOnce(wait);
      // Capture (wait plus frame copy) and the encode in checkTimeouts()
      // each take tens of milliseconds under load. Read input between
      // them too, so key and pointer events do not queue behind both.
      pollSockets(0);
    }
  }
  vlog.info("Event loop stopped");
}

///////////////////////////////////////////////////////////////////////////
// SDesktop

void WinDesktop::start(rfb::VNCServer* /*vs*/)
{
  vlog.debug("First client connected, starting capture");
  running = true;
  // A fresh duplication always delivers an initial frame, which DxgiCapture
  // copies in full. That replaces whatever went stale while paused.
  capture.shutdown();
  if (openCapture()) {
    input.setOutputRect(rfb::Rect(capture.origin().x, capture.origin().y,
                                  capture.origin().x + capture.width(),
                                  capture.origin().y + capture.height()));
    resizeFramebuffer(capture.width(), capture.height());
  }
}

void WinDesktop::stop()
{
  vlog.debug("Last client gone, pausing capture");
  running = false;
  input.releaseAll();
  // Free the duplication (and its GPU resources) while nobody watches.
  capture.shutdown();
  captureOpen = false;
}

unsigned int WinDesktop::setScreenLayout(int fb_width, int fb_height,
                                         const rfb::ScreenSet& layout)
{
  // The session mode decides whether clients may resize. On the console
  // the monitor belongs to the local user: never change its mode. The
  // client is told the resize is prohibited and keeps the current size.
  if (!sessionModeAllowsResize(sessionMode)) {
    vlog.debug("Refusing %dx%d: %s mode never changes the display mode",
               fb_width, fb_height, sessionModeName(sessionMode));
    return rfb::resultProhibited;
  }

  if (layout.num_screens() != 1)
    return rfb::resultInvalid;

  MONITORINFOEXW mi;
  memset(&mi, 0, sizeof(mi));
  mi.cbSize = sizeof(mi);
  POINT pt = { capture.origin().x, capture.origin().y };
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
  if (!GetMonitorInfoW(mon, &mi))
    return rfb::resultInvalid;

  // Only modes the display driver offers can be set (unlike Xvnc, which
  // can pick any size). Virtual display drivers usually offer many.
  DEVMODEW best;
  bool found = false;
  DEVMODEW dm;
  memset(&dm, 0, sizeof(dm));
  dm.dmSize = sizeof(dm);
  for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &dm); i++) {
    if ((int)dm.dmPelsWidth == fb_width && (int)dm.dmPelsHeight == fb_height &&
        dm.dmBitsPerPel == 32) {
      if (!found || dm.dmDisplayFrequency > best.dmDisplayFrequency)
        best = dm;
      found = true;
    }
  }
  if (!found) {
    vlog.info("No %dx%d mode on %ls", fb_width, fb_height, mi.szDevice);
    return rfb::resultInvalid;
  }

  best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL |
                  DM_DISPLAYFREQUENCY;
  LONG rc = ChangeDisplaySettingsExW(mi.szDevice, &best, NULL, 0, NULL);
  if (rc != DISP_CHANGE_SUCCESSFUL) {
    vlog.error("ChangeDisplaySettingsEx failed: %ld", rc);
    return rfb::resultProhibited;
  }

  // DXGI reports ACCESS_LOST next; recreate now so the reply carries the
  // new size.
  capture.shutdown();
  if (openCapture()) {
    input.setOutputRect(rfb::Rect(capture.origin().x, capture.origin().y,
                                  capture.origin().x + capture.width(),
                                  capture.origin().y + capture.height()));
    resizeFramebuffer(capture.width(), capture.height());
  }
  return rfb::resultSuccess;
}

void WinDesktop::handleClipboardAnnounceBinary(const unsigned num,
                                               const char mimes[][32])
{
  clipboard.clientAnnounced(server, num, mimes);
}

void WinDesktop::clearLocalClipboards()
{
  if (OpenClipboard(NULL)) {
    EmptyClipboard();
    CloseClipboard();
  }
}

///////////////////////////////////////////////////////////////////////////
// InputHandler

void WinDesktop::keyEvent(rdr::U32 keysym, rdr::U32 keycode, bool down)
{
  input.keyEvent(keysym, keycode, down);
}

void WinDesktop::pointerEvent(const rfb::Point& pos, int buttonMask,
                              const bool skipClick, const bool skipRelease,
                              int scrollX, int scrollY)
{
  input.pointerEvent(pos, buttonMask, skipClick, skipRelease, scrollX, scrollY);
}

void WinDesktop::directMouseEvent(int dx, int dy, int buttonMask,
                                  int scrollX, int scrollY)
{
  directMouseEventWithPosition(dx, dy, buttonMask, scrollX, scrollY);
}

rfb::Point WinDesktop::directMouseEventWithPosition(int dx, int dy,
                                                    int buttonMask,
                                                    int scrollX, int scrollY)
{
  POINT cur;
  if (!GetCursorPos(&cur))
    cur.x = cur.y = 0;
  rfb::Point rel(cur.x - capture.origin().x + dx,
                 cur.y - capture.origin().y + dy);
  bool skipClick = false, skipRelease = false;
  server->getDLPRegionSkipFlags(rel, skipClick, skipRelease);

  rfb::Point p = input.relativePointerEvent(dx, dy, buttonMask, skipClick,
                                            skipRelease, scrollX, scrollY);
  lastCursorPos = p;
  server->setCursorPos(p, false);
  return p;
}

void WinDesktop::touchEvent(int x, int y, int type, uint32_t id)
{
  input.touchEvent(x, y, type, id);
}
