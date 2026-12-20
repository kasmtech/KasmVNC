/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// The KasmVNC Windows service.
//
// The service process runs as LocalSystem in session 0, which has no
// interactive desktop. It starts a worker, the same kasmvncserver.exe with
// -ServiceWorker, as SYSTEM in the session that owns the physical console,
// and restarts it in the new console session when the console changes
// hands (sign-out, fast user switching). The worker is the ordinary server:
// capture, input, clipboard and the web server. As SYSTEM it can follow the
// input desktop to the sign-in screen, the lock screen and the UAC prompt.
//
//   SCM -> kasmvncserver.exe -RunAsService      (session 0, LocalSystem)
//            |  job object: the worker dies with the service
//            +-> kasmvncserver.exe -ServiceWorker  (console session, SYSTEM,
//                                                   privileges removed)
//
// The service also
//   - calls SendSAS for Ctrl+Alt+Del when the worker signals an event;
//   - in virtual_display mode owns the virtual monitors and their heartbeat,
//     so a monitor exists from boot, survives worker restarts and is
//     removed by the driver's watchdog if the service dies;
//   - keeps configuration, certificate, passwords and logs in
//     %ProgramData%\KasmVNC, readable by SYSTEM and Administrators only.

#ifndef KASMWIN_SERVICE_H
#define KASMWIN_SERVICE_H

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace kasmwin {

  extern const wchar_t* const serviceName;

  // %ProgramData%\KasmVNC
  std::wstring serviceDataDir();
  // Creates the data directory and its logs folder if needed and gives
  // them a protected DACL: full control for SYSTEM and Administrators,
  // nothing for anyone else. Returns false with a message on failure.
  bool secureDataDir(std::string& error);

  // Command line verbs. Each returns the process exit code. Install and
  // uninstall also register and remove the Event Log manifest
  // (kasmvnc-events.man next to the exe).
  int installService();
  // -ConfigureService: the service settings -InstallService applies after
  // CreateService, for a service the MSI created.
  int configureService();
  int uninstallService();
  int startService();
  int stopService();

  // What the service needs from main.cxx.
  struct ServiceConfig {
    // Loads the YAML layers, the Group Policy and the parameters; false
    // on a fatal error. Called again when the policy changes.
    std::function<bool()> load;
    // Set by load() in either case:
    std::string loadError;       // why load() failed
    bool policyError = false;    // ... because of an invalid policy value
    std::string policySummary;   // "Name=value, ..." of the applied policies
    std::string lockedParameters;
    // Valid after a successful load():
    std::string sessionMode = "console";
    bool virtualDisplay = false;
    std::string virtualDisplaySize, virtualDisplayGpu;
    unsigned watchdogMs = 5000;
  };

  // -RunAsService: hands the process to the service control manager.
  int runService(ServiceConfig& config);

  // -ServiceWorker: the handles the service passed in.
  struct WorkerHandles {
    HANDLE stop = nullptr;  // signalled when the worker must exit
    HANDLE sas = nullptr;   // set by the worker to request Ctrl+Alt+Del
    // Anonymous pipes for the single sign-on ticket of a switch of user
    // (SsoHandoff.h): written by this worker for the next one, and the
    // one the previous worker wrote (null when there is none).
    HANDLE handoffOut = nullptr;
    HANDLE handoffIn = nullptr;
  };
  // The arguments after -ServiceWorker: stop sas [handoffOut handoffIn],
  // handle values in decimal; handoffIn is 0 when there is none.
  bool parseWorkerHandles(const std::vector<std::string>& args, WorkerHandles& out);

}

#endif
