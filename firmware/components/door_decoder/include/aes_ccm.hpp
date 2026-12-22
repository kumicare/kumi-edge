#pragma once
#include <cstddef>
#include <cstdint>

namespace kumi {

// Injected AES-128-CCM adapter. Implementations must not log key material.
class AesCcm {
  public:
    virtual ~AesCcm() = default;
    AesCcm(const AesCcm &) = delete;
    AesCcm &operator=(const AesCcm &) = delete;

    // Decrypt ciphertext and verify a 4-byte tag. plaintext must hold ciphertext_len bytes.
    // Returns false on authentication failure or crypto error.
    virtual bool decrypt_and_verify(const uint8_t key[16], const uint8_t nonce[12],
                                    const uint8_t *aad, size_t aad_len, const uint8_t *ciphertext,
                                    size_t ciphertext_len, const uint8_t tag[4],
                                    uint8_t *plaintext) = 0;

  protected:
    AesCcm() = default;
};

} // namespace kumi
