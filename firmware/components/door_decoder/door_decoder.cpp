#include "door_decoder.hpp"

namespace kumi {
namespace {

uint16_t read_le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

DecodeResult fail(DecodeStatus status) {
    DecodeResult result;
    result.status = status;
    return result;
}

} // namespace

DecodeResult DoorDecoder::decode(const uint8_t *frame, size_t frame_len, const uint8_t *key,
                                 size_t key_len) const {
    if (!key || key_len != kKeySize)
        return fail(DecodeStatus::InvalidArgument);
    if (!frame)
        return fail(frame_len == 0 ? DecodeStatus::Truncated : DecodeStatus::InvalidArgument);
    if (frame_len < kMinFrameSize || frame_len > kMaxFrameSize)
        return fail(DecodeStatus::Truncated);

    const uint16_t product_id = read_le16(frame + 2);
    if (product_id != kProductId)
        return fail(DecodeStatus::WrongProduct);

    // Layout matches legacy/python-bridge/decrypt_xiaomi.py:
    // [0:2] unused here, [2:5] product+counter, [5:11] MAC, then ciphertext||ext||tag.
    const uint8_t *mac = frame + 5;
    const uint8_t *product_and_counter = frame + 2;
    const uint8_t *encrypted = frame + 11;
    const size_t encrypted_len = frame_len - 11;
    if (encrypted_len < 7)
        return fail(DecodeStatus::Truncated);

    const size_t ciphertext_len = encrypted_len - 7;
    const uint8_t *ciphertext = encrypted;
    const uint8_t *extended_counter = encrypted + ciphertext_len;
    const uint8_t *tag = extended_counter + 3;

    uint8_t nonce[12];
    for (size_t i = 0; i < 6; ++i)
        nonce[i] = mac[i];
    for (size_t i = 0; i < 3; ++i)
        nonce[6 + i] = product_and_counter[i];
    for (size_t i = 0; i < 3; ++i)
        nonce[9 + i] = extended_counter[i];

    const uint8_t aad = 0x11;
    uint8_t plaintext[kMaxFrameSize]{};
    if (!crypto_.decrypt_and_verify(key, nonce, &aad, 1, ciphertext, ciphertext_len, tag,
                                    plaintext)) {
        return fail(DecodeStatus::AuthFailed);
    }

    if (ciphertext_len < 4)
        return fail(DecodeStatus::Truncated);

    const uint16_t object_id = read_le16(plaintext);
    const uint8_t object_length = plaintext[2];
    if (ciphertext_len < static_cast<size_t>(3) + object_length)
        return fail(DecodeStatus::Truncated);
    if (object_id != kDoorObjectId || object_length != 1)
        return fail(DecodeStatus::UnknownType);

    DecodeResult result;
    result.status = DecodeStatus::Ok;
    switch (plaintext[3]) {
    case 0:
        result.event = DoorEvent::Open;
        return result;
    case 1:
        result.event = DoorEvent::Closed;
        return result;
    case 2:
        result.event = DoorEvent::LeftOpen;
        return result;
    default:
        return fail(DecodeStatus::UnknownType);
    }
}

} // namespace kumi
