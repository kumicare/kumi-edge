#include "esp_nvs_store.hpp"
#include "image_builder.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>

namespace fake_nvs {
State state;

namespace {
std::string open_name;
nvs_open_mode_t open_mode = NVS_READONLY;
constexpr nvs_handle_t kHandle = 7;

std::map<std::string, Item> &items(nvs_handle_t handle) {
    assert(handle == kHandle && !open_name.empty());
    return state.namespaces[open_name];
}
esp_err_t take_result() {
    const esp_err_t result = state.next_result;
    state.next_result = ESP_OK;
    return result;
}
esp_err_t set(nvs_handle_t handle, const char *key, nvs_type_t type, const void *data,
              std::size_t len) {
    assert(open_mode != NVS_READONLY && std::strlen(key) <= 15);
    const esp_err_t result = take_result();
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    if (result == ESP_OK)
        items(handle)[key] = {type, {bytes, bytes + len}};
    return result;
}
} // namespace
} // namespace fake_nvs

using namespace fake_nvs;

esp_err_t nvs_flash_init() {
    ++state.inits;
    return state.init_result;
}
esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out) {
    assert(std::strlen(name) <= 15);
    ++state.opens;
    if (state.open_result != ESP_OK)
        return state.open_result;
    open_name = name;
    open_mode = mode;
    *out = kHandle;
    return ESP_OK;
}
void nvs_close(nvs_handle_t handle) {
    assert(handle == kHandle);
    ++state.closes;
}
esp_err_t nvs_find_key(nvs_handle_t handle, const char *key, nvs_type_t *type) {
    const auto &all = items(handle);
    const auto it = all.find(key);
    if (it == all.end())
        return ESP_ERR_NVS_NOT_FOUND;
    *type = it->second.type;
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, std::size_t *len) {
    const auto &bytes = items(handle).at(key).bytes;
    if (out == nullptr) {
        *len = bytes.size();
        return ESP_OK;
    }
    const esp_err_t result = take_result();
    if (result != ESP_OK)
        return result;
    if (*len < bytes.size())
        return ESP_ERR_NVS_INVALID_LENGTH;
    std::memcpy(out, bytes.data(), bytes.size());
    *len = bytes.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, std::size_t len) {
    return set(handle, key, NVS_TYPE_BLOB, data, len);
}
esp_err_t nvs_get_u64(nvs_handle_t handle, const char *key, std::uint64_t *value) {
    const auto &item = items(handle).at(key);
    if (item.type != NVS_TYPE_U64)
        return ESP_ERR_NVS_TYPE_MISMATCH;
    const esp_err_t result = take_result();
    if (result == ESP_OK)
        std::memcpy(value, item.bytes.data(), sizeof(*value));
    return result;
}
esp_err_t nvs_set_u64(nvs_handle_t handle, const char *key, std::uint64_t value) {
    return set(handle, key, NVS_TYPE_U64, &value, sizeof(value));
}
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
    const esp_err_t result = take_result();
    if (result != ESP_OK)
        return result;
    return items(handle).erase(key) != 0 ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_commit(nvs_handle_t handle) {
    assert(handle == kHandle);
    ++state.commits;
    return take_result();
}

