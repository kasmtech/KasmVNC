/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// KasmVNC credential provider (KasmVNCCredentialProvider.dll), loaded by
// LogonUI on the sign-in and lock screens.
//
// Single sign-on (SsoMode password): after a web login whose password
// Windows accepted, the KasmVNC worker offers a one-time ticket on
// \\.\pipe\KasmVNC.sso.<session> (SsoProtocol.h). This provider polls for it,
// shows one tile while it holds a ticket and submits it at once, which signs
// the account in or unlocks it. With no ticket it enumerates zero
// credentials, so the sign-in screen is unchanged. Every other provider
// stays available.
//
// Static CRT: LogonUI loads the DLL with System32's search path and cannot
// find app-local CRT DLLs. Registered by kasmvncserver
// -InstallCredentialProvider. Disabled while the file
// %ProgramData%\KasmVNC\credential-provider-disable exists.
// Design: win/docs/authentication-and-sso.md, section 6.

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#define SECURITY_WIN32
#include <security.h>
#include <ntsecapi.h>
#include <unknwn.h>
#include <credentialprovider.h>
#include <new>
#include <stdio.h>
#include <string>

#include "SsoProtocol.h"

// kasmsso::kProviderClsid
static const CLSID CLSID_KasmVNCCredentialProvider = {
    0x561449e1, 0x928a, 0x4c0a, {0x8c, 0x97, 0xeb, 0x63, 0x77, 0x3b, 0xe1, 0xb4}};

static HINSTANCE g_module;
static LONG g_objects;
static LONG g_locks;

static const wchar_t kLogPath[] = L"%ProgramData%\\KasmVNC\\logs\\credential-provider.log";
static const wchar_t kKillSwitchPath[] = L"%ProgramData%\\KasmVNC\\credential-provider-disable";

static std::wstring Expand(const wchar_t *path)
{
  wchar_t buf[MAX_PATH];
  DWORD n = ExpandEnvironmentStringsW(path, buf, MAX_PATH);
  return n > 0 && n <= MAX_PATH ? std::wstring(buf) : std::wstring();
}

static DWORD CurrentSession()
{
  DWORD s = 0;
  ProcessIdToSessionId(GetCurrentProcessId(), &s);
  return s;
}

// ---------------------------------------------------------------- logging

// Account names and results only; never a password.
static void Log(const wchar_t *fmt, ...)
{
  wchar_t msg[1024];
  va_list ap;
  va_start(ap, fmt);
  _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
  va_end(ap);

  SYSTEMTIME st;
  GetLocalTime(&st);
  wchar_t line[1200];
  _snwprintf_s(line, _countof(line), _TRUNCATE,
               L"%04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu tid=%lu %s\r\n",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
               st.wSecond, st.wMilliseconds, GetCurrentProcessId(),
               GetCurrentThreadId(), msg);
  char utf8[2400];
  int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8),
                              nullptr, nullptr);
  if (n <= 1)
    return;
  const std::wstring path = Expand(kLogPath);
  if (path.empty())
    return;
  HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE)
    return;
  DWORD w;
  WriteFile(f, utf8, (DWORD)(n - 1), &w, nullptr);
  CloseHandle(f);
}

