// Single-producer/single-consumer ring buffer that can live in shared memory.
// Ported from Market Systems Workstation:
// https://github.com/Muhammad-Ali-Farhan/market-systems-workstation
// native/include/market_engine/concurrency/SpscRingBuffer.hpp
// Changes for Tickguard: storage is inline (no heap pointer) and indices are fixed
// 64-bit, so the whole object can be placed in a segment mapped by two processes;
// the atomics must be lock-free, which is what makes them valid across processes.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace tg::ipc {

template <typename Value, std::size_t Capacity>
class SpscRing {
public:
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two.");
    static_assert(std::is_trivially_copyable_v<Value>, "Values are copied with plain stores.");
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "Cross-process atomics require lock-free 64-bit atomics.");

    // Publish one value; returns false rather than blocking when the ring is full.
    bool push(const Value& value) noexcept {
        // Only the producer writes tail_; acquiring head_ observes slots the
        // consumer has released before they are reused.
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (tail - head >= Capacity) {
            return false;
        }
        // Write the payload, then publish it with a release store of tail_.
        buffer_[tail & Mask] = value;
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Copy up to maximum_count values, in FIFO order, into caller-owned storage.
    std::size_t consume_batch(Value* destination, std::size_t maximum_count) noexcept {
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(tail - head, maximum_count));
        for (std::size_t index = 0; index < count; ++index) {
            destination[index] = buffer_[(head + index) & Mask];
        }
        if (count != 0) {
            // Release: reads complete before the producer may reuse these slots.
            head_.store(head + count, std::memory_order_release);
        }
        return count;
    }

    // Exact when called by either endpoint; approximate from anywhere else.
    [[nodiscard]] std::uint64_t size_approx() const noexcept {
        return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
    }

    static constexpr std::size_t capacity() noexcept { return Capacity; }

private:
    static constexpr std::uint64_t Mask = Capacity - 1;
    // Separate cache lines so producer and consumer index updates do not falsely share.
    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    alignas(64) Value buffer_[Capacity];
};

}  // namespace tg::ipc
