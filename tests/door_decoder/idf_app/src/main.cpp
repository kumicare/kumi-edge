#include "door_decoder.hpp"
#include "psa_aes_ccm.hpp"
#include "psa/crypto.h"

#include <cstdio>
#include <cstring>

namespace {

// Synthetic known-answer vectors. Key is bytes(range(16)); MAC is 01:02:03:04:05:06.
// Not a device secret. Board execution remains pending until human testing.
constexpr uint8_t kKey[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
constexpr uint8_t kWrongKey[16] = {};

constexpr uint8_t kOpen[] = {0x58, 0x58, 0x8b, 0x09, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                             0x5d, 0x21, 0x4d, 0x00, 0x00, 0x00, 0x00, 0x59, 0x9d, 0x0c, 0xd3};
constexpr uint8_t kClosed[] = {0x58, 0x58, 0x8b, 0x09, 0x02, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                               0x96, 0xc9, 0x90, 0x27, 0x00, 0x00, 0x00, 0x6a, 0xc3, 0xfd, 0x3c};
constexpr uint8_t kLeftOpen[] = {0x58, 0x58, 0x8b, 0x09, 0x03, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                 0x3b, 0xf0, 0x83, 0xe8, 0x00, 0x00, 0x00, 0x15, 0x7c, 0x40, 0x2e};
constexpr uint8_t kUnknown[] = {0x58, 0x58, 0x8b, 0x09, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                0x45, 0x21, 0x4d, 0x00, 0x00, 0x00, 0x00, 0xe3, 0x42, 0x06, 0x4f};

int g_failed = 0;

void expect_event(kumi::DoorDecoder &decoder, const uint8_t *frame, size_t len, const uint8_t *key,
                  kumi::DoorEvent want, const char *label) {
    const auto result = decoder.decode(frame, len, key, 16);
    const bool ok = result.status == kumi::DecodeStatus::Ok && result.event == want;
    std::printf("SMOKE %s %s\n", label, ok ? "PASS" : "FAIL");
    if (!ok)
        ++g_failed;
}

void expect_status(kumi::DoorDecoder &decoder, const uint8_t *frame, size_t len, const uint8_t *key,
                   size_t key_len, kumi::DecodeStatus want, const char *label) {
    const auto result = decoder.decode(frame, len, key, key_len);
    const bool ok = result.status == want;
    std::printf("SMOKE %s %s\n", label, ok ? "PASS" : "FAIL");
    if (!ok)
        ++g_failed;
}

} // namespace

extern "C" void app_main() {
    if (psa_crypto_init() != PSA_SUCCESS) {
        std::printf("SMOKE PSA_INIT FAIL\n");
        return;
    }

    kumi::PsaAesCcm crypto;
    kumi::DoorDecoder decoder(crypto);

    expect_event(decoder, kOpen, sizeof(kOpen), kKey, kumi::DoorEvent::Open, "OPEN");
    expect_event(decoder, kClosed, sizeof(kClosed), kKey, kumi::DoorEvent::Closed, "CLOSED");
    expect_event(decoder, kLeftOpen, sizeof(kLeftOpen), kKey, kumi::DoorEvent::LeftOpen,
                 "LEFT_OPEN");

    expect_status(decoder, kOpen, sizeof(kOpen), kWrongKey, 16, kumi::DecodeStatus::AuthFailed,
                  "WRONG_KEY");

    uint8_t wrong_product[sizeof(kOpen)];
    std::memcpy(wrong_product, kOpen, sizeof(kOpen));
    wrong_product[2] ^= 0x01;
    expect_status(decoder, wrong_product, sizeof(wrong_product), kKey, 16,
                  kumi::DecodeStatus::WrongProduct, "WRONG_PRODUCT");

    uint8_t bad_tag[sizeof(kOpen)];
    std::memcpy(bad_tag, kOpen, sizeof(kOpen));
    bad_tag[sizeof(kOpen) - 1] ^= 0x01;
    expect_status(decoder, bad_tag, sizeof(bad_tag), kKey, 16, kumi::DecodeStatus::AuthFailed,
                  "BAD_TAG");

    expect_status(decoder, kOpen, 17, kKey, 16, kumi::DecodeStatus::Truncated, "TRUNCATED");
    expect_status(decoder, kUnknown, sizeof(kUnknown), kKey, 16, kumi::DecodeStatus::UnknownType,
                  "UNKNOWN_TYPE");

    std::printf("SMOKE %s failed=%d board_execution=pending\n", g_failed ? "FAIL" : "PASS",
                g_failed);
}
