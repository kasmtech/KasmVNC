/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "SsoBroker.h"

#include <windows.h>
#include <dpapi.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <stdio.h>

#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <network/identity.h>
#include <rfb/Configuration.h>
#include <rfb/LogWriter.h>
#include <rfb/ServerCore.h>

#include "EventLog.h"
#include "InputDesktop.h"
#include "SsoHandoff.h"
#include "SsoProtocol.h"

using namespace kasmwin;

static rfb::LogWriter vlog("SSO");

static rfb::StringParameter ssoMode("SsoMode",
  "Single sign-on into the Windows console after a web login: none, or "
  "password (the password Windows just accepted for the web login signs "
  "the same account in, or unlocks it, through the KasmVNC credential "
  "provider; needs IdentitySource os and sslOnly)",
  "none");

namespace {

  struct Ticket {
    std::vector<BYTE> blob;     // the protocol message, CryptProtectMemory'd
    DWORD length = 0;           // message bytes within blob
    ULONGLONG expires = 0;      // GetTickCount64
    std::string address, user;
    const char* scenario = "";
    DWORD session = 0;
  };

  struct State {
    std::mutex mutex;
    std::optional<Ticket> ticket;
    HANDLE wake = nullptr;      // auto-reset: a new ticket, or stop
    bool running = false;       // the pipe thread owns the pipe
    bool stopping = false;
    std::thread thread;
    bool active = false;        // configured: hooks installed
    std::string switchUser;     // sso::switchRequest()
    ULONGLONG switchExpires = 0;
    std::optional<Ticket> switchTicket;  // for the worker after the switch
    HANDLE handoffOut = nullptr;         // pipe to the service (setHandoffPipe)
  };

  State& state()
  {
    static State* s = new State();
    return *s;
  }

  void wipe(std::vector<BYTE>& v)
  {
    if (!v.empty())
      SecureZeroMemory(v.data(), v.size());
    v.clear();
  }

  void append(std::vector<BYTE>& msg, const std::wstring& s)
  {
    const UINT32 chars = (UINT32)s.size();
    const BYTE* c = (const BYTE*)&chars;
    msg.insert(msg.end(), c, c + sizeof(chars));
    const BYTE* p = (const BYTE*)s.data();
    msg.insert(msg.end(), p, p + chars * sizeof(wchar_t));
  }

