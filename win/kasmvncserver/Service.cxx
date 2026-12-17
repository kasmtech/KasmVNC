/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "Service.h"

#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <dpapi.h>

#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <memory>
#include <vector>

#include <rfb/LogWriter.h>

#include "EventLog.h"
#include "PolicyRegistry.h"
#include "ServicePolicy.h"
#include "SsoHandoff.h"
#include "SsoProtocol.h"
#include "Setup.h"
#include "VirtualDisplay.h"
#include "WinDesktop.h"

using namespace kasmwin;

static rfb::LogWriter vlog("Service");

const wchar_t* const kasmwin::serviceName = L"KasmVNC";
static const wchar_t* const displayName = L"KasmVNC Server";
static const wchar_t* const description =
  L"Shares this computer's console, including the Windows sign-in screen, "
  L"with web browsers (KasmVNC).";

// Full control for SYSTEM and Administrators only, not inherited from
// %ProgramData% (whose default lets every user create files).
static const wchar_t* const dataDirSddl = L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";

// The service object: Administrators manage it; SYSTEM, interactive users
// and services may query it. Nobody else may start, stop or reconfigure it.
// (The same as Windows' default for a new service, made explicit.)
static const wchar_t* const serviceSddl =
  L"D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)"
  L"(A;;CCLCSWLOCRRC;;;IU)(A;;CCLCSWLOCRRC;;;SU)";

namespace {

  std::string narrow(const std::wstring& w)
  {
    if (w.empty())
      return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
  }

  std::wstring widen(const std::string& s)
  {
    if (s.empty())
      return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
  }

  std::string lastErrorText(const char* what, DWORD e = GetLastError())
  {
    char buf[256];
    snprintf(buf, sizeof(buf), "%s failed (error %lu)", what, e);
    return buf;
  }

  std::wstring exePath()
  {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
      DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
      if (n < buf.size())
        return std::wstring(buf.data(), n);
      buf.resize(buf.size() * 2);
    }
  }

  std::wstring parentDir(const std::wstring& path)
  {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : path.substr(0, slash);
  }

  struct ScHandle {
    SC_HANDLE h;
    explicit ScHandle(SC_HANDLE h_ = nullptr) : h(h_) {}
    ~ScHandle() { if (h) CloseServiceHandle(h); }
    operator SC_HANDLE() const { return h; }
  };

  struct LocalMem {
    void* p = nullptr;
    ~LocalMem() { if (p) LocalFree(p); }
  };

  bool sidIs(PSID sid, WELL_KNOWN_SID_TYPE type)
  {
    return IsWellKnownSid(sid, type) != FALSE;
  }

  // TrustedInstaller owns system folders such as Program Files.
  bool isTrustedInstaller(PSID sid)
  {
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text))
      return false;
    bool ti = wcscmp(text, L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464") == 0;
    LocalFree(text);
    return ti;
  }

  // A service running as SYSTEM must not load anything a non-administrator
  // can replace or add (an exe or DLL in a user-writable folder is a
  // privilege escalation). Reports the first account other than SYSTEM,
  // Administrators or TrustedInstaller that may write to 'path'.
  bool writableByOthers(const std::wstring& path, std::string& who)
  {
    PACL dacl = nullptr;
    LocalMem sd;
    DWORD rc = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                     nullptr, nullptr, &dacl, nullptr, &sd.p);
    if (rc != ERROR_SUCCESS) {
      who = lastErrorText("GetNamedSecurityInfo", rc);
      return true;
    }
    if (!dacl) {
      who = "everyone (no DACL)";
      return true;
    }
    const ACCESS_MASK write = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
                              FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE |
                              WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD i = 0; i < dacl->AceCount; i++) {
      ACE_HEADER* ace = nullptr;
      if (!GetAce(dacl, i, (void**)&ace) || ace->AceType != ACCESS_ALLOWED_ACE_TYPE)
        continue;
      if (ace->AceFlags & INHERIT_ONLY_ACE)
        continue;
      ACCESS_ALLOWED_ACE* allowed = (ACCESS_ALLOWED_ACE*)ace;
      PSID sid = &allowed->SidStart;
      if (!(allowed->Mask & write))
        continue;
      if (sidIs(sid, WinLocalSystemSid) || sidIs(sid, WinBuiltinAdministratorsSid) ||
          isTrustedInstaller(sid))
        continue;
      LPWSTR text = nullptr;
      who = ConvertSidToStringSidW(sid, &text) ? narrow(text) : std::string("an unknown account");
      if (text)
        LocalFree(text);
      return true;
    }
    return false;
  }

  bool applyProtectedDacl(const std::wstring& path, std::string& error)
  {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(dataDirSddl, SDDL_REVISION_1, &sd, nullptr)) {
      error = lastErrorText("ConvertStringSecurityDescriptorToSecurityDescriptor");
      return false;
    }
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);

    // Administrators become the owner, so an account that created the
    // folder before the service was installed cannot change it back.
    BYTE adminSid[SECURITY_MAX_SID_SIZE];
    DWORD adminSize = sizeof(adminSid);
    CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminSid, &adminSize);

    // Every file and folder below gets the same inherited DACL: explicit
    // entries someone added earlier are removed.
    std::vector<wchar_t> p(path.begin(), path.end());
    p.push_back(L'\0');
    DWORD rc = TreeResetNamedSecurityInfoW(p.data(), SE_FILE_OBJECT,
                                           OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
                                             PROTECTED_DACL_SECURITY_INFORMATION,
                                           adminSid, nullptr, dacl, nullptr, FALSE, nullptr,
                                           ProgressInvokeNever, nullptr);
    LocalFree(sd);
    if (rc != ERROR_SUCCESS) {
      error = lastErrorText("TreeResetNamedSecurityInfo", rc);
      return false;
    }
    return true;
  }

  // The SoftwareSASGeneration policy: 1 = services, 2 = Ease of Access
  // applications, 3 = both. SendSAS from a service needs 1 or 3.
  DWORD softwareSasPolicy()
  {
    DWORD value = 0, size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System",
                     L"SoftwareSASGeneration", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
      return 0;
    return value;
  }

  bool sasAllowedForServices(DWORD policy) { return policy == 1 || policy == 3; }
}

