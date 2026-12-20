/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h. */
#pragma once
#include <stdio.h>
#include <windows.h>

#define RTLD_LAZY   1
#define RTLD_NOW    2
#define RTLD_LOCAL  0
#define RTLD_GLOBAL 0

static inline void *dlopen(const char *file, int mode)
{
  (void)mode;
  /* Search the application directory and System32 only, never the CWD. */
  return (void *)LoadLibraryExA(file, NULL,
                                LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                                LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static inline void *dlsym(void *handle, const char *name)
{
  return (void *)GetProcAddress((HMODULE)handle, name);
}

static inline int dlclose(void *handle)
{
  return FreeLibrary((HMODULE)handle) ? 0 : -1;
}

static inline const char *dlerror(void)
{
  static char buf[64];
  DWORD err = GetLastError();
  if (!err)
    return NULL;
  snprintf(buf, sizeof(buf), "Windows error %lu", err);
  return buf;
}
