/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "WinDesktop.h"

#include <algorithm>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include <wtsapi32.h>

#include <network/TcpSocket.h>
#include <network/identity.h>
#include <network/websocket_reconnect.h>
#include <rfb/Configuration.h>
#include <rfb/LogWriter.h>
#include <rfb/ServerCore.h>
#include <rfb/VNCServerST.h>
#include <rfb/ledStates.h>
#include <rfb/screenTypes.h>

#include "EventLog.h"
#include "ServicePolicy.h"
#include "SsoBroker.h"

using namespace kasmwin;
using namespace network;

static rfb::LogWriter vlog("WinDesktop");

// Read end of the wakeup pipe that websocket.c writes to (see main.cxx).
extern "C" int wakeuppipe[2];

// DXGI hands out BGRA. Same layout as Xvnc's default depth-24 framebuffer.
static const rfb::PixelFormat bgrx(32, 24, false, true, 255, 255, 255,
                                   16, 8, 0);

// session mode virtual_display
static rfb::StringParameter virtualDisplaySize(
  "VirtualDisplaySize",
  "virtual_display: size of the first virtual monitor, used until a client "
  "sends its own layout", "1920x1080");
static rfb::StringParameter virtualDisplayGpu(
  "VirtualDisplayGpu",
  "virtual_display: GPU that renders the virtual monitors, as part of its "
  "name (e.g. NVIDIA) or an adapter LUID HHHHHHHH:LLLLLLLL; empty keeps the "
  "driver's choice", "");
static rfb::IntParameter virtualDisplayWatchdog(
  "VirtualDisplayWatchdog",
  "virtual_display: milliseconds without a heartbeat after which the driver "
  "removes the virtual monitors (the server sends one every quarter of it)",
  5000, 1000, 60000);

VirtualDisplaySettings kasmwin::virtualDisplaySettings()
{
  VirtualDisplaySettings v;
  v.size = (const char*)virtualDisplaySize;
  v.gpu = (const char*)virtualDisplayGpu;
  v.watchdogMs = (unsigned)(int)virtualDisplayWatchdog;
  return v;
}

bool kasmwin::parseVirtualDisplaySize(const std::string& size, int& w, int& h)
{
  char tail = 0;
  return sscanf(size.c_str(), "%dx%d%c", &w, &h, &tail) == 2 &&
         w >= (int)KVD_MIN_WIDTH && w <= (int)KVD_MAX_WIDTH &&
         h >= (int)KVD_MIN_HEIGHT && h <= (int)KVD_MAX_HEIGHT;
}

WinDesktop::WinDesktop(std::list<SocketListener*> listeners_,
                       const char* name, int outputIndex_,
                       SessionMode mode,
                       const rfb::video_encoders::EncoderProbe& probe,
                       bool serviceWorker_)
  : sessionMode(mode), serviceWorker(serviceWorker_), server(NULL),
    listeners(listeners_), pf(bgrx),
    waitTurn(0), outputIndex(outputIndex_), running(false),
    stopRequested(false),
    clipboard(rfb::Server::DLP_Clip_Types), clipboardOn(true),
    lastLeds(rfb::ledUnknown), cursorVisible(true)
{
  // Capture and input happen on this thread: put it on the desktop that
  // has the input (the sign-in screen, when started by the service at
  // boot).
  inputDesktop.sync();
  updateClipboardGate();
  ProcessIdToSessionId(GetCurrentProcessId(), &ownSession);
  refreshSessionOwner();

  // The framebuffer must exist before the server: clients get its size in
  // ServerInit.
  if (sessionMode == SessionMode::VirtualDisplay) {
    initVirtualDisplay();
  } else {
    // Capture once to learn the output geometry.
    outputs.resize(1);
    Output& o = outputs[0];
    o.capture.reset(new DxgiCapture);
    if (!openOutput(o))
      throw rdr::Exception("Cannot capture the desktop: %s",
                           o.capture->lastError().c_str());
    pb.reset(new rfb::ManagedPixelBuffer(pf, o.capture->width(),
                                         o.capture->height()));
    o.rect = pb->getRect();
    desktopOrigin = o.capture->origin();
    vlog.info("Capturing %s (%dx%d at %d,%d)",
              o.capture->outputName().c_str(), o.capture->width(),
              o.capture->height(), desktopOrigin.x, desktopOrigin.y);
  }
  setInputRect();

  server = new rfb::VNCServerST(name, this, probe);
  server->setPixelBuffer(pb.get(), computeLayout());

  for (SocketListener* l : listeners)
    if (l->getMessager())
      server->setAPIMessager(l->getMessager());

  if (!clipboard.start())
    vlog.error("Clipboard sharing is unavailable");
}