std::wstring kasmwin::serviceDataDir()
{
  wchar_t buf[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"ProgramData", buf, MAX_PATH);
  std::wstring base = (n && n < MAX_PATH) ? std::wstring(buf, n) : std::wstring(L"C:\\ProgramData");
  return base + L"\\KasmVNC";
}

bool kasmwin::secureDataDir(std::string& error)
{
  const std::wstring dir = serviceDataDir();
  for (const std::wstring& d : { dir, dir + L"\\logs" }) {
    if (!CreateDirectoryW(d.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
      error = lastErrorText(("CreateDirectory " + narrow(d)).c_str());
      return false;
    }
  }
  return applyProtectedDacl(dir, error);
}

///////////////////////////////////////////////////////////////////////////
// Command line verbs

// Everything about the service object beyond CreateService: description,
// failure actions, required privileges and its DACL. Shared by
// -InstallService and -ConfigureService (which the MSI runs after its
// ServiceInstall row), so both install paths configure it identically.
// Returns false if any step failed (each failure is printed).
static bool configureServiceObject(SC_HANDLE svc)
{
  bool failed = false;
  auto warn = [](const char* what) {
    fprintf(stderr, "Warning: %s\n", lastErrorText(what).c_str());
    return true;
  };
  SERVICE_DESCRIPTIONW desc = { const_cast<LPWSTR>(description) };
  if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc))
    failed = warn("Setting the description");

  // Restart after a crash: 5 s, 10 s, then every 30 s; forget after a day.
  SC_ACTION actions[3] = { { SC_ACTION_RESTART, 5000 }, { SC_ACTION_RESTART, 10000 },
                           { SC_ACTION_RESTART, 30000 } };
  SERVICE_FAILURE_ACTIONSW failure = {};
  failure.dwResetPeriod = 24 * 3600;
  failure.cActions = 3;
  failure.lpsaActions = actions;
  if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure))
    failed = warn("Setting the failure actions");
  SERVICE_FAILURE_ACTIONS_FLAG flag = { TRUE };
  if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag))
    failed = warn("Setting the failure actions flag");

  // Least privilege: of LocalSystem's privileges the service keeps those
  // it needs to start the worker in another session (Tcb for the token's
  // session id, AssignPrimaryToken and IncreaseQuota for
  // CreateProcessAsUser). The worker gets none of them.
  static const wchar_t privileges[] =
    L"SeTcbPrivilege\0SeAssignPrimaryTokenPrivilege\0SeIncreaseQuotaPrivilege\0"
    L"SeChangeNotifyPrivilege\0SeCreateGlobalPrivilege\0SeImpersonatePrivilege\0";
  SERVICE_REQUIRED_PRIVILEGES_INFOW required = { const_cast<LPWSTR>(privileges) };
  if (!ChangeServiceConfig2W(svc, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &required))
    failed = warn("Limiting the service's privileges");

  PSECURITY_DESCRIPTOR sd = nullptr;
  if (ConvertStringSecurityDescriptorToSecurityDescriptorW(serviceSddl, SDDL_REVISION_1, &sd, nullptr)) {
    if (!SetServiceObjectSecurity(svc, DACL_SECURITY_INFORMATION, sd))
      failed = warn("SetServiceObjectSecurity");
    LocalFree(sd);
  } else {
    failed = warn("Parsing the service security descriptor");
  }

  return !failed;
}

int kasmwin::installService()
{
  const std::wstring exe = exePath();
  const std::wstring dir = parentDir(exe);
  std::string who;
  if (writableByOthers(dir, who) || writableByOthers(exe, who)) {
    fprintf(stderr,
            "Refusing to install: %s can write to %s.\n"
            "The service runs as SYSTEM, so its folder must be writable by SYSTEM and\n"
            "Administrators only. Install KasmVNC under %%ProgramFiles%% (for example\n"
            "C:\\Program Files\\KasmVNC) and run the install from there.\n",
            who.c_str(), narrow(dir).c_str());
    return 1;
  }

  std::string error;
  std::string groupError;
  if (!setup::ensureGroups(groupError))
    fprintf(stderr, "Warning: cannot create the local group \"KasmVNC Users\": %s\n", groupError.c_str());
  if (!secureDataDir(error)) {
    fprintf(stderr, "Cannot prepare %s: %s\n", narrow(serviceDataDir()).c_str(), error.c_str());
    return 1;
  }

  ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE));
  if (!scm) {
    fprintf(stderr, "%s (run this from an elevated prompt)\n", lastErrorText("OpenSCManager").c_str());
    return 1;
  }

  const std::wstring cmd = widen(quoteArgument(narrow(exe))) + L" -RunAsService";
  ScHandle svc(CreateServiceW(scm, serviceName, displayName, SERVICE_ALL_ACCESS,
                              SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                              cmd.c_str(), nullptr, nullptr, nullptr, nullptr /* LocalSystem */,
                              nullptr));
  if (!svc) {
    DWORD e = GetLastError();
    if (e == ERROR_SERVICE_EXISTS)
      fprintf(stderr, "The %ls service is already installed. Run -UninstallService first.\n", serviceName);
    else
      fprintf(stderr, "%s\n", lastErrorText("CreateService", e).c_str());
    return 1;
  }

  configureServiceObject(svc);

  // The Event Log provider and its channels (Applications and Services
  // Logs > KasmVNC). The service works without them, so only warn.
  std::string eventError;
  if (events::installManifest(eventError))
    printf("Registered the KasmVNC event channels (KasmVNC/Admin, KasmVNC/Operational).\n");
  else
    fprintf(stderr, "Warning: cannot register the event channels: %s\n", eventError.c_str());

  const std::string data = narrow(serviceDataDir());
  printf("Installed the %ls service (automatic start, LocalSystem).\n\n"
         "Configuration, certificate, passwords and logs: %s\n"
         "  kasmvnc.yaml  settings (same keys as on Linux; windows.session_mode)\n"
         "  .kasmpasswd   web logins: kasmvncpasswd.exe -u USER -w \"%s\\.kasmpasswd\"\n"
         "  self.pem      created on first start unless network.ssl names another\n"
         "  logs\\         service.log, kasmvncserver.log\n\n"
         "Start it with -StartService (or: sc start %ls).\n",
         serviceName, data.c_str(), data.c_str(), serviceName);
  if (!sasAllowedForServices(softwareSasPolicy()))
    printf("\nCtrl+Alt+Del from the browser needs the SoftwareSASGeneration policy set\n"
           "to 1 (services) or 3. It is not set, so Windows ignores the request.\n"
           "See BUILDING-windows.md, \"Windows service\".\n");
  return 0;
}

