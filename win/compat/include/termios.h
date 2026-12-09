/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 * Just enough termios to turn console echo off for password prompts. */
#pragma once
#include <io.h>
#include <stdio.h>
#include <windows.h>

typedef unsigned int tcflag_t;
struct termios { tcflag_t c_lflag; };

#define ECHO      0x0008
#define ECHONL    0x0040
#define TCSANOW   0
#define TCSAFLUSH 2

static int kasm_echo_was_off = 0;

static inline HANDLE kasm_console_handle(int fd)
{
  return (HANDLE)_get_osfhandle(fd);
}

static inline int tcgetattr(int fd, struct termios *t)
{
  DWORD mode;
  if (!GetConsoleMode(kasm_console_handle(fd), &mode))
    return -1;
  t->c_lflag = (mode & ENABLE_ECHO_INPUT) ? ECHO : 0;
  return 0;
}

static inline int tcsetattr(int fd, int action, const struct termios *t)
{
  HANDLE h = kasm_console_handle(fd);
  DWORD mode;
  (void)action;
  if (!GetConsoleMode(h, &mode))
    return -1;
  if (t->c_lflag & ECHO)
    mode |= ENABLE_ECHO_INPUT;
  else
    mode &= ~ENABLE_ECHO_INPUT;
  if (!SetConsoleMode(h, mode))
    return -1;
  /* ECHONL: with echo off Windows swallows the Enter key too. Print the
   * newline when echo comes back so the next prompt starts on its own line. */
  if ((t->c_lflag & ECHO) && (t->c_lflag & ECHONL) && kasm_echo_was_off)
    fputs("\n", stdout);
  kasm_echo_was_off = !(t->c_lflag & ECHO);
  return 0;
}
