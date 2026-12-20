/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h. */
#pragma once
#include <io.h>
#include <process.h>
#include <direct.h>
#include <stdlib.h>

#ifndef F_OK
#define F_OK 0
#define W_OK 2
#define R_OK 4
#define X_OK 0
#endif

#define getpid _getpid

#include <fcntl.h>
#include <sys/stat.h>
#include <string.h>
#include <errno.h>

#define fsync _commit

/* Creates and opens a unique file from a template ending in XXXXXX, like
 * POSIX mkstemp: exclusive create, read/write, owner-only, binary mode. */
static inline int mkstemp(char *tmpl)
{
  size_t len = strlen(tmpl);
  for (int attempt = 0; attempt < 100; attempt++) {
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
      errno = EINVAL;
      return -1;
    }
    char candidate[260];
    if (len >= sizeof(candidate)) {
      errno = ENAMETOOLONG;
      return -1;
    }
    memcpy(candidate, tmpl, len + 1);
    if (_mktemp_s(candidate, len + 1) != 0)
      return -1;
    int fd = -1;
    errno_t err = _sopen_s(&fd, candidate, _O_CREAT | _O_EXCL | _O_RDWR | _O_BINARY,
                           _SH_DENYNO, _S_IREAD | _S_IWRITE);
    if (err == 0) {
      memcpy(tmpl, candidate, len + 1);
      return fd;
    }
    if (err != EEXIST)
      return -1;
  }
  errno = EEXIST;
  return -1;
}

/* getopt(3), implemented in compat.c (short options only). */
#ifdef __cplusplus
extern "C" {
#endif
extern char *optarg;
extern int optind, opterr, optopt;
int getopt(int argc, char *const argv[], const char *optstring);
#ifdef __cplusplus
}
#endif