int kasmwin::configureService()
{
  std::string error;
  if (!secureDataDir(error)) {
    fprintf(stderr, "Cannot prepare %s: %s\n", narrow(serviceDataDir()).c_str(), error.c_str());
    return 1;
  }
  ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm) {
    fprintf(stderr, "%s (run this from an elevated prompt)\n", lastErrorText("OpenSCManager").c_str());
    return 1;
  }
  // SERVICE_START too: failure actions that restart the service need it
  // (ChangeServiceConfig2 fails with ERROR_ACCESS_DENIED otherwise).
  ScHandle svc(OpenServiceW(scm, serviceName,
                            SERVICE_CHANGE_CONFIG | SERVICE_START | WRITE_DAC | READ_CONTROL));
  if (!svc) {
    fprintf(stderr, "%s\n", lastErrorText("OpenService").c_str());
    return 1;
  }
  if (!configureServiceObject(svc))
    return 1;
  printf("Configured the %ls service (failure actions, privileges, permissions).\n", serviceName);
  return 0;
}

static bool waitForState(SC_HANDLE svc, DWORD want, DWORD timeoutMs)
{
  const ULONGLONG deadline = GetTickCount64() + timeoutMs;
  SERVICE_STATUS_PROCESS st;
  DWORD needed = 0;
  while (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&st, sizeof(st), &needed)) {
    if (st.dwCurrentState == want)
      return true;
    if (GetTickCount64() > deadline)
      return false;
    Sleep(250);
  }
  return false;
}

int kasmwin::uninstallService()
{
  ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  if (!scm) {
    fprintf(stderr, "%s (run this from an elevated prompt)\n", lastErrorText("OpenSCManager").c_str());
    return 1;
  }
  ScHandle svc(OpenServiceW(scm, serviceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE));
  if (!svc) {
    fprintf(stderr, "%s\n", lastErrorText("OpenService").c_str());
    return 1;
  }
  SERVICE_STATUS st;
  if (ControlService(svc, SERVICE_CONTROL_STOP, &st) && !waitForState(svc, SERVICE_STOPPED, 30000))
    fprintf(stderr, "Warning: the service did not stop within 30 s\n");
  if (!DeleteService(svc)) {
    fprintf(stderr, "%s\n", lastErrorText("DeleteService").c_str());
    return 1;
  }
  // The logged events stay readable in their .evtx files; Event Viewer
  // just cannot format their messages once the provider is gone.
  std::string eventError;
  if (!events::uninstallManifest(eventError))
    fprintf(stderr, "Warning: cannot unregister the event channels: %s\n", eventError.c_str());
  printf("Removed the %ls service. %s was left in place.\n", serviceName,
         narrow(serviceDataDir()).c_str());
  return 0;
}

int kasmwin::startService()
{
  ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  ScHandle svc(scm ? OpenServiceW(scm, serviceName, SERVICE_START | SERVICE_QUERY_STATUS) : nullptr);
  if (!svc || !StartServiceW(svc, 0, nullptr)) {
    fprintf(stderr, "%s\n", lastErrorText("Starting the service").c_str());
    return 1;
  }
  if (!waitForState(svc, SERVICE_RUNNING, 30000)) {
    fprintf(stderr, "The service did not report running within 30 s; see %s\\logs\\service.log\n",
            narrow(serviceDataDir()).c_str());
    return 1;
  }
  printf("The %ls service is running.\n", serviceName);
  return 0;
}

int kasmwin::stopService()
{
  ScHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
  ScHandle svc(scm ? OpenServiceW(scm, serviceName, SERVICE_STOP | SERVICE_QUERY_STATUS) : nullptr);
  SERVICE_STATUS st;
  if (!svc || !ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
    fprintf(stderr, "%s\n", lastErrorText("Stopping the service").c_str());
    return 1;
  }
  if (!waitForState(svc, SERVICE_STOPPED, 30000)) {
    fprintf(stderr, "The service did not stop within 30 s\n");
    return 1;
  }
  printf("The %ls service is stopped.\n", serviceName);
  return 0;
}

bool kasmwin::parseWorkerHandles(const std::vector<std::string>& args, WorkerHandles& out)
{
  if (args.size() != 2 && args.size() != 4)
    return false;
  HANDLE h[4] = {};
  for (size_t i = 0; i < args.size(); i++) {
    char* end = nullptr;
    const unsigned long long v = strtoull(args[i].c_str(), &end, 10);
    if (args[i].empty() || *end)
      return false;
    h[i] = (HANDLE)(uintptr_t)v;
  }
  out.stop = h[0];
  out.sas = h[1];
  out.handoffOut = h[2];
  out.handoffIn = h[3];
  // The events and pipes must be handles this process inherited.
  if (WaitForSingleObject(out.stop, 0) == WAIT_FAILED || WaitForSingleObject(out.sas, 0) == WAIT_FAILED)
    return false;
  if (out.handoffOut && GetFileType(out.handoffOut) != FILE_TYPE_PIPE)
    return false;
  if (out.handoffIn && GetFileType(out.handoffIn) != FILE_TYPE_PIPE)
    return false;
  return true;
}

///////////////////////////////////////////////////////////////////////////
// The service

namespace {