static bool KillSwitchSet()
{
  const std::wstring path = Expand(kKillSwitchPath);
  return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static const wchar_t *ScenarioName(CREDENTIAL_PROVIDER_USAGE_SCENARIO s)
{
  switch (s) {
  case CPUS_LOGON: return L"LOGON";
  case CPUS_UNLOCK_WORKSTATION: return L"UNLOCK";
  case CPUS_CHANGE_PASSWORD: return L"CHANGE_PASSWORD";
  case CPUS_CREDUI: return L"CREDUI";
  case CPUS_PLAP: return L"PLAP";
  default: return L"OTHER";
  }
}

static HRESULT DupString(const wchar_t *s, PWSTR *out)
{
  size_t bytes = (wcslen(s) + 1) * sizeof(wchar_t);
  *out = (PWSTR)CoTaskMemAlloc(bytes);
  if (!*out)
    return E_OUTOFMEMORY;
  memcpy(*out, s, bytes);
  return S_OK;
}

// ---------------------------------------------------------------- ticket

struct Ticket {
  std::wstring user, domain, password;
  void Wipe()
  {
    if (!password.empty())
      SecureZeroMemory(&password[0], password.size() * sizeof(wchar_t));
    password.clear();
    user.clear();
    domain.clear();
  }
};

// Overlapped I/O with a timeout, so LogonUI never hangs on a stuck server.
static bool WaitIo(HANDLE h, OVERLAPPED *ov, BOOL ok, DWORD timeoutMs,
                   DWORD *done)
{
  if (!ok) {
    DWORD e = GetLastError();
    if (e != ERROR_IO_PENDING)
      return false;
  }
  if (WaitForSingleObject(ov->hEvent, timeoutMs) != WAIT_OBJECT_0) {
    CancelIoEx(h, ov);
    GetOverlappedResult(h, ov, done, TRUE);
    return false;
  }
  return GetOverlappedResult(h, ov, done, FALSE) != FALSE;
}

// The pipe server must be kasmvncserver.exe installed next to this DLL (an
// admin-only folder), running as SYSTEM in this session: the KasmVNC
// worker. Only SYSTEM can create the pipe (its DACL), and it is the first
// instance; this check also refuses another SYSTEM process.
static bool ServerTrusted(HANDLE pipe)
{
  ULONG pid = 0, session = 0;
  if (!GetNamedPipeServerProcessId(pipe, &pid) ||
      !GetNamedPipeServerSessionId(pipe, &session)) {
    Log(L"server check: no server pid or session (%lu)", GetLastError());
    return false;
  }
  if (session != CurrentSession()) {
    Log(L"server check: pid %lu runs in session %lu", pid, session);
    return false;
  }
  wchar_t expected[MAX_PATH];
  DWORD n = GetModuleFileNameW(g_module, expected, MAX_PATH);
  if (n == 0 || n >= MAX_PATH)
    return false;
  wchar_t *slash = wcsrchr(expected, L'\\');
  if (!slash)
    return false;
  slash[1] = 0;
  if (wcscat_s(expected, kasmsso::kServerExe) != 0)
    return false;

  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) {
    Log(L"server check: cannot open pid %lu (%lu)", pid, GetLastError());
    return false;
  }
  wchar_t image[MAX_PATH];
  DWORD len = MAX_PATH;
  bool ok = QueryFullProcessImageNameW(proc, 0, image, &len) &&
            _wcsicmp(image, expected) == 0;
  if (!ok)
    Log(L"server check: pid %lu image is not %s", pid, expected);

  if (ok) {
    HANDLE tok = nullptr;
    BYTE ubuf[256];
    DWORD got = 0;
    ok = OpenProcessToken(proc, TOKEN_QUERY, &tok) &&
         GetTokenInformation(tok, TokenUser, ubuf, sizeof(ubuf), &got) &&
         IsWellKnownSid(((TOKEN_USER *)ubuf)->User.Sid, WinLocalSystemSid);
    if (tok)
      CloseHandle(tok);
    if (!ok)
      Log(L"server check: pid %lu is not SYSTEM", pid);
  }
  CloseHandle(proc);
  return ok;
}

static bool ReadField(const BYTE *&p, const BYTE *end, std::wstring &out)
{
  if (end - p < 4)
    return false;
  UINT32 chars;
  memcpy(&chars, p, 4);
  p += 4;
  if (chars > kasmsso::kMaxFieldChars ||
      (size_t)(end - p) < (size_t)chars * sizeof(wchar_t))
    return false;
  out.assign((const wchar_t *)p, chars);
  p += chars * sizeof(wchar_t);
  return true;
}

