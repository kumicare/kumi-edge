#include "observation.hpp"
#include "record_json.hpp"

#include <cstring>

namespace kumi {
namespace observation {
namespace {

// Schema pattern ^[A-Za-z0-9_-]{1,100}$. Nothing in it needs JSON escaping.
bool copy_name(const char *name, char out[kMaxNameLen + 1]) {
    if (!name)
        return false;
    std::size_t len = 0;
    for (; name[len] != '\0'; ++len) {
        const char c = name[len];
        const bool allowed = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                             (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!allowed || len == kMaxNameLen)
            return false;
        out[len] = c;
    }
    out[len] = '\0';
    return len != 0;
}

void format_uuid(const std::uint8_t bytes[16], char out[kUuidLen + 1]) {
    constexpr char hex[] = "0123456789abcdef";
    std::size_t at = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            out[at++] = '-';
        out[at++] = hex[bytes[i] >> 4];
        out[at++] = hex[bytes[i] & 0x0f];
    }
    out[at] = '\0';
}

// The contract allows -127..0 and has no "unknown". RSSI is diagnostic only, so
// an unusable reading must not cost a door event. BLE reports 127 for "not
// available" and permits readings up to +20 dBm.
int contract_rssi(int dbm) {
    if (dbm > 0 && dbm <= 20)
        return 0;
    return dbm < -127 || dbm > 20 ? -127 : dbm;
}

Result make_result(Status status, DecodeStatus decode) {
    Result result;
    result.status = status;
    result.decode = decode;
    return result;
}

} // namespace

bool ObservationWriter::mint_uuid(char out[kUuidLen + 1]) {
    std::uint8_t bytes[16]{};
    if (!random_.fill(bytes, sizeof(bytes)))
        return false;
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0f) | 0x40); // version 4
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3f) | 0x80); // RFC 9562 variant
    // A stuck generator would give different receptions the same identity.
    if (std::memcmp(bytes, boot_uuid_, sizeof(bytes)) == 0 ||
        std::memcmp(bytes, last_uuid_, sizeof(bytes)) == 0)
        return false;
    std::memcpy(last_uuid_, bytes, sizeof(bytes));
    format_uuid(bytes, out);
    return true;
}

Status ObservationWriter::begin(const BootConfig &config) {
    if (started_)
        return Status::AlreadyStarted;
    if (!copy_name(config.device_id, device_id_) || !copy_name(config.gateway_id, gateway_id_) ||
        config.first_sequence == 0)
        return Status::InvalidConfig;
    if (config.boot_counter == 0) // never persisted, or wrapped
        return Status::InvalidBootCounter;
    if (!mint_uuid(boot_id_))
        return Status::RandomFailed;
    std::memcpy(boot_uuid_, last_uuid_, sizeof(boot_uuid_));
    boot_counter_ = config.boot_counter;
    next_sequence_ = config.first_sequence;
    started_ = true;
    return Status::Ok;
}

Result ObservationWriter::write(const Reception &reception, const std::uint8_t *key,
                                std::size_t key_len, Record *out) {
    if (!out)
        return make_result(Status::InvalidArgument, DecodeStatus::InvalidArgument);
    // A failed call must not leave an earlier record behind to be enqueued again.
    out->observation_id[0] = '\0';
    out->payload_len = 0;

    if (!started_)
        return make_result(Status::NotStarted, DecodeStatus::InvalidArgument);
    if (reception.source != Source::XiaomiBle && reception.source != Source::Synthetic)
        return make_result(Status::InvalidArgument, DecodeStatus::InvalidArgument);

    const std::uint8_t *frame = reception.service_data;
    const std::size_t frame_len = reception.service_data_len;
    const DecodeResult decoded = decoder_.decode(frame, frame_len, key, key_len);
    if (decoded.status != DecodeStatus::Ok)
        return make_result(Status::FrameRejected, decoded.status);

    if (next_sequence_ == 0)
        return make_result(Status::SequenceExhausted, decoded.status);

    Fields fields;
    fields.sequence = next_sequence_;
    next_sequence_ = next_sequence_ == UINT32_MAX ? 0 : next_sequence_ + 1;

    std::uint8_t digest[kDigestLen];
    if (!sha256_.digest(frame, frame_len, digest))
        return make_result(Status::DigestFailed, decoded.status);
    char id[kUuidLen + 1];
    if (!mint_uuid(id))
        return make_result(Status::RandomFailed, decoded.status);
    char utc[kUtcLen + 1];

    // Same layout as DoorDecoder: the 8-bit counter is byte 4 and the extended
    // counter is the 3 bytes before the 4-byte tag, least significant first.
    const std::uint8_t *extended = frame + frame_len - 7;
    fields.frame_counter = frame[4];
    fields.extended_counter = static_cast<std::uint32_t>(extended[0]) |
                              static_cast<std::uint32_t>(extended[1]) << 8 |
                              static_cast<std::uint32_t>(extended[2]) << 16;
    fields.observation_id = id;
    fields.device_id = device_id_;
    fields.gateway_id = gateway_id_;
    fields.boot_id = boot_id_;
    fields.boot_counter = boot_counter_;
    fields.event = decoded.event;
    fields.observed_at =
        reception_utc(reception.clock, reception.monotonic_ms, utc) ? utc : nullptr;
    fields.monotonic_ms = reception.monotonic_ms;
    fields.rssi_dbm = contract_rssi(reception.rssi_dbm);
    fields.digest = digest;
    fields.source = reception.source;

    const std::size_t len = serialize(fields, out->payload, sizeof(out->payload));
    if (len == 0)
        return make_result(Status::TooLong, decoded.status);
    std::memcpy(out->observation_id, id, sizeof(id));
    out->payload_len = len;
    return make_result(Status::Ok, decoded.status);
}

const char *to_string(Status value) {
    switch (value) {
    case Status::Ok:
        return "OK";
    case Status::InvalidArgument:
        return "INVALID_ARGUMENT";
    case Status::InvalidConfig:
        return "INVALID_CONFIG";
    case Status::InvalidBootCounter:
        return "INVALID_BOOT_COUNTER";
    case Status::AlreadyStarted:
        return "ALREADY_STARTED";
    case Status::NotStarted:
        return "NOT_STARTED";
    case Status::FrameRejected:
        return "FRAME_REJECTED";
    case Status::SequenceExhausted:
        return "SEQUENCE_EXHAUSTED";
    case Status::RandomFailed:
        return "RANDOM_FAILED";
    case Status::DigestFailed:
        return "DIGEST_FAILED";
    case Status::TooLong:
        return "TOO_LONG";
    }
    return "INVALID_ARGUMENT";
}

} // namespace observation
} // namespace kumi
