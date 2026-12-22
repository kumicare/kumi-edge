#include "outbox.hpp"

#include <cstring>

namespace kumi {
namespace {

constexpr uint32_t kBankMagic = 0x324E424Bu;
constexpr uint32_t kRecordMagic = 0x3258424Fu;
constexpr uint32_t kStatsMagic = 0x32544154u;
constexpr uint8_t kCommitMark = 0xC3;
constexpr size_t kBankHeaderSize = 16;
constexpr size_t kRecordHeaderSize = 24;

static_assert(Outbox::kMaxPayloadLen <= 65535, "payload_len is stored in uint16_t");
static_assert(kRecordHeaderSize + Outbox::kMaxIdLen + Outbox::kMaxPayloadLen + 1 <=
                  Outbox::kSlotSize,
              "slot too small for max record");
static_assert(Outbox::kSlotSize % 4 == 0, "slot size must be 4-byte aligned for flash writes");
static_assert(4096 % Outbox::kSlotSize == 0, "slot size divides 4 KiB flash sector");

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
    if (config_.capacity == 0 || config_.capacity > kMaxPending)
        config_.capacity = kMaxPending;
    if (config_.acked_history > kMaxAckedHistory)
        config_.acked_history = kMaxAckedHistory;
}

size_t Outbox::slots_per_bank() const {
    if (bank_size_ <= kBankHeaderSize)
        return 0;
    return (bank_size_ - kBankHeaderSize) / kSlotSize;
}

size_t Outbox::sectors_per_bank() const {
    if (storage_.sector_size() == 0)
        return 0;
    return bank_size_ / storage_.sector_size();
}

bool Outbox::valid_id(const uint8_t *id, size_t id_len) const {
    return id && id_len > 0 && id_len <= kMaxIdLen;
}

int Outbox::find_id(const uint8_t *id, size_t id_len) const {
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (index_[i].used && ids_equal(index_[i].id, index_[i].id_len, id, id_len))
            return static_cast<int>(i);
    }
    return -1;
}

int Outbox::find_free() const {
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (!index_[i].used)
            return static_cast<int>(i);
    }
    return -1;
}

int Outbox::find_oldest_acked() const {
    int chosen = -1;
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (!index_[i].used || index_[i].state != DeliveryState::BrokerAcked)
            continue;
        if (chosen < 0 || index_[i].sequence < index_[chosen].sequence)
            chosen = static_cast<int>(i);
    }
    return chosen;
}

size_t Outbox::pending_count() const {
    size_t count = 0;
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (index_[i].used && index_[i].state == DeliveryState::Pending)
            ++count;
    }
    return count;
}

size_t Outbox::broker_acked_count() const {
    size_t count = 0;
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (index_[i].used && index_[i].state == DeliveryState::BrokerAcked)
            ++count;
    }
    return count;
}

size_t Outbox::occupied_count() const { return pending_count() + broker_acked_count(); }

