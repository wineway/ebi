#include "ebi_views.h"
#include "views_internal.hpp"
#ifdef EBI_RT_TESTING
#include "tests/views_faults.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

namespace ebi::runtime {
namespace {
using Size = uint64_t;
using Root = ebi_rt_view_root;
using Status = int32_t;
using Lock = std::unique_lock<std::mutex>;

std::unique_ptr<uint8_t[]> duplicate(const uint8_t* data, Size size) {
    auto bytes = std::make_unique_for_overwrite<uint8_t[]>(size ? size : 1);
    constexpr Size chunk = 64 * 1024;
    for (Size done = 0; done < size;) {
        const auto n = std::min(chunk, size - done);
        std::memcpy(bytes.get() + done, data + done, n);
        done += n;
        if (done < size)
            std::this_thread::yield();
    }
    return bytes;
}

// Only the descriptor has a stable address. All roots point through it and
// store offsets relative to the original allocation, never interior pointers.
struct Object {
    std::unique_ptr<uint8_t[]> bytes;
    Size source, size;
    Size roots{}, pins{}, generation{};
};

struct View {
    Object* object;
    Size offset, size;
};

constexpr uint32_t lastRoot = UINT32_MAX >> 2;
} // namespace

struct Views {
    std::mutex mutex;
    bool closed{};
    uint32_t issued{};
    std::map<Size, Object> objects;
    std::map<Root, View> roots;
    ebi_rt_view_stats stats{};
#ifdef EBI_RT_TESTING
    Size failAfter = UINT64_MAX;
#endif

    Views() { stats.quota = UINT64_MAX; }

    // Tag zero is disjoint from each kind of manual resource handle.
    Root next(uint32_t owner) const { return (Root(owner) << 32) | (Root(issued + 1) << 2); }

    Status validate(Root input, uint32_t owner) const {
        auto serial = static_cast<uint32_t>(input) >> 2;
        if (!serial || !(input >> 32) || (input & 3))
            return EBI_RT_BADARG;
        if ((input >> 32) != owner)
            return EBI_RT_NOT_OWNER;
        if (serial > issued)
            return EBI_RT_BADARG;
        return roots.contains(input) ? EBI_RT_OK : EBI_RT_CLOSED;
    }

    Status publish(Root* out, uint32_t owner, View view) {
        if (issued == lastRoot)
            return EBI_RT_SYSTEM_LIMIT;
        auto id = next(owner);
        if (!roots.emplace(id, view).second)
            return EBI_RT_TRAP;
        ++issued;
        ++view.object->roots;
        *out = id;
        return EBI_RT_OK;
    }

    void sweep() {
        for (auto i = objects.begin(); i != objects.end();) {
            auto& object = i->second;
            if (object.roots || object.pins) {
                ++i;
                continue;
            }
            stats.active_bytes -= object.size;
            stats.reclaimed_bytes += object.size;
            ++stats.reclaimed_objects;
            i = objects.erase(i);
        }
    }