WinDesktop::~WinDesktop()
{
  holdDisplay(false);
  if (powerRequest)
    CloseHandle(powerRequest);
  clipboard.stop();
  input.releaseAll();
  delete server;
  while (!listeners.empty()) {
    delete listeners.back();
    listeners.pop_back();
  }
  closeOutputs();
  // Removes the virtual monitors; Windows brings back the displays it had.
  vdisplay.reset();
}

bool WinDesktop::openOutput(Output& o)
{
  DxgiCapture& c = *o.capture;
  bool ok = o.gdiName.empty() ? c.init(outputIndex) : c.initByName(o.gdiName);
  o.lastRetry = GetTickCount();
  if (ok && !o.gdiName.empty() &&
      (c.width() != o.rect.width() || c.height() != o.rect.height())) {
    // A capture larger than its place would write over its neighbours.
    vlog.error("%s is %dx%d, not %dx%d yet; waiting", o.gdiName.c_str(),
               c.width(), c.height(), o.rect.width(), o.rect.height());
    c.shutdown();
    ok = false;
  }
  o.open = ok;
  return ok;
}

void WinDesktop::closeOutputs()
{
  for (Output& o : outputs) {
    o.capture->shutdown();
    o.open = false;
    o.cursorVisible = false;
  }
}

// A fresh duplication always delivers an initial frame, which DxgiCapture
// copies in full. That replaces whatever went stale while paused.
void WinDesktop::reopenOutputs()
{
  for (Output& o : outputs) {
    o.capture->shutdown();
    if (!openOutput(o))
      vlog.info("Cannot capture %s yet: %s",
                o.gdiName.empty() ? "the desktop" : o.gdiName.c_str(),
                o.capture->lastError().c_str());
  }
  if (sessionMode != SessionMode::VirtualDisplay && outputs[0].open) {
    DxgiCapture& c = *outputs[0].capture;
    desktopOrigin = c.origin();
    resizeFramebuffer(c.width(), c.height());
    setInputRect();
  }
}

rfb::ScreenSet WinDesktop::computeLayout() const
{
  if (sessionMode == SessionMode::VirtualDisplay)
    return vlayout;
  rfb::ScreenSet layout;
  layout.add_screen(rfb::Screen(0, 0, 0, pb->width(), pb->height(), 0));
  return layout;
}

void WinDesktop::setInputRect()
{
  if (sessionMode == SessionMode::VirtualDisplay) {
    // Each screen maps on its own: Windows may have moved a monitor away
    // from where the client put it (no overlaps, no gaps).
    std::vector<WinInput::Area> areas;
    for (const Output& o : outputs)
      areas.push_back(WinInput::Area{o.rect, o.desktopPos});
    input.setAreas(areas);
    return;
  }
  input.setOutputRect(rfb::Rect(desktopOrigin.x, desktopOrigin.y,
                                desktopOrigin.x + pb->width(),
                                desktopOrigin.y + pb->height()));
}

