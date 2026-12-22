#include "settings.hpp"

#include <cstring>

namespace kumi {
namespace settings {
namespace {

// A save writes the unused slot and then switches `active`, which is one NVS
// entry. It never overwrites the active slot, because an interrupted write can
// also cost NVS the old value of the same key. See README.md.
constexpr const char *kSlotKeys[] = {"profile_0", "profile_1"};
constexpr std::uint64_t kSlotCount = 2;
constexpr char kActiveKey[] = "active";
// Two copies: NVS silently drops an entry whose checksum fails, and a dropped
// counter would otherwise look like a first boot and start again at 1.
constexpr char kBootKeyA[] = "boot_a";
constexpr char kBootKeyB[] = "boot_b";

constexpr std::size_t kVersionAt = sizeof(kImageMagic);
constexpr std::size_t kLengthAt = kVersionAt + 1;
constexpr std::size_t kCrcAt = kLengthAt + 2;
static_assert(kCrcAt + 4 == kImageHeaderLen, "header layout");
static_assert(kMaxPayloadLen <= UINT16_MAX, "payload length field");

constexpr char kPemBegin[] = "-----BEGIN ";
constexpr char kPemEnd[] = "-----END ";

struct View {
    const std::uint8_t *data = nullptr;
    std::size_t size = 0;

    bool empty() const { return size == 0; }
    device::TextView text() const { return {reinterpret_cast<const char *>(data), size}; }
    device::BytesView bytes() const { return {data, size}; }
};

struct Fields {
    View view[kFieldCount];

