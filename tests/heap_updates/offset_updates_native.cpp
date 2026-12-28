// Call the hidden checked entries with real owners. Inspect the original
// bytes and initialization state before a failing path releases its owner.
#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <array>
#include <cassert>
#include <cstdio>

using Context = ebi_rt_context;
using Handle = ebi_rt_handle;
using Size = uint64_t;
using Byte = uint8_t;

extern "C" {
int ebi_14_offset_updates_set_2(Handle*, Context*, Handle, const Byte*, Size);
int ebi_14_offset_updates_set_3(Handle*, Context*, Handle, Size, const Byte*, Size);
int ebi_14_offset_updates_via_3(Handle*, Context*, Handle, Size, const Byte*, Size);
int __real_ebi_rt_v1_write(Context*, Handle, Size, const Byte*, Size);
int __real_ebi_rt_v1_drop(Context*, Handle);
}

namespace {
constexpr Size capacity = 5;
constexpr Byte payload[]{0, 53, 255, 1, 9, 87};
constexpr Byte first = 41, last = 0, sentinel = 202;

struct Event {
    Context* ctx;
    Handle owner;
    Size storage, offset;
    const Byte* data;
    Size size;
    int status;
    unsigned writes{}, drops{};
} event;

Size backing(Context* ctx, Handle owner) {
    Size result{};
    assert(!ebi_rt_test_storage(&result, ctx, owner));
    return result;
}

void inspect(Context* ctx, Handle owner, bool committed) {
    assert(ctx == event.ctx && owner == event.owner && backing(ctx, owner) == event.storage);
    for (Size i = 0; i < capacity; ++i) {
        const bool changed = committed && i >= event.offset && i - event.offset < event.size;
        Byte byte = sentinel;
        int status = ebi_rt_v1_load_u8(&byte, ctx, owner, i);
        if (changed)
            assert(!status && byte == payload[i - event.offset]);
        else if (i == 0 || i == capacity - 1)
            assert(!status && byte == (i ? last : first));
        else
            assert(status == EBI_RT_BADARG && byte == sentinel);
    }
}

using Entry = decltype(&ebi_14_offset_updates_set_3);

void exercise(Entry dynamic, Size offset, Size size, int fault = 0) {
    Context* ctx{};
    Handle owner{}, neighbor{}, result = UINT64_MAX;
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, capacity + 1, capacity));
    assert(!ebi_rt_v1_alloc(&neighbor, ctx, 1));
    assert(!ebi_rt_v1_alloc_uninit(&owner, ctx, capacity));
    assert(!__real_ebi_rt_v1_write(ctx, neighbor, 0, &sentinel, 1));
    assert(!__real_ebi_rt_v1_write(ctx, owner, 0, &first, 1));
    assert(!__real_ebi_rt_v1_write(ctx, owner, capacity - 1, &last, 1));
    auto other = backing(ctx, neighbor);
    bool fits = offset <= capacity && size <= capacity - offset;
    int status = fits ? fault : EBI_RT_BOUNDS;
    event = {ctx, owner, backing(ctx, owner), offset, size ? payload : nullptr, size, status};
    assert(other != event.storage);
    auto invoke = [&](Handle* out, Context* context, const Byte* data, Size length) {
        if (dynamic)
            return dynamic(out, context, owner, offset, data, length);
        assert(!offset);
        return ebi_14_offset_updates_set_2(out, context, owner, data, length);
    };
    auto call = [&](Handle* out, Context* context) {
        return invoke(out, context, event.data, size);
    };
    // Reject malformed spans, missing slots and missing contexts before owner transfer.
    assert(invoke(&result, ctx, nullptr, 1) == 2);
    assert(invoke(&result, ctx, payload, Size{1} << 63) == 2);
    assert(invoke(&result, ctx, reinterpret_cast<const Byte*>(UINTPTR_MAX - 1), 2) == 2);
    assert(call(nullptr, ctx) == 2 && call(&result, nullptr) == 2 && call(nullptr, nullptr) == 2);
    assert(result == UINT64_MAX && !event.writes && !event.drops);
    inspect(ctx, owner, false);
    if (fault && fault <= EBI_RT_TRAP)
        assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_WRITE, fault));
    constexpr std::array expected{0, 11, 12, 3, 2, 8, 9, 7, 10, 10};
    assert(call(&result, ctx) == expected.at(status));
    assert(event.writes == 1 && event.drops == unsigned(status != 0));
    assert(result == (status ? UINT64_MAX : owner));
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_stats(&stats, ctx));
    assert(stats.allocations == 2 && stats.releases == event.drops);
    assert(stats.implicit_drops == event.drops && !stats.explicit_frees && !stats.snapshots);
    assert(stats.copied_bytes == 3 + (status ? 0 : size));
    assert(stats.charged_bytes == 1 + (status ? 0 : capacity));
    if (!status) {
        inspect(ctx, result, true);
        assert(!ebi_rt_v1_free(ctx, result));
    }
    Byte byte{};
    assert(other == backing(ctx, neighbor));
    assert(!ebi_rt_v1_load_u8(&byte, ctx, neighbor, 0) && byte == sentinel);
    // Reuse the exact quota and check that the old generation stays retired.
    Handle next{};
    assert(!ebi_rt_v1_alloc(&next, ctx, capacity) && next != owner);
    assert(ebi_rt_v1_check_range(ctx, owner, 0, 0) == EBI_RT_CLOSED);
    assert(!ebi_rt_v1_free(ctx, next) && !ebi_rt_v1_free(ctx, neighbor));
    assert(!ebi_rt_v1_stats(&stats, ctx) && !stats.live_handles && !stats.charged_bytes);
    assert(stats.allocations == stats.releases && !stats.exit_reclaims);
    ebi_rt_v1_context_destroy(ctx);
}
} // namespace

extern "C" int __wrap_ebi_rt_v1_write(Context* ctx, Handle owner, Size offset, const Byte* data,
                                      Size size) {
    assert(++event.writes == 1 && !event.drops);
    assert(offset == event.offset && data == event.data && size == event.size);
    inspect(ctx, owner, false);
    // Exercise statuses outside the runtime's injection API as well.
    int status = event.status > EBI_RT_TRAP
                     ? event.status
                     : __real_ebi_rt_v1_write(ctx, owner, offset, data, size);
    assert(status == event.status);
    inspect(ctx, owner, !status);
    return status;
}

extern "C" int __wrap_ebi_rt_v1_drop(Context* ctx, Handle owner) {
    assert(event.status && event.writes == 1 && ++event.drops == 1);
    inspect(ctx, owner, false);
    return __real_ebi_rt_v1_drop(ctx, owner);
}

int main() {
    for (Size size = 0; size <= sizeof(payload); ++size)
        exercise(nullptr, 0, size);
    for (auto entry : {ebi_14_offset_updates_set_3, ebi_14_offset_updates_via_3}) {
        for (Size offset : std::array<Size, 10>{0, 1, 2, 3, 4, 5, 6, (Size{1} << 32) + 1,
                                                Size{1} << 63, UINT64_MAX})
            for (Size size = 0; size <= sizeof(payload); ++size)
                exercise(entry, offset, size);
        for (int fault = 1; fault <= EBI_RT_WAITING; ++fault)
            exercise(entry, 2, 2, fault);
    }
    std::puts("ok");
}
