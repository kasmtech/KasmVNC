/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "audit.h"

#include <stddef.h>

/* Written once at startup before any thread reports, then only read. */
static kasm_audit_sink audit_sink = NULL;

void kasm_audit_set_sink(kasm_audit_sink sink)
{
  audit_sink = sink;
}

static const char *orEmpty(const char *s)
{
  return s ? s : "";
}

static void emit(enum kasm_audit_event event, const char *address,
                 const char *user, const char *detail,
                 enum kasm_audit_direction direction, unsigned long long bytes)
{
  struct kasm_audit_record r;
  kasm_audit_sink sink = audit_sink;
  if (!sink)
    return;
  r.event = event;
  r.address = orEmpty(address);
  r.user = orEmpty(user);
  r.detail = orEmpty(detail);
  r.direction = direction;
  r.bytes = bytes;
  sink(&r);
}

void kasm_audit(enum kasm_audit_event event, const char *address,
                const char *user, const char *detail)
{
  emit(event, address, user, detail, KASM_AUDIT_NONE, 0);
}

void kasm_audit_clipboard(const char *address, const char *user,
                          enum kasm_audit_direction direction,
                          const char *reason, unsigned long long bytes)
{
  emit(KASM_AUDIT_CLIPBOARD_BLOCKED, address, user, reason, direction, bytes);
}

void kasm_audit_disconnect(const char *address, const char *user,
                           const char *reason, unsigned long long seconds)
{
  emit(KASM_AUDIT_CLIENT_DISCONNECTED, address, user, reason, KASM_AUDIT_NONE,
       seconds);
}
