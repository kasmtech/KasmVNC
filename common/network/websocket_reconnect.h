/* Copyright (C) 2026 Kasm Technologies Corp
 *
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

/* The part of websocket.h that C++ server code needs, without OpenSSL:
 * asking every websocket to end with KASM_WS_CLOSE_RECONNECT (4002), so
 * the web clients connect again by themselves. See websocket.h. */

/* ws_request_reconnect: the server process is about to stop and start again
 * (the Windows console moved to another session). Every websocket that
 * closes from now on ends with KASM_WS_CLOSE_RECONNECT, unless a logout
 * ended it. Never cleared. */

#ifndef KASM_WEBSOCKET_RECONNECT_H
#define KASM_WEBSOCKET_RECONNECT_H

#ifdef __cplusplus
extern "C" {
#endif

void ws_request_reconnect(void);
int ws_reconnect_requested(void);

#ifdef __cplusplus
}
#endif

#endif
