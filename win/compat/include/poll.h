/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h. */
#pragma once
#include <winsock2.h>

/* Sockets only: WSAPoll does not accept other handle types. */
static inline int kasm_poll(struct pollfd *fds, unsigned long nfds, int timeout)
{
  return WSAPoll(fds, nfds, timeout);
}
#define poll kasm_poll
typedef unsigned long nfds_t;
