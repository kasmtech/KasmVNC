/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h. */
#pragma once
#include <string.h>

/* Modifies its argument like the GNU/POSIX versions may. */
static inline char *kasm_basename(char *path)
{
  char *a = strrchr(path, '/');
  char *b = strrchr(path, '\\');
  char *p = a > b ? a : b;
  return p ? p + 1 : path;
}

static inline char *kasm_dirname(char *path)
{
  char *a = strrchr(path, '/');
  char *b = strrchr(path, '\\');
  char *p = a > b ? a : b;
  if (!p)
    return (char *) ".";
  if (p == path)
    p++;
  *p = '\0';
  return path;
}

#define basename kasm_basename
#define dirname kasm_dirname