// console: the framebuffer follows the captured monitor's size.
void WinDesktop::resizeFramebuffer(int w, int h)
{
  outputs[0].rect = rfb::Rect(0, 0, w, h);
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

///////////////////////////////////////////////////////////////////////////
// virtual_display

void WinDesktop::initVirtualDisplay()
{
  vdisplay.reset(new VirtualDisplay);
  // Under the service, the service owns the monitors and their heartbeat;
  // this worker lays them out and adopts what is there.
  if (!vdisplay->open((unsigned)(int)virtualDisplayWatchdog, serviceWorker))
    throw rdr::Exception("virtual_display: %s",
                         vdisplay->lastError().c_str());

  // The service sets the render GPU before it adds the first monitor;
  // setting it again here would move live monitors to another adapter.
  const char* gpu = virtualDisplayGpu;
  if (!serviceWorker && gpu && *gpu && !vdisplay->setRenderAdapter(gpu))
    vlog.error("%s; keeping the driver's render GPU",
               vdisplay->lastError().c_str());

  int w = 0, h = 0;
  const char* size = virtualDisplaySize;
  if (!parseVirtualDisplaySize(size, w, h))
    throw rdr::Exception("virtual_display: VirtualDisplaySize \"%s\" is not "
                         "WIDTHxHEIGHT within %ux%u..%ux%u", size,
                         KVD_MIN_WIDTH, KVD_MIN_HEIGHT, KVD_MAX_WIDTH,
                         KVD_MAX_HEIGHT);

  rfb::ScreenSet layout;
  layout.add_screen(rfb::Screen(0, 0, 0, w, h, 0));

  // Under the service, keep the monitors as they are: a previous client
  // may have resized them, and resizing back to VirtualDisplaySize here
  // lands while Windows attaches the session to the console (a reconnect
  // after sign-in). The driver re-creates a resized monitor, and Windows
  // can then stop committing modes on the adapter until a reboot. The
  // next client sets its own size anyway.
  std::vector<VirtualDisplay::Request> have;
  if (serviceWorker && vdisplay->current(have) && !have.empty()) {
    rfb::ScreenSet adopted;
    w = h = 0;
    for (const VirtualDisplay::Request& r : have) {
      adopted.add_screen(rfb::Screen(r.id, r.x, r.y, r.width, r.height, 0));
      w = std::max(w, r.x + r.width);
      h = std::max(h, r.y + r.height);
    }
    layout = adopted;
    vlog.info("Keeping the service's %u virtual monitor(s), %dx%d",
              (unsigned)have.size(), w, h);
  }

  if (!applyVirtualLayout(w, h, layout))
    throw rdr::Exception("virtual_display: cannot create the virtual "
                         "monitor: %s", vdisplay->lastError().c_str());
}

// Makes the virtual monitors match the client's screens and puts each
// output where the client put its screen. The framebuffer is replaced.
bool WinDesktop::applyVirtualLayout(int fbWidth, int fbHeight,
                                    const rfb::ScreenSet& layout)
{
  std::vector<VirtualDisplay::Request> want;
  // Windows needs a primary at 0,0: the screen at the client's 0,0, else
  // the lowest id (screens are sorted by id).
  unsigned primary = layout.begin()->id;
  bool atOrigin = false;
  for (const rfb::Screen& s : layout) {
    if (s.id >= KVD_MAX_MONITORS) {
      vlog.error("Screen id %u is above the %u virtual monitors", s.id,
                 KVD_MAX_MONITORS - 1);
      return false;
    }
    want.push_back({ s.id, s.dimensions.tl.x, s.dimensions.tl.y,
                     s.dimensions.width(), s.dimensions.height() });
    if (!atOrigin && s.dimensions.tl.x == 0 && s.dimensions.tl.y == 0) {
      primary = s.id;
      atOrigin = true;
    }
  }

  // The monitors are about to change under the duplications.
  closeOutputs();

  std::vector<VirtualDisplay::Placed> placed;
  if (!vdisplay->apply(want, primary, placed)) {
    vlog.error("Virtual display layout failed: %s",
               vdisplay->lastError().c_str());
    return false;
  }

  rfb::ManagedPixelBuffer* next = new rfb::ManagedPixelBuffer(pf, fbWidth,
                                                              fbHeight);
  // Gaps between screens stay black.
  static const rdr::U32 black = 0;
  next->fillRect(next->getRect(), &black);

  outputs.clear();
  outputs.resize(want.size());
  for (size_t i = 0; i < want.size(); i++) {
    Output& o = outputs[i];
    o.id = want[i].id;
    o.rect = rfb::Rect(want[i].x, want[i].y, want[i].x + want[i].width,
                       want[i].y + want[i].height);
    for (const VirtualDisplay::Placed& p : placed) {
      if (p.id == o.id) {
        o.gdiName = p.gdiName;
        o.desktopPos = rfb::Point(p.x, p.y);
      }
    }
    o.capture.reset(new DxgiCapture);
    if (o.id == primary)
      desktopOrigin = rfb::Point(-want[i].x, -want[i].y);
  }
  waitTurn = 0;
  vlayout = layout;

  if (server)
    server->setPixelBuffer(next, layout);
  pb.reset(next);
  setInputRect();

  if (running)
    reopenOutputs();
  return true;
}

unsigned int WinDesktop::setVirtualScreenLayout(int fb_width, int fb_height,
                                                const rfb::ScreenSet& layout)
{
  if (fb_width == pb->width() && fb_height == pb->height() &&
      layout == vlayout)
    return rfb::resultSuccess;

  char text[2048];
  layout.print(text, sizeof(text));
  vlog.info("Client layout %dx%d, %s", fb_width, fb_height, text);

  if (applyVirtualLayout(fb_width, fb_height, layout))
    return rfb::resultSuccess;

  // Put back what was there; the client is then told the current layout.
  rfb::ScreenSet previous = vlayout;
  if (!applyVirtualLayout(pb->width(), pb->height(), previous))
    vlog.error("Cannot restore the previous layout either");
  return rfb::resultInvalid;
}

///////////////////////////////////////////////////////////////////////////
// Input desktop (sign-in screen, lock screen, Ctrl+Alt+Del, UAC prompt)

void WinDesktop::followInputDesktop()
{
  if (!inputDesktop.sync())
    return;
  // A sign-in switches to the user's desktop: settle who may see it first.
  enforceSessionOwner();
  updateClipboardGate();
  // Duplications belong to the desktop they were made on: recreate them
  // through the capture's recovery path. Outputs that are closed are
  // opened on the new desktop when they are next retried.
  for (Output& o : outputs) {
    if (o.open)
      o.capture->restart();
    o.cursorVisible = false;
  }
  if (server && running)
    server->add_changed(pb->getRect());
}

///////////////////////////////////////////////////////////////////////////
// Console session access
//
// A worker shows one Windows session. With identity_source os every web
// login is a Windows account, and only the account signed in to this
// session may connect: anyone else would watch and drive another person's
// desktop. Anyone who authenticated may see the sign-in screen.
//
// With single sign-on, a session its browsers left is locked after a grace
// period (IdleLock), and another account may switch user away from a locked
// session nobody is connected to, as anyone at a locked PC may: the worker
// disconnects the session (its programs keep running) and single sign-on
// signs the other account in at the sign-in screen that follows.

namespace {
  std::wstring wideUtf8(const std::string& s)
  {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0)
      MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
  }

  std::string narrowUtf8(const std::wstring& w)
  {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0)
      WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
  }

  // A user account's SID, or empty.
  std::vector<unsigned char> lookupUserSid(const std::wstring& name)
  {
    BYTE buf[SECURITY_MAX_SID_SIZE];
    DWORD sidLen = sizeof(buf), domLen = 0;
    SID_NAME_USE use;
    LookupAccountNameW(nullptr, name.c_str(), buf, &sidLen, nullptr, &domLen, &use);
    std::wstring dom(domLen ? domLen : 1, L'\0');
    sidLen = sizeof(buf);
    if (name.empty() ||
        !LookupAccountNameW(nullptr, name.c_str(), buf, &sidLen, &dom[0], &domLen, &use) ||
        use != SidTypeUser)
      return {};
    return std::vector<unsigned char>(buf, buf + GetLengthSid(buf));
  }

  // The client's IP from the server's connection label (user@ip_id), as
  // the connect audit record has it.
  std::string clientIp(const char* label)
  {
    std::string a = label ? label : "";
    if (const auto at = a.rfind('@'); at != std::string::npos)
      a.erase(0, at + 1);
    if (const auto us = a.rfind('_'); us != std::string::npos)
      a.resize(us);
    return a;
  }

  // Never equal to a real SID: when the owner cannot be determined, nobody
  // is let in (fail closed).
  const std::vector<unsigned char> unknownOwner = { 0 };
}

