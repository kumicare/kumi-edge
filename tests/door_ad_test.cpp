#include <initializer_list>
#include "../firmware/ble_probe/src/door_ad.hpp"
#include <cassert>

int main() {
    uint8_t ad[] = {2, 1, 6, 8, 0x16, 0x95, 0xfe, 0, 0, 0x8b, 0x09, 42};
    for (size_t i = 0; i < sizeof(ad); ++i) {
        assert(!door_service(ad, i).bytes);
    }
    const auto match = door_service(ad, sizeof(ad));
    assert(match.bytes == ad + 7 && match.size == 5 && match.bytes[4] == 42);
    for (int i : {3, 4, 5, 6, 9, 10}) {
        ad[i] ^= 1;
        assert(!door_service(ad, sizeof(ad)).bytes);
        ad[i] ^= 1;
    }
    ad[0] = 0;
    assert(!door_service(ad, sizeof(ad)).bytes);
}
