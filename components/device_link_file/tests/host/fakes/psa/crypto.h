#ifndef __FILE_PEER_PSA_CRYPTO_H__
#define __FILE_PEER_PSA_CRYPTO_H__

#include "ble_runtime/tests/host/fakes/stream/psa/crypto.h"

static inline int psa_hash_clone(const psa_hash_operation_t *source,
                                 psa_hash_operation_t *target)
{
    *target = EVP_MD_CTX_new();
    return *target && EVP_MD_CTX_copy_ex(*target, *source) ? PSA_SUCCESS : -1;
}

#endif /* __FILE_PEER_PSA_CRYPTO_H__ */
