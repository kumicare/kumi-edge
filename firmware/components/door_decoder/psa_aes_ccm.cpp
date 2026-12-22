#include "psa_aes_ccm.hpp"

#include "psa/crypto.h"
#include <cstring>

namespace kumi {
namespace {

constexpr psa_algorithm_t kCcmTag4 = PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, 4);

class PsaKey {
  public:
    PsaKey() = default;
    PsaKey(const PsaKey &) = delete;
    PsaKey &operator=(const PsaKey &) = delete;
    ~PsaKey() {
        if (id_ != 0)
            psa_destroy_key(id_);
    }

    bool import_aes128(const uint8_t key[16]) {
        psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
        psa_set_key_algorithm(&attributes, kCcmTag4);
        psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
        psa_set_key_bits(&attributes, 128);
        const psa_status_t status = psa_import_key(&attributes, key, 16, &id_);
        psa_reset_key_attributes(&attributes);
        return status == PSA_SUCCESS;
    }

    psa_key_id_t id() const { return id_; }

  private:
    psa_key_id_t id_ = 0;
};

} // namespace

PsaAesCcm::PsaAesCcm() { psa_crypto_init(); }

bool PsaAesCcm::decrypt_and_verify(const uint8_t key[16], const uint8_t nonce[12],
                                   const uint8_t *aad, size_t aad_len, const uint8_t *ciphertext,
                                   size_t ciphertext_len, const uint8_t tag[4],
                                   uint8_t *plaintext) {
    if (!key || !nonce || !tag || (aad_len && !aad) ||
        (ciphertext_len && (!ciphertext || !plaintext)))
        return false;
    if (ciphertext_len > 64)
        return false;

    PsaKey imported;
    if (!imported.import_aes128(key))
        return false;

    uint8_t combined[68];
    if (ciphertext_len)
        std::memcpy(combined, ciphertext, ciphertext_len);
    std::memcpy(combined + ciphertext_len, tag, 4);

    uint8_t sink = 0;
    uint8_t *out = ciphertext_len ? plaintext : &sink;
    size_t out_len = 0;
    const psa_status_t status =
        psa_aead_decrypt(imported.id(), kCcmTag4, nonce, 12, aad, aad_len, combined,
                         ciphertext_len + 4, out, ciphertext_len ? ciphertext_len : 1, &out_len);
    std::memset(combined, 0, sizeof(combined));
    return status == PSA_SUCCESS && out_len == ciphertext_len;
}

} // namespace kumi