bool Outbox::fill_view(const IndexEntry &entry, ObservationView *out) {
    if (!out)
        return false;
    if (entry.payload_len && !storage_.read(entry.flash_offset + kRecordHeaderSize + kMaxIdLen,
                                            payload_buf_, entry.payload_len))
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

bool Outbox::slot_is_erased(const uint8_t *slot) const {
    for (size_t i = 0; i < kSlotSize; ++i) {
        if (slot[i] != 0xFF)
            return false;
    }
    return true;
}

bool Outbox::bank_is_blank(size_t bank) const {
    uint8_t buf[64];
    const size_t start = bank_offset(bank);
    const size_t end = start + bank_size_;
    for (size_t offset = start; offset < end; offset += sizeof(buf)) {
        const size_t chunk = (end - offset) < sizeof(buf) ? (end - offset) : sizeof(buf);
        if (!storage_.read(offset, buf, chunk))
            return false;
        for (size_t i = 0; i < chunk; ++i) {
            if (buf[i] != 0xFF)
                return false;
        }
    }
    return true;
}

OutboxStatus Outbox::erase_bank(size_t bank) {
    if (bank_is_blank(bank))
        return OutboxStatus::Ok;
    const size_t sectors = sectors_per_bank();
    if (erase_count_ + sectors > config_.max_erases)
        return OutboxStatus::WearLimit;
    const size_t start = bank_offset(bank);
    const size_t first = start / storage_.sector_size();
    for (size_t i = 0; i < sectors; ++i) {
        if (!storage_.erase_sector(first + i))
            return OutboxStatus::StorageError;
        ++erase_count_;
    }
    return persist_counters();
}

OutboxStatus Outbox::persist_counters() {
    uint32_t generation = 0;
    if (!read_bank_header(active_bank_, &generation))
        return OutboxStatus::Ok;
    if (!ensure_append_space())
        return OutboxStatus::Ok;
    return append_stats();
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
    const OutboxStatus erased = erase_bank(bank);
    if (erased != OutboxStatus::Ok)
        return erased;
    return write_bank_header(bank, generation);
}

bool Outbox::ensure_append_space() {
    return next_offset_ + kSlotSize <= bank_offset(active_bank_) + bank_size_;
}

OutboxStatus Outbox::append_record(const IndexEntry &entry, const uint8_t *payload) {
    if (!ensure_append_space()) {
        const size_t live_before = occupied_count();
        const OutboxStatus compacted = compact();
        if (compacted != OutboxStatus::Ok)
            return compacted;
        if (!ensure_append_space() || occupied_count() >= slots_per_bank())
            return OutboxStatus::StorageError;
        (void)live_before;
    }
    if (!ensure_append_space())
        return OutboxStatus::StorageError;

    std::memset(slot_buf_, 0xFF, sizeof(slot_buf_));
    write_u32(slot_buf_, kRecordMagic);
    write_u64(slot_buf_ + 8, entry.sequence);
    slot_buf_[16] = static_cast<uint8_t>(entry.state);
    slot_buf_[17] = entry.id_len;
    write_u16(slot_buf_ + 18, entry.payload_len);
    std::memcpy(slot_buf_ + kRecordHeaderSize, entry.id, entry.id_len);
    if (entry.payload_len)
        std::memcpy(slot_buf_ + kRecordHeaderSize + kMaxIdLen, payload, entry.payload_len);
    write_u32(slot_buf_ + 4,
              crc32(slot_buf_ + 8, kRecordHeaderSize - 8 + kMaxIdLen + entry.payload_len));

    if (!storage_.write(next_offset_, slot_buf_, kSlotSize - 1))
        return OutboxStatus::StorageError;
    const uint8_t commit = kCommitMark;
    if (!storage_.write(next_offset_ + kSlotSize - 1, &commit, 1))
        return OutboxStatus::StorageError;

    next_offset_ += kSlotSize;
    if (overflow_dirty_) {
        overflow_dirty_ = false;
        const OutboxStatus persisted = persist_counters();
        if (persisted != OutboxStatus::Ok)
            return persisted;
    }
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::append_stats() {
    if (!ensure_append_space()) {
        const OutboxStatus compacted = compact();
        if (compacted != OutboxStatus::Ok)
            return compacted;
    }
    if (!ensure_append_space())
        return OutboxStatus::StorageError;

    std::memset(slot_buf_, 0xFF, sizeof(slot_buf_));
    write_u32(slot_buf_, kStatsMagic);
    write_u32(slot_buf_ + 8, erase_count_);
    write_u32(slot_buf_ + 12, overflow_count_);
    write_u32(slot_buf_ + 16, corrupt_count_);
    write_u32(slot_buf_ + 20, acked_retired_count_);
    write_u32(slot_buf_ + 24, reformat_count_);
    write_u32(slot_buf_ + 28, salvage_dropped_count_);
    write_u32(slot_buf_ + 4, crc32(slot_buf_ + 8, 24));

    if (!storage_.write(next_offset_, slot_buf_, kSlotSize - 1))
        return OutboxStatus::StorageError;
    const uint8_t commit = kCommitMark;
    if (!storage_.write(next_offset_ + kSlotSize - 1, &commit, 1))
        return OutboxStatus::StorageError;
    next_offset_ += kSlotSize;
    return OutboxStatus::Ok;
}

bool Outbox::decode_observation(const uint8_t *slot, IndexEntry *entry) const {
    if (slot[kSlotSize - 1] != kCommitMark || read_u32(slot) != kRecordMagic)
        return false;
    const uint8_t id_len = slot[17];
    const uint16_t payload_len = read_u16(slot + 18);
    const uint8_t state = slot[16];
    if (id_len == 0 || id_len > kMaxIdLen || payload_len > kMaxPayloadLen)
        return false;
    if (state < static_cast<uint8_t>(DeliveryState::Pending) ||
        state > static_cast<uint8_t>(DeliveryState::Retired))
        return false;
    const uint32_t expect = crc32(slot + 8, kRecordHeaderSize - 8 + kMaxIdLen + payload_len);
    if (read_u32(slot + 4) != expect)
        return false;
    entry->used = true;
    entry->id_len = id_len;
    std::memcpy(entry->id, slot + kRecordHeaderSize, id_len);
    entry->payload_len = payload_len;
    entry->state = static_cast<DeliveryState>(state);
    entry->sequence = read_u64(slot + 8);
    return true;
}

OutboxStatus Outbox::load_bank(size_t bank) {
    for (size_t i = 0; i < kMaxIndex; ++i)
        index_[i] = IndexEntry{};
    next_sequence_ = 1;

    const size_t start = bank_offset(bank) + kBankHeaderSize;
    const size_t end = bank_offset(bank) + bank_size_;
    size_t cursor = start;
    while (cursor + kSlotSize <= end) {
        if (!storage_.read(cursor, slot_buf_, kSlotSize))
            return OutboxStatus::StorageError;
        if (slot_is_erased(slot_buf_))
            break;
        cursor += kSlotSize;

        if (slot_buf_[kSlotSize - 1] == kCommitMark && read_u32(slot_buf_) == kStatsMagic) {
            if (read_u32(slot_buf_ + 4) == crc32(slot_buf_ + 8, 24)) {
                const uint32_t stored_erase = read_u32(slot_buf_ + 8);
                const uint32_t stored_overflow = read_u32(slot_buf_ + 12);
                const uint32_t stored_corrupt = read_u32(slot_buf_ + 16);
                const uint32_t stored_retired = read_u32(slot_buf_ + 20);
                const uint32_t stored_reformat = read_u32(slot_buf_ + 24);
                const uint32_t stored_dropped = read_u32(slot_buf_ + 28);
                if (stored_erase > erase_count_)
                    erase_count_ = stored_erase;
                if (stored_overflow > overflow_count_)
                    overflow_count_ = stored_overflow;
                if (stored_corrupt > corrupt_count_)
                    corrupt_count_ = stored_corrupt;
                if (stored_retired > acked_retired_count_)
                    acked_retired_count_ = stored_retired;
                if (stored_reformat > reformat_count_)
                    reformat_count_ = stored_reformat;
                if (stored_dropped > salvage_dropped_count_)
                    salvage_dropped_count_ = stored_dropped;
            } else {
                ++corrupt_count_;
            }
            continue;
        }

        IndexEntry decoded;
        if (!decode_observation(slot_buf_, &decoded)) {
            ++corrupt_count_;
            continue;
        }

        if (decoded.sequence >= next_sequence_)
            next_sequence_ = decoded.sequence + 1;

        const int existing = find_id(decoded.id, decoded.id_len);
        if (decoded.state == DeliveryState::BackendCommitted ||
            decoded.state == DeliveryState::Retired) {
            if (existing >= 0)
                index_[existing] = IndexEntry{};
            continue;
        }

        int target = existing;
        if (target < 0)
            target = find_free();
        if (target < 0)
            return OutboxStatus::Corrupt;
        if (existing >= 0 && index_[existing].sequence > decoded.sequence)
            continue;

        decoded.flash_offset = cursor - kSlotSize;
        index_[target] = decoded;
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

    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (!index_[i].used)
            continue;
        if (index_[i].payload_len &&
            !storage_.read(index_[i].flash_offset + kRecordHeaderSize + kMaxIdLen, scratch_payload_,
                           index_[i].payload_len)) {
            const OutboxStatus restored = load_bank(previous_bank);
            generation_ = previous_generation;
            return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
        }
        const size_t written_at = next_offset_;
        const uint8_t empty_payload = 0;
        const uint8_t *bytes = index_[i].payload_len ? scratch_payload_ : &empty_payload;
        // compact() writes into a freshly erased bank, so append_record must not recurse.
        if (!ensure_append_space()) {
            const OutboxStatus restored = load_bank(previous_bank);
            generation_ = previous_generation;
            return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
        }
        const size_t saved_next = next_offset_;
        std::memset(slot_buf_, 0xFF, sizeof(slot_buf_));
        write_u32(slot_buf_, kRecordMagic);
        write_u64(slot_buf_ + 8, index_[i].sequence);
        slot_buf_[16] = static_cast<uint8_t>(index_[i].state);
        slot_buf_[17] = index_[i].id_len;
        write_u16(slot_buf_ + 18, index_[i].payload_len);
        std::memcpy(slot_buf_ + kRecordHeaderSize, index_[i].id, index_[i].id_len);
        if (index_[i].payload_len)
            std::memcpy(slot_buf_ + kRecordHeaderSize + kMaxIdLen, bytes, index_[i].payload_len);
        write_u32(slot_buf_ + 4,
                  crc32(slot_buf_ + 8, kRecordHeaderSize - 8 + kMaxIdLen + index_[i].payload_len));
        if (!storage_.write(next_offset_, slot_buf_, kSlotSize - 1)) {
            const OutboxStatus restored = load_bank(previous_bank);
            generation_ = previous_generation;
            return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
        }
        const uint8_t commit = kCommitMark;
        if (!storage_.write(next_offset_ + kSlotSize - 1, &commit, 1)) {
            const OutboxStatus restored = load_bank(previous_bank);
            generation_ = previous_generation;
            return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
        }
        next_offset_ = saved_next + kSlotSize;
        index_[i].flash_offset = written_at;
    }

    if (!ensure_append_space()) {
        const OutboxStatus restored = load_bank(previous_bank);
        generation_ = previous_generation;
        return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
    }
    std::memset(slot_buf_, 0xFF, sizeof(slot_buf_));
    write_u32(slot_buf_, kStatsMagic);
    write_u32(slot_buf_ + 8, erase_count_);
    write_u32(slot_buf_ + 12, overflow_count_);
    write_u32(slot_buf_ + 16, corrupt_count_);
    write_u32(slot_buf_ + 20, acked_retired_count_);
    write_u32(slot_buf_ + 24, reformat_count_);
    write_u32(slot_buf_ + 28, salvage_dropped_count_);
    write_u32(slot_buf_ + 4, crc32(slot_buf_ + 8, 24));
    if (!storage_.write(next_offset_, slot_buf_, kSlotSize - 1)) {
        const OutboxStatus restored = load_bank(previous_bank);
        generation_ = previous_generation;
        return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
    }
    const uint8_t stats_commit = kCommitMark;
    if (!storage_.write(next_offset_ + kSlotSize - 1, &stats_commit, 1)) {
        const OutboxStatus restored = load_bank(previous_bank);
        generation_ = previous_generation;
        return restored == OutboxStatus::Ok ? OutboxStatus::StorageError : restored;
    }
    next_offset_ += kSlotSize;

    const OutboxStatus header = write_bank_header(dest, next_generation);
    if (header != OutboxStatus::Ok) {
        const OutboxStatus restored = load_bank(previous_bank);
        generation_ = previous_generation;
        return restored == OutboxStatus::Ok ? header : restored;
    }
    generation_ = next_generation;
    return OutboxStatus::Ok;
}

bool Outbox::scan_has_committed_record() const {
    for (size_t bank = 0; bank < 2; ++bank) {
        const size_t start = bank_offset(bank) + kBankHeaderSize;
        const size_t end = bank_offset(bank) + bank_size_;
        for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
            if (!storage_.read(cursor, slot_buf_, kSlotSize))
                return false;
            if (slot_buf_[kSlotSize - 1] != kCommitMark)
                continue;
            if (read_u32(slot_buf_) == kRecordMagic || read_u32(slot_buf_) == kStatsMagic)
                return true;
        }
    }
    return false;
}

uint8_t Outbox::state_rank(DeliveryState state) const { return static_cast<uint8_t>(state); }

void Outbox::apply_salvage_record(const IndexEntry &decoded) {
    const int existing = find_id(decoded.id, decoded.id_len);
    const bool terminal =
        decoded.state == DeliveryState::BackendCommitted || decoded.state == DeliveryState::Retired;
    if (terminal) {
        if (existing >= 0 && decoded.sequence >= index_[existing].sequence)
            index_[existing] = IndexEntry{};
        return;
    }
    if (salvage_has_terminal(decoded.id, decoded.id_len, decoded.sequence))
        return;
    if (existing >= 0) {
        if (decoded.sequence < index_[existing].sequence)
            return;
        if (decoded.sequence == index_[existing].sequence &&
            state_rank(decoded.state) < state_rank(index_[existing].state))
            return;
        index_[existing] = decoded;
        return;
    }
    const int slot = find_free();
    if (slot >= 0)
        index_[slot] = decoded;
}

bool Outbox::salvage_has_terminal(const uint8_t *id, size_t id_len, uint64_t sequence) const {
    for (size_t bank = 0; bank < 2; ++bank) {
        const size_t start = bank_offset(bank) + kBankHeaderSize;
        const size_t end = bank_offset(bank) + bank_size_;
        for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
            if (!storage_.read(cursor, slot_buf_, kSlotSize))
                return false;
            IndexEntry decoded;
            if (!decode_observation(slot_buf_, &decoded))
                continue;
            if (decoded.id_len != id_len || std::memcmp(decoded.id, id, id_len) != 0)
                continue;
            if ((decoded.state == DeliveryState::BackendCommitted ||
                 decoded.state == DeliveryState::Retired) &&
                decoded.sequence >= sequence)
                return true;
        }
    }
    return false;
}

