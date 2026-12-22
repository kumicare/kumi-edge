#include "esp_nvs_store.hpp"

#include "nvs_flash.h"

namespace kumi {
namespace settings {
namespace {

StoreStatus to_status(esp_err_t err) {
    switch (err) {
    case ESP_OK:
        return StoreStatus::Ok;
    case ESP_ERR_NVS_NOT_FOUND:
        return StoreStatus::NotFound;
    case ESP_ERR_NVS_NOT_ENOUGH_SPACE:
        return StoreStatus::NoSpace;
    case ESP_ERR_NVS_NO_FREE_PAGES:
        return StoreStatus::NoFreePages;
    case ESP_ERR_NVS_NEW_VERSION_FOUND:
        return StoreStatus::NewVersionFound;
    default:
        return StoreStatus::Failed;
    }
}

// For a key that was just found: NOT_FOUND now means that its data is damaged.
StoreStatus to_read_status(esp_err_t err) {
    return err == ESP_OK ? StoreStatus::Ok : StoreStatus::Failed;
}

} // namespace

EspNvsStore::~EspNvsStore() {
    if (open_)
        nvs_close(handle_);
}

StoreStatus EspNvsStore::begin() {
    if (open_)
        return StoreStatus::Ok;
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        const StoreStatus status = to_status(err);
        return status == StoreStatus::NotFound ? StoreStatus::Failed : status;
    }
    // PURGE overwrites replaced secrets with zeros instead of only unlinking them.
    err = nvs_open(kNvsNamespace, NVS_READWRITE_PURGE, &handle_);
    open_ = err == ESP_OK;
    return to_status(err);
}

StoreStatus EspNvsStore::find(const char *key, nvs_type_t type) const {
    if (!open_)
        return StoreStatus::NotReady;
    nvs_type_t found = NVS_TYPE_ANY;
    const esp_err_t err = nvs_find_key(handle_, key, &found);
    if (err != ESP_OK)
        return to_status(err);
    return found == type ? StoreStatus::Ok : StoreStatus::WrongType;
}

StoreStatus EspNvsStore::read_blob(const char *key, std::uint8_t *out, std::size_t capacity,
                                   std::size_t *len) {
    const StoreStatus found = find(key, NVS_TYPE_BLOB);
    if (found != StoreStatus::Ok)
        return found;
    std::size_t size = 0;
    esp_err_t err = nvs_get_blob(handle_, key, nullptr, &size);
    if (err != ESP_OK)
        return to_read_status(err);
    if (size > capacity)
        return StoreStatus::TooLong;
    err = nvs_get_blob(handle_, key, out, &size);
    if (err == ESP_OK)
        *len = size;
    return to_read_status(err);
}

StoreStatus EspNvsStore::write_blob(const char *key, const std::uint8_t *data, std::size_t len) {
    return open_ ? to_status(nvs_set_blob(handle_, key, data, len)) : StoreStatus::NotReady;
}

StoreStatus EspNvsStore::read_u64(const char *key, std::uint64_t *value) {
    const StoreStatus found = find(key, NVS_TYPE_U64);
    return found == StoreStatus::Ok ? to_read_status(nvs_get_u64(handle_, key, value)) : found;
}

StoreStatus EspNvsStore::write_u64(const char *key, std::uint64_t value) {
    return open_ ? to_status(nvs_set_u64(handle_, key, value)) : StoreStatus::NotReady;
}

StoreStatus EspNvsStore::erase_key(const char *key) {
    return open_ ? to_status(nvs_erase_key(handle_, key)) : StoreStatus::NotReady;
}

StoreStatus EspNvsStore::commit() {
    return open_ ? to_status(nvs_commit(handle_)) : StoreStatus::NotReady;
}

} // namespace settings
} // namespace kumi
