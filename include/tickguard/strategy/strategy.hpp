// The strategy: rebuilds the book, computes features, and asks the fixed-point
// model for a direction under a deadline. The deadline is checked before each
// layer; if the budget is already spent, a cheap deterministic rule (microprice
// offset) decides instead, so a decision is never late because of the model.
// "Let the model be wrong, never late": correctness and safety stay in the
// separate risk gate, not here.

#pragma once

#include <cstdint>
#include <cstdlib>

#include "tickguard/book/l2_types.hpp"
#include "tickguard/model/features.hpp"
#include "tickguard/model/mlp.hpp"
#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/replay/replayer.hpp"
#include "tickguard/risk/risk_engine.hpp"
#include "tickguard/time/clock.hpp"

namespace tg::strategy {

enum class DecisionSource : std::uint8_t {
    model = 0,                   // full model ran within budget
    fallback_before_layer1 = 1,  // budget already spent before inference started
    fallback_before_layer2 = 2,  // budget ran out between the two layers
};

struct Config {
    std::uint64_t lot{l2::QuantityScale / 100};  // 0.01 BTC per unit of target position
    std::int32_t fallback_threshold{0};          // |microprice offset| (1/100 tick) the fallback needs
};

struct Stats {
    std::uint64_t depth_events{0};
    std::uint64_t decisions{0};  // depth events with valid features
    std::uint64_t model_complete{0};
    std::uint64_t fallback_before_layer1{0};
    std::uint64_t fallback_before_layer2{0};
    std::uint64_t orders{0};
    std::uint64_t accepted{0};
    std::uint64_t rejected{0};
    std::uint64_t decision_hash{14'695'981'039'346'656'037ULL};  // FNV-1a over decisions and outcomes
};

using NowFunction = std::uint64_t (*)() noexcept;

class Strategy {
public:
    explicit Strategy(const Config& config = {}, NowFunction now = &clock::now) : config_(config), now_(now) {}

    // Process one event. Returns true and fills `order` when the target position
    // differs from the current one. deadline_ticks == 0 disables the deadline
    // (logic mode: the full model always runs, so decisions are reproducible).
    bool on_event(const l2::binary::Event& event, std::uint64_t sequence, std::uint64_t deadline_ticks,
                  risk::Order& order) {
        replayer_.apply(event);
        if (event.type == l2::binary::EventType::boundary) {
            extractor_.reset();
            return false;
        }
        if (event.type != l2::binary::EventType::depth) {
            return false;
        }
        ++stats_.depth_events;
        if (!extractor_.update(replayer_.book(), features_)) {
            return false;
        }
        ++stats_.decisions;

        model::Label direction = model::flat;
        DecisionSource source = DecisionSource::model;
        if (deadline_ticks != 0 && now_() > deadline_ticks) {
            source = DecisionSource::fallback_before_layer1;
            ++stats_.fallback_before_layer1;
            direction = fallback();
        } else {
            model::Mlp::layer1(features_, hidden_);
            if (deadline_ticks != 0 && now_() > deadline_ticks) {
                source = DecisionSource::fallback_before_layer2;
                ++stats_.fallback_before_layer2;
                direction = fallback();
            } else {
                model::Mlp::layer2(hidden_, logits_);
                direction = logits_.argmax();
                ++stats_.model_complete;
            }
        }
        mix(sequence);
        mix(static_cast<std::uint64_t>(direction));
        mix(static_cast<std::uint64_t>(source));

        const auto lot = static_cast<std::int64_t>(config_.lot);
        if (direction == model::up) {
            target_ = lot;
        } else if (direction == model::down) {
            target_ = -lot;
        }  // flat: keep the current target
        if (target_ == position_) {
            return false;
        }
        const std::int64_t delta = target_ - position_;
        order.side = delta > 0 ? risk::Side::buy : risk::Side::sell;
        order.quantity = static_cast<std::uint64_t>(std::llabs(delta));
        order.price = delta > 0 ? replayer_.book().best_ask().price : replayer_.book().best_bid().price;
        ++stats_.orders;
        mix(static_cast<std::uint64_t>(order.side));
        mix(order.quantity);
        return true;
    }

    // Report what the risk gate decided; an accepted order is assumed filled.
    void on_order_result(const risk::Order& order, risk::Verdict verdict) noexcept {
        if (verdict == risk::Verdict::accepted) {
            ++stats_.accepted;
            const auto quantity = static_cast<std::int64_t>(order.quantity);
            position_ += order.side == risk::Side::buy ? quantity : -quantity;
        } else {
            ++stats_.rejected;
        }
        mix(static_cast<std::uint64_t>(verdict));
    }

    [[nodiscard]] std::int64_t position() const noexcept { return position_; }
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] const l2::FlatOrderBook& book() const noexcept { return replayer_.book(); }

private:
    Config config_;
    NowFunction now_;
    l2::Replayer replayer_;
    model::FeatureExtractor extractor_;
    model::FeatureVector features_{};
    model::Mlp::Hidden hidden_{};
    model::Logits logits_{};
    std::int64_t target_{0};
    std::int64_t position_{0};
    Stats stats_;

    // Deterministic rule used when the model cannot finish in time.
    [[nodiscard]] model::Label fallback() const noexcept {
        const std::int32_t offset = features_[model::microprice_offset];
        if (offset > config_.fallback_threshold) {
            return model::up;
        }
        if (offset < -config_.fallback_threshold) {
            return model::down;
        }
        return model::flat;
    }

    void mix(std::uint64_t value) noexcept {
        for (int byte = 0; byte < 8; ++byte) {
            stats_.decision_hash ^= (value >> (8 * byte)) & 0xFFU;
            stats_.decision_hash *= 1'099'511'628'211ULL;
        }
    }
};

}  // namespace tg::strategy
