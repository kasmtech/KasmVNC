/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 * Windows has no primary group; report "users". */
#pragma once
#include <errno.h>
#include <string.h>
#include <pwd.h>

struct group {
  char *gr_name;
  gid_t gr_gid;
};

static inline int getgrgid_r(gid_t gid, struct group *grp, char *buf,
                             size_t buflen, struct group **result)
{
  (void)gid;
  *result = NULL;
  if (buflen < 6)
    return ERANGE;
  strcpy(buf, "users");
  memset(grp, 0, sizeof(*grp));
  grp->gr_name = buf;
  *result = grp;
  return 0;
}
