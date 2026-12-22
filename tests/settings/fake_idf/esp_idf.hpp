#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Just enough of the ESP-IDF 6.1.1 NVS API for the adapter test. The erase
// functions for a partition or a namespace are absent on purpose, so the adapter
// cannot call one and still link.
using esp_err_t = int;
using nvs_handle_t = std::uint32_t;

constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
constexpr esp_err_t ESP_ERR_NOT_FOUND = 0x105;
constexpr esp_err_t ESP_ERR_NVS_NOT_FOUND = 0x1102;
constexpr esp_err_t ESP_ERR_NVS_TYPE_MISMATCH = 0x1103;
constexpr esp_err_t ESP_ERR_NVS_NOT_ENOUGH_SPACE = 0x1105;
constexpr esp_err_t ESP_ERR_NVS_REMOVE_FAILED = 0x1108;
constexpr esp_err_t ESP_ERR_NVS_INVALID_LENGTH = 0x110c;
constexpr esp_err_t ESP_ERR_NVS_NO_FREE_PAGES = 0x110d;
constexpr esp_err_t ESP_ERR_NVS_NEW_VERSION_FOUND = 0x1110;

enum nvs_open_mode_t { NVS_READONLY, NVS_READWRITE, NVS_READWRITE_PURGE };
enum nvs_type_t { NVS_TYPE_U64 = 0x08, NVS_TYPE_BLOB = 0x42, NVS_TYPE_ANY = 0xff };

namespace fake_nvs {

struct Item {
    nvs_type_t type;
    std::vector<std::uint8_t> bytes;
};

struct State {
    esp_err_t init_result = ESP_OK;
    esp_err_t open_result = ESP_OK;
    esp_err_t next_result = ESP_OK; // returned once by the next read, write or commit
    int inits = 0;
    int opens = 0;
    int closes = 0;
    int commits = 0;
    std::map<std::string, std::map<std::string, Item>> namespaces;
};
extern State state;

} // namespace fake_nvs

esp_err_t nvs_flash_init();
esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *out);
void nvs_close(nvs_handle_t handle);
esp_err_t nvs_find_key(nvs_handle_t handle, const char *key, nvs_type_t *type);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, std::size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *data, std::size_t len);
esp_err_t nvs_get_u64(nvs_handle_t handle, const char *key, std::uint64_t *value);
esp_err_t nvs_set_u64(nvs_handle_t handle, const char *key, std::uint64_t value);
esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key);
esp_err_t nvs_commit(nvs_handle_t handle);
