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

// POSIX helpers for the Windows build. See kasm_win32_compat.h.

#undef fclose /* this file implements the hook, so it needs the real one */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <io.h>

int kasm_gettimeofday(struct timeval *tv, void *tz)
{
  (void) tz;
  if (!tv)
    return 0;

  // FILETIME is 100ns intervals since 1601-01-01; precise variant has
  // sub-microsecond resolution on Windows 8+.
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);

  ULARGE_INTEGER t;
  t.LowPart = ft.dwLowDateTime;
  t.HighPart = ft.dwHighDateTime;

  const unsigned long long epochDelta = 116444736000000000ULL;
  unsigned long long us = (t.QuadPart - epochDelta) / 10;

  tv->tv_sec = (long) (us / 1000000ULL);
  tv->tv_usec = (long) (us % 1000000ULL);
  return 0;
}

char *kasm_realpath(const char *path, char *resolved)
{
  if (!path)
    return NULL;

  char *out = resolved ? resolved : (char *) malloc(PATH_MAX);
  if (!out)
    return NULL;

  if (!_fullpath(out, path, PATH_MAX)) {
    if (!resolved)
      free(out);
    return NULL;
  }

  DWORD attrs = GetFileAttributesA(out);
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    if (!resolved)
      free(out);
    return NULL;
  }

  return out;
}

char *kasm_strndup(const char *s, size_t n)
{
  size_t len = strnlen(s, n);
  char *out = (char *) malloc(len + 1);
  if (!out)
    return NULL;
  memcpy(out, s, len);
  out[len] = '\0';
  return out;
}

void *kasm_memrchr(const void *s, int c, size_t n)
{
  const unsigned char *p = (const unsigned char *) s;
  while (n--) {
    if (p[n] == (unsigned char) c)
      return (void *) (p + n);
  }
  return NULL;
}

void *kasm_memmem(const void *haystack, size_t hlen, const void *needle, size_t nlen)
{
  const unsigned char *h = (const unsigned char *) haystack;
  if (!nlen)
    return (void *) h;
  for (; hlen >= nlen; h++, hlen--) {
    if (*h == *(const unsigned char *) needle && !memcmp(h, needle, nlen))
      return (void *) h;
  }
  return NULL;
}

int kasm_usleep(unsigned long usec)
{
  // Sleep() has millisecond granularity; round up so callers always yield.
  DWORD ms = (DWORD) ((usec + 999) / 1000);
  Sleep(ms);
  return 0;
}

char *kasm_expand_path(const char *path)
{
  if (!path)
    return NULL;

  char tilde[PATH_MAX];
  const char *src = path;

  if (path[0] == '~' && (path[1] == '\0' || path[1] == '/' || path[1] == '\\')) {
    snprintf(tilde, sizeof(tilde), "%%USERPROFILE%%%s", path + 1);
    src = tilde;
  }

  DWORD needed = ExpandEnvironmentStringsA(src, NULL, 0);
  if (!needed)
    return _strdup(src);

  char *out = (char *) malloc(needed);
  if (!out)
    return NULL;
  ExpandEnvironmentStringsA(src, out, needed);

  for (char *p = out; *p; p++) {
    if (*p == '/')
      *p = '\\';
  }

  return out;
}

/* getopt(3): short options, "x:" for an argument, no GNU permutation. */
char *optarg = NULL;
int optind = 1, opterr = 1, optopt = 0;

int getopt(int argc, char *const argv[], const char *optstring)
{
  static int pos = 1;
  const char *spec;

  optarg = NULL;
  if (optind >= argc || !argv[optind] || argv[optind][0] != '-' ||
      argv[optind][1] == '\0')
    return -1;
  if (!strcmp(argv[optind], "--")) {
    optind++;
    return -1;
  }

  optopt = (unsigned char)argv[optind][pos];
  spec = strchr(optstring, optopt);
  if (!spec || optopt == ':') {
    if (opterr && *optstring != ':')
      fprintf(stderr, "%s: invalid option -- '%c'\n", argv[0], optopt);
    if (!argv[optind][++pos]) {
      optind++;
      pos = 1;
    }
    return '?';
  }

  if (spec[1] == ':') {
    if (argv[optind][pos + 1]) {
      optarg = &argv[optind][pos + 1];
    } else if (optind + 1 < argc) {
      optarg = argv[++optind];
    } else {
      if (opterr && *optstring != ':')
        fprintf(stderr, "%s: option requires an argument -- '%c'\n",
                argv[0], optopt);
      optind++;
      pos = 1;
      return *optstring == ':' ? ':' : '?';
    }
    optind++;
    pos = 1;
  } else if (!argv[optind][++pos]) {
    optind++;
    pos = 1;
  }
  return optopt;
}

