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

// Force-included (/FI) into every translation unit of the Windows build.
// Supplies the small set of POSIX/GNU definitions the shared KasmVNC code
// expects, so that common/ needs as few _WIN32 conditionals as possible.
// Never included on Linux.

#ifndef KASM_WIN32_COMPAT_H
#define KASM_WIN32_COMPAT_H

#ifndef _WIN32
#error "kasm_win32_compat.h is only for Windows builds"
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE
#endif
#ifndef _WINSOCK_DEPRECATED_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#endif

// winsock2.h must precede windows.h
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <BaseTsd.h>
#include <sys/types.h>
#include <sys/stat.h>

#ifndef _SSIZE_T_DEFINED
typedef SSIZE_T ssize_t;
#define _SSIZE_T_DEFINED
#endif

#ifndef S_IRUSR
#define S_IRUSR _S_IREAD
#define S_IWUSR _S_IWRITE
#define S_IXUSR 0
#define S_IRWXU (_S_IREAD | _S_IWRITE)
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif

// GCC attributes used throughout the shared code
#ifndef __attribute__
#define __attribute__(x)
#endif
#ifndef __unused_attr
#define __unused_attr
#endif
#ifndef __printf_attr
#define __printf_attr(a, b)
#endif

#ifndef __thread
#define __thread __declspec(thread)
#endif

#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
// PThreads4W (vcpkg). Shared code uses pthread types in headers that do not
// include pthread.h themselves; glibc pulls it in transitively.
#include <pthread.h>

typedef int clockid_t;
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
#define CLOCK_MONOTONIC_RAW 1
#define CLOCK_MONOTONIC_COARSE 1
#ifndef CLOCK_PROCESS_CPUTIME_ID
#define CLOCK_PROCESS_CPUTIME_ID 2
#endif
#ifndef CLOCK_THREAD_CPUTIME_ID
#define CLOCK_THREAD_CPUTIME_ID 3
#endif

#define _SC_CLK_TCK          2
#define _SC_PAGESIZE         30
#define _SC_PAGE_SIZE        _SC_PAGESIZE
#define _SC_NPROCESSORS_CONF 83
#define _SC_NPROCESSORS_ONLN 84

#ifdef __cplusplus
extern "C" {
#endif

// Implemented in win/compat/compat.c
int kasm_clock_gettime(clockid_t clk, struct timespec *ts);
ssize_t kasm_pread(int fd, void *buf, size_t count, long long offset);
long kasm_sysconf(int name);
// Write-only fmemopen(3): backed by a temporary file whose contents are
// copied into the caller's buffer by fclose (as glibc's fmemopen would hold
// them), NUL-terminated when there is room.
FILE *kasm_fmemopen(void *buf, size_t size, const char *mode);
int kasm_fclose(FILE *f);
char *kasm_strchrnul(const char *s, int c);
char *kasm_strcasestr(const char *haystack, const char *needle);
int kasm_inet_aton(const char *cp, struct in_addr *inp);
int kasm_gettimeofday(struct timeval *tv, void *tz);
char *kasm_realpath(const char *path, char *resolved);
char *kasm_strndup(const char *s, size_t n);
void *kasm_memrchr(const void *s, int c, size_t n);
void *kasm_memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen);
int kasm_usleep(unsigned long usec);
// Expands %VAR% and a leading "~" (USERPROFILE). Returns malloc'd string.
char *kasm_expand_path(const char *path);

#ifdef __cplusplus
}
#endif

#define gettimeofday kasm_gettimeofday
#define realpath kasm_realpath
#define strndup kasm_strndup
#define memrchr kasm_memrchr
#define memmem kasm_memmem
#define usleep kasm_usleep
#define clock_gettime kasm_clock_gettime
#define pread kasm_pread
#define sysconf kasm_sysconf
// stdio.h is already included above, so the CRT's own declarations keep
// their names; only later uses are redirected.
#define fmemopen kasm_fmemopen
#define fclose kasm_fclose
#define strchrnul kasm_strchrnul
#define strcasestr kasm_strcasestr
#define inet_aton kasm_inet_aton
#define bcmp memcmp
#define fseeko _fseeki64
#define ftello _ftelli64
// No symbolic links to worry about for the web server's own files.
#define lstat stat
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif

static inline long random(void) { return rand(); }
static inline void srandom(unsigned seed) { srand(seed); }

static inline struct tm *kasm_localtime_r(const time_t *t, struct tm *r)
{
  return localtime_s(r, t) ? NULL : r;
}
static inline struct tm *kasm_gmtime_r(const time_t *t, struct tm *r)
{
  return gmtime_s(r, t) ? NULL : r;
}
#define localtime_r kasm_localtime_r
#define gmtime_r kasm_gmtime_r

// GCC bit-twiddling builtins used by the encoders.
static inline int kasm_ctz(unsigned x)
{
  unsigned long i;
  _BitScanForward(&i, x);
  return (int)i;
}
static inline int kasm_ctzll(unsigned long long x)
{
  unsigned long i;
  _BitScanForward64(&i, x);
  return (int)i;
}
static inline int kasm_clz(unsigned x)
{
  unsigned long i;
  _BitScanReverse(&i, x);
  return 31 - (int)i;
}
static inline int kasm_clzll(unsigned long long x)
{
  unsigned long i;
  _BitScanReverse64(&i, x);
  return 63 - (int)i;
}
static inline int kasm_ffs(int x)
{
  unsigned long i;
  return _BitScanForward(&i, (unsigned)x) ? (int)i + 1 : 0;
}
#define __builtin_ctz kasm_ctz
#define __builtin_ctzl kasm_ctz
#define __builtin_ctzll kasm_ctzll
#define __builtin_clz kasm_clz
#define __builtin_clzl kasm_clz
#define __builtin_clzll kasm_clzll
#define __builtin_ffs kasm_ffs
#define __builtin_popcount __popcnt
#define __builtin_popcountll __popcnt64
#define __builtin_expect(x, y) (x)
#define __builtin_bswap16 _byteswap_ushort
#define __builtin_bswap32 _byteswap_ulong
#define __builtin_bswap64 _byteswap_uint64

#ifndef timersub
#define timersub(a, b, result)                                  \
  do {                                                          \
    (result)->tv_sec = (a)->tv_sec - (b)->tv_sec;               \
    (result)->tv_usec = (a)->tv_usec - (b)->tv_usec;            \
    if ((result)->tv_usec < 0) {                                \
      --(result)->tv_sec;                                       \
      (result)->tv_usec += 1000000;                             \
    }                                                           \
  } while (0)
#endif

#endif // KASM_WIN32_COMPAT_H
