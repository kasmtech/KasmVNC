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

/*
 * crypt_r() for the Windows build, supporting only the SHA-256-crypt ("$5$")
 * scheme that kasmpasswd uses, so password files are interchangeable with
 * the Linux build (glibc/libxcrypt). Implements the published
 * "Unix crypt using SHA-256 and SHA-512" specification by Ulrich Drepper,
 * using OpenSSL for SHA-256. Any other scheme returns NULL.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/crypto.h>

#include "include/crypt.h"

#define SALT_MAX 16
#define ROUNDS_DEFAULT 5000
#define ROUNDS_MIN 1000
#define ROUNDS_MAX 999999999UL

static const char b64t[] =
  "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

typedef struct {
  EVP_MD_CTX *ctx;
} sha_t;

static int sha_init(sha_t *s)
{
  s->ctx = EVP_MD_CTX_new();
  return s->ctx && EVP_DigestInit_ex(s->ctx, EVP_sha256(), NULL);
}

static int sha_add(sha_t *s, const void *p, size_t n)
{
  return EVP_DigestUpdate(s->ctx, p, n);
}

static int sha_finish(sha_t *s, unsigned char out[32])
{
  unsigned int len = 0;
  int ok = EVP_DigestFinal_ex(s->ctx, out, &len) && len == 32;
  EVP_MD_CTX_free(s->ctx);
  s->ctx = NULL;
  return ok;
}

static char *b64_from_24bit(char *cp, size_t *buflen, unsigned b2, unsigned b1, unsigned b0, int n)
{
  unsigned w = (b2 << 16) | (b1 << 8) | b0;
  while (n-- > 0 && *buflen > 0) {
    *cp++ = b64t[w & 0x3f];
    (*buflen)--;
    w >>= 6;
  }
  return cp;
}

char *crypt_r(const char *key, const char *setting, struct crypt_data *data)
{
  static const char prefix[] = "$5$";
  static const char rounds_prefix[] = "rounds=";

  if (!key || !setting || !data || strncmp(setting, prefix, 3) != 0)
    return NULL;

  const char *salt = setting + 3;
  unsigned long rounds = ROUNDS_DEFAULT;
  int rounds_custom = 0;

  if (!strncmp(salt, rounds_prefix, sizeof(rounds_prefix) - 1)) {
    const char *num = salt + sizeof(rounds_prefix) - 1;
    char *end;
    unsigned long r = strtoul(num, &end, 10);
    if (*end == '$') {
      salt = end + 1;
      rounds = r < ROUNDS_MIN ? ROUNDS_MIN : (r > ROUNDS_MAX ? ROUNDS_MAX : r);
      rounds_custom = 1;
    }
  }

  size_t salt_len = strcspn(salt, "$");
  if (salt_len > SALT_MAX)
    salt_len = SALT_MAX;
  const size_t key_len = strlen(key);

  unsigned char alt[32], tmp[32];
  unsigned char *p_bytes = NULL, *s_bytes = NULL;
  char *result = NULL;
  sha_t ctx = { 0 }, alt_ctx = { 0 };
  size_t cnt;

  /* B = SHA(key | salt | key) */
  if (!sha_init(&alt_ctx) || !sha_add(&alt_ctx, key, key_len) ||
      !sha_add(&alt_ctx, salt, salt_len) || !sha_add(&alt_ctx, key, key_len) ||
      !sha_finish(&alt_ctx, alt))
    goto out;

  /* A = SHA(key | salt | B... | bits-of-keylen selection) */
  if (!sha_init(&ctx) || !sha_add(&ctx, key, key_len) || !sha_add(&ctx, salt, salt_len))
    goto out;
  for (cnt = key_len; cnt > 32; cnt -= 32)
    sha_add(&ctx, alt, 32);
  sha_add(&ctx, alt, cnt);
  for (cnt = key_len; cnt > 0; cnt >>= 1) {
    if (cnt & 1)
      sha_add(&ctx, alt, 32);
    else
      sha_add(&ctx, key, key_len);
  }
  if (!sha_finish(&ctx, alt))
    goto out;

  /* DP = SHA(key repeated key_len times); P = DP stretched to key_len */
  if (!sha_init(&alt_ctx))
    goto out;
  for (cnt = 0; cnt < key_len; cnt++)
    sha_add(&alt_ctx, key, key_len);
  if (!sha_finish(&alt_ctx, tmp))
    goto out;
  p_bytes = (unsigned char *) malloc(key_len ? key_len : 1);
  if (!p_bytes)
    goto out;
  for (cnt = 0; cnt + 32 <= key_len; cnt += 32)
    memcpy(p_bytes + cnt, tmp, 32);
  memcpy(p_bytes + cnt, tmp, key_len - cnt);

  /* DS = SHA(salt repeated 16 + A[0] times); S = DS stretched to salt_len */
  if (!sha_init(&alt_ctx))
    goto out;
  for (cnt = 0; cnt < 16u + alt[0]; cnt++)
    sha_add(&alt_ctx, salt, salt_len);
  if (!sha_finish(&alt_ctx, tmp))
    goto out;
  s_bytes = (unsigned char *) malloc(salt_len ? salt_len : 1);
  if (!s_bytes)
    goto out;
  memcpy(s_bytes, tmp, salt_len); /* salt_len <= 16 < 32 */

  for (unsigned long r = 0; r < rounds; r++) {
    if (!sha_init(&ctx))
      goto out;
    if (r & 1)
      sha_add(&ctx, p_bytes, key_len);
    else
      sha_add(&ctx, alt, 32);
    if (r % 3 != 0)
      sha_add(&ctx, s_bytes, salt_len);
    if (r % 7 != 0)
      sha_add(&ctx, p_bytes, key_len);
    if (r & 1)
      sha_add(&ctx, alt, 32);
    else
      sha_add(&ctx, p_bytes, key_len);
    if (!sha_finish(&ctx, alt))
      goto out;
  }

  {
    char *cp = data->output;
    size_t buflen = sizeof(data->output);
    int n;

    if (rounds_custom)
      n = snprintf(cp, buflen, "%srounds=%lu$%.*s$", prefix, rounds, (int) salt_len, salt);
    else
      n = snprintf(cp, buflen, "%s%.*s$", prefix, (int) salt_len, salt);
    if (n < 0 || (size_t) n >= buflen)
      goto out;
    cp += n;
    buflen -= n;

    cp = b64_from_24bit(cp, &buflen, alt[0], alt[10], alt[20], 4);
    cp = b64_from_24bit(cp, &buflen, alt[21], alt[1], alt[11], 4);
    cp = b64_from_24bit(cp, &buflen, alt[12], alt[22], alt[2], 4);
    cp = b64_from_24bit(cp, &buflen, alt[3], alt[13], alt[23], 4);
    cp = b64_from_24bit(cp, &buflen, alt[24], alt[4], alt[14], 4);
    cp = b64_from_24bit(cp, &buflen, alt[15], alt[25], alt[5], 4);
    cp = b64_from_24bit(cp, &buflen, alt[6], alt[16], alt[26], 4);
    cp = b64_from_24bit(cp, &buflen, alt[27], alt[7], alt[17], 4);
    cp = b64_from_24bit(cp, &buflen, alt[18], alt[28], alt[8], 4);
    cp = b64_from_24bit(cp, &buflen, alt[9], alt[19], alt[29], 4);
    cp = b64_from_24bit(cp, &buflen, 0, alt[31], alt[30], 3);
    if (buflen == 0)
      goto out;
    *cp = '\0';
    result = data->output;
  }

out:
  if (ctx.ctx)
    EVP_MD_CTX_free(ctx.ctx);
  if (alt_ctx.ctx)
    EVP_MD_CTX_free(alt_ctx.ctx);
  OPENSSL_cleanse(alt, sizeof(alt));
  OPENSSL_cleanse(tmp, sizeof(tmp));
  if (p_bytes) {
    OPENSSL_cleanse(p_bytes, key_len ? key_len : 1);
    free(p_bytes);
  }
  if (s_bytes) {
    OPENSSL_cleanse(s_bytes, salt_len ? salt_len : 1);
    free(s_bytes);
  }
  return result;
}
