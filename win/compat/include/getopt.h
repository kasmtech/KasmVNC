/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 * getopt() itself is declared in unistd.h; getopt_long is not provided. */
#pragma once
#include <unistd.h>

struct option {
  const char *name;
  int has_arg;
  int *flag;
  int val;
};
#define no_argument       0
#define required_argument 1
#define optional_argument 2
