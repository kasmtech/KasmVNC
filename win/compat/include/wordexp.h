/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 *
 * KasmVNC only uses wordexp() with WRDE_NOCMD to expand "~" in configured
 * paths. This implements that subset: a leading "~" maps to %USERPROFILE%
 * and %VAR% references are expanded. No word splitting or globbing. */
#pragma once
#include <stdlib.h>

#define WRDE_NOCMD 4

typedef struct {
  size_t we_wordc;
  char **we_wordv;
  size_t we_offs;
} wordexp_t;

static inline int wordexp(const char *words, wordexp_t *pwordexp, int flags)
{
  (void) flags;
  pwordexp->we_wordc = 0;
  pwordexp->we_offs = 0;
  pwordexp->we_wordv = (char **) calloc(2, sizeof(char *));
  if (!pwordexp->we_wordv)
    return 1;
  pwordexp->we_wordv[0] = kasm_expand_path(words);
  if (!pwordexp->we_wordv[0])
    return 1;
  pwordexp->we_wordc = 1;
  return 0;
}

static inline void wordfree(wordexp_t *pwordexp)
{
  if (pwordexp->we_wordv) {
    free(pwordexp->we_wordv[0]);
    free(pwordexp->we_wordv);
    pwordexp->we_wordv = NULL;
  }
  pwordexp->we_wordc = 0;
}
