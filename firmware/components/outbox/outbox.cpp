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

void encode_bank_header(uint8_t *header, uint32_t generation) {
    std::memset(header, 0, kBankHeaderSize);
    write_u32(header, kBankMagic);
    write_u32(header + 4, generation);
    write_u32(header + 8, crc32(header + 4, 4));
    header[12] = kCommitMark;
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

bool Outbox::region_is_blank(size_t start, size_t end, bool *blank) const {
    uint8_t buf[64];
    *blank = false;
    for (size_t offset = start; offset < end; offset += sizeof(buf)) {
        const size_t chunk = (end - offset) < sizeof(buf) ? (end - offset) : sizeof(buf);
        if (!storage_.read(offset, buf, chunk))
            return false;
        for (size_t i = 0; i < chunk; ++i) {
            if (buf[i] != 0xFF)
                return true;
        }
    }
    *blank = true;
    return true;
}

OutboxStatus Outbox::erase_bank(size_t bank) {
    const size_t start = bank_offset(bank);
    bool blank = false;
    if (!region_is_blank(start, start + bank_size_, &blank))
        return OutboxStatus::StorageError;
    if (blank)
        return OutboxStatus::Ok;
    const size_t sectors = sectors_per_bank();
    if (erase_count_ + sectors > config_.max_erases)
        return OutboxStatus::WearLimit;
    const size_t first = start / storage_.sector_size();
    for (size_t i = 0; i < sectors; ++i) {
        if (!storage_.erase_sector(first + i))
            return OutboxStatus::StorageError;
        ++erase_count_;
    }
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::write_bank_header(size_t bank, uint32_t generation) {
    uint8_t header[kBankHeaderSize];
    encode_bank_header(header, generation);
    if (!storage_.write(bank_offset(bank), header, kBankHeaderSize))
        return OutboxStatus::StorageError;
    return OutboxStatus::Ok;
}

Outbox::HeaderState Outbox::read_bank_header(size_t bank, uint32_t *generation) const {
    uint8_t header[kBankHeaderSize]{};
    if (!storage_.read(bank_offset(bank), header, kBankHeaderSize))
        return HeaderState::Unreadable;
    if (read_u32(header) != kBankMagic || header[12] != kCommitMark ||
        read_u32(header + 8) != crc32(header + 4, 4))
        return HeaderState::Invalid;
    *generation = read_u32(header + 4);
    return HeaderState::Valid;
}

// Only a blank partition may be formatted. The one exception is a first header that lost
// power while it was written: no record can exist before that header is complete.
OutboxStatus Outbox::format_blank_partition() {
    uint8_t expected[kBankHeaderSize];
    uint8_t found[kBankHeaderSize]{};
    bool blank = false;
    encode_bank_header(expected, 1);
    if (!storage_.read(0, found, kBankHeaderSize) ||
        !region_is_blank(kBankHeaderSize, storage_.size(), &blank))
        return OutboxStatus::StorageError;
    for (size_t i = 0; i < kBankHeaderSize; ++i) {
        // Programming only clears bits, so a torn header still has every bit of the full one.
        if ((found[i] & expected[i]) != expected[i])
            blank = false;
    }
    if (!blank)
        return OutboxStatus::Corrupt;

    ++reformat_count_;
    OutboxStatus status = erase_bank(0);
    if (status == OutboxStatus::Ok)
        status = write_bank_header(0, 1);
    if (status == OutboxStatus::Ok)
        status = load_bank(0);
    if (status != OutboxStatus::Ok)
        return status;
    generation_ = 1;
    return append_stats();
}

bool Outbox::ensure_append_space() const {
    return next_offset_ + kSlotSize <= bank_offset(active_bank_) + bank_size_;
}

// Moves next_offset_ to an erased slot. A failed write can leave a slot partly written, and
// load_bank() stops at an erased slot, so neither reuse nor a blind skip would be safe.
OutboxStatus Outbox::reserve_slot() {
    for (int attempt = 0; attempt < 2; ++attempt) {
        for (; ensure_append_space(); next_offset_ += kSlotSize) {
            if (!storage_.read(next_offset_, slot_buf_, kSlotSize))
                return OutboxStatus::StorageError;
            if (slot_is_erased(slot_buf_))
                return OutboxStatus::Ok;
        }
        if (attempt == 0) {
            const OutboxStatus compacted = compact();
            if (compacted != OutboxStatus::Ok)
                return compacted;
        }
    }
    return OutboxStatus::StorageError;
}

// Writes slot_buf_ to an erased slot, commit mark last.
OutboxStatus Outbox::write_slot(size_t offset) {
    const uint8_t commit = kCommitMark;
    if (!storage_.write(offset, slot_buf_, kSlotSize - 1) ||
        !storage_.write(offset + kSlotSize - 1, &commit, 1))
        return OutboxStatus::StorageError;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::append_record(IndexEntry &entry, const uint8_t *payload) {
    // First the counter: the index does not know the new record until this call returns.
    if (overflow_dirty_) {
        const OutboxStatus persisted = append_stats();
        if (persisted != OutboxStatus::Ok)
            return persisted;
    }
    const OutboxStatus reserved = reserve_slot();
    if (reserved != OutboxStatus::Ok)
        return reserved;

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

    const OutboxStatus written = write_slot(next_offset_);
    if (written != OutboxStatus::Ok)
        return written;
    entry.flash_offset = next_offset_;
    next_offset_ += kSlotSize;
    return OutboxStatus::Ok;
}

OutboxStatus Outbox::write_stats(size_t offset) {
    std::memset(slot_buf_, 0xFF, sizeof(slot_buf_));
    write_u32(slot_buf_, kStatsMagic);
    write_u32(slot_buf_ + 8, erase_count_);
    write_u32(slot_buf_ + 12, overflow_count_);
    write_u32(slot_buf_ + 16, corrupt_count_);
    write_u32(slot_buf_ + 20, acked_retired_count_);
    write_u32(slot_buf_ + 24, reformat_count_);
    write_u32(slot_buf_ + 28, salvage_dropped_count_);
    write_u32(slot_buf_ + 4, crc32(slot_buf_ + 8, 24));
    return write_slot(offset);
}

OutboxStatus Outbox::append_stats() {
    OutboxStatus status = reserve_slot();
    if (status == OutboxStatus::Ok)
        status = write_stats(next_offset_);
    if (status != OutboxStatus::Ok)
        return status;
    next_offset_ += kSlotSize;
    overflow_dirty_ = false;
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

// Copies one record without changing its bytes.
OutboxStatus Outbox::copy_record(const IndexEntry &entry, size_t offset) {
    if (!storage_.read(entry.flash_offset, slot_buf_, kSlotSize))
        return OutboxStatus::StorageError;
    IndexEntry stored;
    if (!decode_observation(slot_buf_, &stored) || !same_record(stored, entry))
        return OutboxStatus::Corrupt;
    return write_slot(offset);
}

OutboxStatus Outbox::compact() { return move_live_records(1 - active_bank_, generation_ + 1); }

// Writes every indexed record to dest and makes it the active bank. Until the header of dest
// is valid, the index and the active bank stay as they are, so a failure loses nothing.
OutboxStatus Outbox::move_live_records(size_t dest, uint32_t generation) {
    if (occupied_count() >= slots_per_bank())
        return OutboxStatus::Corrupt;
    OutboxStatus status = erase_bank(dest);
    if (status != OutboxStatus::Ok)
        return status;

    const size_t first = bank_offset(dest) + kBankHeaderSize;
    size_t offset = first;
    for (const IndexEntry &entry : index_) {
        if (!entry.used)
            continue;
        status = copy_record(entry, offset);
        if (status != OutboxStatus::Ok)
            return status;
        offset += kSlotSize;
    }
    status = write_stats(offset);
    if (status != OutboxStatus::Ok)
        return status;
    offset += kSlotSize;

    if (write_bank_header(dest, generation) != OutboxStatus::Ok) {
        // The header may be complete although the write failed. A reboot would then use dest,
        // so new records must not go to the old bank.
        uint32_t stored = 0;
        const HeaderState header = read_bank_header(dest, &stored);
        if (header == HeaderState::Unreadable)
            opened_ = false; // open() decides
        if (header != HeaderState::Valid)
            return OutboxStatus::StorageError;
    }

    active_bank_ = dest;
    generation_ = generation;
    next_offset_ = offset;
    overflow_dirty_ = false;
    offset = first;
    for (IndexEntry &entry : index_) {
        if (!entry.used)
            continue;
        entry.flash_offset = offset;
        offset += kSlotSize;
    }
    return OutboxStatus::Ok;
}

bool Outbox::scan_has_committed_record(bool *found) const {
    *found = false;
    for (size_t bank = 0; bank < 2; ++bank) {
        const size_t start = bank_offset(bank) + kBankHeaderSize;
        const size_t end = bank_offset(bank) + bank_size_;
        for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
            if (!storage_.read(cursor, slot_buf_, kSlotSize))
                return false;
            if (slot_buf_[kSlotSize - 1] != kCommitMark)
                continue;
            if (read_u32(slot_buf_) == kRecordMagic || read_u32(slot_buf_) == kStatsMagic) {
                *found = true;
                return true;
            }
        }
    }
    return true;
}

uint8_t Outbox::state_rank(DeliveryState state) const { return static_cast<uint8_t>(state); }

OutboxStatus Outbox::apply_salvage_record(const IndexEntry &decoded) {
    const int existing = find_id(decoded.id, decoded.id_len);
    const bool terminal =
        decoded.state == DeliveryState::BackendCommitted || decoded.state == DeliveryState::Retired;
    if (terminal) {
        if (existing >= 0 && decoded.sequence >= index_[existing].sequence)
            index_[existing] = IndexEntry{};
        return OutboxStatus::Ok;
    }
    bool ended = false;
    if (!salvage_has_terminal(decoded.id, decoded.id_len, decoded.sequence, &ended))
        return OutboxStatus::StorageError;
    if (ended)
        return OutboxStatus::Ok;
    if (existing >= 0) {
        if (decoded.sequence < index_[existing].sequence)
            return OutboxStatus::Ok;
        if (decoded.sequence == index_[existing].sequence &&
            state_rank(decoded.state) < state_rank(index_[existing].state))
            return OutboxStatus::Ok;
        index_[existing] = decoded;
        return OutboxStatus::Ok;
    }
    const int slot = find_free();
    if (slot >= 0)
        index_[slot] = decoded;
    return OutboxStatus::Ok;
}

bool Outbox::salvage_has_terminal(const uint8_t *id, size_t id_len, uint64_t sequence,
                                  bool *found) const {
    *found = false;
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
                decoded.sequence >= sequence) {
                *found = true;
                return true;
            }
        }
    }
    return true;
}

