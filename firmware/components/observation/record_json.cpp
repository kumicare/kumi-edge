#include "record_json.hpp"

#include <cstring>

namespace kumi {
namespace observation {
namespace {

constexpr char kHex[] = "0123456789abcdef";

constexpr std::int64_t kMinUnixMs = 1735689600000;   // 2025-01-01, same floor as connectivity
constexpr std::int64_t kMaxUnixMs = 253402300799999; // 9999-12-31T23:59:59.999Z

class Json {
  public:
    Json(std::uint8_t *out, std::size_t capacity) : out_(out), capacity_(capacity) {}

    Json &raw(const char *text) { return bytes(text, std::strlen(text)); }

    Json &string(const char *text) { return raw("\"").raw(text).raw("\""); }

    Json &number(std::uint64_t value) {
        char digits[20];
        std::size_t used = 0;
        do {
            digits[sizeof(digits) - ++used] = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value);
        return bytes(digits + sizeof(digits) - used, used);
    }

    Json &hex(const std::uint8_t *data, std::size_t len) {
        for (std::size_t i = 0; i < len; ++i) {
            const char pair[2] = {kHex[data[i] >> 4], kHex[data[i] & 0x0f]};
            bytes(pair, sizeof(pair));
        }
        return *this;
    }

    std::size_t length() const { return overflow_ ? 0 : used_; }

  private:
    Json &bytes(const char *data, std::size_t len) {
        if (overflow_ || len > capacity_ - used_) {
            overflow_ = true;
            return *this;
        }
        std::memcpy(out_ + used_, data, len);
        used_ += len;
        return *this;
    }

    std::uint8_t *out_;
    std::size_t capacity_;
    std::size_t used_ = 0;
    bool overflow_ = false;
};

void put_digits(char *out, std::int64_t value, int width) {
    while (width-- > 0) {
        out[width] = static_cast<char>('0' + value % 10);
        value /= 10;
    }
}

bool is_leap(int year) { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; }

} // namespace

std::size_t serialize(const Fields &f, std::uint8_t *out, std::size_t capacity) {
    Json json(out, capacity);
    json.raw("{\"contractVersion\":\"observation-v1\",\"observationId\":").string(f.observation_id);
    json.raw(",\"deviceId\":").string(f.device_id);
    json.raw(",\"gatewayId\":").string(f.gateway_id);
    json.raw(",\"bootId\":").string(f.boot_id);
    json.raw(",\"bootCounter\":").number(f.boot_counter);
    json.raw(",\"sequence\":").number(f.sequence);
    json.raw(",\"sensorType\":\"DOOR_CONTACT\",\"eventType\":").string(door_event_name(f.event));
    if (f.observed_at)
        json.raw(",\"clockQuality\":\"SYNCED\",\"observedAt\":").string(f.observed_at);
    else
        json.raw(",\"clockQuality\":\"UNSYNCED\",\"observedAt\":null");
    json.raw(",\"monotonicMs\":").number(f.monotonic_ms);
    json.raw(f.rssi_dbm < 0 ? ",\"rssi\":-" : ",\"rssi\":");
    json.number(static_cast<std::uint64_t>(f.rssi_dbm < 0 ? -f.rssi_dbm : f.rssi_dbm));
    json.raw(",\"frameEvidence\":{\"digestAlg\":\"SHA-256\",\"digest\":\"");
    json.hex(f.digest, kDigestLen);
    json.raw("\",\"authenticated\":true,\"sensorFrameCounter\":").number(f.frame_counter);
    json.raw(",\"sensorExtendedCounter\":").number(f.extended_counter);
    json.raw("},\"source\":");
    json.string(f.source == Source::XiaomiBle ? "XIAOMI_BLE" : "SYNTHETIC_OBSERVATION");
    json.raw("}");
    return json.length();
}

bool reception_utc(const ClockSnapshot &clock, std::uint64_t reception_ms, char out[kUtcLen + 1]) {
    // A sync that completed after the reception does not cover it.
    if (!clock.synced || reception_ms < clock.anchor_monotonic_ms ||
        reception_ms > clock.valid_until_ms)
        return false;
    if (clock.unix_ms < kMinUnixMs || clock.unix_ms > kMaxUnixMs)
        return false;
    const std::uint64_t elapsed = reception_ms - clock.anchor_monotonic_ms;
    if (elapsed > static_cast<std::uint64_t>(kMaxUnixMs - clock.unix_ms))
        return false;

    const std::int64_t unix_ms = clock.unix_ms + static_cast<std::int64_t>(elapsed);
    const std::int64_t ms_of_day = unix_ms % 86400000;
    std::int64_t days = unix_ms / 86400000;
    // Whole 400-year cycles first, so the loop below is bounded.
    int year = 1970 + static_cast<int>(days / 146097) * 400;
    days %= 146097;
    while (days >= (is_leap(year) ? 366 : 365)) {
        days -= is_leap(year) ? 366 : 365;
        ++year;
    }
    const int month_days[12] = {31, is_leap(year) ? 29 : 28, 31, 30, 31, 30, 31, 31, 30, 31, 30,
                                31};
    int month = 0;
    while (days >= month_days[month])
        days -= month_days[month++];

    std::memcpy(out, "0000-00-00T00:00:00.000Z", kUtcLen + 1);
    put_digits(out, year, 4);
    put_digits(out + 5, month + 1, 2);
    put_digits(out + 8, days + 1, 2);
    put_digits(out + 11, ms_of_day / 3600000, 2);
    put_digits(out + 14, ms_of_day / 60000 % 60, 2);
    put_digits(out + 17, ms_of_day / 1000 % 60, 2);
    put_digits(out + 20, ms_of_day % 1000, 3);
    return true;
}

} // namespace observation
} // namespace kumi
