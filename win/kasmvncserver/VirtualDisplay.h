/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// VirtualDisplay - the server's side of the Kasm Virtual Display driver
// (session mode virtual_display). It talks to the driver only through the
// IOCTLs in kvd_ioctl.h, so no driver code is linked in.
//
// The client owns the layout: each client screen is one virtual monitor,
// monitor id = screen id. apply() makes the driver's monitors match the
// requested screens (ADD / SET_MODE / REMOVE), places them on the Windows
// desktop with SetDisplayConfig, and reports where each one is and which
// GDI device (\\.\DISPLAYn) shows it, so capture can find it by name.
//
// Needs SYSTEM or an administrator (the driver's control interface admits
// nobody else) and the console session (SetDisplayConfig).

#ifndef KASMWIN_VIRTUALDISPLAY_H
#define KASMWIN_VIRTUALDISPLAY_H

#include <windows.h>

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kvd_ioctl.h"

namespace kasmwin {

  class VirtualDisplay {
  public:
    // One wanted monitor. x/y are in the client's layout (framebuffer
    // coordinates); apply() moves the primary to the Windows origin.
    struct Request {
      unsigned id;
      int x, y, width, height;
    };

    // Where a monitor ended up.
    struct Placed {
      unsigned id;
      int x, y;               // Windows desktop coordinates
      int width, height;
      std::string gdiName;    // e.g. \\.\DISPLAY7, as DXGI reports it
    };

    VirtualDisplay();
    ~VirtualDisplay();         // removes every monitor and closes
    VirtualDisplay(const VirtualDisplay&) = delete;
    VirtualDisplay& operator=(const VirtualDisplay&) = delete;

    // Creates the driver's software device if needed (it does not survive a
    // reboot), opens the control interface, checks the protocol, removes
    // monitors a crashed predecessor left behind, and starts the heartbeat.
    // With adopt (the worker of the Windows service), monitors that are
    // already there belong to the service: they are kept, and close()
    // leaves them for the next worker.
    bool open(unsigned watchdogMs, bool adopt = false);
    void close();

    // Render GPU for every monitor: an adapter LUID "HHHHHHHH:LLLLLLLL" or
    // part of an adapter's name, e.g. "NVIDIA". Best before the first ADD.
    bool setRenderAdapter(const std::string& spec);

    // Makes the monitors match 'want' and places them. 'primary' is the id
    // of the monitor that becomes the Windows primary (at 0,0). On success
    // 'placed' holds one entry per request, in the same order.
    bool apply(const std::vector<Request>& want, unsigned primary,
               std::vector<Placed>& placed);

    // The monitors that exist now, at their current sizes, positioned as
    // Windows shows them (shifted so the layout starts at 0,0). A monitor
    // with no active display path yet gets the next free spot to the
    // right. Empty when there are none. The worker of the service starts
    // from this so it does not resize a monitor while Windows is still
    // attaching a session to it.
    bool current(std::vector<Request>& have);

    void removeAll();

    // Adds monitor 'id' at this size unless it exists. Places nothing:
    // the Windows service uses it at boot, before a worker (in the console
    // session) can lay the monitors out.
    bool ensureMonitor(unsigned id, int width, int height);

    // False when the driver no longer has a ready adapter, or when
    // 'expectMonitors' and every monitor is gone. Seen after the PC resumed
    // from sleep: the control interface stays, but every request fails
    // (error 1168) until the device restarts. Sets lastError().
    bool healthy(bool expectMonitors);

    const std::string& lastError() const { return error; }

  private:
    bool ioctl(DWORD code, const void* in, DWORD inSize,
               void* out, DWORD outSize, const char* what);
    bool status(KVD_STATUS& s);
    bool openInterface();
    bool createDevice();
    // Restarts the driver's device (as pnputil /restart-device does). Every
    // handle to the control interface must be closed first, or Windows
    // vetoes the removal.
    bool restartDevice();
    bool waitReady(KVD_STATUS& s, unsigned ms);
    bool waitForTargets(const std::vector<Request>& want, KVD_STATUS& s);
    bool setLayout(const std::vector<Request>& want, unsigned primary,
                   const KVD_STATUS& s);
    bool layoutMatches(const std::vector<Request>& want, unsigned primary,
                       const KVD_STATUS& s);
    bool locate(const std::vector<Request>& want, unsigned primary,
                const KVD_STATUS& s, std::vector<Placed>& placed);
    void pingLoop();

    HANDLE handle;
    unsigned watchdog;
    bool keep;                 // adopted: close() leaves the monitors
    std::string error;

    std::mutex ioLock;         // one IOCTL at a time (ping thread + caller)
    std::thread pinger;
    std::mutex pingLock;
    std::condition_variable pingWake;
    bool pingStop;
  };

}

#endif
