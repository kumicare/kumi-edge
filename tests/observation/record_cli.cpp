// Test helper: one configuration line, then one reception per line, on stdin.
//   DEVICE GATEWAY BOOT_COUNTER FIRST_SEQUENCE RANDOM_START KEY_HEX
//   FRAME_HEX RSSI MONOTONIC_MS SYNCED UNIX_MS ANCHOR_MS VALID_UNTIL_MS xiaomi|synthetic
// Prints STATUS DECODE_STATUS ID JSON, with "-" for an empty ID or JSON.
#include "host_adapters.hpp"
#include "host_aes_ccm.hpp"

#include <iostream>
#include <string>

namespace obs = kumi::observation;

namespace {
std::vector<std::uint8_t> parse_hex(const std::string &text) {
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2)
        out.push_back(static_cast<std::uint8_t>(std::stoi(text.substr(i, 2), nullptr, 16)));
    return out;
}
} // namespace

int main() {
    std::string device, gateway, key_hex;
    obs::BootConfig config;
    int random_start = 0;
    if (!(std::cin >> device >> gateway >> config.boot_counter >> config.first_sequence >>
          random_start >> key_hex))
        return 2;
    config.device_id = device.c_str();
    config.gateway_id = gateway.c_str();
    const auto key = parse_hex(key_hex);

    kumi::HostAesCcm crypto;
    kumi::DoorDecoder decoder(crypto);
    HostSha256 sha256;
    FakeRandom random(static_cast<std::uint8_t>(random_start));
    obs::ObservationWriter writer(decoder, sha256, random);
    const obs::Status begun = writer.begin(config);
    if (begun != obs::Status::Ok) {
        std::cout << obs::to_string(begun) << "\n";
        return 1;
    }
    std::string frame_hex, source;
    obs::Reception in;
    while (std::cin >> frame_hex >> in.rssi_dbm >> in.monotonic_ms >> in.clock.synced >>
           in.clock.unix_ms >> in.clock.anchor_monotonic_ms >> in.clock.valid_until_ms >> source) {
        const auto frame = parse_hex(frame_hex);
        in.service_data = frame.data();
        in.service_data_len = frame.size();
        in.source = source == "xiaomi" ? obs::Source::XiaomiBle : obs::Source::Synthetic;
        obs::Record record;
        const obs::Result result = writer.write(in, key.data(), key.size(), &record);
        const std::string json(record.payload, record.payload + record.payload_len);
        std::cout << obs::to_string(result.status) << " " << kumi::decode_status_name(result.decode)
                  << " " << (record.observation_id[0] ? record.observation_id : "-") << " "
                  << (json.empty() ? "-" : json) << "\n";
    }
    return 0;
}