bool Outbox::find_salvage_copy_in_bank(size_t bank, const IndexEntry &entry, size_t *offset) const {
    const size_t start = bank_offset(bank) + kBankHeaderSize;
    const size_t end = bank_offset(bank) + bank_size_;
    for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
        if (!storage_.read(cursor, slot_buf_, kSlotSize))
            return false;
        IndexEntry decoded;
        if (!decode_observation(slot_buf_, &decoded))
            continue;
        if (decoded.sequence != entry.sequence || decoded.state != entry.state ||
            decoded.id_len != entry.id_len || decoded.payload_len != entry.payload_len)
            continue;
        if (std::memcmp(decoded.id, entry.id, entry.id_len) != 0)
            continue;
        if (offset)
            *offset = cursor;
        return true;
    }
    return false;
}

bool Outbox::offset_in_bank(size_t offset, size_t bank) const {
    const size_t start = bank_offset(bank);
    return offset >= start && offset < start + bank_size_;
}

size_t Outbox::count_free_trailing_slots(size_t bank, size_t *first_free_offset) const {
    const size_t start = bank_offset(bank) + kBankHeaderSize;
    const size_t end = bank_offset(bank) + bank_size_;
    size_t last_used_end = start;
    for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
        if (!storage_.read(cursor, slot_buf_, kSlotSize))
            break;
        if (!slot_is_erased(slot_buf_))
            last_used_end = cursor + kSlotSize;
    }
    if (first_free_offset)
        *first_free_offset = last_used_end;
    return (end - last_used_end) / kSlotSize;
}

