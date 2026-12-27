// Run the generated code against the native runtime. Observe the identities
// on both sides of the real write call, not just the eventual frozen value.
#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>

using C = ebi_rt_context;
using H = ebi_rt_handle;
using B = ebi_rt_binary;
extern "C" {
int ebi_8_move_set_main_0(B*, C*);
int ebi_8_readback_main_0(B*, C*);
int ebi_8_renewset_main_0(B*, C*);
int ebi_12_update_paths_versions_0(B*, C*);
int ebi_12_update_paths_bounded_1(B*, C*, const uint8_t*, uint64_t);
int ebi_7_updates_add2_1(uint16_t*, C*, uint8_t);
int ebi_12_update_paths_add2_1(uint16_t*, C*, uint8_t);
int ebi_10_inline_rec_change_2(uint16_t*, C*, uint8_t, uint8_t);
int ebi_12_update_paths_previous_2(uint16_t*, C*, uint8_t, uint8_t);
int __real_ebi_rt_v1_alloc(H*, C*, uint64_t);
int __real_ebi_rt_v1_write(C*, H, uint64_t, const uint8_t*, uint64_t);
int __real_ebi_rt_v1_freeze(B*, C*, H);
int __real_ebi_rt_v1_drop(C*, H);
}

namespace {
struct Event {
    H handle;
    uint64_t backing, offset, length;
    int status;
};
struct Events {
    std::array<Event, 3> alloc;
    std::array<Event, 2> write;
    unsigned acquired{}, writes{}, drops{};
    Event freeze{};
    uint64_t copied{}, snapshots{};
} events;

uint64_t backing(C* c, H h) {
    uint64_t result{};
    assert(!ebi_rt_test_storage(&result, c, h));
    return result;
}
ebi_rt_stats stats(C* c) {
    ebi_rt_stats s{};
    assert(!ebi_rt_v1_stats(&s, c));
    return s;
}

struct Process {
    C* ctx{};
    B out{};
    explicit Process(unsigned quota) {
        events = {};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, quota, 8));
    }
    ~Process() {
        auto s = stats(ctx);
        assert(!s.live_handles && !s.charged_bytes && !s.exit_reclaims && !s.active_blocks);
        assert(!s.active_bytes && s.allocations == s.releases);
        ebi_rt_v1_release_binary(&out);
        ebi_rt_v1_context_destroy(ctx);
    }
};

void compare(int (*program)(B*, C*), unsigned quota) {
    bool renew = program == ebi_8_renewset_main_0;
    bool old = program == ebi_8_readback_main_0;
    bool fail = !quota || (renew && quota < 2);
    Process p(quota);
    auto code = program(&p.out, p.ctx);
    auto s = stats(p.ctx);
    assert(s.allocations == events.acquired && events.drops == s.implicit_drops);
    if (fail) {
        assert(code == 3 && !p.out.data && !p.out.size);
        assert(s.allocations == (quota ? 1 : 0) && s.implicit_drops == s.allocations);
        assert(!events.writes && !s.freezes && !s.copied_bytes);
        return;
    }
    assert(!code && p.out.size == 1 && p.out.data[0] == 42);
    assert(events.writes == 2 && s.allocations == (renew ? 3 : 1));
    assert(s.implicit_drops == (renew ? 2 : 0) && s.freezes == 1);
    for (unsigned i = 0; i < 2; ++i) {
        auto& write = events.write[i];
        auto& input = events.alloc[renew ? i + 1 : 0];
        assert(write.handle == input.handle && write.backing == input.backing);
        assert(write.offset == 0 && write.length == 1 && write.status == 0);
        assert((write.handle == events.alloc[0].handle) == !renew);
        assert((write.backing == events.alloc[0].backing) == !renew);
    }
    assert(events.freeze.handle == events.write[1].handle);
    assert(events.freeze.backing == events.write[1].backing);
    assert(events.snapshots == (old ? 2 : 0) && s.snapshots == events.snapshots + 1);
    assert(events.copied == 2 + events.snapshots && s.copied_bytes == events.copied + 1);
}

