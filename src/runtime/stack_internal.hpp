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

    // Compiler frames and user regions can have different lifetimes. Keep
    // independent cursors so an internal reservation cannot consume a byte
    // of the source program's quota or invalidate a caller result slot.
    struct alignas(EBI_RT_FRAME_ALIGNMENT) Unit {
        uint8_t data[EBI_RT_FRAME_ALIGNMENT];
    };
    struct Segment {
        std::unique_ptr<Unit[]> units;
        size_t size{};
        uint8_t* previousTop{};
        uint8_t* base() const { return reinterpret_cast<uint8_t*>(units.get()); }
    };
    std::vector<Segment> segments;
    size_t active{};
    ebi_rt_frame_cursor cursor{};
    // The creating worker is permanent. Only execution intervals end at
    // leave. Standalone resource tables can still be shared before use as
    // a process, subject to the existing transfer and pinning protocol.
    const Size creator;
    bool assigned{};
    bool running{};
    ebi_rt_stack_stats state{};

    Interval& interval() { return intervals[state.sync_depth - 1]; }
    bool reserve(Frame& frame, size_t extent, size_t alignment);
    int32_t limit();
    int32_t fallback(ebi_rt_stack_fallback why, int32_t status = EBI_RT_SYSTEM_LIMIT);
    void removeFrame();
    void releaseEmptyBlock();

public:
    DataStack();
    const ebi_rt_stack_stats& stats() const { return state; }
    bool protectedStack() const { return running || state.sync_depth; }
    bool inProcess() const { return running; }
    bool hasCreator() const { return creator != 0; }
    bool isAssigned() const { return assigned; }
    bool foreign() const;
    bool claim();
    bool otherWorker() const;
    int32_t processEnter();
    int32_t processLeave();
    ebi_rt_frame_cursor* frameCursor() { return &cursor; }
    int32_t grow(Size bytes, int32_t fault);
    int32_t shrink();
    bool currentFrame(const void* frame, Size bytes) const;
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
