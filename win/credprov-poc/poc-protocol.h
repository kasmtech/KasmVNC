// Shared constants for the credential provider PoC and its ticket server.
#pragma once

namespace kasmsso {

static const wchar_t kPipeName[] = L"\\\\.\\pipe\\kasmsso-poc";
static const wchar_t kServerExe[] = L"kasmsso-poc-server.exe";
static const wchar_t kLogPath[] = L"C:\\ProgramData\\KasmVNC\\cp-poc.log";
static const wchar_t kKillSwitchPath[] = L"C:\\ProgramData\\KasmVNC\\cp-poc-disable";

// Client -> server: 8-byte hello. Server -> client: 8-byte magic, then
// user, domain, password, each as UINT32 character count + UTF-16 text.
static const char kHello[] = "KSSOHELO";
static const char kTicketMagic[] = "KSSOTKT1";
static const unsigned kMagicLen = 8;
static const unsigned kMaxFieldChars = 256;
static const unsigned kMaxMessage = 8 + 3 * (4 + 2 * 256);

static const unsigned long kPollIntervalMs = 1000;
static const unsigned long kIoTimeoutMs = 3000;

} // namespace kasmsso
