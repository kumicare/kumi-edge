#pragma once
#include "aes_ccm.hpp"

namespace kumi {

// ESP-IDF PSA Crypto AES-128-CCM with a 4-byte tag. Call psa_crypto_init() before use,
// or construct this adapter which initializes PSA once.
class PsaAesCcm : public AesCcm {
  public:
    PsaAesCcm();

    bool decrypt_and_verify(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad,
                            size_t aad_len, const uint8_t *ciphertext, size_t ciphertext_len,
                            const uint8_t tag[4], uint8_t *plaintext) override;
};

} // namespace kumi
