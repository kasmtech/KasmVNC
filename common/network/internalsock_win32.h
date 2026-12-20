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

/*
 * Windows transport for the internal connection between the websocket
 * server thread (websockify.c) and the RFB server (WebsocketListener).
 *
 * On Linux both ends use abstract-namespace AF_UNIX sockets and the client
 * socket's name carries the authenticated "user@ip_time" identity, which the
 * RFB side reads back with getpeername(). Windows has no abstract namespace,
 * so here:
 *
 *  - sockets are AF_UNIX pathname sockets inside a per-process directory
 *    whose DACL grants access only to the server's own user, so other local
 *    users cannot reach the RFB server by bypassing websocket auth;
 *  - the identity is handed over through an in-process table keyed by the
 *    client socket's bound path, instead of being encoded in the name.
 *
 * Connections whose path is not in the table get no identity and are
 * rejected by the caller.
 */

#ifndef __NETWORK_INTERNALSOCK_WIN32_H__
#define __NETWORK_INTERNALSOCK_WIN32_H__

#ifdef _WIN32

#ifdef __cplusplus
extern "C" {
#endif

/* Creates, binds and listens on the server's internal socket.
 * Returns the socket, or -1 with WSAGetLastError() set. */
int kasm_internal_listen(void);

/* Connects a new client socket to the internal listener, associating it with
 * identity. Returns the socket, or -1 with WSAGetLastError() set. */
int kasm_internal_connect(const char *identity);

/* For a socket accepted from the internal listener, returns the identity the
 * client registered (malloc'd, caller frees) and forgets it. NULL if none. */
char *kasm_internal_take_identity(int sock);

/* Removes the socket directory. Safe to call more than once. */
void kasm_internal_cleanup(void);

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 */

#endif /* __NETWORK_INTERNALSOCK_WIN32_H__ */
