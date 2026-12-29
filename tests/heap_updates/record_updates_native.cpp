// The test probe exposes checked entries with their hidden pointer ABI.
#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

using C = ebi_rt_context;
using H = ebi_rt_handle;
using Type = ebi_rt_cell_type;
using Image = std::array<uint8_t, 16>;

struct Packet {
    uint8_t tag, mode;
    uint32_t left, right;
    uint8_t mark;
};
static_assert(sizeof(Packet) == 16 && offsetof(Packet, left) == 4 && offsetof(Packet, mark) == 12);
using Quad = std::array<uint32_t, 4>;
struct Empty {};

extern "C" {
int ebi_14_record_updates_replace_2(H*, C*, H, const Packet*);
int ebi_14_record_updates_reverse_2(H*, C*, const Packet*, H);
int ebi_14_record_updates_packed_2(H*, C*, const Quad*, H);
int ebi_14_record_updates_empty_2(H*, C*, H, const Empty*);
int __real_ebi_rt_v1_cell_store(C*, H, const Type*, const void*);
int __real_ebi_rt_v1_drop(C*, H);
}

namespace {
struct Event {
    C* context;
    H owner;
    const Type* type;
    Image initial, next;
    int status;
    uint64_t storage{};
    unsigned stores{}, drops{};
} event;

// Read only live native fields. Host padding is deliberately nonzero.
Image snapshot(const Type& type, const void* data) {
    Image image{};
    if (std::string_view(type.shape) == "(11441)") {
        auto* src = static_cast<const uint8_t*>(data);
        std::memcpy(image.data(), src, 2);
        std::memcpy(image.data() + 4, src + 4, 9);
    } else if (type.size) {
        std::memcpy(image.data(), data, type.size);
    }
    return image;
}

void verify(H handle, const Image& expected) {
    Image actual{};
    assert(!ebi_rt_v1_cell_load(actual.data(), event.context, handle, event.type));
    assert(actual == expected);
    if (handle == event.owner) {
        uint64_t storage{};
        assert(!ebi_rt_test_storage(&storage, event.context, handle) && storage == event.storage);
    }
}

template <typename Record, typename Call>
void exercise(const Type& type, const Record& input, int status, Call call) {
    C* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 2 * type.size, type.size));
    auto next = snapshot(type, &input);
    auto old = next;
    for (auto& byte : old)
        byte ^= UINT8_MAX;
    old = snapshot(type, old.data());
    // Leave no spare quota. Even two empty records must be distinct owners.
    H owner{}, other{}, out = UINT64_MAX;
    assert(!ebi_rt_v1_cell_alloc(&other, ctx, &type, old.data()));
    assert(!ebi_rt_v1_cell_alloc(&owner, ctx, &type, old.data()) && owner != other);
    event = {ctx, owner, &type, old, next, status};
    assert(!ebi_rt_test_storage(&event.storage, ctx, owner));
    for (int mask = 0; mask < 7; ++mask)
        assert(call(mask & 1 ? &out : nullptr, mask & 2 ? ctx : nullptr, owner,
                    mask & 4 ? &input : nullptr) == 2);
    assert(!event.stores && !event.drops && out == UINT64_MAX);
    verify(owner, old);

    if (status && status <= EBI_RT_TRAP)
        assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_CELL_STORE, status));
    constexpr std::array result{0, 11, 12, 2, 2, 8, 9, 7, 10, 10};
    assert(call(&out, ctx, owner, &input) == result.at(status));
    assert(event.stores == 1 && event.drops == unsigned(status != 0));
    assert(out == (status ? UINT64_MAX : owner));
    verify(other, old);
    if (!status) {
        verify(out, next);
        assert(!ebi_rt_v1_cell_free(ctx, out, &type));
    }
    assert(ebi_rt_v1_cell_load(old.data(), ctx, owner, &type) == EBI_RT_CLOSED);
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_stats(&stats, ctx) && stats.charged_bytes == type.size &&
           stats.live_handles == 1);
    assert(!ebi_rt_v1_cell_free(ctx, other, &type));
    ebi_rt_cell_stats cells{};
    assert(!ebi_rt_v1_cell_stats(&cells, ctx));
    assert(cells.allocations == 2 && cells.stores == unsigned(!status));
    assert(cells.drops == event.drops && cells.frees == 2 - event.drops);
    assert(!ebi_rt_v1_stats(&stats, ctx) && !stats.live_handles && !stats.charged_bytes);
    assert(stats.allocations == 2 && stats.releases == 2);
    ebi_rt_v1_context_destroy(ctx);
}
} // namespace

extern "C" int __wrap_ebi_rt_v1_cell_store(C* ctx, H h, const Type* type, const void* fields) {
    assert(ctx == event.context && h == event.owner && ++event.stores == 1 && !event.drops);
    assert(type && type->version == EBI_RT_CELL_ABI && type->size == event.type->size &&
           type->alignment == event.type->alignment &&
           !std::strcmp(type->identity, event.type->identity) &&
           !std::strcmp(type->shape, event.type->shape));
    verify(h, event.initial);
    assert(fields && snapshot(*type, fields) == event.next);
    auto bytes = std::string_view(type->shape) == "(11441)" ? 11u : type->size;
    ebi_rt_stats before{}, after{};
    assert(!ebi_rt_v1_stats(&before, ctx));
    // ABI mismatch and waiting are outside the one-shot injection API.
    int status = event.status > EBI_RT_TRAP ? event.status
                                            : __real_ebi_rt_v1_cell_store(ctx, h, type, fields);
    assert(status == event.status && !ebi_rt_v1_stats(&after, ctx));
    assert(after.copied_bytes - before.copied_bytes == (status ? 0 : bytes));
    assert(after.charged_bytes == before.charged_bytes && after.allocations == before.allocations);
    verify(h, status ? event.initial : event.next);
    return status;
}

extern "C" int __wrap_ebi_rt_v1_drop(C* ctx, H h) {
    assert(ctx == event.context && h == event.owner && event.status);
    assert(event.stores == 1 && ++event.drops == 1);
    verify(h, event.initial);
    return __real_ebi_rt_v1_drop(ctx, h);
}

int main(int argc, char** argv) {
    // Identities are encoded from the fixture names by the Python driver.
    assert(argc == 5);
    Type packet{EBI_RT_CELL_ABI, 4, 16, argv[1], "(11441)"};
    Type mirror{EBI_RT_CELL_ABI, 4, 16, argv[2], "(11441)"};
    Type quad{EBI_RT_CELL_ABI, 4, 16, argv[3], "(4444)"};
    Type empty{EBI_RT_CELL_ABI, 1, 0, argv[4], "()"};
    Packet p;
    std::memset(&p, 0xa5, sizeof p);
    p.tag = 255;
    p.mode = 0;
    p.left = 0x80000001;
    p.right = 0x12345678;
    p.mark = 128;
    Quad q{0, 1, 0x80000000, UINT32_MAX};
    for (int status = 0; status <= EBI_RT_WAITING; ++status) {
        exercise(packet, p, status, ebi_14_record_updates_replace_2);
        exercise(mirror, p, status, [](H* out, C* ctx, H h, const Packet* v) {
            return ebi_14_record_updates_reverse_2(out, ctx, v, h);
        });
        exercise(quad, q, status, [](H* out, C* ctx, H h, const Quad* v) {
            return ebi_14_record_updates_packed_2(out, ctx, v, h);
        });
        exercise(empty, Empty{}, status, ebi_14_record_updates_empty_2);
    }
    std::puts("ok");
}