const std::vector<unsigned char>& WinDesktop::accountSid(const std::string& name)
{
  auto it = sidCache.find(name);
  if (it == sidCache.end())
    it = sidCache.emplace(name, lookupUserSid(wideUtf8(name))).first;
  return it->second;
}

void WinDesktop::refreshSessionOwner()
{
  std::vector<unsigned char> sid;
  std::string name;
  bool locked = false;
  WTSINFOEXW* info = nullptr;
  DWORD bytes = 0;
  if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, ownSession, WTSSessionInfoEx,
                                  (LPWSTR*)&info, &bytes) && info && info->Level == 1) {
    const WTSINFOEX_LEVEL1_W& l1 = info->Data.WTSInfoExLevel1;
    const std::wstring user = l1.UserName, domain = l1.DomainName;
    if (!user.empty()) {
      locked = l1.SessionFlags == WTS_SESSIONSTATE_LOCK;
      const std::wstring full = domain.empty() ? user : domain + L"\\" + user;
      name = narrowUtf8(full);
      sid = lookupUserSid(full);
      if (sid.empty())
        sid = unknownOwner;
    }
  } else {
    name = "(unknown)";
    sid = unknownOwner;
  }
  if (info)
    WTSFreeMemory(info);
  if (sid != ownerSid) {
    vlog.info("Session %lu: %s", ownSession,
              sid.empty() ? "nobody is signed in" : ("signed in: " + name).c_str());
    sidCache.clear();
  }
  ownerSid = sid;
  ownerName = name;
  ownerLocked = locked;
}

