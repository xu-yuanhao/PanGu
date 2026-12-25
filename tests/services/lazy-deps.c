#include "curl-lazy.h"
#include "crypto-lazy.h"
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

static int fail_loading;
void *__real_dlopen(const char *filename, int flags);
void *__wrap_dlopen(const char *filename, int flags) {
  if (fail_loading && filename &&
      (strstr(filename, "libcurl") || strstr(filename, "libcrypto")))
    return NULL;
  return __real_dlopen(filename, flags);
}

int main(void) {
  static const unsigned char sha256_abc[32] = {
    0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,
    0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
    0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,
    0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
  };
  unsigned char hash[32];
  unsigned char secret[] = "secret";

  fail_loading = 1;
  if (curl_easy_init()) return 1;
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_FAILED_INIT) return 2;
  if (SHA256((const unsigned char *)"abc", 3, hash)) return 3;
  OPENSSL_cleanse(secret, sizeof(secret));
  for (size_t i = 0; i < sizeof(secret); ++i)
    if (secret[i]) return 4;
  if (CRYPTO_memcmp("same", "same", 4)) return 5;
  if (!CRYPTO_memcmp("same", "diff", 4)) return 6;

  fail_loading = 0;
  CURL *easy = curl_easy_init();
  if (!easy) return 7;
  if (curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                       (curl_off_t)12345678901) != CURLE_OK) return 10;
  curl_easy_cleanup(easy);
  curl_global_cleanup();
  memset(hash, 0, sizeof(hash));
  if (!SHA256((const unsigned char *)"abc", 3, hash)) return 8;
  if (memcmp(hash, sha256_abc, sizeof(hash))) return 9;
  return 0;
}
