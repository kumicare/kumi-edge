#include "host_adapters.hpp"
#include "host_aes_ccm.hpp"
#include "record_json.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace kumi;
using namespace kumi::observation;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            std::printf("%s:%d: %s\n", __func__, __LINE__, #condition);                            \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

// Synthetic vectors shared with tests/door_decoder/idf_app. Not a device secret.
constexpr std::uint8_t kKey[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
constexpr std::uint8_t kWrongKey[16] = {};
constexpr std::uint8_t kOpen[] = {0x58, 0x58, 0x8b, 0x09, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                  0x5d, 0x21, 0x4d, 0x00, 0x00, 0x00, 0x00, 0x59, 0x9d, 0x0c, 0xd3};
constexpr std::uint8_t kUnknown[] = {0x58, 0x58, 0x8b, 0x09, 0x01, 0x01, 0x02, 0x03,
                                     0x04, 0x05, 0x06, 0x45, 0x21, 0x4d, 0x00, 0x00,
                                     0x00, 0x00, 0xe3, 0x42, 0x06, 0x4f};
constexpr std::int64_t kNewYear2026 = 1767225600000;

struct Rig {
    HostAesCcm crypto;
    DoorDecoder decoder{crypto};
    HostSha256 sha256;
    FakeRandom random;
    ObservationWriter writer{decoder, sha256, random};
    Record record;

    Status begin(std::uint64_t boot_counter = 7, std::uint32_t first_sequence = 1) {
        return writer.begin({"front-door", "gateway-a", boot_counter, first_sequence});
    }
    Result write(const Reception &in, const std::uint8_t *key = kKey) {
        return writer.write(in, key, 16, &record);
    }
    std::string json() const {
        return std::string(record.payload, record.payload + record.payload_len);
    }
    bool empty() const { return record.payload_len == 0 && record.observation_id[0] == '\0'; }
    bool has(const std::string &text) const { return json().find(text) != std::string::npos; }
};

Reception reception() {
    Reception in;
    in.service_data = kOpen;
    in.service_data_len = sizeof(kOpen);
    in.monotonic_ms = 5000;
    in.rssi_dbm = -61;
    in.source = Source::Synthetic;
    return in;
}

ClockSnapshot synced(std::uint64_t anchor, std::uint64_t until) {
    ClockSnapshot clock;
    clock.synced = true;
    clock.unix_ms = kNewYear2026;
    clock.anchor_monotonic_ms = anchor;
    clock.valid_until_ms = until;
    return clock;
}

void test_begin_validates_configuration() {
    const std::string longest(kMaxNameLen, 'd');
    const std::string too_long(kMaxNameLen + 1, 'd');
    const char *bad[] = {nullptr, "",    too_long.c_str(), "a b", "a\"b", "a\\b", "a/b",
                         "a\n",   "\x80"};
    for (const char *name : bad) {
        Rig rig;
        CHECK(rig.writer.begin({name, "gateway-a", 1, 1}) == Status::InvalidConfig);
        CHECK(rig.writer.begin({"front-door", name, 1, 1}) == Status::InvalidConfig);
        CHECK(rig.write(reception()).status == Status::NotStarted);
        // A corrected configuration can still start this object.
        CHECK(rig.writer.begin({longest.c_str(), "AZaz09_-", 1, 1}) == Status::Ok);
    }
    Rig rig;
    CHECK(rig.begin(0) == Status::InvalidBootCounter);
    CHECK(rig.begin(1, 0) == Status::InvalidConfig);
    CHECK(rig.writer.boot_id()[0] == '\0');
}

void test_begin_once_and_strings_are_copied() {
    Rig rig;
    char device[] = "front-door";
    CHECK(rig.writer.begin({device, "gateway-a", 7, 1}) == Status::Ok);
    std::memset(device, 'x', sizeof(device) - 1);
    const std::string boot = rig.writer.boot_id();
    // A second begin() would restart the sequence under a new bootId.
    CHECK(rig.begin() == Status::AlreadyStarted);
    CHECK(boot == rig.writer.boot_id());
    CHECK(rig.write(reception()).status == Status::Ok);
    CHECK(rig.has("\"deviceId\":\"front-door\""));
}

void test_uuid_format_and_random_failures() {
    Rig rig;
    rig.random.fail = true;
    CHECK(rig.begin() == Status::RandomFailed);
    CHECK(rig.write(reception()).status == Status::NotStarted);
    rig.random.fail = false;
    rig.random.next = 0xf0;
    CHECK(rig.begin() == Status::Ok);
    CHECK(std::string(rig.writer.boot_id()) == "f0f1f2f3-f4f5-46f7-b8f9-fafbfcfdfeff");

    rig.random.fail = true;
    CHECK(rig.write(reception()).status == Status::RandomFailed);
    CHECK(rig.empty());
    rig.random.fail = false;
    CHECK(rig.write(reception()).status == Status::Ok);
    CHECK(std::string(rig.record.observation_id) == "10111213-1415-4617-9819-1a1b1c1d1e1f");
    CHECK(rig.has("\"observationId\":\"10111213-1415-4617-9819-1a1b1c1d1e1f\""));
    CHECK(rig.has("\"sequence\":2,")); // the failed one stays visible as a gap
}

void test_stuck_random_never_repeats_an_identity() {
    Rig boot;
    boot.random.step = 0;
    CHECK(boot.begin() == Status::Ok);
    CHECK(boot.write(reception()).status == Status::RandomFailed); // equals bootId

    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    rig.random.step = 0;
    CHECK(rig.write(reception()).status == Status::Ok);
    CHECK(rig.write(reception()).status == Status::RandomFailed); // equals the last one
    CHECK(rig.empty());
    // Back to the bytes that made the bootId.
    rig.random.step = 1;
    rig.random.next = 0;
    CHECK(rig.write(reception()).status == Status::RandomFailed);
}

void test_rejected_frames_produce_nothing() {
    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    CHECK(rig.write(reception()).status == Status::Ok);
    const int digests = rig.sha256.calls;

    const auto rejected = [&](const Reception &in, const std::uint8_t *key, DecodeStatus why) {
        const Result result = rig.write(in, key);
        CHECK(result.status == Status::FrameRejected && result.decode == why);
        CHECK(rig.empty());
    };
    Reception in = reception();
    rejected(in, kWrongKey, DecodeStatus::AuthFailed);
    rejected(in, nullptr, DecodeStatus::InvalidArgument);
    in.service_data_len = 17;
    rejected(in, kKey, DecodeStatus::Truncated);
    in = reception();
    in.service_data = nullptr;
    rejected(in, kKey, DecodeStatus::InvalidArgument);
    in = reception();
    in.service_data = kUnknown;
    rejected(in, kKey, DecodeStatus::UnknownType);
    // Counter bytes are authenticated: changing one must not yield evidence.
    for (const std::size_t at : {4, 15, 16, 17}) {
        std::uint8_t frame[sizeof(kOpen)];
        std::memcpy(frame, kOpen, sizeof(frame));
        frame[at] ^= 1;
        in.service_data = frame;
        rejected(in, kKey, DecodeStatus::AuthFailed);
    }
    CHECK(rig.sha256.calls == digests);
    // Rejected frames are not receptions and use no sequence number.
    CHECK(rig.write(reception()).status == Status::Ok);
    CHECK(rig.has("\"sequence\":2,"));
}

void test_digest_failure() {
    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    CHECK(rig.write(reception()).status == Status::Ok);
    rig.sha256.fail = true;
    CHECK(rig.write(reception()).status == Status::DigestFailed);
    CHECK(rig.empty());
}

void test_sequence_exhaustion_is_permanent() {
    Rig rig;
    CHECK(rig.begin(UINT64_MAX, UINT32_MAX - 1) == Status::Ok);
    CHECK(rig.write(reception()).status == Status::Ok);
    CHECK(rig.has("\"bootCounter\":18446744073709551615,\"sequence\":4294967294,"));
    CHECK(rig.write(reception()).status == Status::Ok);
    CHECK(rig.has("\"sequence\":4294967295,"));
    for (int i = 0; i < 3; ++i) {
        CHECK(rig.write(reception()).status == Status::SequenceExhausted);
        CHECK(rig.empty());
    }
    CHECK(rig.begin() == Status::AlreadyStarted);
}

void test_source_must_be_stated() {
    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    Reception in = reception();
    in.source = Source::Unspecified;
    CHECK(rig.write(in).status == Status::InvalidArgument);
    in.source = static_cast<Source>(9);
    CHECK(rig.write(in).status == Status::InvalidArgument);
    in.source = Source::Synthetic;
    CHECK(rig.write(in).status == Status::Ok);
    CHECK(rig.has("\"source\":\"SYNTHETIC_OBSERVATION\"}") && !rig.has("XIAOMI"));
    in.source = Source::XiaomiBle;
    CHECK(rig.write(in).status == Status::Ok);
    CHECK(rig.has("\"source\":\"XIAOMI_BLE\"}") && !rig.has("SYNTHETIC"));
    CHECK(rig.writer.write(in, kKey, 16, nullptr).status == Status::InvalidArgument);
}

void test_reception_time_boundaries() {
    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    const auto observed = [&](const ClockSnapshot &clock) {
        Reception in = reception(); // received at 5000
        in.clock = clock;
        CHECK(rig.write(in).status == Status::Ok);
        CHECK(rig.has("\"monotonicMs\":5000,"));
        if (rig.has("\"clockQuality\":\"UNSYNCED\",\"observedAt\":null,"))
            return std::string("null");
        const std::string marker = "\"clockQuality\":\"SYNCED\",\"observedAt\":\"";
        const std::size_t at = rig.json().find(marker);
        CHECK(at != std::string::npos);
        return rig.json().substr(at + marker.size(), kUtcLen);
    };
    CHECK(observed(ClockSnapshot{}) == "null");
    CHECK(observed(synced(3766, 9000)) == "2026-01-01T00:00:01.234Z");
    CHECK(observed(synced(5000, 5000)) == "2026-01-01T00:00:00.000Z");
    CHECK(observed(synced(5001, 9000)) == "null");             // synchronized after the reception
    CHECK(observed(synced(UINT64_MAX, UINT64_MAX)) == "null"); // subtraction must not wrap
    CHECK(observed(synced(1000, 4999)) == "null");             // mapping had expired
    ClockSnapshot clock = synced(1000, 9000);
    clock.synced = false;
    CHECK(observed(clock) == "null");

    // Implausible wall clocks, including values that would overflow.
    clock = synced(5000, UINT64_MAX);
    for (const std::int64_t bad : {std::int64_t{0}, std::int64_t{-1}, INT64_MIN, INT64_MAX,
                                   std::int64_t{1735689599999}, std::int64_t{253402300800000}}) {
        clock.unix_ms = bad;
        CHECK(observed(clock) == "null");
    }
    clock.unix_ms = 1735689600000;
    CHECK(observed(clock) == "2025-01-01T00:00:00.000Z");
    clock.unix_ms = 253402300799999;
    CHECK(observed(clock) == "9999-12-31T23:59:59.999Z");
    clock.anchor_monotonic_ms = 4999;
    CHECK(observed(clock) == "null");
    char utc[kUtcLen + 1];
    CHECK(!reception_utc(synced(0, UINT64_MAX), UINT64_MAX, utc));
}

void test_rssi_stays_in_contract() {
    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    const struct {
        int dbm;
        const char *want;
    } cases[] = {{0, "0"},     {-1, "-1"},          {-127, "-127"},     {-128, "-127"},
                 {1, "0"},     {20, "0"},           {21, "-127"},       {127, "-127"},
                 {-61, "-61"}, {INT32_MAX, "-127"}, {INT32_MIN, "-127"}};
    for (const auto &item : cases) {
        Reception in = reception();
        in.rssi_dbm = item.dbm;
        CHECK(rig.write(in).status == Status::Ok);
        CHECK(rig.has(std::string("\"rssi\":") + item.want + ","));
    }
}

void test_maximum_record_and_overflow() {
    const std::string name(kMaxNameLen, 'n');
    const std::uint8_t digest[kDigestLen] = {};
    Fields fields;
    fields.observation_id = fields.boot_id = "00000000-0000-4000-8000-000000000000";
    fields.device_id = fields.gateway_id = name.c_str();
    fields.boot_counter = fields.monotonic_ms = UINT64_MAX;
    fields.sequence = UINT32_MAX;
    fields.event = DoorEvent::LeftOpen;
    fields.observed_at = "9999-12-31T23:59:59.999Z";
    fields.rssi_dbm = -127;
    fields.digest = digest;
    fields.frame_counter = 255;
    fields.extended_counter = 0xffffff;
    fields.source = Source::Synthetic;

    std::uint8_t out[kMaxRecordLen + 1];
    CHECK(serialize(fields, out, sizeof(out)) == kMaxRecordLen);
    CHECK(serialize(fields, out, kMaxRecordLen) == kMaxRecordLen);
    for (std::size_t capacity = 0; capacity < kMaxRecordLen; ++capacity) {
        std::vector<std::uint8_t> small(capacity); // exact size, so ASan sees any overrun
        CHECK(serialize(fields, small.data(), capacity) == 0);
    }
}

void test_retry_keeps_the_same_bytes() {
    Rig rig;
    CHECK(rig.begin() == Status::Ok);
    CHECK(rig.write(reception()).status == Status::Ok); // UNSYNCED
    const Record stored = rig.record;
    Reception later = reception();
    later.clock = synced(4000, 9000);
    CHECK(rig.write(later).status == Status::Ok);
    CHECK(std::strcmp(stored.observation_id, rig.record.observation_id) != 0);
    const std::string old(stored.payload, stored.payload + stored.payload_len);
    CHECK(old.find("\"clockQuality\":\"UNSYNCED\",\"observedAt\":null,") != std::string::npos);
}

} // namespace

int main() {
    test_begin_validates_configuration();
    test_begin_once_and_strings_are_copied();
    test_uuid_format_and_random_failures();
    test_stuck_random_never_repeats_an_identity();
    test_rejected_frames_produce_nothing();
    test_digest_failure();
    test_sequence_exhaustion_is_permanent();
    test_source_must_be_stated();
    test_reception_time_boundaries();
    test_rssi_stays_in_contract();
    test_maximum_record_and_overflow();
    test_retry_keeps_the_same_bytes();
    std::printf("observation tests passed\n");
}