  const char* sessionEventName(DWORD type)
  {
    switch (type) {
    case WTS_CONSOLE_CONNECT: return "console connect";
    case WTS_CONSOLE_DISCONNECT: return "console disconnect";
    case WTS_REMOTE_CONNECT: return "remote connect";
    case WTS_REMOTE_DISCONNECT: return "remote disconnect";
    case WTS_SESSION_LOGON: return "logon";
    case WTS_SESSION_LOGOFF: return "logoff";
    case WTS_SESSION_LOCK: return "lock";
    case WTS_SESSION_UNLOCK: return "unlock";
    case WTS_SESSION_REMOTE_CONTROL: return "remote control";
    case WTS_SESSION_CREATE: return "create";
    case WTS_SESSION_TERMINATE: return "terminate";
    default: return "other";
    }
  }

  // Set by the control handler when the PC resumes from sleep; the
  // supervisor then checks the virtual display at once.
  std::atomic<bool> g_powerResumed{false};

  // Larger than any hand-off message, so the worker's single write never
  // waits for the service to read.
  const DWORD kHandoffPipeBuffer = 16384;

  void wipeBytes(std::vector<BYTE>& v)
  {
    if (!v.empty())
      SecureZeroMemory(v.data(), v.size());
    v.clear();
  }

  class Supervisor {
  public:
    Supervisor(ServiceConfig& c, bool loaded) : config(c), configOk(loaded) {}
    ~Supervisor() { cleanup(); }

    bool init();
    void run(HANDLE stopEvent, HANDLE wakeEvent);
    // Admin events for the configuration just loaded.
    void reportConfig();

  private:
    bool startWorker(DWORD session);
    void stopWorker(const char* why);
    void reapWorker();
    void handleSas();
    void openVirtualDisplay();
    void checkVirtualDisplay(ULONGLONG now);
    void reloadPolicy();
    bool waitPolicySettled(HANDLE stopEvent);
    HANDLE openWorkerLog();
    void cleanup();
    // The single sign-on ticket of a switch of user (SsoHandoff.h).
    void collectHandoff();
    HANDLE passHandoff();
    void dropHandoff();

    ServiceConfig& config;
    // A configuration (YAML or policy) that does not load runs no worker
    // until a policy change makes it load: fail closed.
    bool configOk;
    bool stopping = false;  // stopWorker() in progress: the exit is expected
    PolicyWatcher policyWatcher;
    HANDLE workerJob = nullptr;   // the running worker's own job (newWorkerJob)
    HANDLE workerStop = nullptr;
    HANDLE sasEvent = nullptr;
    PROCESS_INFORMATION worker = {};
    DWORD workerSession = 0;
    ULONGLONG workerStarted = 0;
    HANDLE handoffRead = nullptr;        // read end of the running worker's pipe
    std::vector<BYTE> pendingHandoff;    // CryptProtectMemory'd message
    DWORD pendingLength = 0;
    ULONGLONG pendingAt = 0;
    RetryBackoff restartBackoff{2000, 60000};

    std::unique_ptr<VirtualDisplay> vdisplay;
    RetryBackoff displayBackoff{2000, 30000};
    ULONGLONG nextDisplayCheck = 0;
    bool noMonitorsSeen = false;  // the last check found no monitors
  };

  bool Supervisor::init()
  {
    // Inheritable, but only into the worker (PROC_THREAD_ATTRIBUTE_HANDLE_LIST).
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    workerStop = CreateEventW(&sa, TRUE, FALSE, nullptr);
    sasEvent = CreateEventW(&sa, FALSE, FALSE, nullptr);
    if (!workerStop || !sasEvent) {
      vlog.error("%s", lastErrorText("CreateEvent").c_str());
      return false;
    }

    DWORD policy = softwareSasPolicy();
    if (!sasAllowedForServices(policy)) {
      vlog.info("SoftwareSASGeneration is %lu: Windows will ignore Ctrl+Alt+Del from the "
                "browser until it is 1 or 3", policy);
      events::sasPolicyBlocks(policy);
    }

    // Group Policy applies live: a change reloads the configuration.
    if (!policyWatcher.arm())
      vlog.error("Cannot watch HKLM\\%s; policy changes apply at the next service start",
                 policyKey);
    return true;
  }

  void Supervisor::reportConfig()
  {
    if (!configOk) {
      vlog.error("Configuration not loaded: %s", config.loadError.c_str());
      if (config.policyError)
        events::policyInvalid(config.loadError);
      else
        events::configurationError(config.loadError);
      return;
    }
    events::policyApplied(config.policySummary, config.lockedParameters);
  }

  // Group Policy writes values one at a time, and a refresh may delete
  // the key before writing it again. Wait until the key has been quiet
  // for 2 s (at most 10 s) so one refresh reloads once, and a half-written
  // policy is never applied. Returns false if the service is stopping.
  bool Supervisor::waitPolicySettled(HANDLE stopEvent)
  {
    const ULONGLONG start = GetTickCount64();
    for (;;) {
      HANDLE w[2] = { stopEvent, policyWatcher.event() };
      const DWORD r = WaitForMultipleObjects(w[1] ? 2 : 1, w, FALSE, 2000);
      if (r == WAIT_OBJECT_0)
        return false;
      if (r != WAIT_OBJECT_0 + 1)
        return true;  // quiet for 2 s
      policyWatcher.arm();
      if (GetTickCount64() - start >= 10000)
        return true;
    }
  }