namespace {

using namespace kumi::settings;

void test_start_failures_are_reported_and_leave_the_store_closed() {
    const struct {
        esp_err_t err;
        StoreStatus status;
    } cases[] = {{ESP_ERR_NVS_NO_FREE_PAGES, StoreStatus::NoFreePages},
                 {ESP_ERR_NVS_NEW_VERSION_FOUND, StoreStatus::NewVersionFound},
                 {ESP_ERR_NOT_FOUND, StoreStatus::Failed},
                 {ESP_ERR_NVS_NOT_FOUND, StoreStatus::Failed},
                 {ESP_FAIL, StoreStatus::Failed}};
    for (const auto &item : cases) {
        state = State{};
        state.init_result = item.err;
        EspNvsStore store;
        assert(store.begin() == item.status);
        assert(state.inits == 1 && state.opens == 0);

        std::uint8_t byte = 0;
        std::size_t len = 0;
        std::uint64_t value = 0;
        assert(store.read_blob("k", &byte, 1, &len) == StoreStatus::NotReady);
        assert(store.write_blob("k", &byte, 1) == StoreStatus::NotReady);
        assert(store.read_u64("k", &value) == StoreStatus::NotReady);
        assert(store.write_u64("k", 1) == StoreStatus::NotReady);
        assert(store.erase_key("k") == StoreStatus::NotReady);
        assert(store.commit() == StoreStatus::NotReady);

        const BootCounter counter = next_boot_counter(store);
        assert(counter.status == BootCounterStatus::ReadFailed && counter.value == 0);
        assert(counter.store == StoreStatus::NotReady);
        assert(state.namespaces.empty());
    }
    state = State{};
    state.open_result = ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    EspNvsStore store;
    assert(store.begin() == StoreStatus::NoSpace);
    assert(store.commit() == StoreStatus::NotReady);
    state.open_result = ESP_OK;
    assert(store.begin() == StoreStatus::Ok);
}

void test_only_the_own_namespace_is_used() {
    state = State{};
    state.namespaces["foreign"]["active"] = {NVS_TYPE_U64, {1, 2, 3, 4, 5, 6, 7, 8}};
    state.namespaces["foreign"]["profile_0"] = {NVS_TYPE_BLOB, {1, 2, 3}};
    {
        EspNvsStore store;
        assert(store.begin() == StoreStatus::Ok && store.begin() == StoreStatus::Ok);
        assert(state.opens == 1 && open_mode == NVS_READWRITE_PURGE);
        const auto buffer = std::make_unique<ImageBuffer>();
        const auto profile = std::make_unique<Profile>();
        for (const char *tag : {"one", "two", "six"}) {
            const test::Bytes image = test::valid_values(tag).image();
            std::copy(image.begin(), image.end(), buffer->data());
            assert(save_profile(store, *buffer, image.size(), BoardTarget::esp32).ok());
            assert(profile->load(store, *buffer, BoardTarget::esp32).ok());
            assert(profile->home_id() == "home-" + std::string(tag));
        }
        assert(next_boot_counter(store).value == 1);
        assert(next_boot_counter(store).value == 2);
        assert(state.commits > 0);
    }
    assert(state.closes == 1);
    assert(state.namespaces.size() == 2 && state.namespaces.count("kumi_cfg") == 1);
    assert(state.namespaces["foreign"].size() == 2);
    assert(state.namespaces["foreign"]["profile_0"].bytes.size() == 3);
}

void test_types_lengths_and_errors() {
    state = State{};
    EspNvsStore store;
    assert(store.begin() == StoreStatus::Ok);
    std::uint8_t out[4] = {9, 9, 9, 9};
    const std::uint8_t in[4] = {1, 2, 3, 4};
    std::size_t len = 99;
    std::uint64_t value = 99;
    assert(store.read_blob("blob", out, 4, &len) == StoreStatus::NotFound);
    assert(store.read_u64("number", &value) == StoreStatus::NotFound);
    assert(store.write_blob("blob", in, 4) == StoreStatus::Ok);
    assert(store.write_u64("number", 5) == StoreStatus::Ok);
    assert(store.read_blob("number", out, 4, &len) == StoreStatus::WrongType);
    assert(store.read_u64("blob", &value) == StoreStatus::WrongType);
    assert(store.read_blob("blob", out, 3, &len) == StoreStatus::TooLong);
    assert(len == 99 && value == 99 && out[0] == 9);
    // The key exists but its data does not: damaged, not absent.
    state.next_result = ESP_ERR_NVS_NOT_FOUND;
    assert(store.read_blob("blob", out, 4, &len) == StoreStatus::Failed && len == 99);
    state.next_result = ESP_ERR_NVS_NOT_FOUND;
    assert(store.read_u64("number", &value) == StoreStatus::Failed);
    assert(store.read_blob("blob", out, 4, &len) == StoreStatus::Ok && len == 4 && out[3] == 4);
    assert(store.read_u64("number", &value) == StoreStatus::Ok && value == 5);

    state.next_result = ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    assert(store.write_blob("blob", in, 4) == StoreStatus::NoSpace);
    state.next_result = ESP_ERR_NVS_REMOVE_FAILED;
    assert(store.write_u64("number", 6) == StoreStatus::Failed);
    state.next_result = ESP_FAIL;
    assert(store.commit() == StoreStatus::Failed);
    state.next_result = ESP_FAIL;
    assert(store.erase_key("blob") == StoreStatus::Failed);
    assert(store.erase_key("blob") == StoreStatus::Ok);
    assert(store.erase_key("blob") == StoreStatus::NotFound);
}

} // namespace

int main() {
    test_start_failures_are_reported_and_leave_the_store_closed();
    test_only_the_own_namespace_is_used();
    test_types_lengths_and_errors();
    std::puts("esp store tests passed");
}
