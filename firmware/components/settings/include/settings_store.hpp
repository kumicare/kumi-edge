#pragma once
#include <cstddef>
#include <cstdint>

namespace kumi {
namespace settings {

enum class StoreStatus : std::uint8_t {
    Ok,
    NotFound,
    WrongType,
    TooLong,
    NoSpace,
    NoFreePages,     // NVS_NO_FREE_PAGES at start. Never answered with an erase.
    NewVersionFound, // NVS written by a newer ESP-IDF. Never answered with an erase.
    NotReady,
    Failed,
};

// Key-value storage limited to one namespace. There is deliberately no way to
// erase more than one key. A change is durable only after commit() returns Ok.
// Do not rely on a blob surviving an interrupted write to its own key: ESP-IDF
// 6.1.1 can lose the old value too. An interrupted u64 write keeps either value.
class Store {
  public:
    virtual ~Store() = default;
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;

    // Leaves *len unchanged unless it returns Ok.
    virtual StoreStatus read_blob(const char *key, std::uint8_t *out, std::size_t capacity,
                                  std::size_t *len) = 0;
    virtual StoreStatus write_blob(const char *key, const std::uint8_t *data, std::size_t len) = 0;
    virtual StoreStatus read_u64(const char *key, std::uint64_t *value) = 0;
    virtual StoreStatus write_u64(const char *key, std::uint64_t value) = 0;
    virtual StoreStatus erase_key(const char *key) = 0;
    virtual StoreStatus commit() = 0;

  protected:
    Store() = default;
};

} // namespace settings
} // namespace kumi