  // A policy change (or a Group Policy refresh that rewrote the same
  // values). Only a real change in the effective policy, or in whether the
  // configuration loads, restarts the worker; the worker reads the new
  // configuration as it starts. Changes in kasmvnc.yaml alone still need a
  // service restart.
  void Supervisor::reloadPolicy()
  {
    const bool wasOk = configOk;
    const std::string oldPolicy = config.policySummary, oldError = config.loadError;
    const std::string oldMode = config.sessionMode, oldSize = config.virtualDisplaySize,
                      oldGpu = config.virtualDisplayGpu;
    const unsigned oldWatchdog = config.watchdogMs;

    const bool ok = config.load();
    if (ok == wasOk && config.policySummary == oldPolicy && config.loadError == oldError &&
        config.sessionMode == oldMode && config.virtualDisplaySize == oldSize &&
        config.virtualDisplayGpu == oldGpu && config.watchdogMs == oldWatchdog)
      return;

    vlog.info("Group Policy changed; reloading the configuration");
    events::policyChanged();
    stopWorker("policy changed");
    restartBackoff.succeeded();
    configOk = ok;
    reportConfig();
    if (!ok) {
      if (vdisplay) {
        vlog.info("Removing the virtual monitors");
        vdisplay.reset();
      }
      return;
    }
    if (config.sessionMode != oldMode) {
      vlog.info("Session mode changed from %s to %s", oldMode.c_str(), config.sessionMode.c_str());
      events::sessionModeChanged(oldMode.c_str(), config.sessionMode.c_str());
    }
    if (vdisplay && (!config.virtualDisplay || config.virtualDisplaySize != oldSize ||
                     config.virtualDisplayGpu != oldGpu || config.watchdogMs != oldWatchdog)) {
      vlog.info("Recreating the virtual monitors with the new settings");
      vdisplay.reset();
    }
    displayBackoff.succeeded();
  }

  void Supervisor::cleanup()
  {
    stopWorker("service stopping");
    dropHandoff();
    if (vdisplay) {
      vlog.info("Removing the virtual monitors");
      vdisplay.reset();
    }
    if (workerStop) CloseHandle(workerStop);
    if (sasEvent) CloseHandle(sasEvent);
    workerStop = sasEvent = nullptr;
  }

  // virtual_display: the service owns the monitors. Monitor 0 exists from
  // boot, so the sign-in screen has a display before anyone connects, and
  // stays while workers come and go. The worker in the console session
  // lays it out (SetDisplayConfig works only there).
  void Supervisor::openVirtualDisplay()
  {
    if (!configOk || !config.virtualDisplay || vdisplay)
      return;
    const ULONGLONG now = GetTickCount64();
    if (!displayBackoff.due(now))
      return;
    int w = 0, h = 0;
    if (!parseVirtualDisplaySize(config.virtualDisplaySize, w, h)) {
      vlog.error("VirtualDisplaySize \"%s\" is invalid; using 1920x1080",
                 config.virtualDisplaySize.c_str());
      w = 1920;
      h = 1080;
    }
    std::unique_ptr<VirtualDisplay> vd(new VirtualDisplay);
    bool ok = vd->open(config.watchdogMs);
    if (ok && !config.virtualDisplayGpu.empty() && !vd->setRenderAdapter(config.virtualDisplayGpu))
      vlog.error("%s; keeping the driver's render GPU", vd->lastError().c_str());
    ok = ok && vd->ensureMonitor(0, w, h);
    if (!ok) {
      // One Admin event per streak of failures, not one per retry.
      if (displayBackoff.failures() == 0)
        events::virtualDisplayUnavailable(vd->lastError());
      displayBackoff.failed(now);
      vlog.error("Virtual display: %s (retrying in %llu ms)", vd->lastError().c_str(),
                 (unsigned long long)displayBackoff.remaining(now));
      return;
    }
    displayBackoff.succeeded();
    vdisplay = std::move(vd);
    vlog.info("Virtual display ready: monitor 0 at %dx%d", w, h);
    char size[32];
    snprintf(size, sizeof(size), "%dx%d", w, h);
    events::virtualDisplayReady(size);
  }

  // The driver can lose its adapter while the service runs (seen after
  // sleep and resume: every request then fails with error 1168 and the
  // screen is gone until the device restarts), or IddCx can drop the
  // monitors across a power transition while the adapter stays. Drop the
  // monitors and the worker, which holds its own handle to the driver and
  // would veto a device restart, then open again: open() restarts the
  // device if the adapter is gone and adds monitor 0 back. No monitors
  // counts only when two checks 5 s apart see it: a worker changing the
  // layout removes monitors before it adds the new ones.
  void Supervisor::checkVirtualDisplay(ULONGLONG now)
  {
    const bool resumed = g_powerResumed.exchange(false);
    if (!vdisplay || (!resumed && now < nextDisplayCheck))
      return;
    nextDisplayCheck = now + 5000;
    if (vdisplay->healthy(false)) {
      if (vdisplay->healthy(true)) {
        noMonitorsSeen = false;
        return;
      }
      if (!noMonitorsSeen) {
        noMonitorsSeen = true;
        return;
      }
    }
    noMonitorsSeen = false;
    const std::string why = vdisplay->lastError();
    vlog.error("Virtual display: %s; recreating it", why.c_str());
    events::virtualDisplayUnavailable(why);
    stopWorker("the virtual display was lost");
    restartBackoff.succeeded();
    vdisplay.reset();
    displayBackoff.succeeded();
    openVirtualDisplay();
  }

