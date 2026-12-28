#define PG_LAZY_CRYPTO_IMPLEMENTATION
#include "crypto-lazy.h"

#ifdef PG_LAZY_CRYPTO
#include <dlfcn.h>
#include <pthread.h>
#include <string.h>

/* The first provider stays pinned for process lifetime. OpenSSL owns global
 * RNG, provider, error and atexit state which is not tied to one caller. */
#define CRYPTO_SYMBOLS(X) \
  X(CRYPTO_memcmp) \
  X(OPENSSL_cleanse) \
  X(SHA256) \
  X(RAND_bytes) \
  X(BIO_new_mem_buf) \
  X(BIO_free) \
  X(PEM_read_bio_PrivateKey) \
  X(EVP_Digest) \
  X(EVP_EncodeBlock) \
  X(EVP_MD_CTX_new) \
  X(EVP_MD_CTX_free) \
  X(EVP_PKEY_new) \
  X(EVP_PKEY_free) \
  X(EVP_PKEY_get_base_id) \
  X(EVP_sha256) \
  X(EVP_DigestSignInit) \
  X(EVP_DigestSignUpdate) \
  X(EVP_DigestSignFinal)

struct crypto_api {
#define DECLARE(name) __typeof__(&name) name;
  CRYPTO_SYMBOLS(DECLARE)
#undef DECLARE
};

static struct crypto_api api;
static int ready;
static __typeof__(&EVP_DecodeBlock) decode_block;

static int load_crypto(void) {
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  int ok = 0;
  if (pthread_mutex_lock(&lock))
    return 0;
  if (ready)
    ok = 1;
  else {
    void *library = dlopen("libcrypto.so.3", RTLD_NOW | RTLD_LOCAL);
    if (!library)
      library = dlopen("libcrypto.so.1.1", RTLD_NOW | RTLD_LOCAL);
    if (library) {
      int missing = 0;
#define RESOLVE(name) do { \
      void *sym = dlsym(library, #name); \
      if (!sym) ++missing; \
      else { \
        _Static_assert(sizeof(api.name) == sizeof(sym), \
          "POSIX function pointer size"); \
        memcpy(&api.name, &sym, sizeof(sym)); \
      } \
    } while (0);
      CRYPTO_SYMBOLS(RESOLVE)
#undef RESOLVE
      if (!api.EVP_PKEY_get_base_id) {
        void *sym = dlsym(library, "EVP_PKEY_base_id");
        if (sym) {
          memcpy(&api.EVP_PKEY_get_base_id, &sym, sizeof(sym));
          --missing;
        }
      }
      if (missing)
        dlclose(library);
      else {
        /* Optional for Bedrock, never gate login on this symbol. */
        void *decode=dlsym(library,"EVP_DecodeBlock");
        if (decode) memcpy(&decode_block,&decode,sizeof(decode));
        ready = 1;
        ok = 1;
      }
    }
  }
  pthread_mutex_unlock(&lock);
  return ok;
}

int pg_lazy_CRYPTO_memcmp(const void *in_a, const void *in_b, size_t len) {
  if (load_crypto())
    return api.CRYPTO_memcmp(in_a, in_b, len);
  const volatile unsigned char *a = in_a, *b = in_b;
  unsigned char different = 0;
  while (len--)
    different |= (unsigned char)(*a++ ^ *b++);
  return different;
}
void pg_lazy_OPENSSL_cleanse(void *ptr, size_t len) {
  if (load_crypto()) {
    api.OPENSSL_cleanse(ptr, len);
    return;
  }
  volatile unsigned char *p = ptr;
  while (len--)
    *p++ = 0;
}
unsigned char *pg_lazy_SHA256(const unsigned char *data, size_t len,
    unsigned char *hash) {
  return load_crypto() ? api.SHA256(data, len, hash) : NULL;
}
int pg_lazy_RAND_bytes(unsigned char *buf, int num) {
  return load_crypto() ? api.RAND_bytes(buf, num) : 0;
}
BIO *pg_lazy_BIO_new_mem_buf(const void *buf, int len) {
  return load_crypto() ? api.BIO_new_mem_buf(buf, len) : NULL;
}
int pg_lazy_BIO_free(BIO *bio) {
  return load_crypto() ? api.BIO_free(bio) : 0;
}
EVP_PKEY *pg_lazy_PEM_read_bio_PrivateKey(BIO *bp, EVP_PKEY **x,
    pem_password_cb *cb, void *u) {
  return load_crypto() ? api.PEM_read_bio_PrivateKey(bp, x, cb, u) : NULL;
}
int pg_lazy_EVP_Digest(const void *data, size_t count, unsigned char *md,
    unsigned int *size, const EVP_MD *type, ENGINE *impl) {
  return load_crypto() ? api.EVP_Digest(data, count, md, size, type, impl) : 0;
}
int pg_lazy_EVP_DecodeBlock(unsigned char *t, const unsigned char *f, int n) {
  return load_crypto() && decode_block ? decode_block(t,f,n) : -1;
}
int pg_lazy_EVP_EncodeBlock(unsigned char *t, const unsigned char *f, int n) {
  return load_crypto() ? api.EVP_EncodeBlock(t, f, n) : -1;
}
EVP_MD_CTX *pg_lazy_EVP_MD_CTX_new(void) {
  return load_crypto() ? api.EVP_MD_CTX_new() : NULL;
}
void pg_lazy_EVP_MD_CTX_free(EVP_MD_CTX *ctx) {
  if (load_crypto()) api.EVP_MD_CTX_free(ctx);
}
EVP_PKEY *pg_lazy_EVP_PKEY_new(void) {
  return load_crypto() ? api.EVP_PKEY_new() : NULL;
}
void pg_lazy_EVP_PKEY_free(EVP_PKEY *pkey) {
  if (load_crypto()) api.EVP_PKEY_free(pkey);
}
int pg_lazy_EVP_PKEY_get_base_id(const EVP_PKEY *pkey) {
  return load_crypto() ? api.EVP_PKEY_get_base_id(pkey) : 0;
}
const EVP_MD *pg_lazy_EVP_sha256(void) {
  return load_crypto() ? api.EVP_sha256() : NULL;
}
int pg_lazy_EVP_DigestSignInit(EVP_MD_CTX *ctx, EVP_PKEY_CTX **pctx,
    const EVP_MD *type, ENGINE *impl, EVP_PKEY *pkey) {
  return load_crypto()
    ? api.EVP_DigestSignInit(ctx, pctx, type, impl, pkey) : 0;
}
int pg_lazy_EVP_DigestSignUpdate(EVP_MD_CTX *ctx, const void *data, size_t len) {
  return load_crypto() ? api.EVP_DigestSignUpdate(ctx, data, len) : 0;
}
int pg_lazy_EVP_DigestSignFinal(EVP_MD_CTX *ctx, unsigned char *sigret,
    size_t *siglen) {
  return load_crypto() ? api.EVP_DigestSignFinal(ctx, sigret, siglen) : 0;
}
#endif
