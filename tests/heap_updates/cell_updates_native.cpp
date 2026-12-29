// Hidden checked entries are exposed only by test_llvm_probe. Inspect the
// live owner while a real store or cleanup is executing.
#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

using C = ebi_rt_context;
using H = ebi_rt_handle;
using Type = ebi_rt_cell_type;
extern "C" {
int ebi_12_cell_updates_swap8_2(H*, C*, uint8_t, H);
int ebi_12_cell_updates_swap32_2(H*, C*, H, uint32_t);
int __real_ebi_rt_v1_cell_store(C*, H, const Type*, const void*);
int __real_ebi_rt_v1_drop(C*, H);
}

namespace {
struct Event {
    C* context{};
    H input{};
    const Type* type{};
    uint32_t oldValue{}, newValue{};
    int status{};
    uint64_t backing{};
    unsigned writes{}, drops{};
} event;

void verify(C* ctx, H h, uint32_t value) {
    uint64_t ordinal{};
    uint32_t actual{};
    assert(ctx == event.context && h == event.input);
    assert(!ebi_rt_test_storage(&ordinal, ctx, h) && ordinal == event.backing);
    assert(!ebi_rt_v1_cell_load(&actual, ctx, h, event.type) && actual == value);
}

void exercise(const Type& type, uint32_t next, int status) {
    C* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, type.size, type.size));
    bool byte = type.size == 1;
    uint32_t old = next ^ (byte ? UINT8_MAX : UINT32_MAX);
    H owner{}, out = UINT64_MAX;
    assert(!ebi_rt_v1_cell_alloc(&owner, ctx, &type, &old));
    event = {ctx, owner, &type, old, next, status};
    assert(!ebi_rt_test_storage(&event.backing, ctx, owner));
    auto call = [&](H* result, C* context) {
        return byte ? ebi_12_cell_updates_swap8_2(result, context, uint8_t(next), owner)
                    : ebi_12_cell_updates_swap32_2(result, context, owner, next);
    };
    assert(call(nullptr, ctx) == 2 && call(&out, nullptr) == 2 && call(nullptr, nullptr) == 2);
    assert(!event.writes && !event.drops && out == UINT64_MAX);
    verify(ctx, owner, old);
    if (status && status <= EBI_RT_TRAP)
        assert(!ebi_rt_test_fail_next(ctx, EBI_RT_TEST_CELL_STORE, status));
    // A failed cell store reports badarg for bounds. Byte writes also have
    // a tagged bounds result whose failed 'ok' match reports badmatch.
    constexpr std::array result{0, 11, 12, 2, 2, 8, 9, 7, 10, 10};
    assert(call(&out, ctx) == result.at(status));
    assert(event.writes == 1 && event.drops == unsigned(status != 0));
    assert(out == (status ? UINT64_MAX : owner));
    if (!status) {
        verify(ctx, out, next);
        assert(!ebi_rt_v1_cell_free(ctx, out, &type));
    }
    ebi_rt_cell_stats cells{};
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_cell_stats(&cells, ctx));
    assert(cells.allocations == 1 && cells.stores == unsigned(!status));
    assert(cells.drops == event.drops && cells.frees == unsigned(!status));
    assert(!ebi_rt_v1_stats(&stats, ctx) && !stats.live_handles && !stats.charged_bytes);
    ebi_rt_v1_context_destroy(ctx);
}
} // namespace

extern "C" int __wrap_ebi_rt_v1_cell_store(C* ctx, H h, const Type* type, const void* fields) {
    assert(++event.writes == 1 && !event.drops);
    verify(ctx, h, event.oldValue);
    assert(type && type->version == EBI_RT_CELL_ABI && type->size == event.type->size &&
           type->alignment == event.type->alignment &&
           !std::strcmp(type->identity, event.type->identity) &&
           !std::strcmp(type->shape, event.type->shape));
    assert(fields);
    uint32_t actual{};
    std::memcpy(&actual, fields, type->size);
    assert(actual == event.newValue);
    // Exercise the two statuses outside the runtime's injection API too.
    int result = event.status > EBI_RT_TRAP ? event.status
                                            : __real_ebi_rt_v1_cell_store(ctx, h, type, fields);
    assert(result == event.status);
    verify(ctx, h, result ? event.oldValue : event.newValue);
    return result;
}

extern "C" int __wrap_ebi_rt_v1_drop(C* ctx, H h) {
    assert(event.status && event.writes == 1 && ++event.drops == 1);
    verify(ctx, h, event.oldValue);
    return __real_ebi_rt_v1_drop(ctx, h);
}

int main() {
    const Type byte{EBI_RT_CELL_ABI, 1, 1, "u8", "1"}, word{EBI_RT_CELL_ABI, 4, 4, "u32", "4"};
    for (uint32_t n = 0; n <= UINT8_MAX; ++n)
        exercise(byte, n, 0);
    for (uint32_t n : {0u, 1u, 255u, 256u, 0x80000000u, UINT32_MAX})
        exercise(word, n, 0);
    for (int status = 1; status <= EBI_RT_WAITING; ++status) {
        exercise(byte, 255u, status);
        exercise(word, UINT32_MAX, status);
    }
    std::puts("ok");
}
