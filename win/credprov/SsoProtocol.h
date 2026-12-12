/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// Wire protocol between the KasmVNC worker (kasmvncserver.exe -ServiceWorker,
// SsoBroker.cxx) and the KasmVNC credential provider in LogonUI
// (KasmVNCCredentialProvider.cpp). Both run as SYSTEM in the console session.
//
// The worker creates \\.\pipe\KasmVNC.sso.<session id> only while a ticket
// is waiting (at most kTicketLifetimeMs), DACL SYSTEM only, first instance,
// local clients only. The provider polls for it every kPollIntervalMs.
//
//   provider -> worker: kHello (8 bytes)
//   worker -> provider: kTicketMagic (8 bytes), then user, domain, password,
//                       each a UINT32 character count and that many UTF-16
//                       characters (no terminator).
//
// Each side checks the other before anything else is exchanged: the worker
// accepts only System32\LogonUI.exe running as SYSTEM in its own session;
// the provider accepts only kasmvncserver.exe from its own folder running
// as SYSTEM in its own session. One ticket, one delivery.

#ifndef KASMVNC_SSO_PROTOCOL_H
#define KASMVNC_SSO_PROTOCOL_H

namespace kasmsso {

  // COM class of KasmVNCCredentialProvider.dll, registered under
  // HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers.
  static const wchar_t kProviderClsid[] = L"{561449E1-928A-4C0A-8C97-EB63773BE1B4}";
  static const wchar_t kProviderDll[] = L"KasmVNCCredentialProvider.dll";

  // Followed by the decimal session id.
  static const wchar_t kPipePrefix[] = L"\\\\.\\pipe\\KasmVNC.sso.";
  static const wchar_t kPipeSddl[] = L"D:P(A;;GA;;;SY)";
  static const wchar_t kServerExe[] = L"kasmvncserver.exe";

  static const char kHello[] = "KVSSOHI1";
  static const char kTicketMagic[] = "KVSSOTK1";
  static const unsigned kMagicLen = 8;
  static const unsigned kMaxFieldChars = 256;
  static const unsigned kMaxMessage = 8 + 3 * (4 + 2 * 256);

  static const unsigned long kPollIntervalMs = 1000;
  static const unsigned long kIoTimeoutMs = 3000;
  static const unsigned long kTicketLifetimeMs = 30000;

} // namespace kasmsso

#endif
