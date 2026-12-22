#pragma once
#include "device.hpp"
#include "settings_store.hpp"
#include <cstddef>
#include <cstdint>

namespace kumi {
namespace settings {

using device::BoardTarget;
using device::Millis;

// The tag on the wire and in flash is the enum value plus one. Append only.
enum class Field : std::uint8_t {
    BoardId,
    GatewayId,
    HomeId,
    DeviceId,
    Target,
    Mode,
    WifiSsid,
    WifiPassword,
    MqttHost,
    MqttPort,
    MqttClientId,
    MqttUsername,
    MqttPassword,
    TrustSource,
    CaPem,
    ClientCertPem,
    ClientKeyPem,
    SensorBindkey,
};
constexpr std::size_t kFieldCount = 18;

enum class Mode : std::uint8_t { Unset = 0, CaptureOnly = 1, LabNetwork = 2 };
enum class TrustSource : std::uint8_t { CaPem = 1, CertificateBundle = 2 };

constexpr std::size_t kTopicIdMax = 100; // observation-v1 deviceId and MQTT topic part limit

// Largest accepted value per field, in Field order.
constexpr std::uint16_t kFieldMax[kFieldCount] = {
    device::kBoardIdMax,
    device::kBoardIdMax,
    kTopicIdMax,
    kTopicIdMax,
    1,
    1,
    device::kSsidMax,
    device::kPasswordMax,
    device::kHostMax,
    2,
    device::kClientIdMax,
    device::kUserMax,
    device::kPasswordMax,
    1,
    device::kPemMax,
    device::kPemMax,
    device::kPemMax,
    device::kBindkeySize,
};

// Profile image, used unchanged as provisioning request and as stored blob:
//   magic A5 'K' 'C' 'F' | version u8 | payload length u16 | CRC-32 u32 | payload
// The payload is a list of tag u8 | length u16 | value. Integers are big-endian.
// The CRC (zlib polynomial) covers version, payload length and payload.
constexpr std::uint8_t kImageMagic[4] = {0xA5, 'K', 'C', 'F'};
constexpr std::uint8_t kImageVersion = 1;
constexpr std::size_t kImageHeaderLen = 11;
constexpr std::size_t kFieldHeaderLen = 3;

constexpr std::size_t max_payload_len() {
    std::size_t total = 0;
    for (const std::uint16_t max : kFieldMax)
        total += kFieldHeaderLen + max;
    return total;
}
constexpr std::size_t kMaxPayloadLen = max_payload_len();
constexpr std::size_t kMaxImageLen = kImageHeaderLen + kMaxPayloadLen;

// Holds secrets, so it is wiped on clear() and destruction. About 7 KiB: use
// static or heap storage, not a task stack.
class ImageBuffer {
  public:
    ImageBuffer() = default;
    ~ImageBuffer() { clear(); }
    ImageBuffer(const ImageBuffer &) = delete;
    ImageBuffer &operator=(const ImageBuffer &) = delete;

    std::uint8_t *data() { return bytes_; }
    const std::uint8_t *data() const { return bytes_; }
    void clear();

  private:
    std::uint8_t bytes_[kMaxImageLen]{};
};

class FieldSet {
  public:
    void add(Field field) { bits_ |= bit(field); }
    bool has(Field field) const { return (bits_ & bit(field)) != 0; }
    bool empty() const { return bits_ == 0; }

  private:
    static std::uint32_t bit(Field field) { return 1u << static_cast<unsigned>(field); }
    std::uint32_t bits_ = 0;
};
static_assert(kFieldCount <= 32, "FieldSet is 32 bits wide");

enum class ProfileStatus : std::uint8_t {
    Ok,
    Absent,             // nothing stored yet, every required field is missing
    Corrupt,            // broken structure or checksum, fields cannot be trusted
    UnsupportedVersion, // written by other firmware, left untouched
    Invalid,            // see missing and invalid
    StoreFailed,        // see store
};

// Safe to log: holds field names only, never a value or a value's length.
struct ProfileReport {
    ProfileStatus status = ProfileStatus::Absent;
    StoreStatus store = StoreStatus::Ok;
    FieldSet missing;
    FieldSet invalid;

