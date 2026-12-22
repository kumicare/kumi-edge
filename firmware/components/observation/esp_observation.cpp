#include "esp_observation.hpp"

#include "esp_random.h"
#include "psa/crypto.h"

namespace kumi {
namespace observation {

bool EspRandomSource::fill(std::uint8_t *out, std::size_t len) {
    if (!out)
        return false;
    esp_fill_random(out, len);
    return true;
}

bool PsaSha256::digest(const std::uint8_t *data, std::size_t len, std::uint8_t out[kDigestLen]) {
    if (!data || !out || psa_crypto_init() != PSA_SUCCESS) // init is idempotent
        return false;
    std::size_t written = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, data, len, out, kDigestLen, &written) == PSA_SUCCESS &&
           written == kDigestLen;
}

} // namespace observation
} // namespace kumi
