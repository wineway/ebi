#include "ebi_runtime.h"
#include "tests/ebi_runtime_test.h"

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

using Ctx = ebi_rt_context;
using Status = int32_t;
using Int = __int128_t;

extern "C" {
Status ebi_10_view_bytes_probe_3(uint8_t*, Ctx*, Int, Int, Int);
Status ebi_10_view_bytes_extent_2(uint64_t*, Ctx*, Int, Int);
Status ebi_10_view_bytes_bound_1(uint8_t*, Ctx*, Int);
Status ebi_10_view_bytes_direct_0(uint8_t*, Ctx*);
Status ebi_10_view_bytes_nested_3(uint8_t*, Ctx*, Int, Int, Int);
Status ebi_10_view_bytes_regional_2(uint8_t*, Ctx*, Int, Int);
Status ebi_10_view_bytes_incoming_1(uint8_t*, Ctx*, const uint8_t*, uint64_t);
}

namespace {
enum Backing { Heap, Arena, Input };
struct Costs {
    uint64_t writes;
    Backing backing = Heap;
    Status readFault{};
};

template <class Result, class... Params, class... Args>
void run(const std::string& name, Status (*fn)(Result*, Ctx*, Params...), Status expected,
         uint64_t value, Costs costs, Args... args) {
    Ctx* ctx{};
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, 8))
        throw std::runtime_error(name + " context");
    std::unique_ptr<Ctx, decltype(&ebi_rt_v1_context_destroy)> guard(ctx,
                                                                     ebi_rt_v1_context_destroy);
    if (costs.readFault && ebi_rt_test_fail_next(ctx, EBI_RT_TEST_READ, costs.readFault))
        throw std::runtime_error(name + " inject");
    Result result = 197;
    Status status = fn(&result, ctx, args...);
    if (status != expected || result != (expected ? 197 : value))
        throw std::runtime_error(name + " status=" + std::to_string(status) +
                                 " result=" + std::to_string(result));

    // Check the exact ownership and payload cost before context teardown.
    ebi_rt_stats s{};
    if (ebi_rt_v1_stats(&s, ctx) || s.active_blocks || s.live_handles || s.charged_bytes ||
        s.active_bytes || s.exit_reclaims || s.allocations != (costs.backing != Input) ||
        s.releases != s.allocations || s.implicit_drops != (costs.backing == Heap) ||
        s.arena_closes != (costs.backing == Arena) || s.snapshots || s.freezes ||
        s.copied_bytes != costs.writes)
        throw std::runtime_error(name + " unexpected cleanup or copy");
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2)
        return 2;
    const Status bounds = std::stoi(argv[1]);
    constexpr Status badarg = 2, noMatch = 3, trap = 7, notOwner = 8, closed = 9;
    constexpr Int wide = Int(1) << 64;
    auto probe = ebi_10_view_bytes_probe_3;
    run("raw", probe, 0, 255, {5}, 1, 3, 2);
    run("second interval", probe, 0, 40, {5}, 5, 2, 1);
    run("interior gap", probe, badarg, 0, {5}, 1, 6, 0);
    run("bounds before gap", probe, bounds, 0, {5}, 0, 9, 0);
    run("negative offset", probe, bounds, 0, {5}, -1, 1, 0);
    run("negative count", probe, bounds, 0, {5}, 1, -1, 0);
    run("negative index", probe, bounds, 0, {5}, 1, 2, -1);
    run("wide offset", probe, bounds, 0, {5}, wide + 1, 2, 0);
    run("wide count", probe, bounds, 0, {5}, 1, wide + 2, 0);
    run("wide index", probe, bounds, 0, {5}, 1, 2, wide + 1);
    run("overflow", probe, bounds, 0, {5}, 2, wide - 1, 0);
    run("read trap", probe, trap, 0, {5, Heap, EBI_RT_TRAP}, 1, 2, 0);
    run("read closed", probe, closed, 0, {5, Heap, EBI_RT_CLOSED}, 1, 2, 0);
    run("read foreign", probe, notOwner, 0, {5, Heap, EBI_RT_NOT_OWNER}, 1, 2, 0);
    run("read badarg", probe, badarg, 0, {5, Heap, EBI_RT_BADARG}, 1, 2, 0);
    run("read bounds", probe, bounds, 0, {5, Heap, EBI_RT_BOUNDS}, 1, 2, 0);
    run("no invalid read", probe, bounds, 0, {5, Heap, EBI_RT_TRAP}, 1, 2, 2);
    run("empty read", probe, bounds, 0, {5, Heap, EBI_RT_TRAP}, 8, 0, 0);

    auto extent = ebi_10_view_bytes_extent_2;
    run("length", extent, 0, 2, {2}, 1, 2);
    run("length over gap", extent, badarg, 0, {2}, 1, 3);
    run("empty end", extent, 0, 0, {2}, 8, 0);
    run("empty past end", extent, bounds, 0, {2}, 9, 0);
    run("empty gap", extent, 0, 0, {2}, 4, 0);

    auto bound = ebi_10_view_bytes_bound_1;
    run("bound", bound, 0, 42, {2}, 2);
    run("bound gap", bound, badarg, 0, {2}, 1);
    run("failed pattern", bound, noMatch, 0, {2}, 7);
    run("bound closed", bound, closed, 0, {2, Heap, EBI_RT_CLOSED}, 2);
    run("direct", ebi_10_view_bytes_direct_0, 0, 30, {7});
    run("get trap", ebi_10_view_bytes_direct_0, trap, 0, {6, Heap, EBI_RT_TRAP});

    auto nested = ebi_10_view_bytes_nested_3;
    run("subview", nested, 0, 30, {4}, 1, 2, 1);
    run("subview end", nested, 0, 0, {4}, 3, 0, 0);
    run("subview past end", nested, bounds, 0, {4}, 4, 0, 0);
    run("outside parent", nested, bounds, 0, {4}, 2, 2, 1);
    run("outside child", nested, bounds, 0, {4}, 1, 1, 1);

    auto regional = ebi_10_view_bytes_regional_2;
    run("arena", regional, 0, 91, {2, Arena}, 3, 1);
    run("arena gap", regional, badarg, 0, {2, Arena}, 2, 3);
    run("arena bounds", regional, bounds, 0, {2, Arena}, 5, 1);
    run("arena trap", regional, trap, 0, {2, Arena, EBI_RT_TRAP}, 2, 2);

    uint8_t input[]{44, 45};
    run("static ABI", ebi_10_view_bytes_incoming_1, 0, 45, {0, Input}, input, 2);
    run("static short", ebi_10_view_bytes_incoming_1, bounds, 0, {0, Input}, input, 1);
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