  std::string narrow(const std::wstring& w)
  {
    if (w.empty())
      return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0)
      WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
  }

  bool waitIo(HANDLE h, OVERLAPPED* ov, BOOL ok, DWORD timeoutMs, DWORD* done)
  {
    if (!ok && GetLastError() != ERROR_IO_PENDING)
      return false;
    if (WaitForSingleObject(ov->hEvent, timeoutMs) != WAIT_OBJECT_0) {
      CancelIoEx(h, ov);
      GetOverlappedResult(h, ov, done, TRUE);
      return false;
    }
    return GetOverlappedResult(h, ov, done, FALSE) != FALSE;
  }

  // The client must be System32\LogonUI.exe, running as SYSTEM in this
  // worker's session. Returns the refusal reason, or nullptr if trusted.
  const char* checkClient(HANDLE pipe, DWORD session, ULONG& pid)
  {
    ULONG clientSession = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || !GetNamedPipeClientSessionId(pipe, &clientSession))
      return "the client process cannot be identified";
    if (clientSession != session)
      return "the client runs in another session";

    if (!ImpersonateNamedPipeClient(pipe))
      return "the client token cannot be read";
    HANDLE tok = nullptr;
    const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tok);
    RevertToSelf();
    if (!opened)
      return "the client token cannot be read";
    BYTE buf[256];
    DWORD got = 0;
    const bool system = GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &got) &&
                        IsWellKnownSid(((TOKEN_USER*)buf)->User.Sid, WinLocalSystemSid);
    CloseHandle(tok);
    if (!system)
      return "the client is not SYSTEM";

    wchar_t expected[MAX_PATH];
    const UINT n = GetSystemDirectoryW(expected, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16)
      return "the system directory is unknown";
    wcscat_s(expected, L"\\LogonUI.exe");
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
      return "the client process cannot be opened";
    wchar_t image[MAX_PATH];
    DWORD len = MAX_PATH;
    const bool logonUi = QueryFullProcessImageNameW(proc, 0, image, &len) && _wcsicmp(image, expected) == 0;
    CloseHandle(proc);
    return logonUi ? nullptr : "the client is not System32\\LogonUI.exe";
  }

  // One connected client: check it, then hand over the ticket once.
  void serveClient(HANDLE pipe, OVERLAPPED& ov, const std::wstring& pipeName, DWORD session)
  {
    DWORD n = 0;
    BYTE hello[16] = {};
    ResetEvent(ov.hEvent);
    if (!waitIo(pipe, &ov, ReadFile(pipe, hello, sizeof(hello), nullptr, &ov), kasmsso::kIoTimeoutMs, &n) ||
        n != kasmsso::kMagicLen || memcmp(hello, kasmsso::kHello, kasmsso::kMagicLen) != 0) {
      vlog.info("A client of %s sent no valid hello", narrow(pipeName).c_str());
      return;
    }
    ULONG pid = 0;
    if (const char* why = checkClient(pipe, session, pid)) {
      vlog.error("Refused process %lu on %s: %s", pid, narrow(pipeName).c_str(), why);
      events::ssoPipeClientRejected(narrow(pipeName), pid, why);
      return;
    }

    std::optional<Ticket> t;
    {
      State& s = state();
      std::lock_guard<std::mutex> lock(s.mutex);
      if (s.ticket && GetTickCount64() < s.ticket->expires)
        t = std::move(s.ticket);
      s.ticket.reset();
    }
    if (!t)
      return;
    if (!CryptUnprotectMemory(t->blob.data(), (DWORD)t->blob.size(), CRYPTPROTECTMEMORY_SAME_PROCESS)) {
      vlog.error("Cannot decrypt the single sign-on ticket (error %lu)", GetLastError());
      wipe(t->blob);
      return;
    }
    ResetEvent(ov.hEvent);
    const bool sent = waitIo(pipe, &ov, WriteFile(pipe, t->blob.data(), t->length, nullptr, &ov),
                             kasmsso::kIoTimeoutMs, &n) && n == t->length;
    wipe(t->blob);
    if (!sent) {
      vlog.error("Sending the single sign-on ticket to LogonUI (process %lu) failed", pid);
      return;
    }
    // Let the provider read before the pipe is disconnected.
    BYTE tail[4];
    ResetEvent(ov.hEvent);
    waitIo(pipe, &ov, ReadFile(pipe, tail, sizeof(tail), nullptr, &ov), kasmsso::kIoTimeoutMs, &n);
    vlog.info("Single sign-on ticket for %s (%s) handed to LogonUI (process %lu)",
              t->user.c_str(), t->scenario, pid);
    events::ssoTicketDelivered(t->address, t->user, t->scenario, t->session);
  }

  // The pipe exists only while a ticket waits: the provider polls for it.
  void servePipe()
  {
    State& s = state();
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const std::wstring pipeName = kasmsso::kPipePrefix + std::to_wstring(session);

    PSECURITY_DESCRIPTOR sd = nullptr;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(kasmsso::kPipeSddl, SDDL_REVISION_1, &sd, nullptr)) {
      SECURITY_ATTRIBUTES sa = { sizeof(sa), sd, FALSE };
      // First instance: nobody else may have created this name before us.
      pipe = CreateNamedPipeW(pipeName.c_str(),
                              PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                              PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                              1, kasmsso::kMaxMessage, kasmsso::kMaxMessage, 0, &sa);
      LocalFree(sd);
    }
    if (pipe == INVALID_HANDLE_VALUE) {
      vlog.error("Cannot create %s (error %lu); no single sign-on", narrow(pipeName).c_str(), GetLastError());
      std::lock_guard<std::mutex> lock(s.mutex);
      if (s.ticket)
        wipe(s.ticket->blob);
      s.ticket.reset();
      s.running = false;
      return;
    }

    OVERLAPPED ov = {};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool pending = false;
    for (;;) {
      ULONGLONG remain = 0;
      {
        std::lock_guard<std::mutex> lock(s.mutex);
        const ULONGLONG now = GetTickCount64();
        if (s.ticket && !s.stopping && now >= s.ticket->expires) {
          vlog.info("Single sign-on ticket for %s expired unused", s.ticket->user.c_str());
          events::ssoTicketExpired(s.ticket->address, s.ticket->user, s.ticket->scenario, s.ticket->session);
          wipe(s.ticket->blob);
          s.ticket.reset();
        }
        if (s.stopping || !s.ticket) {
          if (s.ticket)
            wipe(s.ticket->blob);
          s.ticket.reset();
          s.running = false;   // a new offer joins this thread and starts another
          break;
        }
        remain = s.ticket->expires - now;
      }
      if (!pending) {
        ResetEvent(ov.hEvent);
        if (ConnectNamedPipe(pipe, &ov) || GetLastError() == ERROR_PIPE_CONNECTED)
          SetEvent(ov.hEvent);
        else if (GetLastError() != ERROR_IO_PENDING) {
          vlog.error("Waiting on %s failed (error %lu)", narrow(pipeName).c_str(), GetLastError());
          std::lock_guard<std::mutex> lock(s.mutex);
          if (s.ticket)
            wipe(s.ticket->blob);
          s.ticket.reset();
          s.running = false;
          break;
        }
        pending = true;
      }
      HANDLE handles[2] = { ov.hEvent, s.wake };
      const DWORD w = WaitForMultipleObjects(2, handles, FALSE, (DWORD)remain);
      if (w != WAIT_OBJECT_0)
        continue;   // a new ticket, stop, or expiry: decided at the top
      pending = false;
      DWORD n = 0;
      if (GetOverlappedResult(pipe, &ov, &n, FALSE) || GetLastError() == ERROR_PIPE_CONNECTED)
        serveClient(pipe, ov, pipeName, session);
      DisconnectNamedPipe(pipe);
    }
    if (pending) {
      DWORD n = 0;
      CancelIoEx(pipe, &ov);
      GetOverlappedResult(pipe, &ov, &n, TRUE);
    }
    CloseHandle(ov.hEvent);
    CloseHandle(pipe);
  }

  std::string inputDesktopName()
  {
    HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!desk)
      return std::string();
    const std::string name = desktopName(desk);
    CloseDesktop(desk);
    return name;
  }

  bool sameAccount(const std::wstring& domain, const std::wstring& user, const std::vector<unsigned char>& sid)
  {
    const std::wstring full = domain.empty() ? user : domain + L"\\" + user;
    BYTE buf[SECURITY_MAX_SID_SIZE];
    DWORD sidLen = sizeof(buf), domLen = 0;
    SID_NAME_USE use;
    LookupAccountNameW(nullptr, full.c_str(), buf, &sidLen, nullptr, &domLen, &use);
    std::wstring dom(domLen ? domLen : 1, L'\0');
    sidLen = sizeof(buf);
    if (!LookupAccountNameW(nullptr, full.c_str(), buf, &sidLen, &dom[0], &domLen, &use))
      return false;
    return !sid.empty() && EqualSid((PSID)buf, (PSID)sid.data());
  }

  const char* protect(Ticket& t);

  // The provider message for login, protected for this process, valid for
  // kTicketLifetimeMs. Returns the refusal reason, or nullptr.
  const char* makeTicket(const kasm::identity::OsLogin& login, Ticket& t)
  {
    if (login.user.size() > kasmsso::kMaxFieldChars || login.domain.size() > kasmsso::kMaxFieldChars ||
        login.password.empty() || login.password.size() > kasmsso::kMaxFieldChars)
      return "user name, domain or password too long for the ticket";
    t.blob.assign(kasmsso::kTicketMagic, kasmsso::kTicketMagic + kasmsso::kMagicLen);
    append(t.blob, login.user);
    append(t.blob, login.domain);
    append(t.blob, login.password);
    return protect(t);
  }

  // Pads and encrypts t.blob, whose first t.length bytes (set here when
  // zero) are the message, and sets the expiry. Returns the refusal
  // reason, or nullptr.
  const char* protect(Ticket& t)
  {
    if (!t.length)
      t.length = (DWORD)t.blob.size();
    t.blob.resize((t.length + CRYPTPROTECTMEMORY_BLOCK_SIZE - 1) / CRYPTPROTECTMEMORY_BLOCK_SIZE *
                  CRYPTPROTECTMEMORY_BLOCK_SIZE, 0);
    if (!CryptProtectMemory(t.blob.data(), (DWORD)t.blob.size(), CRYPTPROTECTMEMORY_SAME_PROCESS)) {
      wipe(t.blob);
      vlog.error("Cannot protect the single sign-on ticket (error %lu)", GetLastError());
      return "the ticket cannot be protected in memory";
    }
    t.expires = GetTickCount64() + kasmsso::kTicketLifetimeMs;
    return nullptr;
  }

  void offer(Ticket&& t);

  // Runs on the connection thread that just checked the password.
  // Whether onLogin() would issue a ticket now: this worker is on the
  // console, nobody is signed in there or the session is locked, and no
  // ticket is pending. The identity code then checks a cached Basic login
  // with Windows again, so a reconnect to a locked console unlocks it.
  bool loginWanted()
  {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (WTSGetActiveConsoleSessionId() != session)
      return false;
    {
      State& s = state();
      std::lock_guard<std::mutex> lock(s.mutex);
      if (s.stopping || (s.ticket && GetTickCount64() < s.ticket->expires))
        return false;
      if (!s.switchUser.empty() && GetTickCount64() < s.switchExpires)
        return false;         // a switch of user is under way
    }
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx,
                                     (LPWSTR*)&info, &bytes) || !info || info->Level != 1) {
      if (info)
        WTSFreeMemory(info);
      return false;
    }
    const WTSINFOEX_LEVEL1_W& l1 = info->Data.WTSInfoExLevel1;
    const bool wanted = l1.UserName[0] == L'\0' || l1.SessionFlags == WTS_SESSIONSTATE_LOCK;
    WTSFreeMemory(info);
    return wanted;
  }

  void onLogin(const kasm::identity::OsLogin& login)
  {
    const std::string user = login.id.user, address = login.ip;
    if (!login.id.write) {
      events::ssoRefused(address, user, "view-only login");
      return;
    }
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (WTSGetActiveConsoleSessionId() != session) {
      events::ssoRefused(address, user, "this worker is not on the console session");
      return;
    }
    // The session state decides, not the input desktop: Windows 11 shows
    // the lock screen on the user's Default desktop and switches to
    // Winlogon only while the password box is up.

    const char* scenario = nullptr;
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx,
                                     (LPWSTR*)&info, &bytes) || !info || info->Level != 1) {
      if (info)
        WTSFreeMemory(info);
      events::ssoRefused(address, user, "the console session cannot be queried");
      return;
    }
    const WTSINFOEX_LEVEL1_W& l1 = info->Data.WTSInfoExLevel1;
    const std::wstring consoleUser = l1.UserName, consoleDomain = l1.DomainName;
    const LONG flags = l1.SessionFlags;
    WTSFreeMemory(info);
    if (consoleUser.empty()) {
      scenario = "logon";
    } else if (!sameAccount(consoleDomain, consoleUser, login.sid) && flags == WTS_SESSIONSTATE_LOCK) {
      // Switch user, as at a locked PC. WinDesktop decides whether it may
      // (no connection of the signed-in account) and disconnects the
      // session; this login signs in at the sign-in screen that follows.
      // That screen is in a new session, with a new worker: this one hands
      // the ticket to the service when it switches (handOffSwitchTicket).
      Ticket t;
      const char* why = makeTicket(login, t);
      if (why)
        events::ssoRefused(address, user, why);   // the switch still happens
      t.address = address;
      t.user = user;
      t.scenario = "logon";
      State& s = state();
      std::lock_guard<std::mutex> lock(s.mutex);
      s.switchUser = user;
      s.switchExpires = GetTickCount64() + kasmsso::kTicketLifetimeMs;
      if (s.switchTicket)
        wipe(s.switchTicket->blob);
      s.switchTicket.reset();
      if (!why)
        s.switchTicket = std::move(t);
      vlog.info("%s asks to switch user away from %s's locked session", user.c_str(),
                narrow(consoleDomain + L"\\" + consoleUser).c_str());
      return;
    } else if (!sameAccount(consoleDomain, consoleUser, login.sid)) {
      vlog.info("No single sign-on for %s: %s is signed in on the console", user.c_str(),
                narrow(consoleDomain + L"\\" + consoleUser).c_str());
      events::ssoRefused(address, user, "another account is signed in on the console");
      return;
    } else if (flags == WTS_SESSIONSTATE_LOCK) {
      scenario = "unlock";
    } else {
      // The account's own session is unlocked (its desktop, a UAC prompt or
      // the Ctrl+Alt+Del screen). Nothing to sign in to.
      const std::string desk = inputDesktopName();
      vlog.debug("No single sign-on for %s: session not locked (input desktop %s)", user.c_str(),
                 desk.empty() ? "unknown" : desk.c_str());
      return;
    }

    Ticket t;
    if (const char* why = makeTicket(login, t)) {
      events::ssoRefused(address, user, why);
      return;
    }
    t.address = address;
    t.user = user;
    t.scenario = scenario;
    t.session = session;
    offer(std::move(t));
  }

  // Makes t the ticket waiting for LogonUI in this worker's session, and
  // starts the pipe for it.
  void offer(Ticket&& t)
  {
    const std::string user = t.user, address = t.address;
    const char* scenario = t.scenario;
    const DWORD session = t.session;
    State& s = state();
    std::unique_lock<std::mutex> lock(s.mutex);
    if (s.stopping) {
      wipe(t.blob);
      return;
    }
    if (s.ticket)
      wipe(s.ticket->blob);   // the latest login wins
    s.ticket = std::move(t);
    if (!s.running) {
      std::thread old = std::move(s.thread);
      s.running = true;
      lock.unlock();
      if (old.joinable())
        old.join();           // it has stopped using the pipe name
      lock.lock();
      s.thread = std::thread(servePipe);
    } else {
      SetEvent(s.wake);
    }
    lock.unlock();
    vlog.info("Single sign-on ticket for %s (%s, session %lu) waiting for LogonUI", user.c_str(), scenario,
              session);
    events::ssoTicketIssued(address, user, scenario, session);
  }

  const std::wstring providerKey =
    std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\") +
    kasmsso::kProviderClsid;
  const std::wstring clsidKey = std::wstring(L"SOFTWARE\\Classes\\CLSID\\") + kasmsso::kProviderClsid;

  bool providerRegistered()
  {
    HKEY h = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, providerKey.c_str(), 0, KEY_READ, &h) != ERROR_SUCCESS)
      return false;
    RegCloseKey(h);
    return true;
  }

  LSTATUS setString(const std::wstring& key, const wchar_t* name, const std::wstring& value)
  {
    HKEY h = nullptr;
    LSTATUS rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h,
                                 nullptr);
    if (rc != ERROR_SUCCESS)
      return rc;
    rc = RegSetValueExW(h, name, 0, REG_SZ, (const BYTE*)value.c_str(),
                        (DWORD)((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return rc;
  }

  std::wstring providerDllPath()
  {
    wchar_t exe[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
      return std::wstring();
    std::wstring dir(exe, n);
    const size_t slash = dir.find_last_of(L'\\');
    if (slash == std::wstring::npos)
      return std::wstring();
    return dir.substr(0, slash + 1) + kasmsso::kProviderDll;
  }

  std::wstring widen(const std::string& s)
  {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? n : 0, L'\0');
    if (n > 0)
      MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
  }

  // A user account's binary SID, or empty.
  std::vector<unsigned char> userSid(const std::string& name)
  {
    const std::wstring w = widen(name);
    BYTE buf[SECURITY_MAX_SID_SIZE];
    DWORD sidLen = sizeof(buf), domLen = 0;
    SID_NAME_USE use;
    LookupAccountNameW(nullptr, w.c_str(), buf, &sidLen, nullptr, &domLen, &use);
    std::wstring dom(domLen ? domLen : 1, L'\0');
    sidLen = sizeof(buf);
    if (w.empty() || !LookupAccountNameW(nullptr, w.c_str(), buf, &sidLen, &dom[0], &domLen, &use) ||
        use != SidTypeUser)
      return {};
    return std::vector<unsigned char>(buf, buf + GetLengthSid(buf));
  }

  // Web Log out with "desktop": signs the account out of Windows when it is
  // the one signed in to this worker's console session. Programs in the
  // session are closed; unsaved work is lost (the web client warns first).
  bool signOutDesktop(const std::string& user, const char* ip, const char*& reason)
  {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (WTSGetActiveConsoleSessionId() != session) {
      reason = "this worker is not on the console session";
      return false;
    }
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx,
                                     (LPWSTR*)&info, &bytes) || !info || info->Level != 1) {
      if (info)
        WTSFreeMemory(info);
      reason = "the console session cannot be queried";
      return false;
    }
    const std::wstring consoleUser = info->Data.WTSInfoExLevel1.UserName;
    const std::wstring consoleDomain = info->Data.WTSInfoExLevel1.DomainName;
    WTSFreeMemory(info);
    if (consoleUser.empty()) {
      reason = "nobody is signed in to Windows";
      return false;
    }
    if (!sameAccount(consoleDomain, consoleUser, userSid(user))) {
      reason = "another Windows account is signed in";
      return false;
    }
    const std::string owner = narrow(consoleDomain + L"\\" + consoleUser);
    if (!WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, session, FALSE)) {
      vlog.error("Signing %s out of session %lu failed (error %lu)", owner.c_str(), session, GetLastError());
      reason = "Windows refused the sign-out";
      return false;
    }
    vlog.info("Signed %s out of Windows (session %lu) at the web user's request", owner.c_str(), session);
    events::desktopSignedOut(ip ? ip : "", user, owner, session);
    return true;
  }

} // namespace

