#include "door_decoder.hpp"
#include "psa_aes_ccm.hpp"
#include "psa/crypto.h"

extern "C" void app_main() {
    if (psa_crypto_init() != PSA_SUCCESS)
        return;
    kumi::PsaAesCcm crypto;
    kumi::DoorDecoder decoder(crypto);
    uint8_t key[kumi::DoorDecoder::kKeySize]{};
    uint8_t frame[kumi::DoorDecoder::kMinFrameSize]{};
    // Compile-and-link check only. Synthetic empty buffers must be rejected.
    const auto result = decoder.decode(frame, sizeof(frame), key, sizeof(key));
    (void)result;
}
