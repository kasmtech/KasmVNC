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

/* See internalsock_win32.h. Compiled only on Windows. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <afunix.h>
#include <aclapi.h>
#include <sddl.h>

#include <openssl/rand.h>

#include "internalsock_win32.h"

#define MAX_PENDING 256

struct pending_identity {
  char path[UNIX_PATH_MAX];
  char *identity;
};

static INIT_ONCE init_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION lock;
static struct pending_identity pending[MAX_PENDING];
static char sock_dir[MAX_PATH];
static char server_path[UNIX_PATH_MAX];
static volatile LONG client_counter;
static int dir_ready;

static BOOL CALLBACK init_lock(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
  (void) once; (void) param; (void) ctx;
  InitializeCriticalSection(&lock);
  return TRUE;
}

/* Removes the files directly inside dir (sockets: no subdirectories are
 * made there), then dir. Returns nonzero if dir is gone. */
static int remove_socket_dir(const char *dir)
{
  char pattern[MAX_PATH], path[MAX_PATH];
  if (snprintf(pattern, sizeof(pattern), "%s\\*", dir) >= (int) sizeof(pattern))
    return 0;
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pattern, &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        continue;   /* ".", "..", or something we did not make: keep */
      if (snprintf(path, sizeof(path), "%s\\%s", dir, fd.cFileName) < (int) sizeof(path))
        DeleteFileA(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
  }
  return RemoveDirectoryA(dir) != 0;
}

/* Whether the directory's owner is owner (the default owner this process
 * gives the directories it creates). Nobody else can make a directory
 * owned by that SID, so only our own leftovers match. */
static int owned_by(const char *dir, PSID owner)
{
  PSID found = NULL;
  PSECURITY_DESCRIPTOR sd = NULL;
  if (GetNamedSecurityInfoA(dir, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &found,
                            NULL, NULL, NULL, &sd) != ERROR_SUCCESS)
    return 0;
  const int same = found && EqualSid(found, owner);
  LocalFree(sd);
  return same;
}

/* A worker killed with its session (or by the service) cannot remove its
 * directory. Removes the kvnc<pid>[-<random>] directories in base that
 * this account owns and whose process is gone, so they do not pile up in
 * %TEMP%. Bounded: a start never spends long here. */
static void remove_stale_dirs(const char *base, PSID owner)
{
  char pattern[MAX_PATH], dir[MAX_PATH];
  if (snprintf(pattern, sizeof(pattern), "%skvnc*", base) >= (int) sizeof(pattern))
    return;
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(pattern, &fd);
  if (h == INVALID_HANDLE_VALUE)
    return;
  int budget = 512;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      continue;
    const char *p = fd.cFileName + 4;
    char *end = NULL;
    const unsigned long pid = strtoul(p, &end, 10);
    if (end == p || (*end && *end != '-') || pid == GetCurrentProcessId())
      continue;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) pid);
    if (proc) {
      CloseHandle(proc);
      continue;   /* a running process, maybe another server */
    }
    if (GetLastError() != ERROR_INVALID_PARAMETER)
      continue;   /* running but not ours to open: keep */
    if (snprintf(dir, sizeof(dir), "%s%s", base, fd.cFileName) >= (int) sizeof(dir))
      continue;
    if (owned_by(dir, owner))
      remove_socket_dir(dir);
  } while (--budget > 0 && FindNextFileA(h, &fd));
  FindClose(h);
}

/* Creates the per-process socket directory with a DACL that only allows the
 * current user (and SYSTEM). Must be called with lock held. */
static int ensure_dir(void)
{
  if (dir_ready)
    return 0;

  char tmp[MAX_PATH];
  DWORD n = GetTempPathA(sizeof(tmp), tmp);
  if (!n || n >= sizeof(tmp))
    return -1;

  /* Leave room for "-<8 hex>", "\\s", "\\c<counter>" and the terminator. */
  char base[MAX_PATH];
  snprintf(base, sizeof(base), "%s", tmp);
  if (strlen(base) + 40 >= UNIX_PATH_MAX) {
    /* Very long %TEMP%; fall back to the shorter ProgramData-independent
     * location next to the Windows directory's drive root. */
    char root[4] = "C:\\";
    char windir[MAX_PATH];
    if (GetWindowsDirectoryA(windir, sizeof(windir)))
      root[0] = windir[0];
    snprintf(base, sizeof(base), "%s", root);
  }

  HANDLE token = NULL;
  char sddl[256];
  char *sidstr = NULL;
  BYTE userbuf[256];
  DWORD len = 0;
  PSECURITY_DESCRIPTOR sd = NULL;
  int ret = -1;

  BYTE ownerbuf[256];
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    goto out;
  if (!GetTokenInformation(token, TokenUser, userbuf, sizeof(userbuf), &len))
    goto out;
  if (GetTokenInformation(token, TokenOwner, ownerbuf, sizeof(ownerbuf), &len))
    remove_stale_dirs(base, ((TOKEN_OWNER *) ownerbuf)->Owner);
  if (!ConvertSidToStringSidA(((TOKEN_USER *) userbuf)->User.Sid, &sidstr))
    goto out;

  /* Protected DACL: full access for this user and SYSTEM, nobody else. */
  snprintf(sddl, sizeof(sddl), "D:P(A;OICI;FA;;;%s)(A;OICI;FA;;;SY)", sidstr);
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL))
    goto out;

  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof(sa);
  sa.lpSecurityDescriptor = sd;
  sa.bInheritHandle = FALSE;

  /* A random suffix: a leftover directory of a killed process whose PID
   * came round again, or one another user made in a shared %TEMP%, is
   * never reused (it may have someone else's ACL) and never blocks us. */
  int made = 0;
  for (int attempt = 0; attempt < 8 && !made; attempt++) {
    unsigned int r = 0;
    if (RAND_bytes((unsigned char *) &r, sizeof(r)) != 1)
      goto out;
    snprintf(sock_dir, sizeof(sock_dir), "%skvnc%lu-%08x", base,
             (unsigned long) GetCurrentProcessId(), r);
    if (CreateDirectoryA(sock_dir, &sa))
      made = 1;
    else if (GetLastError() != ERROR_ALREADY_EXISTS)
      goto out;
  }
  if (!made)
    goto out;

  snprintf(server_path, sizeof(server_path), "%s\\s", sock_dir);
  dir_ready = 1;
  ret = 0;