bool sso::configure(bool serviceWorker, bool tlsRequired, std::string& error)
{
  std::string mode = (const char*)ssoMode;
  if (mode == "none")
    return true;
  if (mode != "password" && mode != "auto") {
    error = "SsoMode must be auto, none or password, not '" + mode + "'";
    return false;
  }
  // auto: password when everything it needs is in place, otherwise none.
  // Only an explicit password turns a missing piece into an error.
  if (mode == "auto") {
    const char* missing = nullptr;
    if (std::string((const char*)rfb::Server::identitySource) != "os")
      missing = "IdentitySource is not os";
    else if (!tlsRequired)
      missing = "TLS is not required";
    else if (!providerRegistered())
      missing = "the credential provider is not registered";
    if (missing) {
      if (serviceWorker)
        vlog.info("SsoMode auto: single sign-on is off (%s)", missing);
      return true;
    }
    mode = "password";
    if (serviceWorker)
      vlog.info("SsoMode auto: single sign-on with the Windows password is on");
  }
  if (std::string((const char*)rfb::Server::identitySource) != "os") {
    error = "SsoMode password needs IdentitySource os: only a password Windows has accepted is passed on";
    return false;
  }
  if (!tlsRequired) {
    error = "SsoMode password needs sslOnly: Windows passwords must not travel without TLS";
    return false;
  }
  if (!serviceWorker) {
    vlog.info("SsoMode password works only under the KasmVNC service; ignored");
    return true;
  }
  if (!providerRegistered()) {
    vlog.error("SsoMode password: the KasmVNC credential provider is not registered "
               "(kasmvncserver -InstallCredentialProvider); users get the normal Windows sign-in");
    events::ssoProviderMissing();
  }

  State& s = state();
  s.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!s.wake) {
    error = "SsoMode password: cannot create an event";
    return false;
  }
  kasm::identity::setOsLoginHook(onLogin);
  kasm::identity::setOsLoginWanted(loginWanted);
  kasm::identity::setDesktopSignOut(signOutDesktop);
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    s.active = true;
  }
  vlog.info("Single sign-on: password (web logins sign the same Windows account in or unlock it)");
  return true;
}

