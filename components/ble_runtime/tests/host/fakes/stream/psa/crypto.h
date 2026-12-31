#ifndef __STREAM_HOST_PSA_CRYPTO_H__
#define __STREAM_HOST_PSA_CRYPTO_H__

#include <stdint.h>
#include <openssl/evp.h>

typedef EVP_MD_CTX *psa_hash_operation_t;

#define PSA_HASH_OPERATION_INIT NULL
#define PSA_SUCCESS 0
#define PSA_ALG_SHA_256 EVP_sha256()

static inline int psa_crypto_init(void)
{
    return PSA_SUCCESS;
}

static inline int psa_hash_setup(psa_hash_operation_t *hash, const EVP_MD *algorithm)
{
    *hash = EVP_MD_CTX_new();
    return *hash && EVP_DigestInit_ex(*hash, algorithm, NULL) ? PSA_SUCCESS : -1;
}

static inline int psa_hash_update(psa_hash_operation_t *hash, const uint8_t *bytes, size_t size)
{
    return EVP_DigestUpdate(*hash, bytes, size) ? PSA_SUCCESS : -1;
}

static inline void psa_hash_abort(psa_hash_operation_t *hash)
{
    EVP_MD_CTX_free(*hash);
    *hash = NULL;
}

static inline int psa_hash_finish(psa_hash_operation_t *hash, uint8_t *digest,
                                  size_t capacity, size_t *size)
{
    unsigned length = 0;
    if (capacity < 32 || !EVP_DigestFinal_ex(*hash, digest, &length))
    {
        return -1;
    }
    psa_hash_abort(hash);
    *size = length;
    return PSA_SUCCESS;
}

static inline int psa_hash_compute(const EVP_MD *algorithm, const uint8_t *bytes, size_t count,
                                   uint8_t *digest, size_t capacity, size_t *length)
{
    unsigned size = 0;
    if (capacity < (size_t)EVP_MD_size(algorithm) ||
            !EVP_Digest(bytes, count, digest, &size, algorithm, NULL))
    {
        return -1;
    }
    *length = size;
    return PSA_SUCCESS;
}

#endif /* __STREAM_HOST_PSA_CRYPTO_H__ */
