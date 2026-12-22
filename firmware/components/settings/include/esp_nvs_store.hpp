#pragma once
#include "nvs.h"
#include "settings_store.hpp"

namespace kumi {
namespace settings {

constexpr char kNvsNamespace[] = "kumi_cfg";

// Default NVS partition, namespace `kumi_cfg` only. Never erases a partition or
// a namespace. Call from one task.
class EspNvsStore final : public Store {
  public:
    EspNvsStore() = default;
    ~EspNvsStore() override;

    // Initializes NVS and opens the namespace. Repeating it after success is
    // harmless. On failure every other call returns NotReady.
    StoreStatus begin();

    StoreStatus read_blob(const char *key, std::uint8_t *out, std::size_t capacity,
                          std::size_t *len) override;
    StoreStatus write_blob(const char *key, const std::uint8_t *data, std::size_t len) override;
    StoreStatus read_u64(const char *key, std::uint64_t *value) override;
    StoreStatus write_u64(const char *key, std::uint64_t value) override;
    StoreStatus erase_key(const char *key) override;
    StoreStatus commit() override;

  private:
    StoreStatus find(const char *key, nvs_type_t type) const;

    nvs_handle_t handle_ = 0;
    bool open_ = false;
};

} // namespace settings
} // namespace kumi