void WinDesktop::countClients(unsigned& owner, unsigned& other)
{
  owner = other = 0;
  if (!server)
    return;
  // Counts; drops nobody.
  server->closeClientsIf(
    [&](const std::string& user, const char*) {
      if (!ownerSid.empty() && accountSid(user) == ownerSid)
        owner++;
      else
        other++;
      return false;
    },
    "");
}

bool WinDesktop::switchable(unsigned ownerClients) const
{
  return !ownerSid.empty() && ownerSid != unknownOwner &&
         userSwitchable(sso::active(), ownerLocked, ownerClients);
}

// Locks the console session; LockWorkStation from this SYSTEM process in
// the session, or, should Windows refuse that, disconnecting the session,
// which also leaves its programs running behind the sign-in screen.
void WinDesktop::lockSession()
{
  const char* method = "lock";
  if (!LockWorkStation()) {
    const DWORD err = GetLastError();
    if (!WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, ownSession, FALSE)) {
      vlog.error("Cannot lock session %lu (LockWorkStation error %lu, WTSDisconnectSession error %lu)",
                 ownSession, err, GetLastError());
      return;
    }
    vlog.info("LockWorkStation failed (error %lu); disconnected session %lu instead", err, ownSession);
    method = "disconnect";
  }
  vlog.info("Locked %s's session %lu: its web connections closed", ownerName.c_str(), ownSession);
  events::consoleLocked(ownerName, ownSession, method);
}

// Switch user: disconnects the owner's locked session for another
// account's web login. The console moves to a new session with the
// sign-in screen; the service restarts the worker there, the web clients
// reconnect (closeClientsForReconnect) and single sign-on signs the
// account in.
void WinDesktop::switchUser(const std::string& user)
{
  std::string ip;
  server->closeClientsIf(
    [&](const std::string& u, const char* address) {
      if (u == user && ip.empty())
        ip = clientIp(address);
      return false;
    },
    "");
  vlog.info("Switching user: disconnecting %s's locked session %lu for %s", ownerName.c_str(), ownSession,
            user.c_str());
  if (!WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, ownSession, FALSE)) {
    vlog.error("Cannot disconnect session %lu to switch user (error %lu)", ownSession, GetLastError());
    sso::clearSwitchRequest();
    return;
  }
  sso::handOffSwitchTicket();
  switchingUser = true;
  events::consoleUserSwitched(ip, user, ownerName, ownSession);
}