int kasm_clock_gettime(clockid_t clk, struct timespec *ts)
{
  if (clk == CLOCK_REALTIME) {
    FILETIME ft;
    ULARGE_INTEGER t;
    GetSystemTimePreciseAsFileTime(&ft);
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    t.QuadPart -= 116444736000000000ULL;  /* 1601 -> 1970, 100 ns units */
    ts->tv_sec = (time_t)(t.QuadPart / 10000000ULL);
    ts->tv_nsec = (long)((t.QuadPart % 10000000ULL) * 100);
    return 0;
  }
  if (clk == CLOCK_PROCESS_CPUTIME_ID || clk == CLOCK_THREAD_CPUTIME_ID) {
    FILETIME c, e, k, u;
    ULARGE_INTEGER kt, ut;
    BOOL ok = clk == CLOCK_PROCESS_CPUTIME_ID ?
      GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u) :
      GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
    if (!ok)
      return -1;
    kt.LowPart = k.dwLowDateTime; kt.HighPart = k.dwHighDateTime;
    ut.LowPart = u.dwLowDateTime; ut.HighPart = u.dwHighDateTime;
    kt.QuadPart += ut.QuadPart;
    ts->tv_sec = (time_t)(kt.QuadPart / 10000000ULL);
    ts->tv_nsec = (long)((kt.QuadPart % 10000000ULL) * 100);
    return 0;
  }
  {
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart)
      QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    ts->tv_sec = (time_t)(now.QuadPart / freq.QuadPart);
    ts->tv_nsec = (long)((now.QuadPart % freq.QuadPart) * 1000000000LL /
                         freq.QuadPart);
  }
  return 0;
}

ssize_t kasm_pread(int fd, void *buf, size_t count, long long offset)
{
  HANDLE h = (HANDLE)_get_osfhandle(fd);
  OVERLAPPED ov;
  DWORD got = 0;
  if (h == INVALID_HANDLE_VALUE) {
    errno = EBADF;
    return -1;
  }
  memset(&ov, 0, sizeof(ov));
  ov.Offset = (DWORD)(offset & 0xffffffff);
  ov.OffsetHigh = (DWORD)(offset >> 32);
  if (count > 0x7fffffff)
    count = 0x7fffffff;
  if (!ReadFile(h, buf, (DWORD)count, &got, &ov)) {
    if (GetLastError() == ERROR_HANDLE_EOF)
      return 0;
    errno = EIO;
    return -1;
  }
  return (ssize_t)got;
}

long kasm_sysconf(int name)
{
  SYSTEM_INFO si;
  switch (name) {
  case _SC_NPROCESSORS_ONLN:
  case _SC_NPROCESSORS_CONF:
    return (long)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
  case _SC_PAGESIZE:
    GetSystemInfo(&si);
    return (long)si.dwPageSize;
  case _SC_CLK_TCK:
    return 100;
  }
  errno = EINVAL;
  return -1;
}

/* ---- fmemopen ("w" only) --------------------------------------------- */

struct kasm_memfile {
  FILE *f;
  char *buf;
  size_t size;
};
static struct kasm_memfile kasm_memfiles[32];
static SRWLOCK kasm_memfiles_lock = SRWLOCK_INIT;

FILE *kasm_fmemopen(void *buf, size_t size, const char *mode)
{
  FILE *f;
  int i;
  if (!buf || !size || !mode || mode[0] != 'w') {
    errno = EINVAL;
    return NULL;
  }
  f = tmpfile();
  if (!f)
    return NULL;
  AcquireSRWLockExclusive(&kasm_memfiles_lock);
  for (i = 0; i < 32; i++) {
    if (!kasm_memfiles[i].f) {
      kasm_memfiles[i].f = f;
      kasm_memfiles[i].buf = (char *)buf;
      kasm_memfiles[i].size = size;
      break;
    }
  }
  ReleaseSRWLockExclusive(&kasm_memfiles_lock);
  if (i == 32) {
    fclose(f);
    errno = EMFILE;
    return NULL;
  }
  return f;
}

int kasm_fclose(FILE *f)
{
  struct kasm_memfile m = { NULL, NULL, 0 };
  int i;
  if (!f)
    return EOF;
  AcquireSRWLockExclusive(&kasm_memfiles_lock);
  for (i = 0; i < 32; i++) {
    if (kasm_memfiles[i].f == f) {
      m = kasm_memfiles[i];
      kasm_memfiles[i].f = NULL;
      break;
    }
  }
  ReleaseSRWLockExclusive(&kasm_memfiles_lock);

  if (m.f) {
    long len;
    size_t n;
    fflush(f);
    len = ftell(f);
    if (len < 0)
      len = 0;
    rewind(f);
    /* Like glibc: at most size bytes, NUL-terminated only if it fits. */
    n = fread(m.buf, 1, (size_t)len < m.size ? (size_t)len : m.size, f);
    if (n < m.size)
      m.buf[n] = '\0';
  }
  return fclose(f);
}

/* ---- GNU/BSD string and socket helpers -------------------------------- */

char *kasm_strchrnul(const char *s, int c)
{
  while (*s && *s != (char)c)
    s++;
  return (char *)s;
}

char *kasm_strcasestr(const char *haystack, const char *needle)
{
  size_t n = strlen(needle);
  if (!n)
    return (char *)haystack;
  for (; *haystack; haystack++)
    if (!_strnicmp(haystack, needle, n))
      return (char *)haystack;
  return NULL;
}

int kasm_inet_aton(const char *cp, struct in_addr *inp)
{
  return inet_pton(AF_INET, cp, inp) == 1;
}
