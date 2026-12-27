#include "stack_internal.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>

#if defined(__linux__)
#include <fcntl.h>
#if __has_include(<linux/fs.h>)
#include <linux/fs.h>
#endif
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ebi::runtime {
namespace {
// pthread_t and std::thread::id can both be reused after a thread exits.
uint64_t workerId() {
    static std::atomic<uint64_t> next{1};
    thread_local const uint64_t id = [] {
        auto value = next.load(std::memory_order_relaxed);
        while (value != UINT64_MAX) {
            if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
                return value;
        }
        return uint64_t{0};
    }();
    return id;
}

uintptr_t stackPointer() {
#if defined(__linux__) && defined(__x86_64__)
    uintptr_t sp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(sp));
    return sp;
#elif defined(__linux__) && defined(__aarch64__)
    uintptr_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    return sp;
#else
    return 0;
#endif
}

// The initial Linux thread can grow its stack. Validate the entire candidate
// corridor against current VMAs and the soft limit on *every* cache hit.
// Only already mapped bytes are eligible for this shortcut. Any change or
// uncertainty (including older kernels) takes the full pthread query.
#if defined(__linux__) && defined(PROCMAP_QUERY)
bool mappedMainStack(uintptr_t sp, uintptr_t bottom, uintptr_t end, uint64_t reserve,
                     uint64_t bytes) {
    struct rlimit limit{};
    if (getrlimit(RLIMIT_STACK, &limit))
        return false;
    const int fd = open("/proc/thread-self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    char name[sizeof("[stack]")]{};
    struct procmap_query query{};
    query.size = sizeof(query);
    query.query_addr = bottom;
    // Do not filter by permission: even an inaccessible intervening VMA
    // invalidates the previously measured range.
    query.query_flags = PROCMAP_QUERY_COVERING_OR_NEXT_VMA;
    query.vma_name_addr = reinterpret_cast<uintptr_t>(name);
    query.vma_name_size = sizeof(name);
    const auto error = ioctl(fd, PROCMAP_QUERY, &query);
    close(fd);
    constexpr auto rw = PROCMAP_QUERY_VMA_READABLE | PROCMAP_QUERY_VMA_WRITABLE;
    if (error || query.vma_name_size != sizeof(name) ||
        std::memcmp(name, "[stack]", sizeof(name)) ||
        (query.vma_flags & (rw | PROCMAP_QUERY_VMA_SHARED)) != rw || query.vma_end < end ||
        query.vma_start > sp || query.vma_end - bottom > limit.rlim_cur)
        return false;
    const auto mapped = sp - std::max<uintptr_t>(bottom, query.vma_start);
    return reserve <= mapped && bytes <= mapped - reserve;
}
#endif

// The runtime does not grant an interval on unknown stack direction, bounds
// or worker stacks (including a switch to an unrelated userspace stack).
bool physicalBounds(uintptr_t sp, [[maybe_unused]] uint64_t reserve,
                    [[maybe_unused]] uint64_t bytes, uintptr_t& bottom, uintptr_t& end) {
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
    // Linux pthread workers have fixed stacks. Do not cache user-provided
    // worker stacks (zero guard). The initial thread has separate checks.
    struct Bounds {
        uint64_t id, generation;
        pthread_t thread;
        uintptr_t bottom, end;
        bool initial;
    };
    static std::atomic<uint64_t> generation{};
    static const bool registered = !pthread_atfork(
        nullptr, nullptr, [] { generation.fetch_add(1, std::memory_order_relaxed); });
    static thread_local Bounds saved{};
    const auto epoch = generation.load(std::memory_order_relaxed);
    const auto self = pthread_self();
    if (saved.id && saved.id == workerId() && saved.generation == epoch &&
        pthread_equal(saved.thread, self)) {
        bool valid = sp >= saved.bottom && sp < saved.end;
#if defined(PROCMAP_QUERY)
        if (valid && saved.initial)
            valid = mappedMainStack(sp, saved.bottom, saved.end, reserve, bytes);
#endif
        if (valid) {
            bottom = saved.bottom;
            end = saved.end;
            return true;
        }
        saved = {};
    }
    pthread_attr_t attributes;
    if (pthread_getattr_np(self, &attributes))
        return false;
    void* base = nullptr;
    size_t size = 0, guard = 0;
    const bool known = !pthread_attr_getstack(&attributes, &base, &size) &&
                       !pthread_attr_getguardsize(&attributes, &guard);
    pthread_attr_destroy(&attributes);
    const auto low = reinterpret_cast<uintptr_t>(base);
    if (!known || !low || guard > size || size > UINTPTR_MAX - low)
        return false;
    bottom = low + guard;
    end = low + size;
    if (registered && sp >= bottom && sp < end) {
        const auto tid = syscall(SYS_gettid);
        const auto pid = getpid();
        if (tid > 0 && tid != pid && guard)
            saved = {workerId(), epoch, self, bottom, end, false};
#if defined(PROCMAP_QUERY)
        if (tid > 0 && tid == pid && !guard)
            saved = {workerId(), epoch, self, bottom, end, true};
#endif
    }
    return true;
#else
    (void)sp;
    (void)bottom;
    (void)end;
    return false;
#endif
}

constexpr auto maxSpan = static_cast<uint64_t>(std::numeric_limits<ptrdiff_t>::max());
constexpr size_t blockSize = 4096;
} // namespace

DataStack::DataStack() : creator(workerId()) {
    state.quota = EBI_RT_STACK_DEFAULT_QUOTA;
    state.reserve = EBI_RT_STACK_MIN_RESERVE;
}

bool DataStack::foreign() const {
    return workerId() != creator;
}

bool DataStack::claim() {
    if (assigned || foreign())
        return false;
    assigned = true;
    return true;
}

bool DataStack::otherWorker() const {
    if (assigned && foreign())
        return true;
    if (!state.sync_depth)
        return false;
    const auto& grant = intervals[state.sync_depth - 1];
    const auto sp = stackPointer();
    return sp < grant.bottom - state.reserve || sp >= grant.end;
}

int32_t DataStack::processEnter() {
    if (protectedStack() || foreign())
        return EBI_RT_NOT_OWNER;
    assigned = true;
    running = true;
    return EBI_RT_OK;
}

int32_t DataStack::processLeave() {
    if (foreign() || otherWorker())
        return EBI_RT_NOT_OWNER;
    if (!running || state.sync_depth)
        return EBI_RT_BADARG;
    running = false;
    releaseEmptyBlock();
    return EBI_RT_OK;
}

// On success the new segment is empty. The same generated instructions
// perform the actual push on both paths. A failed growth has no side effects.
int32_t DataStack::grow(Size bytes, int32_t fault) {
    static_assert(sizeof(Unit) == EBI_RT_FRAME_ALIGNMENT);
    if (!bytes || bytes % sizeof(Unit))
        return EBI_RT_BADARG;
    if (bytes > maxSpan - cursor.stats.used_bytes)
        return EBI_RT_SYSTEM_LIMIT;
    if (active && (bytes <= static_cast<Size>(cursor.end - cursor.top) ||
                   (cursor.base == cursor.top && cursor.frame)))
        return EBI_RT_BADARG;
    if (fault)
        return fault;
    // A larger first frame may replace an unused first segment. Never
    // keep an empty segment between a child and the last live caller.
    const size_t index = cursor.frame ? active : 0;
    if (index == segments.size() || segments[index].size < bytes) {
        const auto capacity = std::max<size_t>(blockSize, bytes);
        try {
            auto storage = std::make_unique_for_overwrite<Unit[]>(capacity / sizeof(Unit));
            if (index == segments.size())
                segments.emplace_back();
            segments[index] = {std::move(storage), capacity, nullptr};
        } catch (...) {
            return EBI_RT_SYSTEM_LIMIT;
        }
        ++cursor.stats.allocations;
    }
    auto& next = segments[index];
    next.previousTop = index ? cursor.top : nullptr;
    cursor.top = cursor.base = next.base();
    cursor.end = cursor.base + next.size;
    active = index + 1;
    ++cursor.stats.grows;
    return EBI_RT_OK;
}

int32_t DataStack::shrink() {
    if (active < 2 || cursor.base != cursor.top || !cursor.frame)
        return EBI_RT_BADARG;
    cursor.top = segments[--active].previousTop;
    auto& prior = segments[active - 1];
    cursor.base = prior.base();
    cursor.end = cursor.base + prior.size;
    return EBI_RT_OK;
}

bool DataStack::currentFrame(const void* frame, Size bytes) const {
    if (!active || !frame || frame != cursor.frame || !cursor.stats.frames ||
        bytes < sizeof(ebi_rt_frame_link) || bytes % EBI_RT_FRAME_ALIGNMENT)
        return false;
    // Bound the whole extent against the owning allocation before reading
    // the link. An empty, newly grown segment has no resumable state.
    const auto& current = segments[active - 1];
    const auto address = reinterpret_cast<uintptr_t>(frame);
    const auto offset = address - reinterpret_cast<uintptr_t>(current.base());
    if (cursor.base != current.base() || cursor.end != current.base() + current.size ||
        offset % EBI_RT_FRAME_ALIGNMENT || offset > current.size || bytes > current.size - offset ||
        cursor.top != current.base() + offset + bytes)
        return false;
    ebi_rt_frame_link link;
    std::memcpy(&link, frame, sizeof(link));
    if (link.cursor != &cursor)
        return false;
    if (!offset && active == 1)
        return !link.previous && cursor.stats.frames == 1;
    const auto& prior = offset ? current : segments[active - 2];
    const auto start = reinterpret_cast<uintptr_t>(prior.base());
    const auto end = offset ? address : reinterpret_cast<uintptr_t>(current.previousTop);
    const auto previous = reinterpret_cast<uintptr_t>(link.previous);
    return cursor.stats.frames > 1 && previous >= start && previous < end &&
           !(previous % EBI_RT_FRAME_ALIGNMENT);
}

int32_t DataStack::configure(const ebi_rt_stack_config& config) {
    if (foreign() || otherWorker())
        return EBI_RT_NOT_OWNER;
    if (state.sync_depth || config.quota < state.used_bytes ||
        config.mode > EBI_RT_MODE_NONPREEMPTIVE)
        return EBI_RT_BADARG;
    state.quota = config.quota;
    state.mode = config.mode;
    state.native_limit = config.native_limit;
    state.work_budget = config.work_budget;
    state.reserve = std::max(config.reserve, EBI_RT_STACK_MIN_RESERVE);
    return EBI_RT_OK;
}

int32_t DataStack::fallback(ebi_rt_stack_fallback why, int32_t status) {
    ++state.sync_fallbacks;
    state.last_fallback = why;
    return status;
}

int32_t DataStack::enter(Size nativeBytes, Size work, bool idle, int32_t fault) {
    if (foreign())
        return EBI_RT_NOT_OWNER;
    state.last_native_request = nativeBytes;
    state.last_work_request = work;
    state.last_headroom = 0;
    if (otherWorker() || !idle)
        return fallback(EBI_RT_FALLBACK_THREAD, EBI_RT_NOT_OWNER);
    if (state.mode == EBI_RT_MODE_UNKNOWN)
        return fallback(EBI_RT_FALLBACK_UNKNOWN);
    if (state.mode != EBI_RT_MODE_NONPREEMPTIVE)
        return fallback(EBI_RT_FALLBACK_PREEMPTIVE);
    if (!state.work_budget || work > state.work_budget - state.work_reserved)
        return fallback(EBI_RT_FALLBACK_BUDGET);
    if (!state.native_limit || nativeBytes > state.native_limit - state.native_reserved)
        return fallback(EBI_RT_FALLBACK_LIMIT);
    if (fault)
        return fallback(EBI_RT_FALLBACK_FAULT, fault);

    uintptr_t bottom = 0, end = 0;
    const auto sp = stackPointer();
    if (!workerId() || !physicalBounds(sp, state.reserve, nativeBytes, bottom, end) ||
        sp < bottom || sp >= end)
        return fallback(EBI_RT_FALLBACK_UNAVAILABLE);
    if (state.reserve > sp - bottom)
        return fallback(EBI_RT_FALLBACK_HEADROOM);
    bottom += state.reserve;
    state.last_headroom = sp - bottom;
    // An outer interval may not yet have materialized its entire bound.
    if (state.sync_depth)
        state.last_headroom = std::min(state.last_headroom, interval().available);
    if (nativeBytes > state.last_headroom)
        return fallback(EBI_RT_FALLBACK_HEADROOM);
    if (!intervals.prepare(state.sync_depth))
        return fallback(EBI_RT_FALLBACK_UNAVAILABLE);

    intervals[state.sync_depth++] = {
        state.frames, nativeBytes, work, 0, state.last_headroom - nativeBytes, bottom, end};
    assigned = true;
    state.native_reserved += nativeBytes;
    state.work_reserved += work;
    ++state.sync_entries;
    state.last_fallback = EBI_RT_FALLBACK_NONE;
    return EBI_RT_OK;
}

int32_t DataStack::leave() {
    if (otherWorker())
        return EBI_RT_NOT_OWNER;
    if (!state.sync_depth || interval().frames != state.frames)
        return EBI_RT_BADARG;
    state.native_reserved -= interval().bytes;
    state.work_reserved -= interval().work;
    --state.sync_depth;
    ++state.sync_leaves;
    return EBI_RT_OK;
}

int32_t DataStack::limit() {
    ++state.limit_failures;
    return EBI_RT_SYSTEM_LIMIT;
}

// Moving the vector moves only block descriptors. An existing payload never
// moves, including when the next aligned object needs a new stack segment.
bool DataStack::reserve(Frame& frame, size_t extent, size_t alignment) {
    auto take = [&](Block& block) {
        void* slot = block.bytes.get() + block.cursor;
        size_t available = block.size - block.cursor;
        if (!std::align(alignment, extent, slot, available))
            return false;
        frame.slot = slot;
        frame.cursor = block.cursor;
        block.cursor = block.size - available + extent;
        return true;
    };
    if (!blocks.empty() && take(blocks.back()))
        return true;
    const auto capacity = std::max<size_t>(blockSize, extent + alignment - 1);
    try {
        Block block{std::make_unique_for_overwrite<std::byte[]>(capacity), capacity, 0};
        if (!take(block))
            return false;
        blocks.push_back(std::move(block));
    } catch (...) {
        return false;
    }
    ++state.process_allocations;
    return true;
}

int32_t DataStack::push(void** out, Size size, Size alignment, void* nativeSlot, int32_t fault) {
    if (foreign() || otherWorker())
        return EBI_RT_NOT_OWNER;
    if (!out || !std::has_single_bit(alignment) || (nativeSlot && !state.sync_depth))
        return EBI_RT_BADARG;
    const auto top = state.used_bytes;
    const auto padding = (-top) & (alignment - 1);
    const auto available = state.quota - top;
    // Zero-size slots have distinct physical identities but no payload charge.
    const auto extent = std::max<Size>(1, size);
    if (padding > available || size > available - padding || extent > maxSpan ||
        alignment - 1 > maxSpan - extent)
        return limit();
    Frame frame{nativeSlot, size, top, SIZE_MAX};
    if (nativeSlot) {
        const auto& grant = interval();
        const auto address = reinterpret_cast<uintptr_t>(nativeSlot);
        const auto sp = stackPointer();
        // The helper may use the reserved margin. The caller's object may not.
        if ((address & (alignment - 1)) || sp < grant.bottom - state.reserve || address < sp ||
            address < grant.bottom || address >= grant.end || extent > grant.end - address)
            return EBI_RT_BADARG;
        if (extent > grant.bytes - grant.payload)
            return limit();
        for (Size i = state.frames; i; --i) {
            const auto& live = frames[i - 1];
            if (!live.native())
                continue;
            const auto start = reinterpret_cast<uintptr_t>(live.slot);
            if (address < start + std::max<Size>(1, live.size) && start < address + extent)
                return EBI_RT_BADARG;
        }
    }
    if (fault)
        return fault == EBI_RT_ENOMEM || fault == EBI_RT_SYSTEM_LIMIT ? limit() : fault;
    if (!frames.prepare(state.frames))
        return limit();
    if (!nativeSlot && !reserve(frame, extent, alignment))
        return limit();
    assigned = true;

    // From here to publication there are no calls which may fail.
    frames[state.frames++] = frame;
    state.used_bytes += padding + size;
    state.peak_bytes = std::max(state.peak_bytes, state.used_bytes);
    if (nativeSlot) {
        interval().payload += extent;
        state.native_bytes += padding + size;
        state.native_peak = std::max(state.native_peak, state.native_bytes);
        state.last_native_address = reinterpret_cast<uintptr_t>(frame.slot);
        ++state.native_pushes;
    } else {
        state.process_bytes += padding + size;
        state.process_peak = std::max(state.process_peak, state.process_bytes);
        state.last_process_address = reinterpret_cast<uintptr_t>(frame.slot);
        ++state.process_pushes;
    }
    *out = frame.slot;
    return EBI_RT_OK;
}

void DataStack::releaseEmptyBlock() {
    if (!blocks.empty() && !blocks.back().cursor) {
        blocks.pop_back();
        ++state.process_releases;
    }
}

void DataStack::removeFrame() {
    const auto& frame = frames[--state.frames];
    const auto charge = state.used_bytes - frame.before;
    if (frame.native()) {
        interval().payload -= std::max<Size>(1, frame.size);
        state.native_bytes -= charge;
        ++state.native_pops;
    } else {
        state.process_bytes -= charge;
        ++state.process_pops;
        blocks.back().cursor = frame.cursor;
        // Keep at most one small empty segment during the active turn.
        // The popped descriptor is already unreachable, and the next
        // reservation still performs the full logical quota check.
        if (!frame.cursor && (!running || blocks.size() > 1 || blocks.back().size > blockSize))
            releaseEmptyBlock();
    }
    state.used_bytes = frame.before;
}

int32_t DataStack::pop(void* slot) {
    if (otherWorker())
        return EBI_RT_NOT_OWNER;
    if (!state.frames || frames[state.frames - 1].slot != slot ||
        (state.sync_depth && state.frames == interval().frames))
        return EBI_RT_BADARG;
    removeFrame();
    return EBI_RT_OK;
}

int32_t DataStack::check(const void* slot, Size offset, Size size) {
    if (otherWorker())
        return EBI_RT_NOT_OWNER;
    for (Size i = state.frames; i; --i) {
        const auto& live = frames[i - 1];
        if (live.slot == slot)
            return offset <= live.size && size <= live.size - offset ? EBI_RT_OK : EBI_RT_BOUNDS;
    }
    return EBI_RT_BADARG;
}

void DataStack::exit() {
    // A cancellation cannot revoke the stack while a worker holds raw
    // addresses. The final leave drains any remaining process frames.
    if (protectedStack())
        return;
    state.exit_reclaims += state.frames;
    while (state.frames)
        removeFrame();
    releaseEmptyBlock();
    auto stats = cursor.stats;
    stats.pops += stats.frames;
    stats.exit_reclaims += stats.frames;
    stats.frames = stats.used_bytes = 0;
    cursor = {};
    cursor.stats = stats;
    segments.clear();
    active = 0;
}

void DataStack::abortResume() {
    // A foreign callback already unwound its own native frames. Discard
    // only descriptors, without dereferencing a vanished frame or taking
    // an interval away from a different worker.
    if (otherWorker())
        return;
    while (state.sync_depth) {
        while (state.frames > interval().frames) {
            ++state.exit_reclaims;
            removeFrame();
        }
        leave();
    }
    running = false;
    exit();
}
} // namespace ebi::runtime