bool sso::active()
{
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  return s.active && !s.stopping;
}

std::string sso::switchRequest()
{
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  if (s.switchUser.empty() || GetTickCount64() >= s.switchExpires)
    return std::string();
  return s.switchUser;
}

void sso::clearSwitchRequest()
{
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.switchUser.clear();
  s.switchExpires = 0;
  if (s.switchTicket)
    wipe(s.switchTicket->blob);
  s.switchTicket.reset();
}

int sso::installProvider()
{
  const std::wstring dll = providerDllPath();
  if (dll.empty() || GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "%s is missing next to kasmvncserver.exe\n", narrow(kasmsso::kProviderDll).c_str());
    return 1;
  }
  // COM class first, then the provider list: LogonUI never sees a provider
  // it cannot create.
  LSTATUS rc = setString(clsidKey, nullptr, L"KasmVNC Credential Provider");
  if (rc == ERROR_SUCCESS)
    rc = setString(clsidKey + L"\\InprocServer32", nullptr, dll);
  if (rc == ERROR_SUCCESS)
    rc = setString(clsidKey + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
  if (rc == ERROR_SUCCESS)
    rc = setString(providerKey, nullptr, L"KasmVNC");
  if (rc != ERROR_SUCCESS) {
    fprintf(stderr, "Registering the credential provider failed (error %ld)%s\n", (long)rc,
            rc == ERROR_ACCESS_DENIED ? "; run from an elevated prompt" : "");
    return 1;
  }
  fprintf(stderr, "Registered the KasmVNC credential provider (%s).\n"
                  "It shows nothing on the sign-in screen until SsoMode is password and a web login "
                  "hands it a ticket. A sign-in or lock screen that is already showing does not "
                  "load it: it takes effect at the next one (switch user, sign out, or restart).\n",
          narrow(dll).c_str());
  return 0;
}

