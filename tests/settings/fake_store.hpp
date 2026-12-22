#pragma once
#include "settings_store.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace test {

using kumi::settings::StoreStatus;

struct PowerLoss {};

enum class Inject {
    None,
    ErrorBefore, // the call fails and changes nothing
    ErrorAfter,  // the call fails although it took effect
    CutBefore,   // power is lost before the call takes effect
    CutAfter,    // power is lost right after it took effect
    CutTorn,     // power is lost with `torn` new bytes written over the old value
    CutLost,     // power is lost and the key being written loses its old value too
};

enum class Durability {
    AtWrite,  // like NVS today, where commit() does nothing
    AtCommit, // like a store that buffers until commit()
};

class FakeStore final : public kumi::settings::Store {
  public:
    explicit FakeStore(Durability durability = Durability::AtWrite) : durability_(durability) {}

    // Injects at call number `at`, counted from 0 since the last arm().
    void arm(Inject inject, int at) {
        inject_ = inject;
        at_ = at;
        calls = 0;
        fired = false;
    }
    void reboot() {
        cache = flash;
        arm(Inject::None, 0);
    }

    StoreStatus read_blob(const char *key, std::uint8_t *out, std::size_t capacity,
                          std::size_t *len) override {
        const Inject now = begin_call(std::string("read ") + key);
        const auto it = cache.find(key);
        if (it == cache.end())
            return end_call(now, StoreStatus::NotFound);
        if (it->second.is_number)
            return end_call(now, StoreStatus::WrongType);
        if (it->second.bytes.size() > capacity)
            return end_call(now, StoreStatus::TooLong);
        std::copy(it->second.bytes.begin(), it->second.bytes.end(), out);
        const StoreStatus status = end_call(now, StoreStatus::Ok);
        if (status == StoreStatus::Ok)
            *len = it->second.bytes.size();
        return status;
    }

    StoreStatus write_blob(const char *key, const std::uint8_t *data, std::size_t len) override {
        return write(key, {false, std::vector<std::uint8_t>(data, data + len)});
    }

    StoreStatus read_u64(const char *key, std::uint64_t *value) override {
        const Inject now = begin_call(std::string("read ") + key);
        const auto it = cache.find(key);
        if (it == cache.end())
            return end_call(now, StoreStatus::NotFound);
        if (!it->second.is_number)
            return end_call(now, StoreStatus::WrongType);
        const StoreStatus status = end_call(now, StoreStatus::Ok);
        if (status == StoreStatus::Ok)
            std::memcpy(value, it->second.bytes.data(), sizeof(*value));
        return status;
    }

    StoreStatus write_u64(const char *key, std::uint64_t value) override {
        Entry entry{true, std::vector<std::uint8_t>(sizeof(value))};
        std::memcpy(entry.bytes.data(), &value, sizeof(value));
        return write(key, entry);
    }

    StoreStatus erase_key(const char *key) override {
        const Inject now = begin_call(std::string("erase ") + key);
        ++writes;
        if (now == Inject::ErrorBefore)
            return StoreStatus::Failed;
        const bool found = cache.erase(key) != 0;
        if (durability_ == Durability::AtWrite)
            flash.erase(key);
        return end_call(now, found ? StoreStatus::Ok : StoreStatus::NotFound);
    }

    StoreStatus commit() override {
        const Inject now = begin_call("commit");
        flash = cache;
        return end_call(now, StoreStatus::Ok);
    }

    void put_u64(const char *key, std::uint64_t value) {
        (void)write_u64(key, value);
        flash = cache;
    }
    void remove(const char *key) {
        cache.erase(key);
        flash.erase(key);
    }

    struct Entry {
        bool is_number;
        std::vector<std::uint8_t> bytes;
    };
    std::map<std::string, Entry> flash; // survives power loss
    std::map<std::string, Entry> cache; // what reads see
    int calls = 0;
    int writes = 0;
    std::string log; // every call since it was last cleared
    std::size_t torn = 0;
    bool fired = false;
    std::string drop_writes; // report success without storing this key, * for all

  private:
    Inject begin_call(const std::string &name) {
        log += name + "\n";
        const Inject now = calls++ == at_ ? inject_ : Inject::None;
        fired = fired || now != Inject::None;
        if (now == Inject::CutBefore)
            throw PowerLoss{};
        return now;
    }
    static StoreStatus end_call(Inject now, StoreStatus status) {
        if (now == Inject::CutAfter || now == Inject::CutTorn || now == Inject::CutLost)
            throw PowerLoss{};
        return now == Inject::None ? status : StoreStatus::Failed;
    }
    StoreStatus write(const char *key, Entry entry) {
        const Inject now = begin_call(std::string("write ") + key);
        ++writes;
        if (now == Inject::ErrorBefore)
            return StoreStatus::Failed;
        // NVS single-entry values are replaced atomically, blobs are not.
        if (now == Inject::CutLost && !entry.is_number) {
            flash.erase(key);
            throw PowerLoss{};
        }
        if (now == Inject::CutTorn && !entry.is_number) {
            const auto old = cache.find(key);
            std::vector<std::uint8_t> mixed =
                old == cache.end() ? std::vector<std::uint8_t>() : old->second.bytes;
            mixed.resize(entry.bytes.size(), 0xFF);
            std::copy_n(entry.bytes.begin(), std::min(torn, entry.bytes.size()), mixed.begin());
            entry.bytes = mixed;
            flash[key] = entry;
            throw PowerLoss{};
        }
        if (drop_writes != "*" && drop_writes != key) {
            cache[key] = entry;
            if (durability_ == Durability::AtWrite)
                flash[key] = entry;
        }
        return end_call(now, StoreStatus::Ok);
    }

    Durability durability_;
    Inject inject_ = Inject::None;
    int at_ = 0;
};

} // namespace test
