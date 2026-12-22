// Host stand-in for the provisioning part of the main app: the real request
// parser, save and load on a fake store. Input on stdin, answers on stdout.
//   board_app decode TARGET          loads one request and prints every value as hex
//   board_app serve TARGET [CASE]    follows the protocol in tools/provision/README.md
#include "fake_store.hpp"
#include "settings.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <string>
#include <unistd.h>

using namespace kumi::settings;
using kumi::device::BoardTarget;

namespace {

ImageBuffer buffer;
ImageBuffer scratch;
Profile profile;

Millis now_ms() {
    using namespace std::chrono;
    return static_cast<Millis>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void line(const std::string &text) {
    const std::string framed = "\r\nkumi-prov " + text + "\r\n";
    if (write(STDOUT_FILENO, framed.data(), framed.size()) < 0)
        _exit(3);
}

std::string report_text(const ProfileReport &report) {
    char text[kReportTextMax];
    return format_report(report, text, sizeof(text)) ? text : "too_long";
}

void print_hex(const char *name, const void *data, std::size_t size) {
    std::printf("%s=", name);
    for (std::size_t i = 0; i < size; ++i)
        std::printf("%02x", static_cast<const unsigned char *>(data)[i]);
    std::printf("\n");
}
void print_hex(const char *name, const char *text) { print_hex(name, text, std::strlen(text)); }
void print_hex(const char *name, kumi::device::BytesView view) {
    print_hex(name, view.data, view.size);
}

int decode(BoardTarget target) {
    RequestParser parser(buffer);
    test::FakeStore store;
    std::uint8_t byte = 0;
    RequestEvent event = RequestEvent::None;
    while (event == RequestEvent::None && read(STDIN_FILENO, &byte, 1) == 1)
        event = parser.push(byte, 0);
    if (event != RequestEvent::Ready) {
        std::printf("request=%s\n", to_string(event));
        return 1;
    }
    ProfileReport report = save_profile(store, buffer, parser.length(), target);
    if (report.ok())
        report = profile.load(store, scratch, target);
    std::printf("%s\n", report_text(report).c_str());
    if (!report.ok())
        return 1;
    const auto &device = profile.device();
    print_hex("board_id", device.identity().board_id);
    print_hex("gateway_id", device.identity().gateway_id);
    print_hex("home_id", profile.home_id());
    print_hex("device_id", profile.device_id());
    print_hex("target", kumi::device::to_string(device.identity().target));
    print_hex("mode", to_string(profile.mode()));
    print_hex("wifi_ssid", device.wifi_ssid());
    print_hex("wifi_password", device.wifi_password());
    print_hex("mqtt_host", device.mqtt_host());
    print_hex("mqtt_port", std::to_string(device.mqtt_port()).c_str());
    print_hex("mqtt_client_id", device.identity().mqtt_client_id);
    print_hex("mqtt_username", device.mqtt_username());
    print_hex("mqtt_password", device.mqtt_password());
    print_hex("trust_source", device.use_certificate_bundle() ? "certificate_bundle" : "ca_pem");
    print_hex("ca_pem", device.tls_ca_pem());
    print_hex("client_cert_pem", device.tls_client_cert_pem());
    print_hex("client_key_pem", device.tls_client_key_pem());
    print_hex("sensor_bindkey", device.sensor_bindkey());
    return 0;
}

int serve(BoardTarget target, const std::string &test_case) {
    RequestParser parser(buffer);
    test::FakeStore store;
    if (test_case == "refused_save")
        store.arm(test::Inject::ErrorBefore, 2);
    const std::string ready =
        "ready version=1 target=" + std::string(kumi::device::to_string(target));
    // Quiet for the parser timeout first, so that no old request is in progress.
    Millis last_input = now_ms();
    Millis last_ready = 0;
    std::size_t received = 0;
    for (;;) {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        const bool readable = poll(&input, 1, 20) > 0;
        const Millis now = now_ms();
        RequestEvent event = parser.poll(now);
        std::uint8_t byte = 0;
        if (readable) {
            if (read(STDIN_FILENO, &byte, 1) != 1)
                return 2;
            last_input = now;
            ++received;
            if (test_case == "lost" && received == 100)
                return 0;
            if (test_case == "silent")
                continue;
            if (test_case == "noise" && received == 50)
                byte = static_cast<std::uint8_t>(byte ^ 1);
            event = parser.push(byte, now);
        }
        if (event == RequestEvent::Ready) {
            // Read it now, because save_profile() wipes the buffer.
            char crc[9];
            const std::uint8_t *at = buffer.data() + kImageHeaderLen - 4;
            std::snprintf(crc, sizeof(crc), "%02x%02x%02x%02x", at[0], at[1], at[2], at[3]);
            const ProfileReport report = save_profile(store, buffer, parser.length(), target);
            if (report.ok() && !profile.load(store, scratch, target).ok())
                return 4;
            line("result crc=" + std::string(crc) + " " + report_text(report));
            parser.reset(); // a real board restarts here after ok
        } else if (event != RequestEvent::None) {
            line(std::string("error ") + to_string(event));
        }
        if (now - last_input >= RequestParser::kIdleTimeoutMs && now - last_ready >= 1000) {
            line(ready);
            last_ready = now;
        }
    }
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3)
        return 64;
    const BoardTarget target =
        std::strcmp(argv[2], "esp32s3") == 0 ? BoardTarget::esp32s3 : BoardTarget::esp32;
    if (std::strcmp(argv[1], "decode") == 0)
        return decode(target);
    return serve(target, argc > 3 ? argv[3] : "");
}