bool WinDesktop::authorizeUser(const char* user, const char* address,
                               std::string& reason)
{
  if (!kasm_identity_os())
    return true;
  refreshSessionOwner();
  unsigned own = 0, other = 0;
  countClients(own, other);
  if (consoleAccessAllowed(ownerSid, accountSid(user ? user : ""), switchable(own)))
    return true;
  const std::string ip = clientIp(address);
  vlog.info("Refused %s from %s: %s is signed in to session %lu", user ? user : "",
            ip.c_str(), ownerName.c_str(), ownSession);
  events::consoleAccessRefused(ip, user ? user : "", ownerName, ownSession);
  reason = "Another Windows account is signed in to this computer";
  return false;
}

// Closes the connections the session's current owner does not allow: a
// sign-in at the console, or through single sign-on, while others watched
// the sign-in screen.
void WinDesktop::enforceSessionOwner()
{
  nextOwnerCheck = GetTickCount64() + 1000;
  if (!server || !kasm_identity_os())
    return;
  refreshSessionOwner();
  unsigned own = 0, other = 0;
  countClients(own, other);
  if (sso::active() && !switchingUser &&
      idleLock.update(GetTickCount64(), own + other, !ownerSid.empty(), ownerLocked)) {
    lockSession();
    refreshSessionOwner();
  }
  if (ownerSid.empty())
    return;
  const bool sw = switchable(own);
  if (sw && !switchingUser) {
    const std::string req = sso::switchRequest();
    bool connected = false;
    if (!req.empty())
      server->closeClientsIf(
        [&](const std::string& user, const char*) {
          connected |= user == req;
          return false;
        },
        "");
    if (connected) {
      switchUser(req);
      return;
    }
  }
  server->closeClientsIf(
    [this, sw](const std::string& user, const char* address) {
      if (consoleAccessAllowed(ownerSid, accountSid(user), sw))
        return false;
      const std::string ip = clientIp(address);
      vlog.info("Closing %s from %s: %s signed in to session %lu", user.c_str(), ip.c_str(),
                ownerName.c_str(), ownSession);
      events::consoleAccessEnded(ip, user, ownerName, ownSession);
      return true;
    },
    "Another Windows account signed in to this computer");
}

