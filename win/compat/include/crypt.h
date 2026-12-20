/* Windows build POSIX shim, see win/compat/kasm_win32_compat.h.
 *
 * crypt_r() limited to SHA-256-crypt ("$5$"), the scheme kasmpasswd uses.
 * Implemented in win/compat/crypt_sha256.c on top of OpenSSL. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct crypt_data {
  int initialized;   /* glibc field, set to 0 by callers; unused here */
  char output[128];
};

char *crypt_r(const char *key, const char *setting, struct crypt_data *data);

#ifdef __cplusplus
}
#endif