// One attempt to collect a ticket. Returns false quietly when no server is
// listening, which is the normal case.
static bool FetchTicket(Ticket &t)
{
  const std::wstring name = kasmsso::kPipePrefix + std::to_wstring(CurrentSession());
  HANDLE pipe = CreateFileW(
      name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
      OPEN_EXISTING,
      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
      nullptr);
  if (pipe == INVALID_HANDLE_VALUE)
    return false;

  bool ok = false;
  BYTE buf[kasmsso::kMaxMessage];
  OVERLAPPED ov = {};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  DWORD mode = PIPE_READMODE_MESSAGE, n = 0;

  do {
    if (!ov.hEvent)
      break;
    if (!ServerTrusted(pipe))
      break;
    if (!SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr)) {
      Log(L"pipe: cannot set message mode (%lu)", GetLastError());
      break;
    }
    ResetEvent(ov.hEvent);
    if (!WaitIo(pipe, &ov,
                WriteFile(pipe, kasmsso::kHello, kasmsso::kMagicLen, nullptr,
                          &ov),
                kasmsso::kIoTimeoutMs, &n) ||
        n != kasmsso::kMagicLen) {
      Log(L"pipe: hello not sent");
      break;
    }
    ResetEvent(ov.hEvent);
    if (!WaitIo(pipe, &ov, ReadFile(pipe, buf, sizeof(buf), nullptr, &ov),
                kasmsso::kIoTimeoutMs, &n)) {
      Log(L"pipe: no ticket received (%lu)", GetLastError());
      break;
    }
    const BYTE *p = buf, *end = buf + n;
    if (n < kasmsso::kMagicLen ||
        memcmp(p, kasmsso::kTicketMagic, kasmsso::kMagicLen) != 0) {
      Log(L"pipe: bad ticket header");
      break;
    }
    p += kasmsso::kMagicLen;
    if (!ReadField(p, end, t.user) || !ReadField(p, end, t.domain) ||
        !ReadField(p, end, t.password) || p != end || t.user.empty() ||
        t.password.empty()) {
      Log(L"pipe: malformed ticket");
      t.Wipe();
      break;
    }
    ok = true;
  } while (false);

  SecureZeroMemory(buf, sizeof(buf));
  if (ov.hEvent)
    CloseHandle(ov.hEvent);
  CloseHandle(pipe);
  return ok;
}

static HRESULT NegotiatePackage(ULONG *pkg)
{
  HANDLE lsa;
  NTSTATUS st = LsaConnectUntrusted(&lsa);
  if (st != STATUS_SUCCESS)
    return HRESULT_FROM_NT(st);
  LSA_STRING name;
  name.Buffer = (PCHAR)NEGOSSP_NAME_A;
  name.Length = (USHORT)strlen(name.Buffer);
  name.MaximumLength = name.Length + 1;
  st = LsaLookupAuthenticationPackage(lsa, &name, pkg);
  LsaDeregisterLogonProcess(lsa);
  return st == STATUS_SUCCESS ? S_OK : HRESULT_FROM_NT(st);
}

// KERB_INTERACTIVE_UNLOCK_LOGON, packed: string Buffers become offsets from
// the start of the blob, which is what LogonUI hands to LSA.
static HRESULT PackLogon(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus,
                         const std::wstring &domain, const std::wstring &user,
                         const std::wstring &password, BYTE **out, DWORD *cb)
{
  const std::wstring *parts[3] = {&domain, &user, &password};
  size_t total = sizeof(KERB_INTERACTIVE_UNLOCK_LOGON);
  for (auto s : parts) {
    if (s->size() * sizeof(wchar_t) > 0xFFFE)
      return E_INVALIDARG;
    total += s->size() * sizeof(wchar_t);
  }
  BYTE *blob = (BYTE *)CoTaskMemAlloc(total);
  if (!blob)
    return E_OUTOFMEMORY;
  ZeroMemory(blob, total);

  auto *kiul = (KERB_INTERACTIVE_UNLOCK_LOGON *)blob;
  kiul->Logon.MessageType = cpus == CPUS_UNLOCK_WORKSTATION
                                ? KerbWorkstationUnlockLogon
                                : KerbInteractiveLogon;
  UNICODE_STRING *fields[3] = {&kiul->Logon.LogonDomainName,
                               &kiul->Logon.UserName, &kiul->Logon.Password};
  size_t off = sizeof(KERB_INTERACTIVE_UNLOCK_LOGON);
  for (int i = 0; i < 3; i++) {
    USHORT bytes = (USHORT)(parts[i]->size() * sizeof(wchar_t));
    fields[i]->Length = bytes;
    fields[i]->MaximumLength = bytes;
    fields[i]->Buffer = (PWSTR)(ULONG_PTR)off;
    memcpy(blob + off, parts[i]->data(), bytes);
    off += bytes;
  }
  *out = blob;
  *cb = (DWORD)total;
  return S_OK;
}

// ---------------------------------------------------------------- fields

enum FieldId { FI_LABEL = 0, FI_USER = 1, FI_COUNT = 2 };