    void collect() {
        // Allocate and copy to-space first. Even if the last allocation fails,
        // all old roots, generations and reclamation counters remain valid.
        std::vector<std::pair<Object*, std::unique_ptr<uint8_t[]>>> moves;
        Size pinned = 0;
#ifdef EBI_RT_TESTING
        auto fail = failAfter;
        failAfter = UINT64_MAX;
#endif
        for (auto& [_, object] : objects) {
            if (object.pins) {
                ++pinned;
                continue;
            }
            if (!object.roots)
                continue;
#ifdef EBI_RT_TESTING
            if (moves.size() == fail)
                throw std::bad_alloc();
#endif
            moves.emplace_back(&object, duplicate(object.bytes.get(), object.size));
        }
        for (auto& [object, replacement] : moves) {
            object->bytes.swap(replacement);
            ++object->generation;
            stats.moved_bytes += object->size;
        }
        stats.moved_objects += moves.size();
        stats.pinned_skips += pinned;
        ++stats.collections;
        sweep();
    }
};

void exitViews(ViewsSlot& slot) {
    if (auto& heap = slot.active) {
        std::lock_guard lock(heap->mutex);
        heap->closed = true;
        heap->roots.clear();
        for (auto& [_, object] : heap->objects)
            object.roots = 0;
        heap->sweep();
    }
}

// The caller holds the context table lock. A read-only observation must
// never register an outstanding view operation that can block process_leave.
void inspectViews(ebi_rt_view_stats& out, const ViewsSlot& slot) {
    if (const auto& heap = slot.active) {
        std::lock_guard lock(heap->mutex);
        out = heap->stats;
        out.objects = heap->objects.size();
        out.roots = heap->roots.size();
    } else {
        out = {};
        out.quota = UINT64_MAX;
    }
}

namespace {
template <typename F>
Status withViews(ebi_rt_context* ctx, ViewAccess access, F execute) noexcept {
    if (!ctx)
        return EBI_RT_BADARG;
    try {
        std::shared_ptr<Views> heap;
        uint32_t owner;
        Size limit;
        if (auto status = accessViews(ctx, access, {}, heap, owner, limit))
            return status;
        if (!heap) {
            if (access != ViewAccess::Create && access != ViewAccess::Collect) {
                // Empty processes still check owner identity. A query or
                // invalid root must not implicitly install a new heap.
                Views empty;
                Lock lock(empty.mutex);
                return execute(empty, owner, limit, lock);
            }
            if (auto error =
                    accessViews(ctx, access, std::make_shared<Views>(), heap, owner, limit))
                return error;
        }
        Lock lock(heap->mutex);
        if (heap->closed)
            return EBI_RT_CLOSED;
        return execute(*heap, owner, limit, lock);
    } catch (const std::bad_alloc&) {
        return EBI_RT_ENOMEM;
    } catch (...) {
        return EBI_RT_TRAP;
    }
}
} // namespace

extern "C" {
Status ebi_rt_v1_view_set_quota(ebi_rt_context* ctx, Size bytes) {
    return withViews(ctx, ViewAccess::Create, [&](Views& heap, uint32_t, Size, Lock&) -> Status {
        if (bytes < heap.stats.active_bytes)
            return EBI_RT_BADARG;
        heap.stats.quota = bytes;
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_view_create(Root* out, ebi_rt_context* ctx, const uint8_t* data, Size size) {
    if (!out || (size && !data))
        return EBI_RT_BADARG;
    return withViews(ctx, ViewAccess::Create,
                     [&](Views& heap, uint32_t owner, Size limit, Lock& lock) -> Status {
                         if (size > limit || size > std::numeric_limits<std::ptrdiff_t>::max())
                             return EBI_RT_SYSTEM_LIMIT;
                         if (size > heap.stats.quota - heap.stats.active_bytes)
                             return EBI_RT_ENOMEM;
                         lock.unlock();
                         auto bytes = duplicate(data, size);
                         lock.lock();
                         if (heap.closed)
                             return EBI_RT_CLOSED;
                         if (size > heap.stats.quota - heap.stats.active_bytes)
                             return EBI_RT_ENOMEM;
                         if (heap.issued == lastRoot)
                             return EBI_RT_SYSTEM_LIMIT;
                         // Identity is observable through aliases. Keep its owner bits
                         // clear so a child cannot look up its parent via this number.
                         const Size id = heap.issued + 1;
                         auto [it, inserted] =
                             heap.objects.emplace(id, Object{std::move(bytes), id, size});
                         if (!inserted)
                             return EBI_RT_TRAP;
                         try {
                             if (auto error = heap.publish(out, owner, {&it->second, 0, size})) {
                                 heap.objects.erase(it);
                                 return error;
                             }
                         } catch (...) {
                             heap.objects.erase(it);
                             throw;
                         }
                         heap.stats.active_bytes += size;
                         return EBI_RT_OK;
                     });
}

Status ebi_rt_v1_view_apply(Root* out, ebi_rt_context* ctx, Root input,
                            ebi_rt_view_callback callback, void* user) {
    if (!callback)
        return EBI_RT_BADARG;
    auto apply = [&](Views& heap, uint32_t owner, Size, Lock& lock) -> Status {
        if (auto error = heap.validate(input, owner))
            return error;
        auto range = heap.roots.at(input);
        auto& object = *range.object;
        auto* data = object.bytes.get() + range.offset;
        ++object.pins;
        ++heap.stats.pins;
        lock.unlock();
        Status result;
        ebi_rt_view projection{};
        try {
            result = callback(out ? &projection : nullptr, data, range.size, user);
        } catch (...) {
            result = EBI_RT_TRAP;
        }
        lock.lock();
        --heap.stats.pins;
        --object.pins;
        if (heap.closed) {
            heap.sweep();
            return result ? result : EBI_RT_CLOSED;
        }
        if (result || !out)
            return result;
        if (!heap.roots.contains(input))
            return EBI_RT_CLOSED;

        // Avoid subtraction of unrelated pointers. Check the exact input
        // extent, not merely its backing allocation, before deriving an offset.
        auto base = reinterpret_cast<uintptr_t>(data);
        auto start = reinterpret_cast<uintptr_t>(projection.data);
        if (start < base || start - base > range.size ||
            projection.size > range.size - (start - base))
            return EBI_RT_BOUNDS;
        return heap.publish(out, owner, {&object, range.offset + (start - base), projection.size});
    };
    return withViews(ctx, ViewAccess::Use, apply);
}

Status ebi_rt_v1_view_write_to_buffer(ebi_rt_context* ctx, ebi_rt_handle buffer, Size offset,
                                      Root input) {
    struct Destination {
        ebi_rt_context* ctx;
        ebi_rt_handle buffer;
        Size offset;
    } destination{ctx, buffer, offset};
    auto write = [](ebi_rt_view*, const uint8_t* data, Size size, void* user) -> Status {
        auto& dst = *static_cast<Destination*>(user);
        return ebi_rt_v1_write(dst.ctx, dst.buffer, dst.offset, data, size);
    };
    return ebi_rt_v1_view_apply(nullptr, ctx, input, write, &destination);
}

Status ebi_rt_v1_view_info(ebi_rt_view_info* out, ebi_rt_context* ctx, Root input) {
    if (!out)
        return EBI_RT_BADARG;
    return withViews(
        ctx, ViewAccess::Info, [&](Views& heap, uint32_t owner, Size, Lock&) -> Status {
            if (auto error = heap.validate(input, owner))
                return error;
            auto& range = heap.roots.at(input);
            *out = {range.object->source, range.offset, range.size, range.object->generation};
            return EBI_RT_OK;
        });
}

Status ebi_rt_v1_view_drop(ebi_rt_context* ctx, Root input) {
    return withViews(ctx, ViewAccess::Use, [&](Views& heap, uint32_t owner, Size, Lock&) -> Status {
        if (auto error = heap.validate(input, owner))
            return error;
        --heap.roots.at(input).object->roots;
        heap.roots.erase(input);
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_view_collect(ebi_rt_context* ctx) {
    return withViews(ctx, ViewAccess::Collect, [](Views& heap, uint32_t, Size, Lock&) -> Status {
        heap.collect();
        return EBI_RT_OK;
    });
}

#ifdef EBI_RT_TESTING
Status ebi_rt_test_view_fail_move(ebi_rt_context* ctx, Size n) {
    return withViews(ctx, ViewAccess::Create, [&](Views& heap, uint32_t, Size, Lock&) -> Status {
        heap.failAfter = n;
        return EBI_RT_OK;
    });
}
#endif
} // extern "C"
} // namespace ebi::runtime
