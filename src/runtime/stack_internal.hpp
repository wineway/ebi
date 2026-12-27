#pragma once

#include "ebi_runtime.h"

#include <array>
#include <cstddef>
#include <memory>
#include <vector>

namespace ebi::runtime {
// One per logical process, serialized by the context table lock. The small
// descriptors are part of the context, never storage for language objects.
class DataStack {
    using Size = uint64_t;
    struct Block {
        std::unique_ptr<std::byte[]> bytes;
        size_t size;
        size_t cursor;
    };
    struct Frame {
        void* slot;
        Size size;
        Size before;
        size_t cursor;
        bool native() const { return cursor == SIZE_MAX; }
    };
    struct Interval {
        Size frames, bytes, work, payload, available;
        uintptr_t bottom, end;
    };
    template <class T, size_t N>
    struct Records {
        std::array<T, N> local;
        std::vector<T> extra;
        const T& operator[](size_t i) const { return i < N ? local[i] : extra[i - N]; }
        T& operator[](size_t i) { return i < N ? local[i] : extra[i - N]; }
        bool prepare(size_t i) noexcept {
            if (i < N || i - N < extra.size())
                return true;
            try {
                extra.emplace_back();
                return true;
            } catch (...) {
                return false;
            }
        }
    };

    Records<Frame, 8> frames;
    Records<Interval, 4> intervals;
    std::vector<Block> blocks;
    Size worker{};
    bool running{};
    ebi_rt_stack_stats state{};

    Interval& interval() { return intervals[state.sync_depth - 1]; }
    bool reserve(Frame& frame, size_t extent, size_t alignment);
    int32_t limit();
    int32_t fallback(ebi_rt_stack_fallback why, int32_t status = EBI_RT_SYSTEM_LIMIT);
    void removeFrame();

public:
    DataStack();
    const ebi_rt_stack_stats& stats() const { return state; }
    bool protectedStack() const { return worker != 0; }
    bool inProcess() const { return running; }
    bool otherWorker() const;
    int32_t processEnter();
    int32_t processLeave();
    int32_t configure(const ebi_rt_stack_config& config);
    int32_t enter(Size nativeBytes, Size work, bool idle, int32_t fault);
    int32_t leave();
    int32_t push(void** out, Size size, Size alignment, void* nativeSlot, int32_t fault);
    int32_t pop(void* slot);
    int32_t check(const void* slot, Size offset, Size size);
    void exit();
    void abortResume();
};
} // namespace ebi::runtime