    const View &operator[](Field field) const { return view[static_cast<std::size_t>(field)]; }
    std::uint8_t byte(Field field) const {
        return (*this)[field].size == 1 ? (*this)[field].data[0] : 0;
    }
};

std::uint16_t read_u16(const std::uint8_t *at) {
    return static_cast<std::uint16_t>((at[0] << 8) | at[1]);
}

std::uint32_t read_u32(const std::uint8_t *at) {
    return (std::uint32_t{at[0]} << 24) | (std::uint32_t{at[1]} << 16) |
           (std::uint32_t{at[2]} << 8) | at[3];
}

std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t *data, std::size_t len) {
    while (len--) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc;
}

std::uint32_t image_crc(const std::uint8_t *image, std::size_t len) {
    std::uint32_t crc = crc32_update(0xFFFFFFFFu, image + kVersionAt, kCrcAt - kVersionAt);
    return ~crc32_update(crc, image + kImageHeaderLen, len - kImageHeaderLen);
}

bool checksum_ok(const std::uint8_t *image, std::size_t len) {
    return read_u32(image + kCrcAt) == image_crc(image, len);
}

bool alphanumeric(std::uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool only_alphanumeric_or(View view, char first, char second) {
    for (std::size_t i = 0; i < view.size; ++i) {
        const std::uint8_t c = view.data[i];
        if (!alphanumeric(c) && c != first && c != second)
            return false;
    }
    return true;
}

bool no_nul(View view) { return std::memchr(view.data, 0, view.size) == nullptr; }

bool pem_ok(View view) {
    constexpr std::size_t begin_len = sizeof(kPemBegin) - 1;
    constexpr std::size_t end_len = sizeof(kPemEnd) - 1;
    if (!no_nul(view) || view.size < begin_len || std::memcmp(view.data, kPemBegin, begin_len) != 0)
        return false;
    for (std::size_t i = begin_len; i + end_len <= view.size; ++i) {
        if (std::memcmp(view.data + i, kPemEnd, end_len) == 0)
            return true;
    }
    return false;
}

bool bindkey_ok(View view) {
    if (view.size != device::kBindkeySize)
        return false;
    std::uint8_t any = 0;
    for (std::size_t i = 0; i < view.size; ++i)
        any = static_cast<std::uint8_t>(any | view.data[i]);
    return any != 0;
}

// Only for a field that is present and not longer than kFieldMax.
bool value_ok(Field field, View view, BoardTarget target) {
    switch (field) {
    case Field::BoardId:
    case Field::GatewayId:
    case Field::HomeId:
    case Field::DeviceId:
    case Field::MqttClientId:
        return only_alphanumeric_or(view, '-', '_');
    case Field::MqttHost:
        return only_alphanumeric_or(view, '-', '.');
    case Field::Target:
        return view.data[0] != 0 && view.data[0] == static_cast<std::uint8_t>(target);
    case Field::Mode:
        return view.data[0] == static_cast<std::uint8_t>(Mode::CaptureOnly) ||
               view.data[0] == static_cast<std::uint8_t>(Mode::LabNetwork);
    case Field::TrustSource:
        return view.data[0] == static_cast<std::uint8_t>(TrustSource::CaPem) ||
               view.data[0] == static_cast<std::uint8_t>(TrustSource::CertificateBundle);
    case Field::MqttPort:
        // DeviceConfig treats every other port as insecure.
        return view.size == 2 && read_u16(view.data) == device::kDefaultMqttPort;
    case Field::WifiSsid:
    case Field::WifiPassword:
    case Field::MqttUsername:
    case Field::MqttPassword:
        return no_nul(view);
    case Field::CaPem:
    case Field::ClientCertPem:
    case Field::ClientKeyPem:
        return pem_ok(view);
    case Field::SensorBindkey:
        return bindkey_ok(view);
    }
    return false;
}

bool required(Field field, const Fields &fields) {
    switch (field) {
    case Field::CaPem:
        return fields.byte(Field::TrustSource) == static_cast<std::uint8_t>(TrustSource::CaPem);
    case Field::ClientCertPem:
        return !fields[Field::ClientKeyPem].empty();
    case Field::ClientKeyPem:
        return !fields[Field::ClientCertPem].empty();
    default:
        return true;
    }
}

device::ProvisioningInput to_input(const Fields &fields) {
    device::ProvisioningInput input;
    input.board_id = fields[Field::BoardId].text();
    input.mqtt_client_id = fields[Field::MqttClientId].text();
    input.gateway_id = fields[Field::GatewayId].text();
    input.target = static_cast<BoardTarget>(fields.byte(Field::Target));
    input.role = device::BoardRole::receiver;
    input.mqtt_host = fields[Field::MqttHost].text();
    input.mqtt_port = read_u16(fields[Field::MqttPort].data);
    input.mqtt_username = fields[Field::MqttUsername].text();
    input.mqtt_password = fields[Field::MqttPassword].bytes();
    input.tls_ca_pem = fields[Field::CaPem].bytes();
    input.tls_client_cert_pem = fields[Field::ClientCertPem].bytes();
    input.tls_client_key_pem = fields[Field::ClientKeyPem].bytes();
    input.sensor_bindkey = fields[Field::SensorBindkey].bytes();
    input.wifi_ssid = fields[Field::WifiSsid].text();
    input.wifi_password = fields[Field::WifiPassword].bytes();
    input.use_certificate_bundle = fields.byte(Field::TrustSource) ==
                                   static_cast<std::uint8_t>(TrustSource::CertificateBundle);
    return input;
}

// Splits the image into views. An empty value counts as missing.
ProfileStatus split(const std::uint8_t *image, std::size_t len, Fields &fields) {
    if (image == nullptr || len < kImageHeaderLen || len > kMaxImageLen ||
        std::memcmp(image, kImageMagic, sizeof(kImageMagic)) != 0)
        return ProfileStatus::Corrupt;
    // Before the checksum, because another version may define it differently.
    if (image[kVersionAt] != kImageVersion)
        return ProfileStatus::UnsupportedVersion;
    if (read_u16(image + kLengthAt) != len - kImageHeaderLen || !checksum_ok(image, len))
        return ProfileStatus::Corrupt;

    std::size_t at = kImageHeaderLen;
    std::uint32_t seen = 0;
    while (at < len) {
        if (len - at < kFieldHeaderLen)
            return ProfileStatus::Corrupt;
        const std::size_t index = static_cast<std::size_t>(image[at]) - 1;
        const std::size_t size = read_u16(image + at + 1);
        at += kFieldHeaderLen;
        if (index >= kFieldCount || (seen & (1u << index)) != 0 || size > len - at)
            return ProfileStatus::Corrupt;
        seen |= 1u << index;
        fields.view[index].data = image + at;
        fields.view[index].size = size;
        at += size;
    }
    return ProfileStatus::Ok;
}

ProfileReport check(const Fields &fields, BoardTarget target) {
    ProfileReport report;
    for (std::size_t i = 0; i < kFieldCount; ++i) {
        const Field field = static_cast<Field>(i);
        const View &view = fields[field];
        if (view.empty()) {
            if (required(field, fields))
                report.missing.add(field);
        } else if (view.size > kFieldMax[i] || !value_ok(field, view, target)) {
            report.invalid.add(field);
        }
    }
    // Exactly one trust source.
    if (!fields[Field::CaPem].empty() &&
        fields.byte(Field::TrustSource) ==
            static_cast<std::uint8_t>(TrustSource::CertificateBundle))
        report.invalid.add(Field::CaPem);

    const bool complete = report.missing.empty() && report.invalid.empty();
    // DeviceConfig has the last word, so nothing is stored that it would refuse.
    report.status = complete && device::validate(to_input(fields)) == device::ProvisionError::none
                        ? ProfileStatus::Ok
                        : ProfileStatus::Invalid;
    return report;
}

ProfileReport parse(const std::uint8_t *image, std::size_t len, BoardTarget target,
                    Fields &fields) {
    ProfileReport report;
    report.status = split(image, len, fields);
    return report.ok() ? check(fields, target) : report;
}

ProfileReport store_failure(StoreStatus status) {
    ProfileReport report;
    report.status = ProfileStatus::StoreFailed;
    report.store = status;
    return report;
}

StoreStatus verify_stored(Store &store, const char *key, ImageBuffer &scratch, std::size_t len,
                          std::uint32_t crc) {
    scratch.clear();
    std::size_t stored_len = 0;
    const StoreStatus status = store.read_blob(key, scratch.data(), kMaxImageLen, &stored_len);
    if (status != StoreStatus::Ok)
        return status;
    const std::uint8_t *image = scratch.data();
    return stored_len == len && read_u32(image + kCrcAt) == crc && checksum_ok(image, len)
               ? StoreStatus::Ok
               : StoreStatus::Failed;
}

StoreStatus verify_u64(Store &store, const char *key, std::uint64_t expected) {
    std::uint64_t stored = 0;
    const StoreStatus status = store.read_u64(key, &stored);
    if (status != StoreStatus::Ok)
        return status;
    return stored == expected ? StoreStatus::Ok : StoreStatus::Failed;
}

// Erasing first keeps the space needed at two images, even if an interrupted
// save left one behind.
StoreStatus clear_slot(Store &store, const char *key) {
    const StoreStatus status = store.erase_key(key);
    return status == StoreStatus::NotFound ? StoreStatus::Ok : status;
}

StoreStatus store_image(Store &store, ImageBuffer &image, std::size_t len) {
    std::uint64_t active = kSlotCount;
    StoreStatus status = store.read_u64(kActiveKey, &active);
    // Without a usable selector no slot can be loaded, so none needs protection.
    if (status != StoreStatus::Ok && status != StoreStatus::NotFound &&
        status != StoreStatus::WrongType)
        return status;
    const std::uint64_t next = status == StoreStatus::Ok && active == 0 ? 1 : 0;
    const std::uint32_t crc = read_u32(image.data() + kCrcAt);

    status = clear_slot(store, kSlotKeys[next]);
    if (status == StoreStatus::Ok)
        status = store.write_blob(kSlotKeys[next], image.data(), len);
    if (status == StoreStatus::Ok)
        status = store.commit();
    if (status == StoreStatus::Ok)
        status = verify_stored(store, kSlotKeys[next], image, len, crc);
    if (status == StoreStatus::Ok)
        status = store.write_u64(kActiveKey, next);
    if (status == StoreStatus::Ok)
        status = store.commit();
    // Never erase the old slot before the switch is known to have worked.
    if (status == StoreStatus::Ok)
        status = verify_u64(store, kActiveKey, next);
    if (status == StoreStatus::Ok)
        status = clear_slot(store, kSlotKeys[1 - next]);
    return status == StoreStatus::Ok ? store.commit() : status;
}

// Appends to a fixed buffer and remembers when something did not fit.
class Text {
  public:
    Text(char *out, std::size_t capacity) : out_(out), capacity_(capacity) {}

    void add(const char *text) {
        while (*text) {
            if (used_ + 1 >= capacity_) {
                fits_ = false;
                return;
            }
            out_[used_++] = *text++;
        }
    }
    void add(const char *label, const FieldSet &set) {
        const char *separator = label;
        for (std::size_t i = 0; i < kFieldCount; ++i) {
            if (!set.has(static_cast<Field>(i)))
                continue;
            add(separator);
            add(to_string(static_cast<Field>(i)));
            separator = ",";
        }
    }
    bool finish() {
        if (capacity_ > 0)
            out_[fits_ ? used_ : 0] = '\0';
        return fits_ && capacity_ > 0;
    }

  private:
    char *out_;
    std::size_t capacity_;
    std::size_t used_ = 0;
    bool fits_ = true;
};

} // namespace

void ImageBuffer::clear() {
    volatile std::uint8_t *bytes = bytes_;
    for (std::size_t i = 0; i < sizeof(bytes_); ++i)
        bytes[i] = 0;
}

ProfileReport inspect(const std::uint8_t *image, std::size_t len, BoardTarget target) {
    Fields fields;
    return parse(image, len, target, fields);
}

ProfileReport Profile::load(Store &store, ImageBuffer &scratch, BoardTarget target) {
    clear();
    scratch.clear();
    Fields fields;
    ProfileReport report;
    std::uint64_t active = 0;
    std::size_t len = 0;
    StoreStatus status = store.read_u64(kActiveKey, &active);
    if (status == StoreStatus::NotFound) {
        report = check(fields, target);
        report.status = ProfileStatus::Absent;
    } else if (status == StoreStatus::Ok && active >= kSlotCount) {
        report.status = ProfileStatus::Corrupt;
    } else {
        if (status == StoreStatus::Ok)
            status = store.read_blob(kSlotKeys[active], scratch.data(), kMaxImageLen, &len);
        if (status == StoreStatus::Ok)
            report = parse(scratch.data(), len, target, fields);
        else if (status == StoreStatus::NotFound)
            report.status = ProfileStatus::Corrupt;
        else
            report = store_failure(status);
    }

    if (report.ok()) {
        if (device_.load(to_input(fields)) == device::ProvisionError::none) {
            const View &home = fields[Field::HomeId];
            const View &sensor = fields[Field::DeviceId];
            std::memcpy(home_id_, home.data, home.size);
            std::memcpy(device_id_, sensor.data, sensor.size);
            mode_ = static_cast<Mode>(fields.byte(Field::Mode));
        } else {
            report.status = ProfileStatus::Invalid;
        }
    }
    scratch.clear();
    return report;
}

void Profile::clear() {
    device_.clear();
    std::memset(home_id_, 0, sizeof(home_id_));
    std::memset(device_id_, 0, sizeof(device_id_));
    mode_ = Mode::Unset;
}

ProfileReport save_profile(Store &store, ImageBuffer &image, std::size_t len, BoardTarget target) {
    ProfileReport report = inspect(image.data(), len, target);
    if (report.ok()) {
        const StoreStatus status = store_image(store, image, len);
        if (status != StoreStatus::Ok)
            report = store_failure(status);
    }
    image.clear();
    return report;
}

BootCounter next_boot_counter(Store &store) {
    constexpr const char *keys[] = {kBootKeyA, kBootKeyB};
    BootCounter result;

    std::uint64_t last = 0;
    for (const char *key : keys) {
        std::uint64_t value = 0;
        const StoreStatus status = store.read_u64(key, &value);
        if (status != StoreStatus::Ok && status != StoreStatus::NotFound) {
            result.store = status;
            return result;
        }
        if (status == StoreStatus::Ok && value > last)
            last = value;
    }
    if (last >= kMaxBootCounter) {
        result.status = BootCounterStatus::Overflow;
        return result;
    }

    const std::uint64_t next = last + 1;
    result.status = BootCounterStatus::WriteFailed;
    for (const char *key : keys) {
        result.store = store.write_u64(key, next);
        if (result.store != StoreStatus::Ok)
            return result;
    }
    result.store = store.commit();
    if (result.store != StoreStatus::Ok)
        return result;
    for (const char *key : keys) {
        result.store = verify_u64(store, key, next);
        if (result.store != StoreStatus::Ok)
            return result;
    }
    result.status = BootCounterStatus::Ok;
    result.value = next;
    return result;
}

RequestEvent RequestParser::push(std::uint8_t byte, Millis now) {
    const RequestEvent expired = poll(now);
    if (ready_)
        return RequestEvent::None;
    last_ = now;

    std::uint8_t *image = buffer_.data();
    if (used_ < sizeof(kImageMagic)) {
        if (byte != kImageMagic[used_])
            used_ = 0;
        if (byte == kImageMagic[used_])
            image[used_++] = byte;
        return expired;
    }

    image[used_++] = byte;
    if (used_ == kVersionAt + 1 && byte != kImageVersion) {
        reset();
        return RequestEvent::UnsupportedVersion;
    }
    if (used_ == kCrcAt) {
        expected_ = kImageHeaderLen + read_u16(image + kLengthAt);
        if (expected_ > kMaxImageLen) {
            reset();
            return RequestEvent::TooLong;
        }
    }
    if (used_ < kImageHeaderLen || used_ < expected_)
        return expired;
    if (!checksum_ok(image, used_)) {
        reset();
        return RequestEvent::BadChecksum;
    }
    ready_ = true;
    return RequestEvent::Ready;
}

RequestEvent RequestParser::poll(Millis now) {
    if (ready_ || used_ == 0 || device::saturating_age(now, last_) < kIdleTimeoutMs)
        return RequestEvent::None;
    const bool started = used_ >= sizeof(kImageMagic);
    reset();
    return started ? RequestEvent::TimedOut : RequestEvent::None;
}

void RequestParser::reset() {
    buffer_.clear();
    used_ = 0;
    expected_ = 0;
    ready_ = false;
}

bool format_report(const ProfileReport &report, char *out, std::size_t capacity) {
    if (out == nullptr)
        return false;
    Text text(out, capacity);
    text.add("profile=");
    text.add(to_string(report.status));
    text.add(" store=");
    text.add(to_string(report.store));
    text.add(" missing=", report.missing);
    text.add(" invalid=", report.invalid);
    return text.finish();
}

const char *to_string(Field value) {
    switch (value) {
    case Field::BoardId:
        return "board_id";
    case Field::GatewayId:
        return "gateway_id";
    case Field::HomeId:
        return "home_id";
    case Field::DeviceId:
        return "device_id";
    case Field::Target:
        return "target";
    case Field::Mode:
        return "mode";
    case Field::WifiSsid:
        return "wifi_ssid";
    case Field::WifiPassword:
        return "wifi_password";
    case Field::MqttHost:
        return "mqtt_host";
    case Field::MqttPort:
        return "mqtt_port";
    case Field::MqttClientId:
        return "mqtt_client_id";
    case Field::MqttUsername:
        return "mqtt_username";
    case Field::MqttPassword:
        return "mqtt_password";
    case Field::TrustSource:
        return "trust_source";
    case Field::CaPem:
        return "ca_pem";
    case Field::ClientCertPem:
        return "client_cert_pem";
    case Field::ClientKeyPem:
        return "client_key_pem";
    case Field::SensorBindkey:
        return "sensor_bindkey";
    }
    return "unknown";
}

const char *to_string(Mode value) {
    switch (value) {
    case Mode::Unset:
        return "unset";
    case Mode::CaptureOnly:
        return "capture_only";
    case Mode::LabNetwork:
        return "lab_network";
    }
    return "unknown";
}

const char *to_string(StoreStatus value) {
    switch (value) {
    case StoreStatus::Ok:
        return "ok";
    case StoreStatus::NotFound:
        return "not_found";
    case StoreStatus::WrongType:
        return "wrong_type";
    case StoreStatus::TooLong:
        return "too_long";
    case StoreStatus::NoSpace:
        return "no_space";
    case StoreStatus::NoFreePages:
        return "no_free_pages";
    case StoreStatus::NewVersionFound:
        return "new_version_found";
    case StoreStatus::NotReady:
        return "not_ready";
    case StoreStatus::Failed:
        return "failed";
    }
    return "unknown";
}

const char *to_string(ProfileStatus value) {
    switch (value) {
    case ProfileStatus::Ok:
        return "ok";
    case ProfileStatus::Absent:
        return "absent";
    case ProfileStatus::Corrupt:
        return "corrupt";
    case ProfileStatus::UnsupportedVersion:
        return "unsupported_version";
    case ProfileStatus::Invalid:
        return "invalid";
    case ProfileStatus::StoreFailed:
        return "store_failed";
    }
    return "unknown";
}

const char *to_string(BootCounterStatus value) {
    switch (value) {
    case BootCounterStatus::Ok:
        return "ok";
    case BootCounterStatus::ReadFailed:
        return "read_failed";
    case BootCounterStatus::WriteFailed:
        return "write_failed";
    case BootCounterStatus::Overflow:
        return "overflow";
    }
    return "unknown";
}

const char *to_string(RequestEvent value) {
    switch (value) {
    case RequestEvent::None:
        return "none";
    case RequestEvent::Ready:
        return "ready";
    case RequestEvent::UnsupportedVersion:
        return "unsupported_version";
    case RequestEvent::TooLong:
        return "too_long";
    case RequestEvent::BadChecksum:
        return "bad_checksum";
    case RequestEvent::TimedOut:
        return "timed_out";
    }
    return "unknown";
}

} // namespace settings
} // namespace kumi