  HANDLE Supervisor::openWorkerLog()
  {
    const std::wstring path = serviceDataDir() + L"\\logs\\kasmvncserver.log";
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
        (((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) > 10ull * 1024 * 1024)
      MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);

    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      vlog.error("%s", lastErrorText("Opening the worker log").c_str());
      return nullptr;
    }
    return h;
  }

  // Kill-on-close: if the service process dies, so does its worker. Each
  // worker gets a new job: Windows ties a job to the session of the first
  // process put in it and refuses (error 5) a process of any other session,
  // so a job kept for the service's lifetime refused every worker once the
  // console had moved to another session.
  static HANDLE newWorkerJob()
  {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
      vlog.error("%s", lastErrorText("CreateJobObject").c_str());
      return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                              JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
      vlog.error("%s", lastErrorText("SetInformationJobObject").c_str());
      CloseHandle(job);
      return nullptr;
    }
    return job;
  }

  bool Supervisor::startWorker(DWORD session)
  {
    HANDLE self = nullptr, restricted = nullptr, job = nullptr;
    // The single sign-on hand-off (SsoHandoff.h): a pipe this worker may
    // write for the next one, and the ticket the previous one wrote.
    HANDLE outRead = nullptr, outWrite = nullptr, inRead = nullptr;
    void* env = nullptr;
    HANDLE log = nullptr;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = nullptr;
    BOOL attrsInit = FALSE;   // DeleteProcThreadAttributeList only after a successful Initialize
    bool ok = false;
    std::string why;
    auto fail = [&](const std::string& message) {
      vlog.error("%s", message.c_str());
      why = message;
    };

    do {
      if (!OpenProcessToken(GetCurrentProcess(),
                            TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                              TOKEN_ADJUST_SESSIONID,
                            &self)) {
        fail(lastErrorText("OpenProcessToken"));
        break;
      }
      // SYSTEM, minus every privilege but SeChangeNotify: the worker
      // needs SYSTEM's identity for the Winlogon desktop and the
      // display driver, not its privileges.
      if (!CreateRestrictedToken(self, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr,
                                 &restricted)) {
        fail(lastErrorText("CreateRestrictedToken"));
        break;
      }
      if (!SetTokenInformation(restricted, TokenSessionId, &session, sizeof(session))) {
        fail(lastErrorText("SetTokenInformation(TokenSessionId)"));
        break;
      }
      if (!CreateEnvironmentBlock(&env, restricted, FALSE))
        env = nullptr;

      log = openWorkerLog();
      std::vector<HANDLE> inherit = { workerStop, sasEvent };
      if (log)
        inherit.push_back(log);
      {
        SECURITY_ATTRIBUTES pipeSa = { sizeof(pipeSa), nullptr, TRUE };
        if (CreatePipe(&outRead, &outWrite, &pipeSa, kHandoffPipeBuffer)) {
          SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
          inherit.push_back(outWrite);
          inRead = passHandoff();
          if (inRead)
            inherit.push_back(inRead);
        } else {
          vlog.error("%s", lastErrorText("CreatePipe").c_str());
          outRead = outWrite = nullptr;
          dropHandoff();
        }
      }

      // The worker joins its job as it is created, so it is never running
      // outside it. Without a job it still starts: only a crash of the
      // service would then leave it running.
      job = newWorkerJob();
      const DWORD nattrs = job ? 2 : 1;
      SIZE_T size = 0;
      InitializeProcThreadAttributeList(nullptr, nattrs, 0, &size);
      attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, size);
      if (!attrs || !(attrsInit = InitializeProcThreadAttributeList(attrs, nattrs, 0, &size)) ||
          !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                     inherit.size() * sizeof(HANDLE), nullptr, nullptr) ||
          (job && !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job,
                                             sizeof(job), nullptr, nullptr))) {
        fail(lastErrorText("UpdateProcThreadAttribute"));
        break;
      }

      STARTUPINFOEXW si = {};
      si.StartupInfo.cb = sizeof(si);
      // The interactive window station; the worker moves itself to
      // whichever of its desktops has the input.
      si.StartupInfo.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
      si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
      si.StartupInfo.hStdOutput = log;
      si.StartupInfo.hStdError = log;
      si.lpAttributeList = attrs;

      // No secrets on the command line: only the inherited handle values.
      const std::wstring exe = exePath();
      std::wstring cmd = widen(quoteArgument(narrow(exe))) + L" -ServiceWorker " +
                         std::to_wstring((uintptr_t)workerStop) + L" " +
                         std::to_wstring((uintptr_t)sasEvent);
      if (outWrite)
        cmd += L" " + std::to_wstring((uintptr_t)outWrite) + L" " + std::to_wstring((uintptr_t)inRead);
      std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
      cmdBuf.push_back(L'\0');
      const std::wstring dir = serviceDataDir();

      ResetEvent(workerStop);
      PROCESS_INFORMATION pi = {};
      auto create = [&]() {
        return CreateProcessAsUserW(restricted, exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE,
                                    CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                      EXTENDED_STARTUPINFO_PRESENT,
                                    env, dir.c_str(), &si.StartupInfo, &pi);
      };
      bool created = create();
      if (!created && job && GetLastError() == ERROR_ACCESS_DENIED) {
        // Should the job still refuse the worker, a worker outside it beats
        // none: only a crash of the service would then leave it running.
        vlog.error("%s; starting the worker outside a job",
                   lastErrorText("CreateProcessAsUser with the job").c_str());
        CloseHandle(job);
        job = nullptr;
        DeleteProcThreadAttributeList(attrs);
        attrsInit = FALSE;
        SIZE_T one = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &one);
        if (one <= size && (attrsInit = InitializeProcThreadAttributeList(attrs, 1, 0, &one)) &&
            UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                      inherit.size() * sizeof(HANDLE), nullptr, nullptr))
          created = create();
        else
          SetLastError(ERROR_ACCESS_DENIED);
      }
      if (!created) {
        fail(lastErrorText("CreateProcessAsUser"));
        break;
      }
      ResumeThread(pi.hThread);
      CloseHandle(pi.hThread);
      pi.hThread = nullptr;

      if (handoffRead)
        CloseHandle(handoffRead);
      handoffRead = outRead;
      outRead = nullptr;
      if (workerJob)
        CloseHandle(workerJob);   // a reaped worker's job (closed there); defensive
      workerJob = job;
      job = nullptr;
      worker = pi;
      workerSession = session;
      workerStarted = GetTickCount64();
      vlog.info("Started worker %lu in console session %lu", pi.dwProcessId, session);
      events::workerStarted(pi.dwProcessId, session);
      ok = true;
    } while (false);
    // Repeated failures are backed off by the caller; report the first.
    if (!ok && restartBackoff.failures() == 0)
      events::workerStartFailed(why);

    if (attrs) {
      if (attrsInit)
        DeleteProcThreadAttributeList(attrs);
      HeapFree(GetProcessHeap(), 0, attrs);
    }
    if (job) CloseHandle(job);   // a failed start: no process in it
    // The worker has its own copies; a failed start drops them all.
    if (outRead) CloseHandle(outRead);
    if (outWrite) CloseHandle(outWrite);
    if (inRead) CloseHandle(inRead);
    if (log) CloseHandle(log);
    if (env) DestroyEnvironmentBlock(env);
    if (restricted) CloseHandle(restricted);
    if (self) CloseHandle(self);
    return ok;
  }

  void Supervisor::stopWorker(const char* why)
  {
    if (!worker.hProcess)
      return;
    vlog.info("Stopping worker %lu (%s)", worker.dwProcessId, why);
    SetEvent(workerStop);
    stopping = true;
    if (WaitForSingleObject(worker.hProcess, 5000) != WAIT_OBJECT_0) {
      vlog.error("Worker %lu did not exit; terminating it", worker.dwProcessId);
      TerminateProcess(worker.hProcess, 1);
      WaitForSingleObject(worker.hProcess, 5000);
    }
    reapWorker();
    stopping = false;
  }

  // After the worker exited: the ticket it wrote when it switched user, kept
  // encrypted for the worker that starts next.
  void Supervisor::collectHandoff()
  {
    if (!handoffRead)
      return;
    DWORD avail = 0;
    if (PeekNamedPipe(handoffRead, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      std::vector<BYTE> buf(avail);
      DWORD n = 0;
      ssohandoff::Handoff h;
      const bool ok = avail <= ssohandoff::kMaxMessage && ReadFile(handoffRead, buf.data(), avail, &n, nullptr) &&
                      n == avail && ssohandoff::decode(buf.data(), n, h);
      wipeBytes(h.ticket);
      if (!ok) {
        vlog.error("Worker %lu handed over a malformed single sign-on ticket; dropped", worker.dwProcessId);
      } else {
        dropHandoff();
        pendingLength = n;
        buf.resize((n + CRYPTPROTECTMEMORY_BLOCK_SIZE - 1) / CRYPTPROTECTMEMORY_BLOCK_SIZE *
                   CRYPTPROTECTMEMORY_BLOCK_SIZE, 0);
        if (CryptProtectMemory(buf.data(), (DWORD)buf.size(), CRYPTPROTECTMEMORY_SAME_PROCESS)) {
          pendingHandoff.swap(buf);
          pendingAt = GetTickCount64();
          vlog.info("Keeping the single sign-on ticket of %s's switch of user for the next worker",
                    h.user.c_str());
        } else {
          vlog.error("%s", lastErrorText("CryptProtectMemory").c_str());
          pendingLength = 0;
        }
      }
      wipeBytes(buf);
    }
    CloseHandle(handoffRead);
    handoffRead = nullptr;
  }

  // The read end of a pipe holding the kept ticket, for the worker about to
  // start; the service forgets the ticket either way.
  HANDLE Supervisor::passHandoff()
  {
    if (pendingHandoff.empty())
      return nullptr;
    HANDLE r = nullptr, w = nullptr;
    if (!ssohandoff::fresh(pendingAt, GetTickCount64(), kasmsso::kTicketLifetimeMs)) {
      vlog.info("The single sign-on ticket of the switch of user expired before a worker started");
    } else if (!CryptUnprotectMemory(pendingHandoff.data(), (DWORD)pendingHandoff.size(),
                                     CRYPTPROTECTMEMORY_SAME_PROCESS)) {
      vlog.error("%s", lastErrorText("CryptUnprotectMemory").c_str());
    } else {
      SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
      if (CreatePipe(&r, &w, &sa, kHandoffPipeBuffer)) {
        SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0);
        DWORD n = 0;
        if (!WriteFile(w, pendingHandoff.data(), pendingLength, &n, nullptr) || n != pendingLength) {
          vlog.error("%s", lastErrorText("Writing the single sign-on hand-off").c_str());
          CloseHandle(r);
          r = nullptr;
        }
        CloseHandle(w);   // the worker reads to the end of the pipe
      } else {
        vlog.error("%s", lastErrorText("CreatePipe").c_str());
        r = nullptr;
      }
    }
    dropHandoff();
    if (r)
      vlog.info("Passing the single sign-on ticket of the switch of user to the new worker");
    return r;
  }

  void Supervisor::dropHandoff()
  {
    wipeBytes(pendingHandoff);
    pendingLength = 0;
    pendingAt = 0;
  }

  void Supervisor::reapWorker()
  {
    if (!worker.hProcess)
      return;
    collectHandoff();
    DWORD code = 0;
    GetExitCodeProcess(worker.hProcess, &code);
    const ULONGLONG ran = GetTickCount64() - workerStarted;
    vlog.info("Worker %lu exited with 0x%08lx after %llu s", worker.dwProcessId, code,
              (unsigned long long)(ran / 1000));
    // A worker that dies right away (bad configuration, port in use)
    // is restarted with growing delays; one that ran for a while, or
    // ended with its session, at once.
    const ULONGLONG now = GetTickCount64();
    if (ran < 10000 && code != 0)
      restartBackoff.failed(now);
    else
      restartBackoff.succeeded();
    // An exit the service did not ask for, with an error code: a crash
    // (0xC...), a fatal error, or a configuration the worker rejected.
    // Not one Windows caused by ending the worker's session.
    if (endedByWindows(code))
      vlog.info("Worker %lu was ended by Windows with its session", worker.dwProcessId);
    else if (code != 0 && !stopping)
      events::workerFailed(worker.dwProcessId, code, ran / 1000, restartBackoff.remaining(now));
    CloseHandle(worker.hProcess);
    worker = PROCESS_INFORMATION();
    // The worker has exited; closing its job ends anything it left in it.
    if (workerJob) {
      CloseHandle(workerJob);
      workerJob = nullptr;
    }
  }

  void Supervisor::handleSas()
  {
    typedef VOID (WINAPI *SendSASFn)(BOOL);
    static SendSASFn sendSAS = (SendSASFn)(void*)GetProcAddress(
      LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), "SendSAS");
    if (!sendSAS) {
      vlog.error("SendSAS is not available");
      return;
    }
    const DWORD policy = softwareSasPolicy();
    vlog.info("Sending Ctrl+Alt+Del (SoftwareSASGeneration %lu)", policy);
    const bool allowed = sasAllowedForServices(policy);
    if (!allowed)
      vlog.info("Windows ignores it unless SoftwareSASGeneration is 1 or 3");
    sendSAS(FALSE);
    events::ctrlAltDelRequested(policy, allowed ? "sent" : "sent, but Windows ignores it");
  }

  void Supervisor::run(HANDLE stopEvent, HANDLE wakeEvent)
  {
    for (;;) {
      openVirtualDisplay();
      checkVirtualDisplay(GetTickCount64());

      const DWORD console = WTSGetActiveConsoleSessionId();
      const ULONGLONG now = GetTickCount64();
      // Without a loadable configuration no worker runs (fail closed).
      const WorkerAction action = configOk
        ? decideWorker(worker.hProcess != nullptr, workerSession, console)
        : (worker.hProcess ? WorkerAction::Stop : WorkerAction::None);
      switch (action) {
      case WorkerAction::None:
        break;
      case WorkerAction::Stop:
        stopWorker(configOk ? "no console session" : "invalid configuration");
        break;
      case WorkerAction::Restart:
        events::workerSessionChanged(workerSession, console);
        stopWorker("the console moved to another session");
        restartBackoff.succeeded();
        [[fallthrough]];
      case WorkerAction::Start:
        if (restartBackoff.due(now) && !startWorker(console))
          restartBackoff.failed(now);
        break;
      }

      DWORD timeout = 2000;
      if (!worker.hProcess && restartBackoff.remaining(now) && restartBackoff.remaining(now) < timeout)
        timeout = (DWORD)restartBackoff.remaining(now);
      HANDLE waits[5] = { stopEvent, wakeEvent, sasEvent, policyWatcher.event(), worker.hProcess };
      // Without a policy watcher event, slot 3 repeats the wake event.
      if (!waits[3])
        waits[3] = wakeEvent;
      DWORD n = worker.hProcess ? 5 : 4;
      DWORD r = WaitForMultipleObjects(n, waits, FALSE, timeout);
      if (r == WAIT_OBJECT_0)
        break;
      if (r == WAIT_OBJECT_0 + 2)
        handleSas();
      if (r == WAIT_OBJECT_0 + 3 && waits[3] != wakeEvent) {
        // Re-arm first, so a change during the reload is not missed.
        policyWatcher.arm();
        if (!waitPolicySettled(stopEvent))
          break;
        reloadPolicy();
      }
      if (r == WAIT_OBJECT_0 + 4)
        reapWorker();
    }
  }

  ServiceConfig* g_config = nullptr;
  SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
  SERVICE_STATUS g_status = {};
  HANDLE g_stopEvent = nullptr;
  HANDLE g_wakeEvent = nullptr;

  void reportStatus(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHint = 0)
  {
    static DWORD checkPoint = 1;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exitCode;
    g_status.dwWaitHint = waitHint;
    g_status.dwControlsAccepted = state == SERVICE_START_PENDING
                                    ? 0
                                    : SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN |
                                        SERVICE_ACCEPT_SESSIONCHANGE | SERVICE_ACCEPT_POWEREVENT;
    g_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkPoint++;
    SetServiceStatus(g_statusHandle, &g_status);
  }

  DWORD WINAPI handlerEx(DWORD control, DWORD type, LPVOID data, LPVOID)
  {
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
      reportStatus(SERVICE_STOP_PENDING, NO_ERROR, 15000);
      SetEvent(g_stopEvent);
      return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE: {
      const WTSSESSION_NOTIFICATION* n = (const WTSSESSION_NOTIFICATION*)data;
      vlog.info("Session %lu: %s", n ? n->dwSessionId : 0, sessionEventName(type));
      events::windowsSessionEvent(n ? n->dwSessionId : 0, sessionEventName(type));
      SetEvent(g_wakeEvent);
      return NO_ERROR;
    }
    case SERVICE_CONTROL_POWEREVENT:
      if (type == PBT_APMRESUMEAUTOMATIC) {
        vlog.info("The system resumed from sleep");
        g_powerResumed = true;
        SetEvent(g_wakeEvent);
      }
      return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
      return NO_ERROR;
    default:
      return ERROR_CALL_NOT_IMPLEMENTED;
    }
  }

  void WINAPI serviceMain(DWORD, LPWSTR*)
  {
    g_statusHandle = RegisterServiceCtrlHandlerExW(serviceName, handlerEx, nullptr);
    if (!g_statusHandle)
      return;
    reportStatus(SERVICE_START_PENDING, NO_ERROR, 10000);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    std::string error;
    if (!secureDataDir(error))
      vlog.error("Cannot secure %s: %s", narrow(serviceDataDir()).c_str(), error.c_str());

    // An invalid configuration does not stop the service: it runs no
    // worker and waits for a policy change that fixes it (or a restart
    // after kasmvnc.yaml is fixed), with the reason in the Admin channel.
    const bool loaded = g_config->load();
    if (!loaded)
      vlog.error("Invalid configuration; no worker runs until it is fixed");

    {
      Supervisor supervisor(*g_config, loaded);
      if (!supervisor.init()) {
        reportStatus(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR);
        return;
      }
      reportStatus(SERVICE_RUNNING);
      vlog.info("Service running (%s)", g_config->sessionMode.c_str());
      events::serviceStarted(g_config->sessionMode.c_str(), __DATE__ " " __TIME__);
      supervisor.reportConfig();
      supervisor.run(g_stopEvent, g_wakeEvent);
      vlog.info("Service stopping");
    }
    events::serviceStopped();
    reportStatus(SERVICE_STOPPED);
  }
}

int kasmwin::runService(ServiceConfig& config)
{
  g_config = &config;
  SERVICE_TABLE_ENTRYW table[] = {
    { const_cast<LPWSTR>(serviceName), serviceMain },
    { nullptr, nullptr },
  };
  if (!StartServiceCtrlDispatcherW(table)) {
    DWORD e = GetLastError();
    if (e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT)
      fprintf(stderr, "-RunAsService is for the service control manager; use -InstallService "
                      "and -StartService\n");
    else
      fprintf(stderr, "%s\n", lastErrorText("StartServiceCtrlDispatcher", e).c_str());
    return 1;
  }
  return 0;
}
