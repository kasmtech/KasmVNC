/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 * opendir/readdir/closedir/scandir/alphasort over FindFirstFileW, with
 * names converted to UTF-8. */
#pragma once
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8

struct dirent {
  unsigned char d_type;
  char d_name[MAX_PATH * 3];
};

typedef struct {
  HANDLE handle;
  WIN32_FIND_DATAW data;
  int first;
  struct dirent ent;
} DIR;

static inline DIR *opendir(const char *path)
{
  wchar_t wpath[MAX_PATH + 3];
  int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH);
  if (n <= 0) {
    errno = ENAMETOOLONG;
    return NULL;
  }
  n--; /* drop the terminator */
  if (n && wpath[n - 1] != L'\\' && wpath[n - 1] != L'/')
    wpath[n++] = L'\\';
  wpath[n++] = L'*';
  wpath[n] = 0;

  DIR *d = (DIR *)calloc(1, sizeof(DIR));
  if (!d) {
    errno = ENOMEM;
    return NULL;
  }
  d->handle = FindFirstFileW(wpath, &d->data);
  if (d->handle == INVALID_HANDLE_VALUE) {
    free(d);
    errno = ENOENT;
    return NULL;
  }
  d->first = 1;
  return d;
}

static inline struct dirent *readdir(DIR *d)
{
  if (!d->first && !FindNextFileW(d->handle, &d->data))
    return NULL;
  d->first = 0;
  WideCharToMultiByte(CP_UTF8, 0, d->data.cFileName, -1, d->ent.d_name,
                      (int)sizeof(d->ent.d_name), NULL, NULL);
  d->ent.d_type = (d->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ?
                  DT_DIR : DT_REG;
  return &d->ent;
}

static inline int closedir(DIR *d)
{
  if (!d)
    return -1;
  FindClose(d->handle);
  free(d);
  return 0;
}

static inline int alphasort(const struct dirent **a, const struct dirent **b)
{
  return strcmp((*a)->d_name, (*b)->d_name);
}

static inline int scandir(const char *path, struct dirent ***namelist,
                          int (*filter)(const struct dirent *),
                          int (*compar)(const struct dirent **,
                                        const struct dirent **))
{
  DIR *d = opendir(path);
  struct dirent *e, **list = NULL;
  size_t count = 0, cap = 0;
  if (!d)
    return -1;
  while ((e = readdir(d))) {
    if (filter && !filter(e))
      continue;
    if (count == cap) {
      size_t ncap = cap ? cap * 2 : 32;
      struct dirent **grown =
        (struct dirent **)realloc(list, ncap * sizeof(*list));
      if (!grown)
        goto fail;
      list = grown;
      cap = ncap;
    }
    list[count] = (struct dirent *)malloc(sizeof(struct dirent));
    if (!list[count])
      goto fail;
    memcpy(list[count++], e, sizeof(struct dirent));
  }
  closedir(d);
  if (compar && count > 1)
    qsort(list, count, sizeof(*list),
          (int (*)(const void *, const void *))compar);
  *namelist = list;
  return (int)count;

fail:
  while (count)
    free(list[--count]);
  free(list);
  closedir(d);
  errno = ENOMEM;
  return -1;
}
