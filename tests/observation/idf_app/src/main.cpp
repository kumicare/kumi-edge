#include "esp_observation.hpp"
#include "psa_aes_ccm.hpp"

#include <cstdio>

namespace obs = kumi::observation;

namespace {
// Synthetic vector shared with tests/door_decoder. Not a device secret.
constexpr uint8_t kKey[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
constexpr uint8_t kOpen[] = {0x58, 0x58, 0x8b, 0x09, 0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                             0x5d, 0x21, 0x4d, 0x00, 0x00, 0x00, 0x00, 0x59, 0x9d, 0x0c, 0xd3};
} // namespace

// Compile-and-link check only. Bluetooth is off here, so these UUIDs are not
// guaranteed to be random.
extern "C" void app_main() {
    static kumi::PsaAesCcm crypto;
    static kumi::DoorDecoder decoder(crypto);
    static obs::PsaSha256 sha256;
    static obs::EspRandomSource random;
    static obs::ObservationWriter writer(decoder, sha256, random);
    static obs::Record record;

    obs::BootConfig config;
    config.device_id = "synthetic-door";
    config.gateway_id = "synthetic-gateway";
    config.boot_counter = 1;
    const obs::Status begun = writer.begin(config);

    obs::Reception reception;
    reception.service_data = kOpen;
    reception.service_data_len = sizeof(kOpen);
    reception.source = obs::Source::Synthetic;
    const obs::Result result = writer.write(reception, kKey, sizeof(kKey), &record);
    std::printf("SMOKE begin=%s write=%s len=%u board_execution=pending\n", obs::to_string(begun),
                obs::to_string(result.status), static_cast<unsigned>(record.payload_len));
}
