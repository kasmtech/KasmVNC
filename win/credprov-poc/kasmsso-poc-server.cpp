// One-shot ticket server for the credential provider PoC.
//
// Reads three lines from stdin -- user, domain ("." for a local account),
// password -- and hands them once to the KasmVNC credential provider running
// inside LogonUI on the active console session, then exits. The password is
// never accepted on the command line and never printed.
//
// Usage (elevated): kasmsso-poc-server.exe [timeout-seconds]   (default 300)
//
// In the real design this role belongs to the KasmVNC service, which would
// issue a ticket after a successful web login (identity_source: os).

#include <windows.h>
#include <sddl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>

#include "poc-protocol.h"

static void Say(const char *fmt, ...)
{
  SYSTEMTIME st;
  GetLocalTime(&st);
  printf("%02u:%02u:%02u ", st.wHour, st.wMinute, st.wSecond);
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  printf("\n");
  fflush(stdout);
}

static std::wstring Widen(const std::string &s)
{
  if (s.empty())
    return {};
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                              (int)s.size(), nullptr, 0);
  if (n <= 0)
    return {};
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

static void Wipe(std::string &s)
{
  if (!s.empty())
    SecureZeroMemory(&s[0], s.size());
  s.clear();
}

static void Wipe(std::wstring &s)
{
  if (!s.empty())
    SecureZeroMemory(&s[0], s.size() * sizeof(wchar_t));
  s.clear();
}

static bool ReadStdinLines(std::string lines[3])
{
  std::string all;
  char buf[512];
  DWORD n;
  HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
  while (ReadFile(in, buf, sizeof(buf), &n, nullptr) && n > 0) {
    all.append(buf, n);
    if (all.size() > 4096)
      break;
  }
  SecureZeroMemory(buf, sizeof(buf));
  size_t pos = 0;
  int got = 0;
  for (; got < 3 && pos <= all.size(); got++) {
    size_t nl = all.find('\n', pos);
    std::string line = all.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    lines[got] = line;
    Wipe(line);
    if (nl == std::string::npos) {
      got++;
      break;
    }
    pos = nl + 1;
  }
  Wipe(all);
  return got == 3 && !lines[0].empty() && !lines[2].empty();
}

static bool WaitIo(HANDLE h, OVERLAPPED *ov, BOOL ok, DWORD timeoutMs, DWORD *done)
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

// The client must be LogonUI.exe from System32, running as SYSTEM, in the
// session that currently owns the physical console.
static bool ClientTrusted(HANDLE pipe)
{
  if (!ImpersonateNamedPipeClient(pipe)) {
    Say("client check: impersonation failed (%lu)", GetLastError());
    return false;
  }
  HANDLE tok = nullptr;
  BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tok);
  RevertToSelf();
  if (!opened) {
    Say("client check: no client token (%lu)", GetLastError());
    return false;
  }
  BYTE ubuf[256];
  DWORD got = 0;
  bool system = GetTokenInformation(tok, TokenUser, ubuf, sizeof(ubuf), &got) &&
                IsWellKnownSid(((TOKEN_USER *)ubuf)->User.Sid, WinLocalSystemSid);
  CloseHandle(tok);
  if (!system) {
    Say("client check: client is not SYSTEM");
    return false;
  }

  ULONG pid = 0, session = 0;
  if (!GetNamedPipeClientProcessId(pipe, &pid) ||
      !GetNamedPipeClientSessionId(pipe, &session)) {
    Say("client check: no client pid/session (%lu)", GetLastError());
    return false;
  }
  DWORD console = WTSGetActiveConsoleSessionId();
  if (session != console) {
    Say("client check: client session %lu is not the console session %lu",
        session, console);
    return false;
  }

  wchar_t expected[MAX_PATH];
  UINT n = GetSystemDirectoryW(expected, MAX_PATH);
  if (n == 0 || n >= MAX_PATH - 16)
    return false;
  wcscat_s(expected, L"\\LogonUI.exe");
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) {
    Say("client check: cannot open client pid %lu (%lu)", pid, GetLastError());
    return false;
  }
  wchar_t image[MAX_PATH];
  DWORD len = MAX_PATH;
  bool ok = QueryFullProcessImageNameW(proc, 0, image, &len) &&
            _wcsicmp(image, expected) == 0;
  CloseHandle(proc);
  if (!ok) {
    Say("client check: pid %lu is not LogonUI.exe", pid);
    return false;
  }
  Say("client check: LogonUI pid %lu, session %lu: trusted", pid, session);
  return true;
}