OutboxStatus Outbox::write_raw_slot(size_t offset, const IndexEntry &entry,
                                    const uint8_t *payload) {
    std::memset(slot_buf_, 0xFF, sizeof(slot_buf_));
    write_u32(slot_buf_, kRecordMagic);
    write_u64(slot_buf_ + 8, entry.sequence);
    slot_buf_[16] = static_cast<uint8_t>(entry.state);
    slot_buf_[17] = entry.id_len;
    write_u16(slot_buf_ + 18, entry.payload_len);
    std::memcpy(slot_buf_ + kRecordHeaderSize, entry.id, entry.id_len);
    if (entry.payload_len)
        std::memcpy(slot_buf_ + kRecordHeaderSize + kMaxIdLen, payload, entry.payload_len);
    write_u32(slot_buf_ + 4,
              crc32(slot_buf_ + 8, kRecordHeaderSize - 8 + kMaxIdLen + entry.payload_len));

    if (!storage_.write(offset, slot_buf_, kSlotSize - 1))
        return OutboxStatus::StorageError;
    const uint8_t commit = kCommitMark;
    if (!storage_.write(offset + kSlotSize - 1, &commit, 1))
        return OutboxStatus::StorageError;
    return OutboxStatus::Ok;
}

void Outbox::drop_unstageable_records(size_t src, size_t available_slots) {
    size_t missing = 0;
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (index_[i].used && !offset_in_bank(index_[i].flash_offset, src))
            ++missing;
    }
    // Never silently drop records: when staging space runs out, keep Pending
    // before BrokerAcked and drop the oldest unstageable entries first.
    while (missing > available_slots) {
        int drop = -1;
        for (size_t i = 0; i < kMaxIndex; ++i) {
            if (!index_[i].used || offset_in_bank(index_[i].flash_offset, src))
                continue;
            if (index_[i].state != DeliveryState::BrokerAcked)
                continue;
            if (drop < 0 || index_[i].sequence < index_[drop].sequence)
                drop = static_cast<int>(i);
        }
        if (drop < 0) {
            for (size_t i = 0; i < kMaxIndex; ++i) {
                if (!index_[i].used || offset_in_bank(index_[i].flash_offset, src))
                    continue;
                if (drop < 0 || index_[i].sequence < index_[drop].sequence)
                    drop = static_cast<int>(i);
            }
        }
        if (drop < 0)
            break;
        index_[drop] = IndexEntry{};
        ++salvage_dropped_count_;
        --missing;
    }
}

