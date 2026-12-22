#pragma once
#include "aes_ccm.hpp"

namespace kumi {

// Host-only AES-128-CCM used by synthetic tests. Firmware uses PsaAesCcm instead.
class HostAesCcm : public AesCcm {
  public:
    bool decrypt_and_verify(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad,
                            size_t aad_len, const uint8_t *ciphertext, size_t ciphertext_len,
                            const uint8_t tag[4], uint8_t *plaintext) override;
};

} // namespace kumi