static const CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR kFields[FI_COUNT] = {
    {FI_LABEL, CPFT_LARGE_TEXT, (LPWSTR)L"KasmVNC sign-in", GUID_NULL},
    {FI_USER, CPFT_SMALL_TEXT, (LPWSTR)L"Account", GUID_NULL},
};

// ---------------------------------------------------------------- credential

class Credential final : public ICredentialProviderCredential {
public:
  Credential(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, Ticket &&t)
      : cpus_(cpus), ticket_(std::move(t))
  {
    InterlockedIncrement(&g_objects);
    display_ = ticket_.domain.empty() || ticket_.domain == L"."
                   ? ticket_.user
                   : ticket_.domain + L"\\" + ticket_.user;
  }

  bool Consumed() const { return consumed_; }

  // IUnknown
  IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  IFACEMETHODIMP_(ULONG) Release() override
  {
    LONG r = InterlockedDecrement(&ref_);
    if (r == 0)
      delete this;
    return r;
  }
  IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv) override
  {
    if (!ppv)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_ICredentialProviderCredential) {
      *ppv = static_cast<ICredentialProviderCredential *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  // ICredentialProviderCredential
  IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents *) override { return S_OK; }
  IFACEMETHODIMP UnAdvise() override { return S_OK; }
  IFACEMETHODIMP SetSelected(BOOL *autoLogon) override
  {
    *autoLogon = consumed_ ? FALSE : TRUE;
    return S_OK;
  }
  IFACEMETHODIMP SetDeselected() override { return S_OK; }
  IFACEMETHODIMP GetFieldState(DWORD id, CREDENTIAL_PROVIDER_FIELD_STATE *st,
                               CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE *ist) override
  {
    if (id >= FI_COUNT)
      return E_INVALIDARG;
    *st = CPFS_DISPLAY_IN_BOTH;
    *ist = CPFIS_NONE;
    return S_OK;
  }
  IFACEMETHODIMP GetStringValue(DWORD id, PWSTR *out) override
  {
    if (id == FI_LABEL)
      return DupString(L"KasmVNC sign-in", out);
    if (id == FI_USER)
      return DupString(display_.c_str(), out);
    return E_INVALIDARG;
  }
  IFACEMETHODIMP GetBitmapValue(DWORD, HBITMAP *) override { return E_NOTIMPL; }
  IFACEMETHODIMP GetCheckboxValue(DWORD, BOOL *, PWSTR *) override { return E_NOTIMPL; }
  IFACEMETHODIMP GetSubmitButtonValue(DWORD, DWORD *) override { return E_NOTIMPL; }
  IFACEMETHODIMP GetComboBoxValueCount(DWORD, DWORD *, DWORD *) override { return E_NOTIMPL; }
  IFACEMETHODIMP GetComboBoxValueAt(DWORD, DWORD, PWSTR *) override { return E_NOTIMPL; }
  IFACEMETHODIMP SetStringValue(DWORD, PCWSTR) override { return E_NOTIMPL; }
  IFACEMETHODIMP SetCheckboxValue(DWORD, BOOL) override { return E_NOTIMPL; }
  IFACEMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override { return E_NOTIMPL; }
  IFACEMETHODIMP CommandLinkClicked(DWORD) override { return E_NOTIMPL; }

  IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE *resp,
                                  CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION *cs,
                                  PWSTR *statusText,
                                  CREDENTIAL_PROVIDER_STATUS_ICON *statusIcon) override
  {
    *resp = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
    *statusText = nullptr;
    *statusIcon = CPSI_NONE;
    ZeroMemory(cs, sizeof(*cs));
    if (consumed_) {
      Log(L"GetSerialization: ticket already used");
      return E_UNEXPECTED;
    }
    consumed_ = true;

    std::wstring domain = ticket_.domain;
    if (domain.empty() || domain == L".") {
      wchar_t host[MAX_COMPUTERNAME_LENGTH + 1];
      DWORD len = _countof(host);
      if (!GetComputerNameW(host, &len)) {
        ticket_.Wipe();
        return HRESULT_FROM_WIN32(GetLastError());
      }
      domain.assign(host, len);
    }

    ULONG pkg = 0;
    HRESULT hr = NegotiatePackage(&pkg);
    if (SUCCEEDED(hr))
      hr = PackLogon(cpus_, domain, ticket_.user, ticket_.password,
                     &cs->rgbSerialization, &cs->cbSerialization);
    ticket_.Wipe();
    if (FAILED(hr)) {
      Log(L"GetSerialization: failed 0x%08lx", hr);
      return hr;
    }
    cs->ulAuthenticationPackage = pkg;
    cs->clsidCredentialProvider = CLSID_KasmVNCCredentialProvider;
    *resp = CPGSR_RETURN_CREDENTIAL_FINISHED;
    Log(L"GetSerialization: %s for %s", ScenarioName(cpus_), display_.c_str());
    return S_OK;
  }

  IFACEMETHODIMP ReportResult(NTSTATUS status, NTSTATUS substatus, PWSTR *statusText,
                              CREDENTIAL_PROVIDER_STATUS_ICON *statusIcon) override
  {
    *statusText = nullptr;
    *statusIcon = CPSI_NONE;
    Log(L"ReportResult: status=0x%08lx substatus=0x%08lx", (ULONG)status,
        (ULONG)substatus);
    return S_OK;
  }