OutboxStatus Outbox::stage_missing_to_bank(size_t src, size_t /*dest*/, size_t /*missing_count*/) {
    size_t stage_offset = 0;
    const size_t free_slots = count_free_trailing_slots(src, &stage_offset);
    drop_unstageable_records(src, free_slots);

    // Stage Pending before BrokerAcked so power loss or tight space preserves Pending.
    for (int pass = 0; pass < 2; ++pass) {
        const DeliveryState want = pass == 0 ? DeliveryState::Pending : DeliveryState::BrokerAcked;
        for (size_t i = 0; i < kMaxIndex; ++i) {
            if (!index_[i].used || index_[i].state != want)
                continue;
            if (offset_in_bank(index_[i].flash_offset, src))
                continue;
            if (index_[i].payload_len &&
                !storage_.read(index_[i].flash_offset + kRecordHeaderSize + kMaxIdLen,
                               scratch_payload_, index_[i].payload_len))
                return OutboxStatus::StorageError;
            const uint8_t empty_payload = 0;
            const uint8_t *bytes = index_[i].payload_len ? scratch_payload_ : &empty_payload;
            const OutboxStatus staged = write_raw_slot(stage_offset, index_[i], bytes);
            if (staged != OutboxStatus::Ok)
                return staged;
            index_[i].flash_offset = stage_offset;
            stage_offset += kSlotSize;
        }
    }
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::salvage() {
    ++reformat_count_;
    for (size_t i = 0; i < kMaxIndex; ++i)
        index_[i] = IndexEntry{};
    next_sequence_ = 1;

    for (size_t bank = 0; bank < 2; ++bank) {
        const size_t start = bank_offset(bank) + kBankHeaderSize;
        const size_t end = bank_offset(bank) + bank_size_;
        for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
            if (!storage_.read(cursor, slot_buf_, kSlotSize))
                return OutboxStatus::StorageError;
            IndexEntry decoded;
            if (!decode_observation(slot_buf_, &decoded))
                continue;
            decoded.flash_offset = cursor;
            apply_salvage_record(decoded);
            if (decoded.sequence >= next_sequence_)
                next_sequence_ = decoded.sequence + 1;
        }
    }

    while (broker_acked_count() > config_.acked_history) {
        const int oldest = find_oldest_acked();
        if (oldest < 0)
            break;
        index_[oldest] = IndexEntry{};
        ++acked_retired_count_;
    }

    size_t missing_in[2]{0, 0};
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (!index_[i].used)
            continue;
        for (size_t bank = 0; bank < 2; ++bank) {
            if (!find_salvage_copy_in_bank(bank, index_[i], nullptr))
                ++missing_in[bank];
        }
    }

    size_t src = 0;
    size_t dest = 1;
    if (missing_in[0] == 0 && missing_in[1] == 0) {
        dest = bank_is_blank(0) ? 0 : 1;
        src = 1 - dest;
    } else if (missing_in[1] == 0) {
        src = 1;
        dest = 0;
    } else if (missing_in[0] == 0) {
        src = 0;
        dest = 1;
    } else {
        const size_t free0 = count_free_trailing_slots(0, nullptr);
        const size_t free1 = count_free_trailing_slots(1, nullptr);
        const bool fits0 = free0 >= missing_in[0];
        const bool fits1 = free1 >= missing_in[1];
        if (fits1 && !fits0) {
            src = 1;
        } else if (fits0 && !fits1) {
            src = 0;
        } else if (free1 >= free0) {
            src = 1;
        } else {
            src = 0;
        }
        dest = 1 - src;
    }

    // Point every record that already exists in src to its src copy.
    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (!index_[i].used)
            continue;
        size_t copy_offset = 0;
        if (find_salvage_copy_in_bank(src, index_[i], &copy_offset))
            index_[i].flash_offset = copy_offset;
    }

    // If live records are split across both banks, stage missing records into
    // free trailing slots of src (data first, commit mark last) before erasing dest.
    if (missing_in[src] > 0) {
        const OutboxStatus staged = stage_missing_to_bank(src, dest, missing_in[src]);
        if (staged != OutboxStatus::Ok)
            return staged;
    }

    const OutboxStatus erased = erase_bank(dest);
    if (erased != OutboxStatus::Ok)
        return erased;
    active_bank_ = dest;
    next_offset_ = bank_offset(dest) + kBankHeaderSize;

    for (size_t i = 0; i < kMaxIndex; ++i) {
        if (!index_[i].used)
            continue;
        if (index_[i].payload_len &&
            !storage_.read(index_[i].flash_offset + kRecordHeaderSize + kMaxIdLen, scratch_payload_,
                           index_[i].payload_len))
            return OutboxStatus::StorageError;
        const uint8_t empty_payload = 0;
        const uint8_t *bytes = index_[i].payload_len ? scratch_payload_ : &empty_payload;
        const OutboxStatus appended = append_record(index_[i], bytes);
        if (appended != OutboxStatus::Ok)
            return appended;
        index_[i].flash_offset = next_offset_ - kSlotSize;
    }

    const OutboxStatus stats = append_stats();
    if (stats != OutboxStatus::Ok)
        return stats;
    const uint32_t next_generation = generation_ == 0 ? 1 : generation_ + 1;
    const OutboxStatus header = write_bank_header(dest, next_generation);
    if (header != OutboxStatus::Ok)
        return header;
    generation_ = next_generation;
    return load_bank(dest);
}

