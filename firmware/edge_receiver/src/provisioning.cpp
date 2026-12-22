#include "provisioning.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace kumi {
namespace edge {
namespace {

using settings::Field;
using settings::RequestEvent;

constexpr std::size_t kReadChunk = 128;
constexpr std::size_t kReadPerTick = 2048; // 20 ms at 115200 baud bring 230 bytes
constexpr std::size_t kCrcAt = settings::kImageHeaderLen - 4;
constexpr char kRouteKey[] = "route"; // written by Pipeline

void wipe(std::uint8_t *data, std::size_t len) {
    volatile std::uint8_t *bytes = data;
    while (len--)
        *bytes++ = 0;
}

} // namespace

bool Provisioning::tick(Millis now) {
    if (!started_) {
        started_ = true;
        last_input_ms_ = now;
    }
    receive(now);
    if (deciding_) {
        if (now - request_ms_ < kSettleMs)
            return false;
        deciding_ = false;
        const bool restart = answer_request();
        parser_.reset();
        return restart;
    }
    // Quiet first: an installer that sends now must not land inside an older request.
    if (now - last_input_ms_ >= settings::RequestParser::kIdleTimeoutMs &&
        now - last_ready_ms_ >= kAnnounceMs) {
        last_ready_ms_ = now;
        line("ready version=%u target=%s", static_cast<unsigned>(settings::kImageVersion),
             device::to_string(target_));
    }
    return false;
}

void Provisioning::receive(Millis now) {
    std::uint8_t bytes[kReadChunk];
    for (std::size_t total = 0; total < kReadPerTick;) {
        const std::size_t len = port_.read(bytes, sizeof(bytes));
        if (len == 0)
            break;
        total += len;
        last_input_ms_ = now;
        for (std::size_t i = 0; i < len; ++i)
            on_event(parser_.push(bytes[i], now), now);
    }
    wipe(bytes, sizeof(bytes));
    on_event(parser_.poll(now), now);
}

void Provisioning::on_event(RequestEvent event, Millis now) {
    if (event == RequestEvent::None)
        return;
    if (event == RequestEvent::Ready) {
        deciding_ = true;
        request_ms_ = now;
        return;
    }
    line("error %s", settings::to_string(event));
}

// Returns true if the store may have changed. A board that goes on with the old
// settings in RAM would record for a route that the store no longer names.
bool Provisioning::answer_request() {
    const std::size_t len = parser_.length();
    char crc[9]; // save_profile() wipes the image
    const std::uint8_t *at = image_.data() + kCrcAt;
    std::snprintf(crc, sizeof(crc), "%02x%02x%02x%02x", at[0], at[1], at[2], at[3]);

    settings::ProfileReport report = settings::inspect(image_.data(), len, target_);
    const bool valid = report.ok();
    if (valid) {
        if (const char *reason = refusal(len)) {
            line("result crc=%s refused=%s", crc, reason);
            return false;
        }
        owner_.stop_capture();
        report = settings::save_profile(store_, image_, len, target_);
    }
    char text[settings::kReportTextMax];
    (void)settings::format_report(report, text, sizeof(text));
    line("result crc=%s %s", crc, text);
    return valid;
}

// Stored records go to the route of the settings that are active when they are sent, so
// settings with another route have to wait for them. Returns nullptr to accept.
const char *Provisioning::refusal(std::size_t len) {
    const pipeline::Status status = owner_.status();
    // While the outbox fails, one record can wait in RAM, and a restart would lose it.
    if (status.outbox != OutboxStatus::Ok || status.waiting)
        return "outbox_unknown";
    if (status.pending == 0)
        return nullptr;
    // The same route keeps them deliverable. That includes the old settings coming
    // back, so the comparison is with the saved route and not with the active profile.
    std::uint64_t saved = 0;
    std::uint64_t wanted = 0;
    const bool same = store_.read_u64(kRouteKey, &saved) == settings::StoreStatus::Ok &&
                      route_of(len, &wanted) && wanted == saved;
    return same ? nullptr : "outbox_pending";
}

// The fingerprint of Pipeline::fingerprint(), for a valid image. If the two ever
// differ, requests are refused; tests/integration compares them.
bool Provisioning::route_of(std::size_t len, std::uint64_t *out) {
    constexpr Field kParts[] = {Field::MqttPort, Field::MqttHost, Field::HomeId, Field::GatewayId,
                                Field::DeviceId};
    std::uint8_t text[2 + device::kHostMax + device::kBoardIdMax + 2 * settings::kTopicIdMax + 4];
    std::size_t used = 0;
    const std::uint8_t *image = image_.data();
    for (const Field part : kParts) {
        for (std::size_t at = settings::kImageHeaderLen; at < len;) {
            const std::size_t size = static_cast<std::size_t>(image[at + 1]) << 8 | image[at + 2];
            const std::uint8_t *value = image + at + settings::kFieldHeaderLen;
            if (image[at] == static_cast<std::uint8_t>(part) + 1) {
                const bool is_text = part != Field::MqttPort;
                if (size + is_text > sizeof(text) - used)
                    return false;
                std::memcpy(text + used, value, size);
                used += size;
                if (is_text)
                    text[used++] = 0;
            }
            at += settings::kFieldHeaderLen + size;
        }
    }
    std::uint8_t digest[observation::kDigestLen];
    if (!sha256_.digest(text, used, digest))
        return false;
    *out = 0;
    for (int i = 0; i < 8; ++i)
        *out = *out << 8 | digest[i];
    return true;
}

void Provisioning::line(const char *format, ...) {
    char text[settings::kReportTextMax + 64] = "\r\nkumi-prov ";
    const std::size_t start = std::strlen(text);
    va_list args;
    va_start(args, format);
    const int len = std::vsnprintf(text + start, sizeof(text) - start - 2, format, args);
    va_end(args);
    if (len < 0 || static_cast<std::size_t>(len) >= sizeof(text) - start - 2)
        return;
    std::memcpy(text + start + len, "\r\n", 2);
    port_.write(text, start + static_cast<std::size_t>(len) + 2);
}

} // namespace edge
} // namespace kumi
