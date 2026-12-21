#include "outbox.hpp"

#include <cstring>

namespace kumi {
namespace {

constexpr uint32_t kBankMagic = 0x4B4E424Bu;
constexpr uint32_t kRecordMagic = 0x3158424Fu;
constexpr uint8_t kCommitMark = 0xC3;
constexpr size_t kBankHeaderSize = 16;
constexpr size_t kRecordHeaderSize = 24;

uint32_t crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = static_cast<uint32_t>(-(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

void write_u16(uint8_t *p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value);
    p[1] = static_cast<uint8_t>(value >> 8);
}

void write_u32(uint8_t *p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value);
    p[1] = static_cast<uint8_t>(value >> 8);
    p[2] = static_cast<uint8_t>(value >> 16);
    p[3] = static_cast<uint8_t>(value >> 24);
}

void write_u64(uint8_t *p, uint64_t value) {
    write_u32(p, static_cast<uint32_t>(value));
    write_u32(p + 4, static_cast<uint32_t>(value >> 32));
}

uint16_t read_u16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t read_u32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64(const uint8_t *p) {
    return static_cast<uint64_t>(read_u32(p)) | (static_cast<uint64_t>(read_u32(p + 4)) << 32);
}

bool ids_equal(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len) {
    return a_len == b_len && std::memcmp(a, b, a_len) == 0;
}

} // namespace

Outbox::Outbox(Storage &storage, Config config) : storage_(storage), config_(config) {
    if (config_.capacity == 0 || config_.capacity > kMaxCapacity)
        config_.capacity = kMaxCapacity;
}

size_t Outbox::slots_per_bank() const {
    if (bank_size_ <= kBankHeaderSize)
        return 0;
    return (bank_size_ - kBankHeaderSize) / kSlotSize;
}

bool Outbox::valid_id(const uint8_t *id, size_t id_len) const {
    return id && id_len > 0 && id_len <= kMaxIdLen;
}

int Outbox::find_id(const uint8_t *id, size_t id_len) const {
    for (size_t i = 0; i < config_.capacity; ++i) {
        if (index_[i].used && ids_equal(index_[i].id, index_[i].id_len, id, id_len))
            return static_cast<int>(i);
    }
    return -1;
}

int Outbox::find_free() const {
    for (size_t i = 0; i < config_.capacity; ++i) {
        if (!index_[i].used)
            return static_cast<int>(i);
    }
    return -1;
}

size_t Outbox::pending_count() const {
    size_t count = 0;
    for (size_t i = 0; i < config_.capacity; ++i) {
        if (index_[i].used && index_[i].state == DeliveryState::Pending)
            ++count;
    }
    return count;
}

size_t Outbox::broker_acked_count() const {
    size_t count = 0;
    for (size_t i = 0; i < config_.capacity; ++i) {
        if (index_[i].used && index_[i].state == DeliveryState::BrokerAcked)
            ++count;
    }
    return count;
}

size_t Outbox::occupied_count() const { return pending_count() + broker_acked_count(); }

bool Outbox::fill_view(const IndexEntry &entry, ObservationView *out) {
    if (!out)
        return false;
    if (!storage_.read(entry.flash_offset + kRecordHeaderSize + kMaxIdLen, payload_buf_,
                       entry.payload_len))
        return false;
    std::memcpy(id_buf_, entry.id, entry.id_len);
    out->id = id_buf_;
    out->id_len = entry.id_len;
    out->payload = payload_buf_;
    out->payload_len = entry.payload_len;
    out->state = entry.state;
    out->sequence = entry.sequence;
    return true;
}

OutboxStatus Outbox::erase_bank(size_t bank) {
    if (erase_count_ >= config_.max_erases)
        return OutboxStatus::WearLimit;
    const size_t start = bank_offset(bank);
    const size_t sectors = bank_size_ / storage_.sector_size();
    const size_t first = start / storage_.sector_size();
    for (size_t i = 0; i < sectors; ++i) {
        if (erase_count_ >= config_.max_erases)
            return OutboxStatus::WearLimit;
        if (!storage_.erase_sector(first + i))
            return OutboxStatus::StorageError;
        ++erase_count_;
    }
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::write_bank_header(size_t bank, uint32_t generation) {
    uint8_t header[kBankHeaderSize]{};
    write_u32(header, kBankMagic);
    write_u32(header + 4, generation);
    write_u32(header + 8, crc32(header + 4, 4));
    header[12] = kCommitMark;
    if (!storage_.write(bank_offset(bank), header, kBankHeaderSize))
        return OutboxStatus::StorageError;
    return OutboxStatus::Ok;
}

bool Outbox::read_bank_header(size_t bank, uint32_t *generation) const {
    uint8_t header[kBankHeaderSize]{};
    if (!storage_.read(bank_offset(bank), header, kBankHeaderSize))
        return false;
    if (read_u32(header) != kBankMagic || header[12] != kCommitMark)
        return false;
    if (read_u32(header + 8) != crc32(header + 4, 4))
        return false;
    *generation = read_u32(header + 4);
    return true;
}

OutboxStatus Outbox::format_bank(size_t bank, uint32_t generation) {
    uint8_t probe[kBankHeaderSize]{};
    if (!storage_.read(bank_offset(bank), probe, kBankHeaderSize))
        return OutboxStatus::StorageError;
    bool blank = true;
    for (size_t i = 0; i < kBankHeaderSize; ++i) {
        if (probe[i] != 0xFF)
            blank = false;
    }
    if (!blank) {
        const OutboxStatus erased = erase_bank(bank);
        if (erased != OutboxStatus::Ok)
            return erased;
    }
    return write_bank_header(bank, generation);
}

OutboxStatus Outbox::append_record(const IndexEntry &entry, const uint8_t *payload) {
    if (next_offset_ + kSlotSize > bank_offset(active_bank_) + bank_size_) {
        const OutboxStatus compacted = compact();
        if (compacted != OutboxStatus::Ok)
            return compacted;
    }
    if (next_offset_ + kSlotSize > bank_offset(active_bank_) + bank_size_)
        return OutboxStatus::StorageError;

    uint8_t slot[kSlotSize];
    std::memset(slot, 0xFF, sizeof(slot));
    write_u32(slot, kRecordMagic);
    write_u64(slot + 8, entry.sequence);
    slot[16] = static_cast<uint8_t>(entry.state);
    slot[17] = entry.id_len;
    write_u16(slot + 18, entry.payload_len);
    std::memcpy(slot + kRecordHeaderSize, entry.id, entry.id_len);
    std::memcpy(slot + kRecordHeaderSize + kMaxIdLen, payload, entry.payload_len);
    write_u32(slot + 4, crc32(slot + 8, kRecordHeaderSize - 8 + kMaxIdLen + entry.payload_len));

    // Write the body first, then the commit mark, so a torn write is ignored on recovery.
    if (!storage_.write(next_offset_, slot, kSlotSize - 1))
        return OutboxStatus::StorageError;
    const uint8_t commit = kCommitMark;
    if (!storage_.write(next_offset_ + kSlotSize - 1, &commit, 1))
        return OutboxStatus::StorageError;

    next_offset_ += kSlotSize;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::load_bank(size_t bank) {
    for (size_t i = 0; i < kMaxCapacity; ++i)
        index_[i] = IndexEntry{};
    next_sequence_ = 1;

    const size_t start = bank_offset(bank) + kBankHeaderSize;
    const size_t end = bank_offset(bank) + bank_size_;
    uint8_t slot[kSlotSize];
    size_t cursor = start;
    while (cursor + kSlotSize <= end) {
        if (!storage_.read(cursor, slot, kSlotSize))
            return OutboxStatus::StorageError;
        bool erased = true;
        for (size_t i = 0; i < kSlotSize; ++i) {
            if (slot[i] != 0xFF) {
                erased = false;
                break;
            }
        }
        if (erased)
            break;
        cursor += kSlotSize;
        if (slot[kSlotSize - 1] != kCommitMark || read_u32(slot) != kRecordMagic)
            continue;

        const uint8_t id_len = slot[17];
        const uint16_t payload_len = read_u16(slot + 18);
        const uint8_t state = slot[16];
        if (id_len == 0 || id_len > kMaxIdLen || payload_len > kMaxPayloadLen)
            continue;
        if (state < static_cast<uint8_t>(DeliveryState::Pending) ||
            state > static_cast<uint8_t>(DeliveryState::BackendCommitted))
            continue;
        const uint32_t expect = crc32(slot + 8, kRecordHeaderSize - 8 + kMaxIdLen + payload_len);
        if (read_u32(slot + 4) != expect)
            continue;

        const uint64_t sequence = read_u64(slot + 8);
        if (sequence >= next_sequence_)
            next_sequence_ = sequence + 1;

        const uint8_t *id = slot + kRecordHeaderSize;
        const int existing = find_id(id, id_len);
        if (state == static_cast<uint8_t>(DeliveryState::BackendCommitted)) {
            if (existing >= 0)
                index_[existing] = IndexEntry{};
            continue;
        }

        int target = existing;
        if (target < 0)
            target = find_free();
        if (target < 0)
            return OutboxStatus::Corrupt;
        if (existing >= 0 && index_[existing].sequence > sequence)
            continue;

        IndexEntry &entry = index_[target];
        entry.used = true;
        entry.id_len = id_len;
        std::memcpy(entry.id, id, id_len);
        entry.payload_len = payload_len;
        entry.state = static_cast<DeliveryState>(state);
        entry.sequence = sequence;
        entry.flash_offset = cursor - kSlotSize;
    }
    next_offset_ = cursor;
    active_bank_ = bank;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::compact() {
    const size_t dest = 1 - active_bank_;
    const OutboxStatus erased = erase_bank(dest);
    if (erased != OutboxStatus::Ok)
        return erased;

    const size_t previous_bank = active_bank_;
    const uint32_t previous_generation = generation_;
    const uint32_t next_generation = generation_ + 1;
    active_bank_ = dest;
    next_offset_ = bank_offset(dest) + kBankHeaderSize;

    uint8_t payload[kMaxPayloadLen];
    for (size_t i = 0; i < config_.capacity; ++i) {
        if (!index_[i].used)
            continue;
        if (!storage_.read(index_[i].flash_offset + kRecordHeaderSize + kMaxIdLen, payload,
                           index_[i].payload_len)) {
            const OutboxStatus restored = load_bank(previous_bank);
            generation_ = previous_generation;
            return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
        }
        const size_t written_at = next_offset_;
        const OutboxStatus appended = append_record(index_[i], payload);
        if (appended != OutboxStatus::Ok) {
            const OutboxStatus restored = load_bank(previous_bank);
            generation_ = previous_generation;
            return restored == OutboxStatus::Ok ? appended : restored;
        }
        index_[i].flash_offset = written_at;
    }

    // Commit the destination bank only after every live record is durable.
    const OutboxStatus header = write_bank_header(dest, next_generation);
    if (header != OutboxStatus::Ok) {
        const OutboxStatus restored = load_bank(previous_bank);
        generation_ = previous_generation;
        return restored == OutboxStatus::Ok ? header : restored;
    }
    generation_ = next_generation;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::recover() {
    uint32_t gen0 = 0;
    uint32_t gen1 = 0;
    const bool valid0 = read_bank_header(0, &gen0);
    const bool valid1 = read_bank_header(1, &gen1);

    if (!valid0 && !valid1) {
        uint8_t probe[kBankHeaderSize]{};
        if (!storage_.read(0, probe, kBankHeaderSize))
            return OutboxStatus::StorageError;
        bool blank = true;
        for (size_t i = 0; i < kBankHeaderSize; ++i) {
            if (probe[i] != 0xFF)
                blank = false;
        }
        if (!blank)
            return OutboxStatus::Corrupt;
        const OutboxStatus formatted = format_bank(0, 1);
        if (formatted != OutboxStatus::Ok)
            return formatted;
        generation_ = 1;
        return load_bank(0);
    }

    size_t chosen = 0;
    if (valid0 && valid1)
        chosen = gen1 > gen0 ? 1 : 0;
    else if (valid1)
        chosen = 1;
    generation_ = chosen == 0 ? gen0 : gen1;
    return load_bank(chosen);
}

OutboxStatus Outbox::open() {
    opened_ = false;
    overflow_count_ = 0;
    if (storage_.sector_size() == 0 || storage_.size() < storage_.sector_size() * 2)
        return OutboxStatus::InvalidArgument;
    if (storage_.size() % storage_.sector_size() != 0)
        return OutboxStatus::InvalidArgument;

    bank_size_ = storage_.size() / 2;
    bank_size_ -= bank_size_ % storage_.sector_size();
    if (slots_per_bank() < config_.capacity)
        return OutboxStatus::InvalidArgument;

    const OutboxStatus recovered = recover();
    if (recovered != OutboxStatus::Ok)
        return recovered;
    opened_ = true;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::enqueue(const uint8_t *id, size_t id_len, const uint8_t *payload,
                             size_t payload_len) {
    if (!opened_)
        return OutboxStatus::InvalidArgument;
    if (!valid_id(id, id_len) || (payload_len && !payload) || payload_len > kMaxPayloadLen)
        return OutboxStatus::InvalidArgument;

    const int existing = find_id(id, id_len);
    if (existing >= 0) {
        uint8_t stored[kMaxPayloadLen];
        if (!storage_.read(index_[existing].flash_offset + kRecordHeaderSize + kMaxIdLen, stored,
                           index_[existing].payload_len))
            return OutboxStatus::StorageError;
        if (index_[existing].payload_len == payload_len &&
            (payload_len == 0 || std::memcmp(stored, payload, payload_len) == 0))
            return OutboxStatus::Ok;
        return OutboxStatus::Conflict;
    }

    if (occupied_count() >= config_.capacity) {
        ++overflow_count_;
        return OutboxStatus::Overflow;
    }

    const int slot = find_free();
    if (slot < 0) {
        ++overflow_count_;
        return OutboxStatus::Overflow;
    }

    IndexEntry entry;
    entry.used = true;
    entry.id_len = static_cast<uint8_t>(id_len);
    std::memcpy(entry.id, id, id_len);
    entry.payload_len = static_cast<uint16_t>(payload_len);
    entry.state = DeliveryState::Pending;
    entry.sequence = next_sequence_;

    const uint8_t empty_payload = 0;
    const uint8_t *bytes = payload_len ? payload : &empty_payload;
    const OutboxStatus appended = append_record(entry, bytes);
    if (appended != OutboxStatus::Ok)
        return appended;

    entry.flash_offset = next_offset_ - kSlotSize;
    index_[slot] = entry;
    ++next_sequence_;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::peek_pending(ObservationView *out) {
    if (!opened_ || !out)
        return OutboxStatus::InvalidArgument;
    int chosen = -1;
    for (size_t i = 0; i < config_.capacity; ++i) {
        if (!index_[i].used || index_[i].state != DeliveryState::Pending)
            continue;
        if (chosen < 0 || index_[i].sequence < index_[chosen].sequence)
            chosen = static_cast<int>(i);
    }
    if (chosen < 0)
        return OutboxStatus::Empty;
    if (!fill_view(index_[chosen], out))
        return OutboxStatus::StorageError;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::get(const uint8_t *id, size_t id_len, ObservationView *out) {
    if (!opened_ || !out || !valid_id(id, id_len))
        return OutboxStatus::InvalidArgument;
    const int existing = find_id(id, id_len);
    if (existing < 0)
        return OutboxStatus::NotFound;
    if (!fill_view(index_[existing], out))
        return OutboxStatus::StorageError;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::mark_broker_acked(const uint8_t *id, size_t id_len) {
    if (!opened_ || !valid_id(id, id_len))
        return OutboxStatus::InvalidArgument;
    const int existing = find_id(id, id_len);
    if (existing < 0)
        return OutboxStatus::NotFound;
    if (index_[existing].state == DeliveryState::BrokerAcked)
        return OutboxStatus::Ok;
    if (index_[existing].state != DeliveryState::Pending)
        return OutboxStatus::InvalidArgument;

    uint8_t payload[kMaxPayloadLen];
    if (!storage_.read(index_[existing].flash_offset + kRecordHeaderSize + kMaxIdLen, payload,
                       index_[existing].payload_len))
        return OutboxStatus::StorageError;

    IndexEntry updated = index_[existing];
    updated.state = DeliveryState::BrokerAcked;
    const uint8_t empty_payload = 0;
    const uint8_t *bytes = updated.payload_len ? payload : &empty_payload;
    const OutboxStatus appended = append_record(updated, bytes);
    if (appended != OutboxStatus::Ok)
        return appended;
    updated.flash_offset = next_offset_ - kSlotSize;
    index_[existing] = updated;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::mark_backend_committed(const uint8_t *id, size_t id_len) {
    if (!opened_ || !valid_id(id, id_len))
        return OutboxStatus::InvalidArgument;
    const int existing = find_id(id, id_len);
    if (existing < 0)
        return OutboxStatus::NotFound;
    // PUBACK is broker receipt only. Backend commit is rejected until that mark exists.
    if (index_[existing].state != DeliveryState::BrokerAcked)
        return OutboxStatus::InvalidArgument;

    uint8_t payload[kMaxPayloadLen];
    if (!storage_.read(index_[existing].flash_offset + kRecordHeaderSize + kMaxIdLen, payload,
                       index_[existing].payload_len))
        return OutboxStatus::StorageError;

    IndexEntry committed = index_[existing];
    committed.state = DeliveryState::BackendCommitted;
    const uint8_t empty_payload = 0;
    const uint8_t *bytes = committed.payload_len ? payload : &empty_payload;
    const OutboxStatus appended = append_record(committed, bytes);
    if (appended != OutboxStatus::Ok)
        return appended;
    index_[existing] = IndexEntry{};
    return OutboxStatus::Ok;
}

} // namespace kumi
