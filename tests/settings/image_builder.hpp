#pragma once
#include "settings.hpp"

#include <map>
#include <string>
#include <vector>

// Builds profile images for the host tests. All values are synthetic.
namespace test {

using kumi::settings::Field;
using Bytes = std::vector<std::uint8_t>;

inline std::uint32_t crc32(const std::uint8_t *data, std::size_t len) {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
    return ~crc;
}

inline Bytes image_from_payload(const Bytes &payload, std::uint8_t version = 1) {
    const std::uint8_t high = static_cast<std::uint8_t>(payload.size() >> 8);
    const std::uint8_t low = static_cast<std::uint8_t>(payload.size());
    Bytes covered{version, high, low};
    covered.insert(covered.end(), payload.begin(), payload.end());
    const std::uint32_t crc = crc32(covered.data(), covered.size());
    Bytes image{0xA5, 'K', 'C', 'F', version, high, low};
    for (int shift = 24; shift >= 0; shift -= 8)
        image.push_back(static_cast<std::uint8_t>(crc >> shift));
    image.insert(image.end(), payload.begin(), payload.end());
    return image;
}

inline void append_field(Bytes &payload, std::uint8_t tag, const std::string &value) {
    payload.push_back(tag);
    payload.push_back(static_cast<std::uint8_t>(value.size() >> 8));
    payload.push_back(static_cast<std::uint8_t>(value.size()));
    payload.insert(payload.end(), value.begin(), value.end());
}

struct Values {
    std::map<Field, std::string> map;

    std::string &operator[](Field field) { return map[field]; }
    Values &set(Field field, const std::string &value) {
        map[field] = value;
        return *this;
    }
    Values &drop(Field field) {
        map.erase(field);
        return *this;
    }
    Bytes payload() const {
        Bytes out;
        for (const auto &item : map)
            append_field(out, static_cast<std::uint8_t>(static_cast<int>(item.first) + 1),
                         item.second);
        return out;
    }
    Bytes image() const { return image_from_payload(payload()); }
};

inline std::string pem(const std::string &body) {
    return "-----BEGIN SYNTHETIC-----\n" + body + "\n-----END SYNTHETIC-----\n";
}

inline std::string pem_of_size(std::size_t size, char fill) {
    return pem(std::string(size - pem("").size(), fill));
}

// `tag` makes every text value differ between two profiles.
inline Values valid_values(const std::string &tag = "one") {
    Values v;
    v[Field::BoardId] = "board-" + tag;
    v[Field::GatewayId] = "gateway-" + tag;
    v[Field::HomeId] = "home-" + tag;
    v[Field::DeviceId] = "door-" + tag;
    v[Field::Target] = std::string(1, '\x01');
    v[Field::Mode] = std::string(1, '\x01');
    v[Field::WifiSsid] = "synthetic-ssid-" + tag;
    v[Field::WifiPassword] = "synthetic-wifi-secret-" + tag;
    v[Field::MqttHost] = tag + ".broker.test";
    v[Field::MqttPort] = std::string("\x22\xB3", 2); // 8883
    v[Field::MqttClientId] = "client-" + tag;
    v[Field::MqttUsername] = "synthetic-user-" + tag;
    v[Field::MqttPassword] = "synthetic-mqtt-secret-" + tag;
    v[Field::TrustSource] = std::string(1, '\x01');
    v[Field::CaPem] = pem("SYNTHETIC-CA-" + tag);
    v[Field::SensorBindkey] = (tag + "-synthetic-bindkey").substr(0, 16);
    return v;
}

// Every field present and as long as allowed.
inline Values largest_values() {
    using namespace kumi;
    Values v = valid_values();
    v[Field::BoardId] = std::string(device::kBoardIdMax, 'b');
    v[Field::GatewayId] = std::string(device::kBoardIdMax, 'g');
    v[Field::HomeId] = std::string(settings::kTopicIdMax, 'h');
    v[Field::DeviceId] = std::string(settings::kTopicIdMax, 'd');
    v[Field::WifiSsid] = std::string(device::kSsidMax, 's');
    v[Field::WifiPassword] = std::string(device::kPasswordMax, 'w');
    v[Field::MqttHost] = std::string(device::kHostMax, 'm');
    v[Field::MqttClientId] = std::string(device::kClientIdMax, 'c');
    v[Field::MqttUsername] = std::string(device::kUserMax, 'u');
    v[Field::MqttPassword] = std::string(device::kPasswordMax, 'p');
    v[Field::CaPem] = pem_of_size(device::kPemMax, 'A');
    v[Field::ClientCertPem] = pem_of_size(device::kPemMax, 'B');
    v[Field::ClientKeyPem] = pem_of_size(device::kPemMax, 'C');
    return v;
}

} // namespace test