out:
  if (sd)
    LocalFree(sd);
  if (sidstr)
    LocalFree(sidstr);
  if (token)
    CloseHandle(token);
  return ret;
}

int kasm_internal_listen(void)
{
  InitOnceExecuteOnce(&init_once, init_lock, NULL, NULL);

  EnterCriticalSection(&lock);
  int ok = ensure_dir();
  LeaveCriticalSection(&lock);
  if (ok < 0) {
    WSASetLastError(WSAEACCES);
    return -1;
  }

  SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET)
    return -1;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, server_path, sizeof(addr.sun_path) - 1);
  DeleteFileA(server_path);

  if (bind(s, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
      listen(s, SOMAXCONN) != 0) {
    int err = WSAGetLastError();
    closesocket(s);
    WSASetLastError(err);
    return -1;
  }

  return (int) s;
}

int kasm_internal_connect(const char *identity)
{
  InitOnceExecuteOnce(&init_once, init_lock, NULL, NULL);

  if (!dir_ready) {
    WSASetLastError(WSAENOTCONN);
    return -1;
  }

  SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET)
    return -1;

  struct sockaddr_un caddr;
  memset(&caddr, 0, sizeof(caddr));
  caddr.sun_family = AF_UNIX;
  snprintf(caddr.sun_path, sizeof(caddr.sun_path), "%s\\c%ld",
           sock_dir, (long) InterlockedIncrement(&client_counter));
  DeleteFileA(caddr.sun_path);

  if (bind(s, (struct sockaddr *) &caddr, sizeof(caddr)) != 0)
    goto fail;

  /* Register before connecting so the identity is there by the time the RFB
   * side accepts. */
  int slot = -1;
  EnterCriticalSection(&lock);
  for (int i = 0; i < MAX_PENDING; i++) {
    if (!pending[i].identity) {
      slot = i;
      strncpy(pending[i].path, caddr.sun_path, sizeof(pending[i].path) - 1);
      pending[i].identity = _strdup(identity ? identity : "");
      break;
    }
  }
  LeaveCriticalSection(&lock);

  if (slot < 0) {
    WSASetLastError(WSAEMFILE);
    goto fail;
  }

  struct sockaddr_un saddr;
  memset(&saddr, 0, sizeof(saddr));
  saddr.sun_family = AF_UNIX;
  strncpy(saddr.sun_path, server_path, sizeof(saddr.sun_path) - 1);

  if (connect(s, (struct sockaddr *) &saddr, sizeof(saddr)) != 0) {
    int err = WSAGetLastError();
    EnterCriticalSection(&lock);
    free(pending[slot].identity);
    pending[slot].identity = NULL;
    LeaveCriticalSection(&lock);
    WSASetLastError(err);
    goto fail;
  }

  return (int) s;

fail:
  {
    int err = WSAGetLastError();
    closesocket(s);
    DeleteFileA(caddr.sun_path);
    WSASetLastError(err);
  }
  return -1;
}

char *kasm_internal_take_identity(int sock)
{
  InitOnceExecuteOnce(&init_once, init_lock, NULL, NULL);

  struct sockaddr_un addr;
  int len = sizeof(addr);
  memset(&addr, 0, sizeof(addr));
  if (getpeername((SOCKET) sock, (struct sockaddr *) &addr, &len) != 0)
    return NULL;

  char *identity = NULL;
  EnterCriticalSection(&lock);
  for (int i = 0; i < MAX_PENDING; i++) {
    if (pending[i].identity && !strcmp(pending[i].path, addr.sun_path)) {
      identity = pending[i].identity;
      pending[i].identity = NULL;
      break;
    }
  }
  LeaveCriticalSection(&lock);

  /* The socket stays usable after its file is removed. */
  if (identity)
    DeleteFileA(addr.sun_path);

  return identity;
}

void kasm_internal_cleanup(void)
{
  InitOnceExecuteOnce(&init_once, init_lock, NULL, NULL);

  EnterCriticalSection(&lock);
  if (dir_ready) {
    /* Client sockets whose connection was never accepted are left too. */
    remove_socket_dir(sock_dir);
    dir_ready = 0;
  }
  LeaveCriticalSection(&lock);
}
