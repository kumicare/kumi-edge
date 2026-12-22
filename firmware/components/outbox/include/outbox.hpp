#pragma once
#include "storage.hpp"
#include <cstddef>
#include <cstdint>

namespace kumi {

enum class OutboxStatus : uint8_t {
    Ok,
    Overflow,
    NotFound,
    Conflict,
    InvalidArgument,
    StorageError,
    Corrupt,
    WearLimit,
    Empty,
};

enum class DeliveryState : uint8_t {
    Pending = 1,
    BrokerAcked = 2,
    BackendCommitted = 3,
    Retired = 4,
};

struct ObservationView {
    const uint8_t *id = nullptr;
    size_t id_len = 0;
    const uint8_t *payload = nullptr;
    size_t payload_len = 0;
    DeliveryState state = DeliveryState::Pending;
    uint64_t sequence = 0;
};

// Bounded durable observation queue. Persist ID and payload bytes before send.
// PUBACK marks broker receipt only; backend commit is a separate transition.
// Capacity limits pending records. BrokerAcked history is bounded so PUBACK
// without a backend-commit downlink cannot block new observations forever.
// Overflow is explicit: pending records are never dropped to make room.
//
// Single owner task only. Callers must post work to that task. ObservationView
// pointers are valid only until the next Outbox call. Do not invoke from a BLE
// callback: flash erase/program can block for tens of milliseconds.
class Outbox {
  public:
    static constexpr size_t kMaxIdLen = 36;
    static constexpr size_t kMaxPayloadLen = 960;
    static constexpr size_t kMaxPending = 32;
    static constexpr size_t kMaxAckedHistory = 32;
    static constexpr size_t kMaxIndex = kMaxPending + kMaxAckedHistory;
    static constexpr size_t kSlotSize = 1024;

    struct Config {
        size_t capacity = 16;
        size_t acked_history = 16;
        uint32_t max_erases = 100000;
    };

    Outbox(Storage &storage, Config config);

    OutboxStatus open();
    OutboxStatus enqueue(const uint8_t *id, size_t id_len, const uint8_t *payload,
                         size_t payload_len);
    OutboxStatus peek_pending(ObservationView *out);
    OutboxStatus get(const uint8_t *id, size_t id_len, ObservationView *out);
    OutboxStatus mark_broker_acked(const uint8_t *id, size_t id_len);
    OutboxStatus mark_backend_committed(const uint8_t *id, size_t id_len);

    size_t pending_count() const;
    size_t broker_acked_count() const;
    size_t occupied_count() const;
    uint32_t overflow_count() const { return overflow_count_; }
    uint32_t erase_count() const { return erase_count_; }
    uint32_t corrupt_count() const { return corrupt_count_; }
    uint32_t acked_retired_count() const { return acked_retired_count_; }
    uint32_t reformat_count() const { return reformat_count_; }
    uint32_t salvage_dropped_count() const { return salvage_dropped_count_; }
    bool overflowed() const { return overflow_count_ > 0; }
    bool opened() const { return opened_; }

  private:
    struct IndexEntry {
        uint8_t id[kMaxIdLen]{};
        uint8_t id_len = 0;
        uint16_t payload_len = 0;
        DeliveryState state = DeliveryState::Pending;
        uint64_t sequence = 0;
        size_t flash_offset = 0;
        bool used = false;
    };

    enum class HeaderState : uint8_t { Valid, Invalid, Unreadable };

    Storage &storage_;
    Config config_;
    IndexEntry index_[kMaxIndex]{};
    uint8_t payload_buf_[kMaxPayloadLen]{};
    uint8_t id_buf_[kMaxIdLen]{};
    mutable uint8_t slot_buf_[kSlotSize]{};
    uint8_t scratch_payload_[kMaxPayloadLen]{};
    size_t bank_size_ = 0;
    size_t active_bank_ = 0;
    uint32_t generation_ = 0;
    size_t next_offset_ = 0;
    uint64_t next_sequence_ = 1;
    uint32_t overflow_count_ = 0;
    uint32_t erase_count_ = 0;
    uint32_t corrupt_count_ = 0;
    uint32_t acked_retired_count_ = 0;
    uint32_t reformat_count_ = 0;
    uint32_t salvage_dropped_count_ = 0;
    bool opened_ = false;
    bool overflow_dirty_ = false;

    size_t bank_offset(size_t bank) const { return bank * bank_size_; }
    size_t slots_per_bank() const;
    size_t sectors_per_bank() const;
    size_t max_live() const { return config_.capacity + config_.acked_history; }
    OutboxStatus format_blank_partition();
    OutboxStatus load_bank(size_t bank);
    OutboxStatus recover();
    OutboxStatus salvage();
    OutboxStatus append_record(IndexEntry &entry, const uint8_t *payload);
    OutboxStatus append_stats();
    OutboxStatus reserve_slot();
    OutboxStatus write_slot(size_t offset);
    OutboxStatus write_stats(size_t offset);
    OutboxStatus copy_record(const IndexEntry &entry, size_t offset);
    OutboxStatus move_live_records(size_t dest, uint32_t generation);
    OutboxStatus compact();
    OutboxStatus erase_bank(size_t bank);
    OutboxStatus write_bank_header(size_t bank, uint32_t generation);
    OutboxStatus retire_oldest_acked();
    HeaderState read_bank_header(size_t bank, uint32_t *generation) const;
    bool slot_is_erased(const uint8_t *slot) const;
    bool decode_observation(const uint8_t *slot, IndexEntry *entry) const;
    int find_id(const uint8_t *id, size_t id_len) const;
    int find_free() const;
    int find_oldest_acked() const;
    bool fill_view(const IndexEntry &entry, ObservationView *out);
    bool valid_id(const uint8_t *id, size_t id_len) const;
    bool ensure_append_space() const;
    uint8_t state_rank(DeliveryState state) const;
    OutboxStatus apply_salvage_record(const IndexEntry &decoded);
    bool same_record(const IndexEntry &a, const IndexEntry &b) const;
    bool offset_in_bank(size_t offset, size_t bank) const;
    OutboxStatus stage_missing_to_bank(size_t src);
    // These return false when the flash cannot be read. The result is then unknown.
    bool region_is_blank(size_t start, size_t end, bool *blank) const;
    bool scan_has_committed_record(bool *found) const;
    bool salvage_has_terminal(const uint8_t *id, size_t id_len, uint64_t sequence,
                              bool *found) const;
    bool find_salvage_copy_in_bank(size_t bank, const IndexEntry &entry, size_t *offset) const;
    bool find_free_trailing_slots(size_t bank, size_t *count, size_t *first_offset) const;
    void drop_unstageable_records(size_t src, size_t available_slots);
};

inline const char *outbox_status_name(OutboxStatus status) {
    switch (status) {
    case OutboxStatus::Ok:
        return "OK";
    case OutboxStatus::Overflow:
        return "OVERFLOW";
    case OutboxStatus::NotFound:
        return "NOT_FOUND";
    case OutboxStatus::Conflict:
        return "CONFLICT";
    case OutboxStatus::InvalidArgument:
        return "INVALID_ARGUMENT";
    case OutboxStatus::StorageError:
        return "STORAGE_ERROR";
    case OutboxStatus::Corrupt:
        return "CORRUPT";
    case OutboxStatus::WearLimit:
        return "WEAR_LIMIT";
    case OutboxStatus::Empty:
        return "EMPTY";
    }
    return "INVALID_ARGUMENT";
}

} // namespace kumi
