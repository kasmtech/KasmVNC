/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/*
 * Security audit hook.
 *
 * The shared server code reports security-relevant events here: web
 * authentication, client connections and data-loss-prevention refusals.
 * A platform installs a sink to forward them to its audit log; the Windows
 * server writes them to the KasmVNC/Operational event channel. Without a
 * sink (Xvnc today) kasm_audit() does nothing, and the server's ordinary
 * log lines stay as they are.
 *
 * Callers pass identities and reasons only: never passwords, tokens,
 * clipboard contents or file contents. The sink may be called from any
 * thread (websocket handler threads, the main loop) and must not block.
 */

#ifndef KASM_NETWORK_AUDIT_H
#define KASM_NETWORK_AUDIT_H

#ifdef __cplusplus
extern "C" {
#endif

enum kasm_audit_event {
  KASM_AUDIT_AUTH_SUCCEEDED = 1,    /* web login accepted for a websocket */
  KASM_AUDIT_AUTH_FAILED,           /* credentials sent and refused */
  KASM_AUDIT_CLIENT_CONNECTED,      /* RFB client accepted */
  KASM_AUDIT_CLIENT_DISCONNECTED,   /* RFB client closed; detail = reason */
  KASM_AUDIT_CLIPBOARD_BLOCKED,     /* DLP refused a clipboard transfer */
  KASM_AUDIT_LOGOUT,                /* web logout; detail = what it ended */
  KASM_AUDIT_CONNECTION_APPROVED,   /* connection prompt accepted; detail = by whom */
  KASM_AUDIT_CONNECTION_REFUSED,    /* connection prompt refused, timed out or not asked; detail = why */
};

/* Which way a blocked clipboard transfer was going. */
enum kasm_audit_direction {
  KASM_AUDIT_NONE = 0,
  KASM_AUDIT_SERVER_TO_CLIENT,
  KASM_AUDIT_CLIENT_TO_SERVER,
};

struct kasm_audit_record {
  enum kasm_audit_event event;
  const char *address;    /* client address, never NULL ("" if unknown) */
  const char *user;       /* web login name, never NULL ("" if none) */
  const char *detail;     /* reason, never NULL ("" if none) */
  enum kasm_audit_direction direction;
  unsigned long long bytes;   /* clipboard size, or connection seconds */
};

typedef void (*kasm_audit_sink)(const struct kasm_audit_record *record);

/* Installs the sink (NULL removes it). Set it once at startup, before
 * any listener exists. */
void kasm_audit_set_sink(kasm_audit_sink sink);

/* Reports an event. NULL strings are passed to the sink as "". */
void kasm_audit(enum kasm_audit_event event, const char *address,
                const char *user, const char *detail);
void kasm_audit_clipboard(const char *address, const char *user,
                          enum kasm_audit_direction direction,
                          const char *reason, unsigned long long bytes);
void kasm_audit_disconnect(const char *address, const char *user,
                           const char *reason, unsigned long long seconds);

#ifdef __cplusplus
}
#endif

#endif
