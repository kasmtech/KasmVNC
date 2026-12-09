/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// WinClipboard - bridges the Windows clipboard and KasmVNC's binary
// clipboard (text/plain, text/html, image/png), mirroring what
// unix/xserver/hw/vnc/vncSelection.c does for X11 selections.
//
// A helper thread owns a message-only window registered with
// AddClipboardFormatListener and only raises a flag. All reads, writes
// and calls into the VNC server happen on the main thread.

#ifndef KASMWIN_WINCLIPBOARD_H
#define KASMWIN_WINCLIPBOARD_H

#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

namespace rfb { class VNCServerST; }

namespace kasmwin {

  class WinClipboard {
  public:
    // allowedMimes: the DLP_ClipTypes list (comma separated). text/plain
    // is always allowed, as on Linux.
    explicit WinClipboard(const char* allowedMimes);
    ~WinClipboard();

    bool start();
    void stop();

    // Main thread: if the local clipboard changed since the last call,
    // push its contents to the clients.
    void poll(rfb::VNCServerST* server);

    // Main thread: a client announced new clipboard contents.
    void clientAnnounced(rfb::VNCServerST* server, unsigned num,
                         const char mimes[][32]);

    // Event that is signalled when the local clipboard changes, for
    // waking the main loop.
    HANDLE changeEvent() const { return event; }

  private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    void threadMain();
    bool allowed(const char* mime) const;
    bool openClipboard();

    std::vector<std::string> mimes;
    std::thread thread;
    std::atomic<HWND> hwnd;
    std::atomic<bool> changed;
    HANDLE event;
    HANDLE ready;
    DWORD ownSequence;
    UINT cfHtml, cfPng;
  };

}

#endif
