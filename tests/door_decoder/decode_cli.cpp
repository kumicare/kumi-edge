#include "door_decoder.hpp"
#include "host_aes_ccm.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int hex_value(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool parse_hex(const char *text, std::vector<uint8_t> &out) {
    out.clear();
    const size_t n = std::strlen(text);
    if (n % 2)
        return false;
    out.resize(n / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = hex_value(text[i * 2]);
        const int lo = hex_value(text[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: decode_cli KEY_HEX FRAME_HEX\n");
        return 2;
    }
    std::vector<uint8_t> key;
    std::vector<uint8_t> frame;
    if (!parse_hex(argv[1], key) || !parse_hex(argv[2], frame)) {
        std::fprintf(stderr, "invalid hex\n");
        return 2;
    }
    kumi::HostAesCcm crypto;
    kumi::DoorDecoder decoder(crypto);
    const uint8_t *frame_ptr = frame.empty() ? nullptr : frame.data();
    const uint8_t *key_ptr = key.empty() ? nullptr : key.data();
    const auto result = decoder.decode(frame_ptr, frame.size(), key_ptr, key.size());
    if (result.status == kumi::DecodeStatus::Ok)
        std::printf("%s\n", kumi::door_event_name(result.event));
    else
        std::printf("REJECT %s\n", kumi::decode_status_name(result.status));
    return 0;
}