private:
  ~Credential()
  {
    ticket_.Wipe();
    InterlockedDecrement(&g_objects);
  }
  LONG ref_ = 1;
  CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus_;
  Ticket ticket_;
  std::wstring display_;
  bool consumed_ = false;
};

// ---------------------------------------------------------------- provider

class Provider final : public ICredentialProvider {
public:
  Provider()
  {
    InterlockedIncrement(&g_objects);
    InitializeCriticalSection(&lock_);
  }

  // IUnknown
  IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
  IFACEMETHODIMP_(ULONG) Release() override
  {
    LONG r = InterlockedDecrement(&ref_);
    if (r == 0)
      delete this;
    return r;
  }
  IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv) override
  {
    if (!ppv)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_ICredentialProvider) {
      *ppv = static_cast<ICredentialProvider *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  // ICredentialProvider
  IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus,
                                  DWORD flags) override
  {
    if (KillSwitchSet()) {
      Log(L"SetUsageScenario(%s): kill switch present, disabled",
          ScenarioName(cpus));
      return E_NOTIMPL;
    }
    if (cpus != CPUS_LOGON && cpus != CPUS_UNLOCK_WORKSTATION)
      return E_NOTIMPL;
    cpus_ = cpus;
    Log(L"SetUsageScenario(%s, flags=0x%lx) session=%lu", ScenarioName(cpus),
        flags, CurrentSession());
    return S_OK;
  }
  IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION *) override
  {
    return E_NOTIMPL;
  }
  IFACEMETHODIMP Advise(ICredentialProviderEvents *events, UINT_PTR ctx) override
  {
    StopPoller();
    if (events_)
      events_->Release();
    events_ = events;
    events_->AddRef();
    ctx_ = ctx;
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_)
      thread_ = CreateThread(nullptr, 0, PollThunk, this, 0, nullptr);
    Log(L"Advise: poller %s", thread_ ? L"started" : L"FAILED");
    return S_OK;
  }
  IFACEMETHODIMP UnAdvise() override
  {
    StopPoller();
    if (events_) {
      events_->Release();
      events_ = nullptr;
    }
    Log(L"UnAdvise");
    return S_OK;
  }
  IFACEMETHODIMP GetFieldDescriptorCount(DWORD *count) override
  {
    *count = FI_COUNT;
    return S_OK;
  }
  IFACEMETHODIMP GetFieldDescriptorAt(DWORD i,
                                      CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR **out) override
  {
    *out = nullptr;
    if (i >= FI_COUNT)
      return E_INVALIDARG;
    auto *d = (CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR *)CoTaskMemAlloc(sizeof(**out));
    if (!d)
      return E_OUTOFMEMORY;
    *d = kFields[i];
    HRESULT hr = DupString(kFields[i].pszLabel, &d->pszLabel);
    if (FAILED(hr)) {
      CoTaskMemFree(d);
      return hr;
    }
    *out = d;
    return S_OK;
  }
  IFACEMETHODIMP GetCredentialCount(DWORD *count, DWORD *def, BOOL *autoLogon) override
  {
    EnterCriticalSection(&lock_);
    if (cred_ && cred_->Consumed()) {
      cred_->Release();
      cred_ = nullptr;
    }
    if (!cred_ && havePending_) {
      cred_ = new (std::nothrow) Credential(cpus_, std::move(pending_));
      pending_.Wipe();
      havePending_ = false;
    }
    *count = cred_ ? 1 : 0;
    *def = cred_ ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT;
    *autoLogon = cred_ ? TRUE : FALSE;
    LeaveCriticalSection(&lock_);
    return S_OK;
  }
  IFACEMETHODIMP GetCredentialAt(DWORD i, ICredentialProviderCredential **out) override
  {
    *out = nullptr;
    EnterCriticalSection(&lock_);
    HRESULT hr = E_INVALIDARG;
    if (i == 0 && cred_)
      hr = cred_->QueryInterface(IID_ICredentialProviderCredential, (void **)out);
    LeaveCriticalSection(&lock_);
    return hr;
  }

