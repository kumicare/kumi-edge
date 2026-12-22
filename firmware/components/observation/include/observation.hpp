#pragma once
#include "door_decoder.hpp"
#include "outbox.hpp"
#include <cstddef>
#include <cstdint>

namespace kumi {
namespace observation {

constexpr std::size_t kUuidLen = 36;
constexpr std::size_t kMaxNameLen = 100; // observation-v1 gatewayId and deviceId limit
constexpr std::size_t kDigestLen = 32;

// Longest record this component can write, every field at its maximum.
constexpr std::size_t kMaxRecordLen = 816;
static_assert(kMaxRecordLen <= Outbox::kMaxPayloadLen, "a record must fit the outbox");
static_assert(kUuidLen <= Outbox::kMaxIdLen, "an observationId must fit the outbox");

// Cryptographic random source. Returns false if it cannot fill the whole buffer.
class RandomSource {
  public:
    virtual ~RandomSource() = default;
    RandomSource(const RandomSource &) = delete;
    RandomSource &operator=(const RandomSource &) = delete;
    virtual bool fill(std::uint8_t *out, std::size_t len) = 0;

  protected:
    RandomSource() = default;
};

class Sha256 {
  public:
    virtual ~Sha256() = default;
    Sha256(const Sha256 &) = delete;
    Sha256 &operator=(const Sha256 &) = delete;
    virtual bool digest(const std::uint8_t *data, std::size_t len,
                        std::uint8_t out[kDigestLen]) = 0;

  protected:
    Sha256() = default;
};

// Where the frame came from. The producer must say so: there is no default that
// could turn synthetic input into a care event, or a real event into a test one.
enum class Source : std::uint8_t { Unspecified, XiaomiBle, Synthetic };

// Wall-clock mapping as it stood when the frame was received. Copy it together
// with the frame. A mapping obtained later must not be used for an older frame.
struct ClockSnapshot {
    bool synced = false;
    std::int64_t unix_ms = 0;              // UTC at anchor_monotonic_ms
    std::uint64_t anchor_monotonic_ms = 0; // when the clock was synchronized
    std::uint64_t valid_until_ms = 0;      // last monotonic time this mapping is trusted
};

// One received advertisement, captured in the BLE callback.
struct Reception {
    const std::uint8_t *service_data = nullptr; // MiBeacon bytes after the 0xFE95 UUID
    std::size_t service_data_len = 0;
    std::uint64_t monotonic_ms = 0; // at reception, not at processing
    int rssi_dbm = 0;
    ClockSnapshot clock{};
    Source source = Source::Unspecified;
};

// Strings are copied by begin().
struct BootConfig {
    const char *device_id = nullptr;
    const char *gateway_id = nullptr;
    std::uint64_t boot_counter = 0; // already incremented and persisted for this boot
    std::uint32_t first_sequence = 1;
};

enum class Status : std::uint8_t {
    Ok,
    InvalidArgument,
    InvalidConfig,
    InvalidBootCounter,
    AlreadyStarted,
    NotStarted,
    FrameRejected, // see Result::decode
    SequenceExhausted,
    RandomFailed,
    DigestFailed,
    TooLong,
};

struct Result {
    Status status = Status::InvalidArgument;
    DecodeStatus decode = DecodeStatus::InvalidArgument; // meaningful for FrameRejected
};

// What Outbox::enqueue() takes. Empty unless write() returned Ok. Keep it
// unchanged to retry an enqueue; writing the frame again makes a new reception.
struct Record {
    char observation_id[kUuidLen + 1]{};
    std::uint8_t payload[kMaxRecordLen]{}; // JSON, not NUL-terminated
    std::size_t payload_len = 0;
};

// Turns one authenticated door frame into one observation-v1 record. It decodes
// the frame itself, so counters and digest can only come from a verified frame.
// It has no clock: every time comes from the Reception.
//
// Single owner task. No heap, locks, logging or flash access.
class ObservationWriter {
  public:
    ObservationWriter(const DoorDecoder &decoder, Sha256 &sha256, RandomSource &random)
        : decoder_(decoder), sha256_(sha256), random_(random) {}
    ObservationWriter(const ObservationWriter &) = delete;
    ObservationWriter &operator=(const ObservationWriter &) = delete;

    // Mints the bootId. Succeeds once per object; may be retried after a failure.
    Status begin(const BootConfig &config);

    // Each authenticated door frame uses one sequence number, even if a later
    // step fails, so a lost record is visible as a gap.
    Result write(const Reception &reception, const std::uint8_t *key, std::size_t key_len,
                 Record *out);

    const char *boot_id() const { return boot_id_; } // "" before begin()

  private:
    bool mint_uuid(char out[kUuidLen + 1]);

    const DoorDecoder &decoder_;
    Sha256 &sha256_;
    RandomSource &random_;
    char device_id_[kMaxNameLen + 1]{};
    char gateway_id_[kMaxNameLen + 1]{};
    char boot_id_[kUuidLen + 1]{};
    std::uint64_t boot_counter_ = 0;
    std::uint32_t next_sequence_ = 0; // 0 once exhausted
    std::uint8_t boot_uuid_[16]{};
    std::uint8_t last_uuid_[16]{};
    bool started_ = false;
};

const char *to_string(Status value);

} // namespace observation
} // namespace kumi