int sso::uninstallProvider()
{
  LSTATUS a = RegDeleteTreeW(HKEY_LOCAL_MACHINE, providerKey.c_str());
  LSTATUS b = RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidKey.c_str());
  bool ok = true;
  for (LSTATUS rc : { a, b }) {
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
      fprintf(stderr, "Removing the credential provider registration failed (error %ld)%s\n", (long)rc,
              rc == ERROR_ACCESS_DENIED ? "; run from an elevated prompt" : "");
      ok = false;
    }
  }
  if (ok)
    fprintf(stderr, "The KasmVNC credential provider is no longer registered. LogonUI may keep the DLL "
                    "loaded until the sign-in screen restarts.\n");
  return ok ? 0 : 1;
}

void sso::shutdown()
{
  State& s = state();
  kasm::identity::setDesktopSignOut(nullptr);
  kasm::identity::setOsLoginWanted(nullptr);
  kasm::identity::setOsLoginHook(nullptr);
  std::thread t;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    s.stopping = true;
    if (s.switchTicket)
      wipe(s.switchTicket->blob);
    s.switchTicket.reset();
    if (s.ticket)
      wipe(s.ticket->blob);
    s.ticket.reset();
    if (s.wake)
      SetEvent(s.wake);
    t = std::move(s.thread);
  }
  if (t.joinable())
    t.join();
}

