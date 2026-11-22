// Recording and checkpoint readers.
// The whole recording is validated once (structure, CRC32, per-event semantics)
// before decoding; EventCursor then decodes into caller-owned, reused buffers so
// steady-state replay performs no heap allocation per event.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "tickguard/book/l2_types.hpp"
#include "tickguard/replay/l2_format.hpp"

namespace tg::l2::binary {

inline std::vector<std::byte> read_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        throw std::runtime_error("Cannot open " + path);
    }
    const auto size = static_cast<std::size_t>(stream.tellg());
    std::vector<std::byte> bytes(size);
    stream.seekg(0);
    if (size != 0 && !stream.read(reinterpret_cast<char*>(bytes.data()),
                                  static_cast<std::streamsize>(size))) {
        throw std::runtime_error("Cannot read " + path);
    }
    return bytes;
}

inline void write_file(const std::string& path, std::span<const std::byte> bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream || !stream.write(reinterpret_cast<const char*>(bytes.data()),
                                 static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("Cannot write " + path);
    }
}

// One decoded event. Only the member matching `type` is meaningful; the level
// vectors keep their capacity between events.
struct Event {
    EventType type{EventType::boundary};
    std::uint64_t receipt_timestamp_ns{0};
    Snapshot snapshot;
    DepthUpdate depth;
    Trade trade;
    BoundaryReason boundary_reason{BoundaryReason::connection_start};
};

namespace detail {

inline void decode_levels(const std::byte* source, std::uint32_t count, std::vector<Level>& output) {
    output.resize(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        LevelRecord record{};
        std::memcpy(&record, source + index * sizeof(LevelRecord), sizeof(record));
        output[index] = Level{record.price, record.quantity};
    }
}

}  // namespace detail

// Decode the event starting at `offset` of an already validated recording into
// `event`, reusing its buffers. Returns the offset of the following event.
inline std::size_t decode_event(std::span<const std::byte> recording, std::size_t offset, Event& event) {
    EventHeader header{};
    std::memcpy(&header, recording.data() + offset, sizeof(header));
    const auto* levels = recording.data() + offset + sizeof(EventHeader);

    event.type = static_cast<EventType>(header.type);
    event.receipt_timestamp_ns = header.receipt_timestamp_ns;
    switch (event.type) {
    case EventType::snapshot:
        event.snapshot.receipt_timestamp_ns = header.receipt_timestamp_ns;
        event.snapshot.last_update_id = header.final_id;
        detail::decode_levels(levels, header.bid_count, event.snapshot.bids);
        detail::decode_levels(levels + header.bid_count * sizeof(LevelRecord), header.ask_count,
                              event.snapshot.asks);
        break;
    case EventType::depth:
        event.depth.receipt_timestamp_ns = header.receipt_timestamp_ns;
        event.depth.event_time_ms = header.exchange_time_ms;
        event.depth.first_update_id = header.first_id;
        event.depth.final_update_id = header.final_id;
        detail::decode_levels(levels, header.bid_count, event.depth.bids);
        detail::decode_levels(levels + header.bid_count * sizeof(LevelRecord), header.ask_count,
                              event.depth.asks);
        break;
    case EventType::trade:
        event.trade.receipt_timestamp_ns = header.receipt_timestamp_ns;
        event.trade.event_time_ms = header.exchange_time_ms;
        event.trade.aggregate_trade_id = header.first_id;
        event.trade.price = header.trade_price;
        event.trade.quantity = header.trade_quantity;
        event.trade.buyer_is_maker = (header.flags & TradeBuyerIsMaker) != 0;
        break;
    case EventType::boundary:
        event.boundary_reason = static_cast<BoundaryReason>(header.flags);
        break;
    }
    return offset + header.record_size;
}

// Byte offset of every event in an already validated recording.
inline std::vector<std::uint64_t> event_offsets(std::span<const std::byte> recording) {
    std::vector<std::uint64_t> offsets;
    std::size_t offset = sizeof(FileHeader);
    while (offset < recording.size()) {
        offsets.push_back(offset);
        EventHeader header{};
        std::memcpy(&header, recording.data() + offset, sizeof(header));
        offset += header.record_size;
    }
    return offsets;
}

class EventCursor {
public:
    explicit EventCursor(std::span<const std::byte> recording) : bytes_(recording) {
        if (!validate_buffer(bytes_)) {
            throw std::runtime_error("Recording failed validation (layout, CRC32, or event semantics).");
        }
        std::memcpy(&header_, bytes_.data(), sizeof(header_));
        offset_ = sizeof(FileHeader);
    }

    [[nodiscard]] const FileHeader& header() const noexcept { return header_; }
    [[nodiscard]] std::uint64_t consumed() const noexcept { return consumed_; }
    [[nodiscard]] std::size_t offset() const noexcept { return offset_; }

    // Decode the next event into `event`. Returns false at end of recording.
    bool next(Event& event) {
        if (offset_ >= bytes_.size()) {
            return false;
        }
        offset_ = decode_event(bytes_, offset_, event);
        ++consumed_;
        return true;
    }

private:
    std::span<const std::byte> bytes_;
    FileHeader header_{};
    std::size_t offset_{0};
    std::uint64_t consumed_{0};
};

// Parse and validate a checkpoint companion file belonging to the given recording.
inline std::vector<CheckpointRecord> parse_checkpoints(std::span<const std::byte> bytes,
                                                       std::uint64_t expected_created_unix_ns) {
    if (bytes.size() < sizeof(CheckpointHeader)) {
        throw std::runtime_error("Checkpoint file has a truncated header.");
    }
    CheckpointHeader header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (std::memcmp(header.magic, CheckpointMagic.data(), CheckpointMagic.size()) != 0 ||
        header.version != Version || header.header_size != sizeof(CheckpointHeader) ||
        header.record_size != sizeof(CheckpointRecord) || header.flags != 0) {
        throw std::runtime_error("Invalid checkpoint file header.");
    }
    if (header.created_unix_ns != expected_created_unix_ns) {
        throw std::runtime_error("Checkpoint file belongs to another recording.");
    }
    const auto payload = bytes.subspan(sizeof(CheckpointHeader));
    if (payload.size() % sizeof(CheckpointRecord) != 0) {
        throw std::runtime_error("Checkpoint file ends with a partial record.");
    }
    std::vector<CheckpointRecord> records(payload.size() / sizeof(CheckpointRecord));
    for (std::size_t index = 0; index < records.size(); ++index) {
        std::memcpy(&records[index], payload.data() + index * sizeof(CheckpointRecord),
                    sizeof(CheckpointRecord));
        if (index > 0 && records[index].event_index <= records[index - 1].event_index) {
            throw std::runtime_error("Checkpoint indices are not strictly increasing.");
        }
    }
    return records;
}

}  // namespace tg::l2::binary