bool Outbox::same_record(const IndexEntry &a, const IndexEntry &b) const {
    return a.sequence == b.sequence && a.state == b.state && a.payload_len == b.payload_len &&
           ids_equal(a.id, a.id_len, b.id, b.id_len);
}

// Sets *offset to 0 when the bank has no copy.
bool Outbox::find_salvage_copy_in_bank(size_t bank, const IndexEntry &entry, size_t *offset) const {
    const size_t start = bank_offset(bank) + kBankHeaderSize;
    const size_t end = bank_offset(bank) + bank_size_;
    *offset = 0;
    for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
        if (!storage_.read(cursor, slot_buf_, kSlotSize))
            return false;
        IndexEntry decoded;
        if (decode_observation(slot_buf_, &decoded) && same_record(decoded, entry)) {
            *offset = cursor;
            return true;
        }
    }
    return true;
}

bool Outbox::offset_in_bank(size_t offset, size_t bank) const {
    const size_t start = bank_offset(bank);
    return offset >= start && offset < start + bank_size_;
}

bool Outbox::find_free_trailing_slots(size_t bank, size_t *count, size_t *first_offset) const {
    const size_t start = bank_offset(bank) + kBankHeaderSize;
    const size_t end = bank_offset(bank) + bank_size_;
    size_t last_used_end = start;
    for (size_t cursor = start; cursor + kSlotSize <= end; cursor += kSlotSize) {
        if (!storage_.read(cursor, slot_buf_, kSlotSize))
            return false;
        if (!slot_is_erased(slot_buf_))
            last_used_end = cursor + kSlotSize;
    }
    *first_offset = last_used_end;
    *count = (end - last_used_end) / kSlotSize;
    return true;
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

OutboxStatus Outbox::stage_missing_to_bank(size_t src) {
    size_t stage_offset = 0;
    size_t free_slots = 0;
    if (!find_free_trailing_slots(src, &free_slots, &stage_offset))
        return OutboxStatus::StorageError;
    drop_unstageable_records(src, free_slots);

    // Stage Pending before BrokerAcked so power loss or tight space preserves Pending.
    for (int pass = 0; pass < 2; ++pass) {
        const DeliveryState want = pass == 0 ? DeliveryState::Pending : DeliveryState::BrokerAcked;
        for (IndexEntry &entry : index_) {
            if (!entry.used || entry.state != want || offset_in_bank(entry.flash_offset, src))
                continue;
            const OutboxStatus staged = copy_record(entry, stage_offset);
            if (staged != OutboxStatus::Ok)
                return staged;
            entry.flash_offset = stage_offset;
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
            const OutboxStatus applied = apply_salvage_record(decoded);
            if (applied != OutboxStatus::Ok)
                return applied;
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
            size_t copy_offset = 0;
            if (!find_salvage_copy_in_bank(bank, index_[i], &copy_offset))
                return OutboxStatus::StorageError;
            if (copy_offset == 0)
                ++missing_in[bank];
        }
    }

    size_t src = 0;
    size_t dest = 1;
    if (missing_in[0] == 0 && missing_in[1] == 0) {
        bool blank = false;
        if (!region_is_blank(0, bank_size_, &blank))
            return OutboxStatus::StorageError;
        dest = blank ? 0 : 1;
        src = 1 - dest;
    } else if (missing_in[1] == 0) {
        src = 1;
        dest = 0;
    } else if (missing_in[0] == 0) {
        src = 0;
        dest = 1;
    } else {
        size_t free0 = 0;
        size_t free1 = 0;
        size_t first_offset = 0;
        if (!find_free_trailing_slots(0, &free0, &first_offset) ||
            !find_free_trailing_slots(1, &free1, &first_offset))
            return OutboxStatus::StorageError;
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
        if (!find_salvage_copy_in_bank(src, index_[i], &copy_offset))
            return OutboxStatus::StorageError;
        if (copy_offset != 0)
            index_[i].flash_offset = copy_offset;
    }

    // If live records are split across both banks, stage missing records into
    // free trailing slots of src (data first, commit mark last) before erasing dest.
    if (missing_in[src] > 0) {
        const OutboxStatus staged = stage_missing_to_bank(src);
        if (staged != OutboxStatus::Ok)
            return staged;
    }

    return move_live_records(dest, generation_ + 1);
}

OutboxStatus Outbox::recover() {
    uint32_t gen0 = 0;
    uint32_t gen1 = 0;
    const HeaderState header0 = read_bank_header(0, &gen0);
    const HeaderState header1 = read_bank_header(1, &gen1);
    if (header0 == HeaderState::Unreadable || header1 == HeaderState::Unreadable)
        return OutboxStatus::StorageError;
    const bool valid0 = header0 == HeaderState::Valid;
    const bool valid1 = header1 == HeaderState::Valid;

    if (!valid0 && !valid1) {
        bool has_record = false;
        if (!scan_has_committed_record(&has_record))
            return OutboxStatus::StorageError;
        return has_record ? salvage() : format_blank_partition();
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
    generation_ = 0;
    overflow_dirty_ = false;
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
    // A failed write may still have reached the flash. Never use its sequence again.
    ++next_sequence_;
    if (appended != OutboxStatus::Ok)
        return appended;

    index_[slot] = entry;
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