void sso::setHandoffPipe(void* out)
{
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.handoffOut = (HANDLE)out;
}

void sso::handOffSwitchTicket()
{
  State& s = state();
  std::optional<Ticket> t;
  HANDLE out = nullptr;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    t = std::move(s.switchTicket);
    s.switchTicket.reset();
    out = s.handoffOut;
  }
  if (!t)
    return;
  if (!out || GetTickCount64() >= t->expires) {
    wipe(t->blob);
    return;
  }
  if (!CryptUnprotectMemory(t->blob.data(), (DWORD)t->blob.size(), CRYPTPROTECTMEMORY_SAME_PROCESS)) {
    vlog.error("Cannot decrypt the single sign-on ticket for the switch of user (error %lu)", GetLastError());
    wipe(t->blob);
    return;
  }
  ssohandoff::Handoff h;
  h.address = t->address;
  h.user = t->user;
  h.ticket.assign(t->blob.begin(), t->blob.begin() + t->length);
  wipe(t->blob);
  std::vector<BYTE> msg = ssohandoff::encode(h);
  wipe(h.ticket);
  DWORD n = 0;
  // The service made the pipe's buffer larger than any message: this
  // write does not wait for the service to read.
  const bool sent = !msg.empty() && WriteFile(out, msg.data(), (DWORD)msg.size(), &n, nullptr) &&
                    n == msg.size();
  const DWORD err = GetLastError();
  wipe(msg);
  if (sent)
    vlog.info("Single sign-on ticket for %s handed to the service for the sign-in screen after the switch",
              h.user.c_str());
  else
    vlog.error("Handing the single sign-on ticket for %s to the service failed (error %lu)", h.user.c_str(), err);
}