void WinDesktop::updateClipboardGate()
{
  const bool on = clipboardAllowedOnDesktop(inputDesktop.name());
  if (on != clipboardOn)
    vlog.info("Clipboard sharing %s on desktop %s", on ? "resumed" : "paused",
              inputDesktop.name().c_str());
  clipboardOn = on;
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

void WinDesktop::applyCursor(const CaptureUpdate& u, Output& o)
{
  if (u.cursorShapeChanged && u.cursor.width > 0 && u.cursor.height > 0) {
    server->setCursor(u.cursor.width, u.cursor.height,
                      rfb::Point(u.cursor.hotX, u.cursor.hotY),
                      u.cursor.rgba.data());
  }

  if (u.cursorPosChanged) {
    // Each duplication reports the pointer as visible only while it is on
    // that output: the pointer is shown if any output has it.
    o.cursorVisible = u.cursorVisible;
    bool visible = false;
    for (const Output& other : outputs)
      visible = visible || other.cursorVisible;
    if (visible != cursorVisible) {
      cursorVisible = visible;
      if (!cursorVisible) {
        // Hidden cursor (e.g. a video player): send a transparent one.
        static const rdr::U8 empty[4] = { 0, 0, 0, 0 };
        server->setCursor(1, 1, rfb::Point(0, 0), empty);
      }
    }
    rfb::Point pos = u.cursorPos.translate(o.rect.tl);
    if ((u.cursorVisible || outputs.size() == 1) &&
        (pos.x != lastCursorPos.x || pos.y != lastCursorPos.y)) {
      lastCursorPos = pos;
      server->setCursorPos(lastCursorPos, false);
    }
  }
}

void WinDesktop::captureOnce(unsigned timeoutMs)
{
  const bool virtualMode = sessionMode == SessionMode::VirtualDisplay;
  bool consoleResize = false;
  bool waited = false;

  int stride;
  rdr::U8* fb = pb->getBufferRW(pb->getRect(), &stride);

  // Every output is polled each round; one of them, in turn, blocks in
  // AcquireNextFrame for the frame interval and the others only check.
  const size_t n = outputs.size();
  for (size_t k = 0; k < n; k++) {
    Output& o = outputs[(waitTurn + k) % n];
    DxgiCapture& c = *o.capture;

    if (!o.open) {
      // Desktop switch, display off, monitor still arriving, etc.
      if (GetTickCount() - o.lastRetry < (virtualMode ? 250u : 1000u) ||
          !openOutput(o))
        continue;
      server->add_changed(o.rect);
      if (!virtualMode) {
        // The framebuffer follows the monitor; resize after this round.
        consoleResize = true;
        continue;
      }
    }

    // A stalled output is tried only now and then: each attempt can hold
    // this thread for seconds, and input and connections wait meanwhile.
    if (!o.stall.due(GetTickCount64()))
      continue;

    // Each output writes straight into its own part of the framebuffer.
    rdr::U8* base = fb + ((size_t)o.rect.tl.y * stride + o.rect.tl.x) * 4;
    CaptureUpdate update;
    const unsigned asked = waited ? 0 : timeoutMs;
    const ULONGLONG started = GetTickCount64();
    DxgiCapture::Result r = c.acquire(asked, base, stride, update);
    waited = true;
    const ULONGLONG ended = GetTickCount64();
    switch (o.stall.attempted(ended, ended - started)) {
    case CaptureStall::Change::Began: {
      char msg[512];
      snprintf(msg, sizeof(msg),
               "%s: Windows held a capture %llu ms (asked to wait %u ms) and "
               "delivers no frames. Capture is retried every few seconds; "
               "connections and input are served meanwhile. If the screen "
               "stays black, restart Windows.",
               o.gdiName.empty() ? c.outputName().c_str() : o.gdiName.c_str(),
               (unsigned long long)(ended - started), asked);
      vlog.error("%s", msg);
      events::virtualDisplayStalled(msg);
      break;
    }
    case CaptureStall::Change::Ended:
      vlog.info("%s: capture returns in time again",
                o.gdiName.empty() ? c.outputName().c_str() : o.gdiName.c_str());
      break;
    case CaptureStall::Change::None:
      break;
    }

    switch (r) {
    case DxgiCapture::Result::NoChange:
      break;
    case DxgiCapture::Result::Reinitialized:
      // The next acquire copies the whole screen.
      if (!virtualMode) {
        consoleResize = true;
      } else if (c.width() != o.rect.width() || c.height() != o.rect.height()) {
        vlog.error("%s changed to %dx%d outside the client's layout",
                   o.gdiName.c_str(), c.width(), c.height());
        c.shutdown();
        o.open = false;
      }
      break;
    case DxgiCapture::Result::Failed:
      vlog.error("Capture failed: %s", c.lastError().c_str());
      c.shutdown();
      o.open = false;
      break;
    case DxgiCapture::Result::Updated:
      for (const CaptureUpdate::Move& m : update.moves)
        server->add_copied(rfb::Region(m.dest.translate(o.rect.tl)), m.delta);
      if (!update.changed.is_empty()) {
        rfb::Region changed(update.changed);
        changed.translate(o.rect.tl);
        server->add_changed(changed);
      }
      applyCursor(update, o);
      break;
    }
  }

  pb->commitBufferRW(pb->getRect());
  if (n)
    waitTurn = (waitTurn + 1) % n;

  if (!waited && timeoutMs)
    Sleep(timeoutMs);

  if (consoleResize && outputs[0].open) {
    DxgiCapture& c = *outputs[0].capture;
    desktopOrigin = c.origin();
    resizeFramebuffer(c.width(), c.height());
    setInputRect();
    server->add_changed(pb->getRect());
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
    followInputDesktop();
    if (GetTickCount64() >= nextOwnerCheck)
      enforceSessionOwner();
    if (clipboardOn)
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
  // The service stops this worker when the console moves to another
  // session and starts one there at once: the web clients should connect
  // again by themselves, as after a dropped connection.
  if (serviceWorker && WTSGetActiveConsoleSessionId() != ownSession) {
    vlog.info("The console moved to another session; asking the web clients to reconnect");
    // Also as the websocket close code: the notice below can be lost.
    ws_request_reconnect();
    server->closeClientsForReconnect("The Windows console moved to another session");
    // Let the notices reach the websocket layer before the process exits.
    const ULONGLONG until = GetTickCount64() + 300;
    while (GetTickCount64() < until)
      pollSockets(50);
  }
  vlog.info("Event loop stopped");
}

///////////////////////////////////////////////////////////////////////////
// SDesktop

void WinDesktop::holdDisplay(bool hold)
{
  if (!powerRequest) {
    if (!hold)
      return;
    static wchar_t reason[] = L"KasmVNC: a browser is connected to this desktop";
    REASON_CONTEXT ctx = {};
    ctx.Version = POWER_REQUEST_CONTEXT_VERSION;
    ctx.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    ctx.Reason.SimpleReasonString = reason;
    powerRequest = PowerCreateRequest(&ctx);
    if (powerRequest == INVALID_HANDLE_VALUE)
      powerRequest = nullptr;
    if (!powerRequest) {
      vlog.error("PowerCreateRequest failed (error %lu)", GetLastError());
      return;
    }
  }
  if (hold) {
    // Turns a display that is already off back on, then keeps it on.
    SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    if (!PowerSetRequest(powerRequest, PowerRequestDisplayRequired) ||
        !PowerSetRequest(powerRequest, PowerRequestSystemRequired))
      vlog.error("PowerSetRequest failed (error %lu)", GetLastError());
  } else {
    PowerClearRequest(powerRequest, PowerRequestDisplayRequired);
    PowerClearRequest(powerRequest, PowerRequestSystemRequired);
  }
}

void WinDesktop::start(rfb::VNCServer* /*vs*/)
{
  vlog.debug("First client connected, starting capture");
  running = true;
  holdDisplay(true);
  reopenOutputs();
}

void WinDesktop::stop()
{
  vlog.debug("Last client gone, pausing capture");
  running = false;
  holdDisplay(false);
  input.releaseAll();
  // Free the duplications (and their GPU resources) while nobody watches.
  // virtual_display keeps the monitors, so windows stay where they are.
  closeOutputs();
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

  if (sessionMode == SessionMode::VirtualDisplay)
    return setVirtualScreenLayout(fb_width, fb_height, layout);

  if (layout.num_screens() != 1)
    return rfb::resultInvalid;

  MONITORINFOEXW mi;
  memset(&mi, 0, sizeof(mi));
  mi.cbSize = sizeof(mi);
  POINT pt = { desktopOrigin.x, desktopOrigin.y };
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
  reopenOutputs();
  return rfb::resultSuccess;
}

void WinDesktop::handleClipboardAnnounceBinary(const unsigned num,
                                               const char mimes[][32])
{
  followInputDesktop();
  if (!clipboardOn) {
    vlog.info("Ignoring the client's clipboard while desktop %s has the "
              "input", inputDesktop.name().c_str());
    return;
  }
  clipboard.clientAnnounced(server, num, mimes);
}

void WinDesktop::clearLocalClipboards()
{
  if (!clipboardOn)
    return;
  if (OpenClipboard(NULL)) {
    EmptyClipboard();
    CloseClipboard();
  }
}

///////////////////////////////////////////////////////////////////////////
// InputHandler

void WinDesktop::keyEvent(rdr::U32 keysym, rdr::U32 keycode, bool down)
{
  // SendInput reaches only the thread's desktop: follow a switch that
  // capture has not noticed yet.
  followInputDesktop();
  input.keyEvent(keysym, keycode, down);
}

void WinDesktop::pointerEvent(const rfb::Point& pos, int buttonMask,
                              const bool skipClick, const bool skipRelease,
                              int scrollX, int scrollY)
{
  followInputDesktop();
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
  followInputDesktop();
  POINT cur;
  if (!GetCursorPos(&cur))
    cur.x = cur.y = 0;
  rfb::Point rel = input.toFramebuffer(rfb::Point(cur.x, cur.y));
  rel = rfb::Point(rel.x + dx, rel.y + dy);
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
  followInputDesktop();
  input.touchEvent(x, y, type, id);
}
