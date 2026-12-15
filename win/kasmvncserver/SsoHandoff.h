/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

// The single sign-on ticket of a switch of user, handed from one service
// worker to the next (SsoBroker.h).
//
// Switch user disconnects the locked session of another account; the
// console moves to a new session with the sign-in screen, and the service
// stops the worker and starts one there. The web login that asked for the
// switch checked its password with the old worker; the browser then
// reconnects to the new one with its login token, never the password. So
// the old worker writes the ticket to an anonymous pipe only the service
// reads, just before it disconnects the session; the service keeps it,
// encrypted in memory, and writes it to an anonymous pipe that only the
// next worker inherits. Nothing reaches the disk or a command line.
//
// The message: kMagic, then the client address, the web user name and the
// ticket (the credential provider message, SsoProtocol.h), each as a
// little-endian uint32 byte count and the bytes. Header-only and
// platform-neutral so the unit tests can exercise it on Linux.

#ifndef KASMWIN_SSOHANDOFF_H
#define KASMWIN_SSOHANDOFF_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <string>
#include <vector>

namespace kasmwin {
namespace ssohandoff {

  static const char kMagic[] = "KVSSOHO1";
  static const size_t kMagicLen = 8;
  static const size_t kMaxText = 1024;    // address, user name
  static const size_t kMaxTicket = 4096;  // > kasmsso::kMaxMessage
  static const size_t kMaxMessage = kMagicLen + 3 * 4 + 2 * kMaxText + kMaxTicket;

  struct Handoff {
    std::string address, user;
    std::vector<unsigned char> ticket;
  };

  inline void appendField(std::vector<unsigned char>& out, const unsigned char* p, size_t n)
  {
    for (int i = 0; i < 4; i++)
      out.push_back((unsigned char)((uint32_t)n >> (8 * i)));
    out.insert(out.end(), p, p + n);
  }

  // Empty when a field is too long.
  inline std::vector<unsigned char> encode(const Handoff& h)
  {
    std::vector<unsigned char> out;
    if (h.address.size() > kMaxText || h.user.size() > kMaxText || h.ticket.empty() ||
        h.ticket.size() > kMaxTicket)
      return out;
    out.reserve(kMagicLen + 12 + h.address.size() + h.user.size() + h.ticket.size());
    out.insert(out.end(), kMagic, kMagic + kMagicLen);
    appendField(out, (const unsigned char*)h.address.data(), h.address.size());
    appendField(out, (const unsigned char*)h.user.data(), h.user.size());
    appendField(out, h.ticket.data(), h.ticket.size());
    return out;
  }

  inline bool readField(const unsigned char* p, size_t len, size_t& pos, size_t max,
                        const unsigned char*& field, size_t& n)
  {
    if (len - pos < 4)
      return false;
    n = (size_t)p[pos] | (size_t)p[pos + 1] << 8 | (size_t)p[pos + 2] << 16 | (size_t)p[pos + 3] << 24;
    pos += 4;
    if (n > max || len - pos < n)
      return false;
    field = p + pos;
    pos += n;
    return true;
  }

  // False for anything but exactly one well-formed message with a ticket.
  inline bool decode(const unsigned char* p, size_t len, Handoff& out)
  {
    if (!p || len < kMagicLen || len > kMaxMessage || memcmp(p, kMagic, kMagicLen) != 0)
      return false;
    size_t pos = kMagicLen, n = 0;
    const unsigned char* f = nullptr;
    Handoff h;
    if (!readField(p, len, pos, kMaxText, f, n))
      return false;
    h.address.assign((const char*)f, n);
    if (!readField(p, len, pos, kMaxText, f, n))
      return false;
    h.user.assign((const char*)f, n);
    if (!readField(p, len, pos, kMaxTicket, f, n) || n == 0 || pos != len)
      return false;
    h.ticket.assign(f, f + n);
    out = std::move(h);
    return true;
  }

  // Whether the service still passes a ticket it read at readAt on to the
  // next worker at now (milliseconds of one clock): only while the login
  // that asked for the switch is fresh.
  inline bool fresh(uint64_t readAt, uint64_t now, uint64_t lifetimeMs)
  {
    return now >= readAt && now - readAt < lifetimeMs;
  }

}
}

#endif