OutboxStatus Outbox::recover() {
    uint32_t gen0 = 0;
    uint32_t gen1 = 0;
    const bool valid0 = read_bank_header(0, &gen0);
    const bool valid1 = read_bank_header(1, &gen1);

    if (!valid0 && !valid1) {
        if (!scan_has_committed_record()) {
            ++reformat_count_;
            const OutboxStatus formatted = format_bank(0, 1);
            if (formatted != OutboxStatus::Ok)
                return formatted;
            generation_ = 1;
            const OutboxStatus loaded = load_bank(0);
            if (loaded != OutboxStatus::Ok)
                return loaded;
            return append_stats();
        }
        return salvage();
    }

    size_t chosen = 0;
    if (valid0 && valid1)
        chosen = gen1 > gen0 ? 1 : 0;
    else if (valid1)
        chosen = 1;
    generation_ = chosen == 0 ? gen0 : gen1;
    const uint32_t generation_floor =
        generation_ > 1 ? (generation_ - 1) * static_cast<uint32_t>(sectors_per_bank()) : 0;
    const OutboxStatus loaded = load_bank(chosen);
    if (loaded != OutboxStatus::Ok)
        return loaded;
    if (erase_count_ < generation_floor)
        erase_count_ = generation_floor;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::open() {
    opened_ = false;
    overflow_count_ = 0;
    erase_count_ = 0;
    corrupt_count_ = 0;
    acked_retired_count_ = 0;
    reformat_count_ = 0;
    salvage_dropped_count_ = 0;
    if (storage_.sector_size() == 0 || storage_.size() < storage_.sector_size() * 2)
        return OutboxStatus::InvalidArgument;
    if (storage_.size() % storage_.sector_size() != 0)
        return OutboxStatus::InvalidArgument;

    bank_size_ = storage_.size() / 2;
    bank_size_ -= bank_size_ % storage_.sector_size();
    if (slots_per_bank() < max_live() + 8)
        return OutboxStatus::InvalidArgument;

    const OutboxStatus recovered = recover();
    if (recovered != OutboxStatus::Ok)
        return recovered;
    opened_ = true;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::retire_oldest_acked() {
    const int oldest = find_oldest_acked();
    if (oldest < 0)
        return OutboxStatus::Ok;
    if (index_[oldest].payload_len &&
        !storage_.read(index_[oldest].flash_offset + kRecordHeaderSize + kMaxIdLen,
                       scratch_payload_, index_[oldest].payload_len))
        return OutboxStatus::StorageError;
    IndexEntry retired = index_[oldest];
    retired.state = DeliveryState::Retired;
    const uint8_t empty_payload = 0;
    const uint8_t *bytes = retired.payload_len ? scratch_payload_ : &empty_payload;
    const OutboxStatus appended = append_record(retired, bytes);
    if (appended != OutboxStatus::Ok)
        return appended;
    index_[oldest] = IndexEntry{};
    ++acked_retired_count_;
    return append_stats();
}

OutboxStatus Outbox::enqueue(const uint8_t *id, size_t id_len, const uint8_t *payload,
                             size_t payload_len) {
    if (!opened_)
        return OutboxStatus::InvalidArgument;
    if (!valid_id(id, id_len) || (payload_len && !payload) || payload_len > kMaxPayloadLen)
        return OutboxStatus::InvalidArgument;

    const int existing = find_id(id, id_len);
    if (existing >= 0) {
        if (index_[existing].payload_len &&
            !storage_.read(index_[existing].flash_offset + kRecordHeaderSize + kMaxIdLen,
                           scratch_payload_, index_[existing].payload_len))
            return OutboxStatus::StorageError;
        if (index_[existing].payload_len == payload_len &&
            (payload_len == 0 || std::memcmp(scratch_payload_, payload, payload_len) == 0))
            return OutboxStatus::Ok;
        return OutboxStatus::Conflict;
    }

    if (pending_count() >= config_.capacity) {
        ++overflow_count_;
        overflow_dirty_ = true;
        return OutboxStatus::Overflow;
    }

    const int slot = find_free();
    if (slot < 0) {
        ++overflow_count_;
        overflow_dirty_ = true;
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
    for (size_t i = 0; i < kMaxIndex; ++i) {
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

    if (index_[existing].payload_len &&
        !storage_.read(index_[existing].flash_offset + kRecordHeaderSize + kMaxIdLen,
                       scratch_payload_, index_[existing].payload_len))
        return OutboxStatus::StorageError;

    IndexEntry updated = index_[existing];
    updated.state = DeliveryState::BrokerAcked;
    const uint8_t empty_payload = 0;
    const uint8_t *bytes = updated.payload_len ? scratch_payload_ : &empty_payload;
    const OutboxStatus appended = append_record(updated, bytes);
    if (appended != OutboxStatus::Ok)
        return appended;
    updated.flash_offset = next_offset_ - kSlotSize;
    index_[existing] = updated;

    while (broker_acked_count() > config_.acked_history) {
        const OutboxStatus retired = retire_oldest_acked();
        if (retired != OutboxStatus::Ok)
            return retired;
    }
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::mark_backend_committed(const uint8_t *id, size_t id_len) {
    if (!opened_ || !valid_id(id, id_len))
        return OutboxStatus::InvalidArgument;
    const int existing = find_id(id, id_len);
    if (existing < 0)
        return OutboxStatus::NotFound;
    if (index_[existing].state != DeliveryState::BrokerAcked)
        return OutboxStatus::InvalidArgument;

    if (index_[existing].payload_len &&
        !storage_.read(index_[existing].flash_offset + kRecordHeaderSize + kMaxIdLen,
                       scratch_payload_, index_[existing].payload_len))
        return OutboxStatus::StorageError;

    IndexEntry committed = index_[existing];
    committed.state = DeliveryState::BackendCommitted;
    const uint8_t empty_payload = 0;
    const uint8_t *bytes = committed.payload_len ? scratch_payload_ : &empty_payload;
    const OutboxStatus appended = append_record(committed, bytes);
    if (appended != OutboxStatus::Ok)
        return appended;
    index_[existing] = IndexEntry{};
    return OutboxStatus::Ok;
}

} // namespace kumi
