#ifndef PANGU_SERVICES_CRYPTO_LAZY_H
#define PANGU_SERVICES_CRYPTO_LAZY_H

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#ifdef PG_LAZY_CRYPTO
#ifndef PG_LAZY_CRYPTO_IMPLEMENTATION
int pg_lazy_CRYPTO_memcmp(const void *in_a, const void *in_b, size_t len);
void pg_lazy_OPENSSL_cleanse(void *ptr, size_t len);
unsigned char *pg_lazy_SHA256(const unsigned char *data, size_t len,
    unsigned char *hash);
int pg_lazy_RAND_bytes(unsigned char *buf, int num);
BIO *pg_lazy_BIO_new_mem_buf(const void *buf, int len);
int pg_lazy_BIO_free(BIO *bio);
EVP_PKEY *pg_lazy_PEM_read_bio_PrivateKey(BIO *bp, EVP_PKEY **x,
    pem_password_cb *cb, void *u);
int pg_lazy_EVP_Digest(const void *data, size_t count, unsigned char *md,
    unsigned int *size, const EVP_MD *type, ENGINE *impl);
int pg_lazy_EVP_DecodeBlock(unsigned char *, const unsigned char *, int);
int pg_lazy_EVP_EncodeBlock(unsigned char *t, const unsigned char *f, int n);
EVP_MD_CTX *pg_lazy_EVP_MD_CTX_new(void);
void pg_lazy_EVP_MD_CTX_free(EVP_MD_CTX *ctx);
EVP_PKEY *pg_lazy_EVP_PKEY_new(void);
void pg_lazy_EVP_PKEY_free(EVP_PKEY *pkey);
int pg_lazy_EVP_PKEY_get_base_id(const EVP_PKEY *pkey);
const EVP_MD *pg_lazy_EVP_sha256(void);
int pg_lazy_EVP_DigestSignInit(EVP_MD_CTX *ctx, EVP_PKEY_CTX **pctx,
    const EVP_MD *type, ENGINE *impl, EVP_PKEY *pkey);
int pg_lazy_EVP_DigestSignUpdate(EVP_MD_CTX *ctx, const void *data, size_t len);
int pg_lazy_EVP_DigestSignFinal(EVP_MD_CTX *ctx, unsigned char *sigret,
    size_t *siglen);

#undef EVP_PKEY_base_id
#define CRYPTO_memcmp pg_lazy_CRYPTO_memcmp
#define OPENSSL_cleanse pg_lazy_OPENSSL_cleanse
#define SHA256 pg_lazy_SHA256
#define RAND_bytes pg_lazy_RAND_bytes
#define BIO_new_mem_buf pg_lazy_BIO_new_mem_buf
#define BIO_free pg_lazy_BIO_free
#define PEM_read_bio_PrivateKey pg_lazy_PEM_read_bio_PrivateKey
#define EVP_Digest pg_lazy_EVP_Digest
#define EVP_DecodeBlock pg_lazy_EVP_DecodeBlock
#define EVP_EncodeBlock pg_lazy_EVP_EncodeBlock
#define EVP_MD_CTX_new pg_lazy_EVP_MD_CTX_new
#define EVP_MD_CTX_free pg_lazy_EVP_MD_CTX_free
#define EVP_PKEY_new pg_lazy_EVP_PKEY_new
#define EVP_PKEY_free pg_lazy_EVP_PKEY_free
#define EVP_PKEY_get_base_id pg_lazy_EVP_PKEY_get_base_id
#define EVP_PKEY_base_id pg_lazy_EVP_PKEY_get_base_id
#define EVP_sha256 pg_lazy_EVP_sha256
#define EVP_DigestSignInit pg_lazy_EVP_DigestSignInit
#define EVP_DigestSignUpdate pg_lazy_EVP_DigestSignUpdate
#define EVP_DigestSignFinal pg_lazy_EVP_DigestSignFinal
#endif
#endif

#endif