void sso::adoptHandoff(void* in)
{
  if (!in)
    return;
  std::vector<BYTE> buf(ssohandoff::kMaxMessage + 1);
  DWORD total = 0, n = 0;
  // The service wrote the whole message and closed its end: read to EOF.
  while (total < buf.size() &&
         ReadFile((HANDLE)in, buf.data() + total, (DWORD)(buf.size() - total), &n, nullptr) && n > 0)
    total += n;
  CloseHandle((HANDLE)in);
  ssohandoff::Handoff h;
  const bool ok = ssohandoff::decode(buf.data(), total, h);
  wipe(buf);
  if (!ok || h.ticket.size() < kasmsso::kMagicLen || h.ticket.size() > kasmsso::kMaxMessage ||
      memcmp(h.ticket.data(), kasmsso::kTicketMagic, kasmsso::kMagicLen) != 0) {
    vlog.error("The single sign-on ticket from the previous worker is malformed; not used");
    wipe(h.ticket);
    return;
  }
  const char* why = nullptr;
  DWORD session = 0;
  ProcessIdToSessionId(GetCurrentProcessId(), &session);
  if (!active()) {
    why = "single sign-on is off";
  } else if (WTSGetActiveConsoleSessionId() != session) {
    why = "this worker is not on the console session";
  } else {
    WTSINFOEXW* info = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, (LPWSTR*)&info,
                                     &bytes) || !info || info->Level != 1)
      why = "the console session cannot be queried";
    else if (info->Data.WTSInfoExLevel1.UserName[0] != L'\0')
      why = "an account is already signed in to this session";
    if (info)
      WTSFreeMemory(info);
  }
  if (why) {
    vlog.info("Single sign-on ticket for %s from the switch of user not used: %s", h.user.c_str(), why);
    events::ssoRefused(h.address, h.user, why);
    wipe(h.ticket);
    return;
  }
  Ticket t;
  t.blob = std::move(h.ticket);
  h.ticket.clear();
  if (const char* failed = protect(t)) {
    events::ssoRefused(h.address, h.user, failed);
    return;
  }
  t.address = h.address;
  t.user = h.user;
  t.scenario = "logon";
  t.session = session;
  offer(std::move(t));
}