    bool ok() const { return status == ProfileStatus::Ok; }
};

// The loaded profile. Static or heap storage only. Strings stay valid until
// clear() or the next load(), so do neither while Wi-Fi or MQTT borrow them.
class Profile {
  public:
    Profile() = default;
    Profile(const Profile &) = delete;
    Profile &operator=(const Profile &) = delete;

    // Leaves the profile empty unless the report is ok(). Never writes to the
    // store. Wipes `scratch`. `target` is the chip this firmware runs on.
    ProfileReport load(Store &store, ImageBuffer &scratch, BoardTarget target);
    void clear();

    bool ready() const { return device_.ready(); }
    const device::DeviceConfig &device() const { return device_; }
    const char *home_id() const { return home_id_; }
    const char *device_id() const { return device_id_; }
    Mode mode() const { return mode_; }

  private:
    device::DeviceConfig device_;
    char home_id_[kTopicIdMax + 1]{};
    char device_id_[kTopicIdMax + 1]{};
    Mode mode_ = Mode::Unset;
};

// Checks an image without storing it.
ProfileReport inspect(const std::uint8_t *image, std::size_t len, BoardTarget target);

// Checks the image, writes it to the unused slot, reads it back, makes that slot
// active and erases the old one. An invalid image never reaches the store.
// Always wipes `image`. After StoreFailed or a power loss the next load finds
// the complete old or the complete new profile. The new profile takes effect at
// the next load, normally after a reboot.
ProfileReport save_profile(Store &store, ImageBuffer &image, std::size_t len, BoardTarget target);

// Integers above this are not exact in every JSON reader.
constexpr std::uint64_t kMaxBootCounter = (std::uint64_t{1} << 53) - 1;

enum class BootCounterStatus : std::uint8_t { Ok, ReadFailed, WriteFailed, Overflow };

struct BootCounter {
    BootCounterStatus status = BootCounterStatus::ReadFailed;
    StoreStatus store = StoreStatus::Ok;
    std::uint64_t value = 0; // 0 unless status is Ok

    bool ok() const { return status == BootCounterStatus::Ok; }
};

// Call once per boot, before the first observation. The value is committed and
// read back before it is returned. Values can be skipped but not repeated.
BootCounter next_boot_counter(Store &store);

enum class RequestEvent : std::uint8_t {
    None,
    Ready, // a complete image with a correct checksum, not yet validated
    UnsupportedVersion,
    TooLong,
    BadChecksum,
    TimedOut, // an incomplete request was dropped
};

// Finds one profile image in a byte stream. No I/O and no echo. Bytes outside a
// request are ignored. Single task.
class RequestParser {
  public:
    static constexpr Millis kIdleTimeoutMs = 2000;

    explicit RequestParser(ImageBuffer &buffer) : buffer_(buffer) {}
    RequestParser(const RequestParser &) = delete;
    RequestParser &operator=(const RequestParser &) = delete;

    RequestEvent push(std::uint8_t byte, Millis now);
    // Call regularly so that an abandoned request does not stay in RAM.
    RequestEvent poll(Millis now);
    // Valid after Ready. Pass it to save_profile(), then call reset(). Input is
    // ignored until then.
    std::size_t length() const { return ready_ ? used_ : 0; }
    void reset();

  private:
    ImageBuffer &buffer_;
    std::size_t used_ = 0;
    std::size_t expected_ = 0;
    Millis last_ = 0;
    bool ready_ = false;
};

// Large enough for every field name.
constexpr std::size_t kReportTextMax = 384;

// For example "profile=invalid store=ok missing=home_id invalid=mqtt_port".
// Returns false and writes "" if it does not fit.
bool format_report(const ProfileReport &report, char *out, std::size_t capacity);

const char *to_string(Field value);
const char *to_string(Mode value);
const char *to_string(StoreStatus value);
const char *to_string(ProfileStatus value);
const char *to_string(BootCounterStatus value);
const char *to_string(RequestEvent value);

} // namespace settings
} // namespace kumi