static void AppendField(std::vector<BYTE> &msg, const std::wstring &s)
{
  UINT32 chars = (UINT32)s.size();
  const BYTE *c = (const BYTE *)&chars;
  msg.insert(msg.end(), c, c + 4);
  const BYTE *p = (const BYTE *)s.data();
  msg.insert(msg.end(), p, p + chars * sizeof(wchar_t));
}

int wmain(int argc, wchar_t **argv)
{
  DWORD timeoutSec = argc > 1 ? (DWORD)_wtoi(argv[1]) : 300;
  if (timeoutSec == 0 || timeoutSec > 3600)
    timeoutSec = 300;

  std::string lines[3];
  if (!ReadStdinLines(lines)) {
    Say("expected three lines on stdin: user, domain, password");
    for (auto &l : lines)
      Wipe(l);
    return 2;
  }
  std::wstring user = Widen(lines[0]), domain = Widen(lines[1]),
               password = Widen(lines[2]);
  for (auto &l : lines)
    Wipe(l);
  if (user.empty() || password.empty() || user.size() > kasmsso::kMaxFieldChars ||
      domain.size() > kasmsso::kMaxFieldChars ||
      password.size() > kasmsso::kMaxFieldChars) {
    Say("invalid ticket fields");
    Wipe(password);
    return 2;
  }

  std::vector<BYTE> msg(kasmsso::kTicketMagic, kasmsso::kTicketMagic + kasmsso::kMagicLen);
  AppendField(msg, user);
  AppendField(msg, domain);
  AppendField(msg, password);
  Wipe(password);

  // SYSTEM only: LogonUI runs as SYSTEM. We already hold the handle.
  PSECURITY_DESCRIPTOR sd = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;GA;;;SY)", SDDL_REVISION_1, &sd, nullptr)) {
    Say("security descriptor failed (%lu)", GetLastError());
    return 1;
  }
  SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
  HANDLE pipe = CreateNamedPipeW(
      kasmsso::kPipeName,
      PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
      1, kasmsso::kMaxMessage, kasmsso::kMaxMessage, 0, &sa);
  LocalFree(sd);
  if (pipe == INVALID_HANDLE_VALUE) {
    Say("cannot create pipe (%lu); is another server running?", GetLastError());
    SecureZeroMemory(msg.data(), msg.size());
    return 1;
  }

  OVERLAPPED ov = {};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ULONGLONG deadline = GetTickCount64() + timeoutSec * 1000ULL;
  Say("ticket for %ls\\%ls waiting up to %lus for LogonUI",
      domain.empty() ? L"." : domain.c_str(), user.c_str(), timeoutSec);

  int rc = 3;
  while (GetTickCount64() < deadline) {
    DWORD n = 0;
    ResetEvent(ov.hEvent);
    BOOL ok = ConnectNamedPipe(pipe, &ov);
    DWORD remain = (DWORD)(deadline - GetTickCount64());
    if (!ok && GetLastError() == ERROR_PIPE_CONNECTED)
      ok = TRUE, SetEvent(ov.hEvent);
    if (!WaitIo(pipe, &ov, ok, remain, &n))
      break;

    BYTE hello[16] = {};
    ResetEvent(ov.hEvent);
    bool served = false;
    if (WaitIo(pipe, &ov, ReadFile(pipe, hello, sizeof(hello), nullptr, &ov),
               kasmsso::kIoTimeoutMs, &n) &&
        n == kasmsso::kMagicLen &&
        memcmp(hello, kasmsso::kHello, kasmsso::kMagicLen) == 0 &&
        ClientTrusted(pipe)) {
      ResetEvent(ov.hEvent);
      if (WaitIo(pipe, &ov,
                 WriteFile(pipe, msg.data(), (DWORD)msg.size(), nullptr, &ov),
                 kasmsso::kIoTimeoutMs, &n) &&
          n == msg.size()) {
        // Wait for the client to close its end.
        BYTE tail[4];
        ResetEvent(ov.hEvent);
        WaitIo(pipe, &ov, ReadFile(pipe, tail, sizeof(tail), nullptr, &ov),
               kasmsso::kIoTimeoutMs, &n);
        served = true;
      }
    }
    DisconnectNamedPipe(pipe);
    if (served) {
      Say("ticket delivered");
      rc = 0;
      break;
    }
    Say("client rejected; still waiting");
  }
  if (rc == 3)
    Say("timed out; no ticket delivered");

  SecureZeroMemory(msg.data(), msg.size());
  CloseHandle(ov.hEvent);
  CloseHandle(pipe);
  return rc;
}