void bounded(unsigned count) {
    Process p(4);
    H neighbor{};
    const uint8_t sentinel = 55;
    assert(!__real_ebi_rt_v1_alloc(&neighbor, p.ctx, 1));
    assert(!__real_ebi_rt_v1_write(p.ctx, neighbor, 0, &sentinel, 1));
    auto storage = backing(p.ctx, neighbor);
    constexpr std::array<uint8_t, 3> bytes{41, 42, 43};
    auto code = ebi_12_update_paths_bounded_1(&p.out, p.ctx, bytes.data(), count);
    assert(events.writes == 2 && events.acquired == 1);
    auto& w = events.write[1];
    assert(w.handle == events.alloc[0].handle && w.backing == events.alloc[0].backing &&
           w.offset == 1 && w.length == count && storage != w.backing);
    if (count > 2) {
        assert(code == 3 && w.status == EBI_RT_BOUNDS && events.drops == 1 && !p.out.data);
        assert(stats(p.ctx).copied_bytes == 4);
    } else {
        uint8_t expected[]{7, 8, 9};
        std::memcpy(expected + 1, bytes.data(), count);
        assert(!code && !w.status && !events.drops && p.out.size == 3);
        assert(!std::memcmp(p.out.data, expected, 3));
    }
    assert(storage == backing(p.ctx, neighbor));
    B result{};
    assert(!__real_ebi_rt_v1_freeze(&result, p.ctx, neighbor));
    assert(result.size == 1 && result.data[0] == sentinel);
    ebi_rt_v1_release_binary(&result);
}

void fault(unsigned point, int status, int expected) {
    Process p(1);
    assert(!ebi_rt_test_fail_next(p.ctx, point, status));
    int code = ebi_8_move_set_main_0(&p.out, p.ctx);
    assert(code == expected && !p.out.data);
    auto s = stats(p.ctx);
    assert(s.implicit_drops == (point == EBI_RT_TEST_WRITE ? 1 : 0));
    if (point == EBI_RT_TEST_WRITE) {
        assert(events.writes == 1 && events.write[0].status == status && !s.copied_bytes);
        assert(events.drops == 1 && s.freezes == 0);
    }
    if (point == EBI_RT_TEST_FREEZE)
        assert(!events.drops && events.writes == 2 && s.freezes == 1);
}

void scalars() {
    Process p(0);
    for (unsigned i = 0; i < 256; i++) {
        for (auto add : {ebi_7_updates_add2_1, ebi_12_update_paths_add2_1}) {
            uint16_t sum{};
            assert(!add(&sum, p.ctx, i) && sum == i + 2);
        }
        for (unsigned j = 0; j < 256; j++)
            for (auto change : {ebi_10_inline_rec_change_2, ebi_12_update_paths_previous_2}) {
                uint16_t sum{};
                assert(!change(&sum, p.ctx, i, j) && sum == i + j);
            }
    }
    assert(!stats(p.ctx).allocations);
}
} // namespace

extern "C" int __wrap_ebi_rt_v1_alloc(H* out, C* c, uint64_t size) {
    int result = __real_ebi_rt_v1_alloc(out, c, size);
    if (!result)
        events.alloc.at(events.acquired++) = {*out, backing(c, *out), 0, size, 0};
    return result;
}
extern "C" int __wrap_ebi_rt_v1_write(C* c, H h, uint64_t offset, const uint8_t* data, uint64_t n) {
    auto id = backing(c, h);
    auto status = __real_ebi_rt_v1_write(c, h, offset, data, n);
    assert(backing(c, h) == id);
    events.write.at(events.writes++) = {h, id, offset, n, status};
    return status;
}
extern "C" int __wrap_ebi_rt_v1_freeze(B* out, C* c, H h) {
    events.freeze = {h, backing(c, h), 0, 0, 0};
    auto s = stats(c);
    events.snapshots = s.snapshots;
    events.copied = s.copied_bytes;
    return __real_ebi_rt_v1_freeze(out, c, h);
}
extern "C" int __wrap_ebi_rt_v1_drop(C* c, H h) {
    assert(backing(c, h));
    ++events.drops;
    auto result = __real_ebi_rt_v1_drop(c, h);
    uint64_t id{};
    assert(!result && ebi_rt_test_storage(&id, c, h) == EBI_RT_CLOSED);
    return result;
}

int main() {
    for (auto quota : {0u, 1u, 2u})
        for (auto program : {ebi_8_move_set_main_0, ebi_8_renewset_main_0, ebi_8_readback_main_0,
                             ebi_12_update_paths_versions_0})
            compare(program, quota);
    for (auto count : {0, 1, 2, 3})
        bounded(count);
    for (auto point : {EBI_RT_TEST_ALLOC, EBI_RT_TEST_PUBLISH, EBI_RT_TEST_FREEZE})
        fault(point, EBI_RT_TRAP, 7);
    constexpr std::array expected{0, 11, 12, 3, 2, 8, 9, 7};
    for (int s = EBI_RT_ENOMEM; s <= EBI_RT_TRAP; s++)
        fault(EBI_RT_TEST_WRITE, s, expected.at(s));
    scalars();
    std::puts("ok");
}
