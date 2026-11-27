// The strategy: rebuilds the book, computes features, and asks the fixed-point
// model for a direction under a deadline. The deadline is checked before each
// layer; if the budget is already spent, a cheap deterministic rule (microprice
// offset) decides instead, so the in-process model never runs past the deadline.
// "Let the model be wrong, but not in charge": correctness and safety stay in the
// separate risk gate, not here.
//
// The model can also live in another process (set_remote): then every way the
// model can fail - too slow, hung, crashed, nonsense output - ends in the same
// fallback, and whatever size it asks for still has to pass the gate.
//
// Reversion (Config::probation_ns): a remote model that misses a deadline is benched.
// The next decisions use the fallback without asking it, until the probation ends;
// then it is asked again. Each further miss doubles the probation (up to
// probation_max_ns); an answer in time resets it. A stalled or slow model then costs
// one timeout per probation, not one per event.

#pragma once

#include <algorithm>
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
    remote_timeout = 3,          // remote model did not answer before the deadline
    remote_down = 4,             // remote model unreachable (crashed, not started)
    remote_invalid = 5,          // remote model answered with an impossible label
    remote_benched = 6,          // remote model on probation after a missed deadline: not asked
};

[[nodiscard]] constexpr const char* to_string(DecisionSource source) noexcept {
    switch (source) {
        case DecisionSource::model: return "model";
        case DecisionSource::fallback_before_layer1: return "fallback_before_layer1";
        case DecisionSource::fallback_before_layer2: return "fallback_before_layer2";
        case DecisionSource::remote_timeout: return "remote_timeout";
        case DecisionSource::remote_down: return "remote_down";
        case DecisionSource::remote_invalid: return "remote_invalid";
        case DecisionSource::remote_benched: return "remote_benched";
    }
    return "unknown";
}

// A model in another process. The callback must return by the deadline.
enum class RemoteStatus : std::uint8_t { ok, late, timeout, down };

struct RemoteAnswer {
    std::uint32_t label{model::flat};  // untrusted: checked here
    std::int32_t lots{1};              // untrusted: passed on, the gate enforces limits
};

using RemoteModel = RemoteStatus (*)(void* context, const model::FeatureVector& features,
                                     std::uint64_t deadline_ticks, RemoteAnswer& answer);

struct Config {
    std::uint64_t lot{l2::QuantityScale / 100};  // 0.01 BTC per unit of target position
    std::int32_t fallback_threshold{0};          // |microprice offset| (1/100 tick) the fallback needs
    std::uint64_t probation_ns{0};               // remote model benched this long after a miss (0: never)
    std::uint64_t probation_max_ns{16'000'000};  // longest probation after repeated misses
};

struct Stats {
    std::uint64_t depth_events{0};
    std::uint64_t decisions{0};  // depth events with valid features
    std::uint64_t model_complete{0};
    std::uint64_t fallback_before_layer1{0};
    std::uint64_t fallback_before_layer2{0};
    std::uint64_t remote_timeout{0};
    std::uint64_t remote_down{0};
    std::uint64_t remote_invalid{0};
    std::uint64_t remote_benched{0};
    std::uint64_t benchings{0};  // times the remote model was put on probation
    std::uint64_t orders{0};
    std::uint64_t accepted{0};
    std::uint64_t rejected{0};
    std::uint64_t decision_hash{14'695'981'039'346'656'037ULL};  // FNV-1a over decisions and outcomes
};

using NowFunction = std::uint64_t (*)() noexcept;

class Strategy {
public:
    explicit Strategy(const Config& config = {}, NowFunction now = &clock::now)
        : config_(config),
          now_(now),
          probation_ticks_(to_ticks(config.probation_ns)),
          probation_max_ticks_(to_ticks(config.probation_max_ns)),
          next_probation_ticks_(probation_ticks_) {}

    // Ask a model in another process instead of running the built-in one.
    void set_remote(RemoteModel model, void* context) noexcept {
        remote_ = model;
        remote_context_ = context;
    }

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
        std::int64_t lots = 1;
        if (remote_ != nullptr) {
            source = ask_remote(deadline_ticks, direction, lots);
        } else if (deadline_ticks != 0 && now_() > deadline_ticks) {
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
        last_source_ = source;
        mix(sequence);
        mix(static_cast<std::uint64_t>(direction));
        mix(static_cast<std::uint64_t>(source));

        const auto lot = static_cast<std::int64_t>(config_.lot) * lots;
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
    [[nodiscard]] DecisionSource last_source() const noexcept { return last_source_; }
    [[nodiscard]] const l2::FlatOrderBook& book() const noexcept { return replayer_.book(); }

private:
    Config config_;
    NowFunction now_;
    l2::Replayer replayer_;
    model::FeatureExtractor extractor_;
    model::FeatureVector features_{};
    model::Mlp::Hidden hidden_{};
    model::Logits logits_{};
    RemoteModel remote_{nullptr};
    void* remote_context_{nullptr};
    std::int64_t target_{0};
    std::int64_t position_{0};
    Stats stats_;
    std::uint64_t probation_ticks_;
    std::uint64_t probation_max_ticks_;
    std::uint64_t next_probation_ticks_;
    std::uint64_t benched_until_{0};
    DecisionSource last_source_{DecisionSource::model};

    static std::uint64_t to_ticks(std::uint64_t ns) noexcept {
        return static_cast<std::uint64_t>(static_cast<double>(ns) *
                                          (static_cast<double>(clock::ticks_per_second()) / 1e9));
    }

    void bench() noexcept {
        if (probation_ticks_ == 0) {
            return;
        }
        benched_until_ = now_() + next_probation_ticks_;
        next_probation_ticks_ = std::min(next_probation_ticks_ * 2, probation_max_ticks_);
        ++stats_.benchings;
    }

    DecisionSource ask_remote(std::uint64_t deadline_ticks, model::Label& direction, std::int64_t& lots) {
        if (deadline_ticks != 0 && now_() > deadline_ticks) {
            ++stats_.fallback_before_layer1;
            direction = fallback();
            return DecisionSource::fallback_before_layer1;
        }
        if (benched_until_ != 0) {
            if (now_() < benched_until_) {
                ++stats_.remote_benched;
                direction = fallback();
                return DecisionSource::remote_benched;
            }
            benched_until_ = 0;  // probation over: ask it again
        }
        RemoteAnswer answer;
        switch (remote_(remote_context_, features_, deadline_ticks, answer)) {
            case RemoteStatus::ok:
                if (answer.label > static_cast<std::uint32_t>(model::up)) {
                    ++stats_.remote_invalid;
                    direction = fallback();
                    return DecisionSource::remote_invalid;
                }
                ++stats_.model_complete;
                next_probation_ticks_ = probation_ticks_;  // back in good standing
                direction = static_cast<model::Label>(answer.label);
                lots = answer.lots;
                return DecisionSource::model;
            case RemoteStatus::late:
                ++stats_.fallback_before_layer1;
                direction = fallback();
                return DecisionSource::fallback_before_layer1;
            case RemoteStatus::timeout:
                ++stats_.remote_timeout;
                bench();
                direction = fallback();
                return DecisionSource::remote_timeout;
            case RemoteStatus::down:
                break;
        }
        ++stats_.remote_down;
        direction = fallback();
        return DecisionSource::remote_down;
    }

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
