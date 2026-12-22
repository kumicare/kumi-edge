#include "door_decoder.hpp"
#include "host_aes_ccm.hpp"

#include <cassert>
#include <cstdint>

int main() {
    kumi::HostAesCcm crypto;
    kumi::DoorDecoder decoder(crypto);
    constexpr uint8_t key[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

    const auto truncated = decoder.decode(key, 4, key, 16);
    assert(truncated.status == kumi::DecodeStatus::Truncated);

    uint8_t wrong_product[22]{};
    const auto product = decoder.decode(wrong_product, sizeof(wrong_product), key, 16);
    assert(product.status == kumi::DecodeStatus::WrongProduct);

    uint8_t door_shaped[22]{};
    door_shaped[2] = 0x8b;
    door_shaped[3] = 0x09;
    const auto bad_key_len = decoder.decode(door_shaped, sizeof(door_shaped), key, 15);
    assert(bad_key_len.status == kumi::DecodeStatus::InvalidArgument);

    const auto null_frame = decoder.decode(nullptr, 22, key, 16);
    assert(null_frame.status == kumi::DecodeStatus::InvalidArgument);

    const auto null_key = decoder.decode(door_shaped, sizeof(door_shaped), nullptr, 16);
    assert(null_key.status == kumi::DecodeStatus::InvalidArgument);

    uint8_t too_long[65]{};
    too_long[2] = 0x8b;
    too_long[3] = 0x09;
    const auto oversized = decoder.decode(too_long, sizeof(too_long), key, 16);
    assert(oversized.status == kumi::DecodeStatus::Truncated);

    const auto unauthenticated = decoder.decode(door_shaped, sizeof(door_shaped), key, 16);
    assert(unauthenticated.status == kumi::DecodeStatus::AuthFailed);
    return 0;
}
