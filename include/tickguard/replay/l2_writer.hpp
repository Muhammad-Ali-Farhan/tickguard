// Byte-exact in-memory encoder for the L2 recording and checkpoint formats.
// Field order, CRC coverage, and checkpoint semantics match the Market Systems
// Workstation Python recorder, so recordings from either writer replay identically.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "tickguard/book/l2_types.hpp"
#include "tickguard/replay/l2_format.hpp"

namespace tg::l2::binary {

class RecordingEncoder {
public:
    RecordingEncoder(std::string_view symbol, std::uint64_t created_unix_ns) {
        if (symbol.empty() || symbol.size() >= sizeof(FileHeader::symbol)) {
            throw std::invalid_argument("Symbol must be 1-15 characters.");
        }
        if (created_unix_ns == 0) {
            throw std::invalid_argument("created_unix_ns must be positive.");
        }
        created_unix_ns_ = created_unix_ns;

        FileHeader header{};
        std::memcpy(header.magic, Magic.data(), Magic.size());
        header.version = Version;
        header.header_size = sizeof(FileHeader);
        header.event_header_size = sizeof(EventHeader);
        header.level_size = sizeof(LevelRecord);
        header.price_scale = static_cast<std::uint64_t>(PriceScale);
        header.quantity_scale = QuantityScale;
        header.created_unix_ns = created_unix_ns;
        std::memcpy(header.symbol, symbol.data(), symbol.size());
        append_pod(events_, header);

        CheckpointHeader checkpoint_header{};
        std::memcpy(checkpoint_header.magic, CheckpointMagic.data(), CheckpointMagic.size());
        checkpoint_header.version = Version;
        checkpoint_header.header_size = sizeof(CheckpointHeader);
        checkpoint_header.record_size = sizeof(CheckpointRecord);
        checkpoint_header.flags = 0;
        checkpoint_header.created_unix_ns = created_unix_ns;
        append_pod(checkpoints_, checkpoint_header);
    }

    void snapshot(const Snapshot& snapshot) {
        EventHeader header{};
        header.type = static_cast<std::uint32_t>(EventType::snapshot);
        header.receipt_timestamp_ns = snapshot.receipt_timestamp_ns;
        header.first_id = snapshot.last_update_id;
        header.final_id = snapshot.last_update_id;
        append_event(header, snapshot.bids, snapshot.asks);
    }

    void depth(const DepthUpdate& update) {
        EventHeader header{};
        header.type = static_cast<std::uint32_t>(EventType::depth);
        header.receipt_timestamp_ns = update.receipt_timestamp_ns;
        header.exchange_time_ms = update.event_time_ms;
        header.first_id = update.first_update_id;
        header.final_id = update.final_update_id;
        append_event(header, update.bids, update.asks);
    }

    void trade(const Trade& trade) {
        EventHeader header{};
        header.type = static_cast<std::uint32_t>(EventType::trade);
        header.flags = trade.buyer_is_maker ? TradeBuyerIsMaker : 0U;
        header.receipt_timestamp_ns = trade.receipt_timestamp_ns;
        header.exchange_time_ms = trade.event_time_ms;
        header.first_id = trade.aggregate_trade_id;
        header.trade_price = trade.price;
        header.trade_quantity = trade.quantity;
        append_event(header, {}, {});
    }

    void boundary(BoundaryReason reason, std::uint64_t receipt_timestamp_ns) {
        EventHeader header{};
        header.type = static_cast<std::uint32_t>(EventType::boundary);
        header.flags = static_cast<std::uint32_t>(reason);
        header.receipt_timestamp_ns = receipt_timestamp_ns;
        append_event(header, {}, {});
    }

    // Record the book state reached after the events written so far.
    void checkpoint(std::uint64_t update_id, std::uint64_t state_hash) {
        if (event_count_ == 0 || event_count_ <= last_checkpoint_index_) {
            throw std::logic_error("Checkpoint indices must be positive and strictly increasing.");
        }
        append_pod(checkpoints_, CheckpointRecord{event_count_, update_id, state_hash});
        last_checkpoint_index_ = event_count_;
    }

    [[nodiscard]] std::uint64_t event_count() const noexcept { return event_count_; }
    [[nodiscard]] std::uint64_t last_checkpoint_index() const noexcept { return last_checkpoint_index_; }
    [[nodiscard]] std::uint64_t created_unix_ns() const noexcept { return created_unix_ns_; }
    [[nodiscard]] const std::vector<std::byte>& events() const noexcept { return events_; }
    [[nodiscard]] const std::vector<std::byte>& checkpoints() const noexcept { return checkpoints_; }

private:
    std::vector<std::byte> events_;
    std::vector<std::byte> checkpoints_;
    std::vector<std::byte> payload_;
    std::uint64_t event_count_{0};
    std::uint64_t last_checkpoint_index_{0};
    std::uint64_t created_unix_ns_{0};

    template <typename T>
    static void append_pod(std::vector<std::byte>& output, const T& value) {
        const auto offset = output.size();
        output.resize(offset + sizeof(T));
        std::memcpy(output.data() + offset, &value, sizeof(T));
    }

    void append_event(EventHeader header, std::span<const Level> bids, std::span<const Level> asks) {
        if (header.receipt_timestamp_ns == 0) {
            throw std::invalid_argument("Event receipt timestamp must be positive.");
        }
        if (bids.size() > MaximumLevelsPerSide || asks.size() > MaximumLevelsPerSide) {
            throw std::invalid_argument("L2 event contains too many levels.");
        }
        payload_.clear();
        for (const auto& level : bids) {
            append_pod(payload_, LevelRecord{level.price, level.quantity});
        }
        for (const auto& level : asks) {
            append_pod(payload_, LevelRecord{level.price, level.quantity});
        }
        header.bid_count = static_cast<std::uint32_t>(bids.size());
        header.ask_count = static_cast<std::uint32_t>(asks.size());
        header.payload_crc32 = crc32(payload_);
        header.record_size = static_cast<std::uint32_t>(sizeof(EventHeader) + payload_.size());
        append_pod(events_, header);
        events_.insert(events_.end(), payload_.begin(), payload_.end());
        ++event_count_;
    }
};

}  // namespace tg::l2::binary
