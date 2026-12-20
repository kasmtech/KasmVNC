/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 * Windows files have no numeric owner; report the current user. */
#pragma once
#include <errno.h>
#include <string.h>
#include <windows.h>

#ifndef KASM_HAVE_UID_T
#define KASM_HAVE_UID_T
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif

#ifndef LOGIN_NAME_MAX
#define LOGIN_NAME_MAX 256
#endif

struct passwd {
  char *pw_name;
  char *pw_dir;
  uid_t pw_uid;
  gid_t pw_gid;
};

static inline int getpwuid_r(uid_t uid, struct passwd *pwd, char *buf,
                             size_t buflen, struct passwd **result)
{
  DWORD len = (DWORD)buflen;
  (void)uid;
  *result = NULL;
  if (!GetUserNameA(buf, &len))
    return ERANGE;
  memset(pwd, 0, sizeof(*pwd));
  pwd->pw_name = buf;
  *result = pwd;
  return 0;
}
