/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

// What a view-only login may do to the desktop: nothing. A login is
// view-only when its permissions lack write, whatever gave them: a
// kasmpasswd user without "w", a viewers_group member under
// identity_source: os, or a token without "w". Such a login may watch, but
// it never sends input, clipboard or a desktop size, never answers a
// connection prompt, and never takes the session over from another user.
//
// Header-only so the unit tests check the same rules the server applies.

#ifndef __RFB_VIEWONLY_H__
#define __RFB_VIEWONLY_H__

#include <cstdint>

namespace rfb::viewonly {

  // The SConnection::AccessRights bits, repeated so this header stands
  // alone; SConnection.cxx defines the same values.
  using Rights = uint16_t;
  constexpr Rights View = 0x0001;
  constexpr Rights KeyEvents = 0x0002;
  constexpr Rights PtrEvents = 0x0004;
  constexpr Rights CutText = 0x0008;
  constexpr Rights SetDesktopSize = 0x0010;
  constexpr Rights NonShared = 0x0020;

  // Everything that changes the desktop or other users' sessions.
  constexpr Rights Control =
    KeyEvents | PtrEvents | CutText | SetDesktopSize | NonShared;

  // The rights a connection keeps when its permissions are (re)read.
  // grant adds Control back to a login that has write again; at connect
  // time nothing is granted beyond the starting rights.
  constexpr Rights forPermissions(Rights rights, bool read, bool write,
                                  bool grant) {
    if (write) {
      if (grant)
        rights |= Control;
    } else {
      rights &= ~Control;
    }
    if (read) {
      if (grant)
        rights |= View;
    } else {
      rights &= ~View;
    }
    return rights;
  }

  // The legacy per-connection status (0 full, 1 view, 2 none). Status 0
  // never gives input to a login without write.
  constexpr Rights forStatus(Rights rights, int status, bool write) {
    switch (status) {
    case 0:
      rights |= View;
      if (write)
        rights |= PtrEvents | KeyEvents;
      break;
    case 1:
      rights = (rights & ~(PtrEvents | KeyEvents)) | View;
      break;
    case 2:
      rights &= ~(PtrEvents | KeyEvents | View);
      break;
    default:
      break;
    }
    return rights;
  }

  enum class Join {
    Shared,   // joins alongside the others
    Exclusive, // alone, nobody to displace
    TakeOver, // closes the others
    Refuse,   // "Server is already in use"
  };

  // How a connection joins, from what the client asked for, the server's
  // sharing settings, its rights and how many authenticated clients there
  // are, itself included. Only a login with NonShared (one with write) may
  // take over; a view-only login that may not share is refused when anyone
  // else is connected.
  constexpr Join join(bool shared, bool alwaysShared, bool neverShared,
                      bool disconnectClients, Rights rights,
                      int authClients) {
    if (alwaysShared)
      shared = true;
    if (!(rights & NonShared))
      shared = true;
    if (neverShared)
      shared = false;
    if (shared)
      return Join::Shared;
    if (disconnectClients && (rights & NonShared))
      return authClients > 1 ? Join::TakeOver : Join::Exclusive;
    return authClients > 1 ? Join::Refuse : Join::Exclusive;
  }

} // namespace rfb::viewonly

#endif