private:
  ~Provider()
  {
    StopPoller();
    if (events_)
      events_->Release();
    if (cred_)
      cred_->Release();
    pending_.Wipe();
    DeleteCriticalSection(&lock_);
    InterlockedDecrement(&g_objects);
  }

  static DWORD WINAPI PollThunk(void *self)
  {
    static_cast<Provider *>(self)->Poll();
    return 0;
  }

  void Poll()
  {
    while (WaitForSingleObject(stop_, kasmsso::kPollIntervalMs) == WAIT_TIMEOUT) {
      EnterCriticalSection(&lock_);
      bool busy = havePending_ || (cred_ && !cred_->Consumed());
      LeaveCriticalSection(&lock_);
      if (busy || KillSwitchSet())
        continue;
      Ticket t;
      if (!FetchTicket(t))
        continue;
      Log(L"ticket received for %s\\%s", t.domain.c_str(), t.user.c_str());
      EnterCriticalSection(&lock_);
      pending_.Wipe();
      pending_ = std::move(t);
      havePending_ = true;
      LeaveCriticalSection(&lock_);
      t.Wipe();
      events_->CredentialsChanged(ctx_);
    }
  }

  void StopPoller()
  {
    if (stop_) {
      SetEvent(stop_);
      if (thread_) {
        // FetchTicket's I/O is bounded by kIoTimeoutMs.
        WaitForSingleObject(thread_, 3 * kasmsso::kIoTimeoutMs);
        CloseHandle(thread_);
        thread_ = nullptr;
      }
      CloseHandle(stop_);
      stop_ = nullptr;
    }
  }

  LONG ref_ = 1;
  CRITICAL_SECTION lock_;
  CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus_ = CPUS_INVALID;
  ICredentialProviderEvents *events_ = nullptr;
  UINT_PTR ctx_ = 0;
  HANDLE stop_ = nullptr, thread_ = nullptr;
  Ticket pending_;
  bool havePending_ = false;
  Credential *cred_ = nullptr;
};

// ---------------------------------------------------------------- COM glue

class ClassFactory final : public IClassFactory {
public:
  IFACEMETHODIMP_(ULONG) AddRef() override { return 2; }
  IFACEMETHODIMP_(ULONG) Release() override { return 1; }
  IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv) override
  {
    if (!ppv)
      return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IClassFactory) {
      *ppv = static_cast<IClassFactory *>(this);
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  IFACEMETHODIMP CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override
  {
    *ppv = nullptr;
    if (outer)
      return CLASS_E_NOAGGREGATION;
    Provider *p = new (std::nothrow) Provider();
    if (!p)
      return E_OUTOFMEMORY;
    HRESULT hr = p->QueryInterface(riid, ppv);
    p->Release();
    return hr;
  }
  IFACEMETHODIMP LockServer(BOOL lock) override
  {
    if (lock)
      InterlockedIncrement(&g_locks);
    else
      InterlockedDecrement(&g_locks);
    return S_OK;
  }
};

static ClassFactory g_factory;

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv)
{
  if (clsid != CLSID_KasmVNCCredentialProvider) {
    *ppv = nullptr;
    return CLASS_E_CLASSNOTAVAILABLE;
  }
  return g_factory.QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow()
{
  return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *)
{
  if (reason == DLL_PROCESS_ATTACH) {
    g_module = inst;
    DisableThreadLibraryCalls(inst);
  }
  return TRUE;
}
