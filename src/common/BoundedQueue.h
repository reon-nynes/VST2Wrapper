#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
namespace nytera
{
// Sequence numbers reserve each cell before publishing its payload. The queue
// supports callbacks from the source's GUI and processing threads concurrently.
template<class T, size_t Capacity, bool AllowPeek = false> class BoundedQueue
{
    static_assert(Capacity > 1 && (Capacity & (Capacity - 1)) == 0);
    static_assert(!AllowPeek || Capacity >= 4);
    struct Cell { std::atomic<size_t> sequence; T value; };
public:
    BoundedQueue()
    {
        for (size_t i = 0; i < Capacity; ++i) cells[i].sequence.store(i, std::memory_order_relaxed);
    }
    bool push(const T& value) noexcept
    {
        auto position = write.load(std::memory_order_relaxed);
        Cell* cell;
        for (;;)
        {
            cell = &cells[position & (Capacity - 1)];
            auto difference = static_cast<intptr_t>(cell->sequence.load(std::memory_order_acquire) - position);
            if (difference == 0)
            {
                if (write.compare_exchange_weak(position, position + 1, std::memory_order_relaxed)) break;
            }
            else if (difference < 0) return false;
            else position = write.load(std::memory_order_relaxed);
        }
        cell->value = value;
        cell->sequence.store(position + 1, std::memory_order_release);
        return true;
    }
    bool empty() const noexcept { return read.load() == write.load(); }
    size_t readPosition() const noexcept { return read.load(); }
    size_t writePosition() const noexcept { return write.load(); }
    // Pin one published cell just for the copy. A concurrent pop can still
    // read it. The last reader releases the cell for reuse by producers.
    // Relative to position: 1 = published, 2 = pinned, 3 = popped while pinned.
    bool peek(size_t position, T& value) noexcept requires AllowPeek
    {
        auto& cell = cells[position & (Capacity - 1)];
        auto ready = position + 1;
        if (!cell.sequence.compare_exchange_strong(ready, position + 2)) return false;
        value = cell.value;
        if (cell.sequence.fetch_sub(1) == position + 3)
            cell.sequence.store(position + Capacity, std::memory_order_release);
        return true;
    }
    bool pop(T& value, std::optional<size_t> before = {}) noexcept
    {
        auto position = read.load(std::memory_order_relaxed);
        Cell* cell;
        for (;;)
        {
            // Another consumer may already have drained the entire saved batch.
            if (before && static_cast<intptr_t>(position - *before) >= 0) return false;
            cell = &cells[position & (Capacity - 1)];
            auto difference = static_cast<intptr_t>(cell->sequence.load(std::memory_order_acquire) - (position + 1));
            if (difference == 0 || (AllowPeek && difference == 1))
            {
                if (read.compare_exchange_weak(position, position + 1, std::memory_order_relaxed)) break;
            }
            else if (difference < 0) return false;
            else position = read.load(std::memory_order_relaxed);
        }
        value = cell->value;
        if constexpr (AllowPeek)
            if (cell->sequence.fetch_add(1) == position + 2) return true;
        cell->sequence.store(position + Capacity, std::memory_order_release);
        return true;
    }
private:
    std::array<Cell, Capacity> cells;
    alignas(64) std::atomic<size_t> write {0};
    alignas(64) std::atomic<size_t> read {0};
};
}
