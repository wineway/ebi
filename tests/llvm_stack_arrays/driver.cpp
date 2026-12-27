#include "ebi_runtime.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>

using Context = ebi_rt_context;
using Binary = ebi_rt_binary;
using Status = int32_t;

extern "C" {
Status ebi_8_vecslots_first_0(uint32_t*, Context*);
Status ebi_8_vecslots_tuple_byte_1(uint8_t*, Context*, uint8_t);
Status ebi_8_vecslots_filled_1(uint16_t*, Context*, uint16_t);
Status ebi_8_vecslots_ranged_1(uint8_t*, Context*, uint8_t);
Status ebi_8_vecslots_byte_at_2(uint8_t*, Context*, uint8_t, uint16_t);
Status ebi_8_vecslots_signed_1(int32_t*, Context*, int32_t);
Status ebi_8_vecslots_real_1(float*, Context*, float);
Status ebi_8_vecslots_empty_1(uint8_t*, Context*, uint8_t);
Status ebi_8_vecslots_local_length_1(uint8_t*, Context*, uint16_t);
Status ebi_8_vecslots_aligned_1(uint64_t*, Context*, uint8_t);
Status ebi_8_vecslots_seeded_1(uint8_t*, Context*, uint8_t);
Status ebi_8_vecslots_seeded_empty_1(uint8_t*, Context*, uint8_t);
Status ebi_8_bufslots_snapshot_0(Binary*, Context*);
Status ebi_8_bufslots_part_2(Binary*, Context*, uint16_t, uint16_t);
Status ebi_8_bufslots_echo_1(Binary*, Context*, const uint8_t*, uint64_t);
Status ebi_8_bufslots_duplicate_1(Binary*, Context*, const uint8_t*, uint64_t);
Status ebi_8_bufslots_failed_write_0(Binary*, Context*);
Status ebi_8_bufslots_empty_0(Binary*, Context*);
Status ebi_8_bufslots_consume_0(uint8_t*, Context*);
}

namespace {
constexpr Status success = 0, noMatch = 3, systemLimit = 12;
using Bytes = std::array<uint8_t, 4>;

void check(bool ok, std::source_location loc = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "stack arrays assertion failed in %s at line %u\n",
                     loc.function_name(), loc.line());
        std::exit(1);
    }
}

struct Run {
    Context* ctx{};
    Run(uint64_t mode, uint64_t quota) {
        // A zero independent-buffer quota makes accidental handle allocation visible.
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0) == EBI_RT_OK);
        ebi_rt_stack_config config{quota, mode, 1024 * 1024, 1024 * 1024, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }

    ebi_rt_stack_stats stats() const {
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(!s.frames && !s.used_bytes && !s.native_bytes && !s.process_bytes);
        check(!s.sync_depth && !s.native_reserved && !s.work_reserved);
        check(s.process_pushes == s.process_pops && s.native_pushes == s.native_pops);
        return s;
    }

    ~Run() {
        auto s = stats();
        check(s.peak_bytes <= s.quota);
        ebi_rt_stats resource{};
        check(ebi_rt_v1_stats(&resource, ctx) == EBI_RT_OK);
        check(!resource.live_handles && !resource.charged_bytes && !resource.allocations);
        ebi_rt_v1_context_destroy(ctx);
    }
};

void arrays(uint64_t mode, Status bounds) {
    Run run(mode, 257);
    uint32_t first{};
    check(ebi_8_vecslots_first_0(&first, run.ctx) == success && first == 1);
    auto one = run.stats();
    check(one.peak_bytes == 16 && one.process_pushes + one.native_pushes == 1);
    if (mode == EBI_RT_MODE_NONPREEMPTIVE)
        check(one.native_pushes == 1 && !one.process_allocations);
    else
        check(one.process_pushes == 1);

    uint8_t byte{};
    for (unsigned n = 0; n < 256; ++n)
        check(ebi_8_vecslots_tuple_byte_1(&byte, run.ctx, n) == success && byte == n);
    check(ebi_8_vecslots_ranged_1(&byte, run.ctx, 120) == success && byte == 120);
    uint16_t word{};
    check(ebi_8_vecslots_filled_1(&word, run.ctx, 0xabcd) == success && word == 0xabcd);
    int32_t sign{};
    check(ebi_8_vecslots_signed_1(&sign, run.ctx, INT32_MIN) == success && sign == INT32_MIN);
    float real{};
    for (float x : {-0.0f, 0.0f, 1.25f, -9.1f}) {
        check(ebi_8_vecslots_real_1(&real, run.ctx, x) == success);
        check(std::bit_cast<uint32_t>(real) == std::bit_cast<uint32_t>(x));
    }
    check(ebi_8_vecslots_local_length_1(&byte, run.ctx, 10) == success && byte == 7);
    for (unsigned i = 0; i < 257; ++i)
        check(ebi_8_vecslots_byte_at_2(&byte, run.ctx, 213, i) == success && byte == 213);
    byte = 132;
    check(ebi_8_vecslots_byte_at_2(&byte, run.ctx, 99, 257) == bounds && byte == 132);
    check(run.stats().peak_bytes == 257);
}

void quotas(uint64_t mode) {
    {
        Run run(mode, 0);
        uint8_t byte = 99;
        // Even an empty fill must first evaluate its seed, which needs one byte.
        check(ebi_8_vecslots_seeded_empty_1(&byte, run.ctx, 7) == systemLimit && byte == 99);
        check(ebi_8_vecslots_empty_1(&byte, run.ctx, 7) == success && byte == 0);
        Binary binary{};
        check(ebi_8_bufslots_empty_0(&binary, run.ctx) == success && !binary.size);
        ebi_rt_v1_release_binary(&binary);
        check(run.stats().peak_bytes == 0);
    }
    {
        // seed/1 has its own reservation, which ends before fill/2 starts.
        Run run(mode, 8);
        uint8_t byte{};
        check(ebi_8_vecslots_seeded_1(&byte, run.ctx, 197) == success && byte == 197);
        auto s = run.stats();
        check(s.peak_bytes == 8 && s.process_pushes + s.native_pushes == 2);
    }
    {
        Run run(mode, 15);
        uint32_t sentinel = 0xbeef;
        check(ebi_8_vecslots_first_0(&sentinel, run.ctx) == systemLimit && sentinel == 0xbeef);
        uint8_t byte{};
        check(ebi_8_vecslots_tuple_byte_1(&byte, run.ctx, 8) == success && byte == 8);
        check(run.stats().peak_bytes == 4);
    }
    for (uint64_t room : {19u, 20u}) {
        // One u8, three bytes of alignment, then four u32s.
        Run run(mode, room);
        uint64_t result = 999;
        Status status = ebi_8_vecslots_aligned_1(&result, run.ctx, 255);
        if (room == 19)
            check(status == systemLimit && result == 999 && run.stats().peak_bytes == 1);
        else
            check(status == success && result == 256 && run.stats().peak_bytes == 20);
    }
    {
        Run run(mode, 255);
        const uint8_t sentinel = 1;
        Binary b{&sentinel, 1};
        check(ebi_8_bufslots_snapshot_0(&b, run.ctx) == systemLimit && b.data == &sentinel &&
              b.size == 1);
        check(!run.stats().peak_bytes);
    }
}

void buffers(uint64_t mode, Status bounds) {
    Binary copy{};
    {
        Run run(mode, 256);
        auto* ctx = run.ctx;
        uint8_t result{};
        check(ebi_8_bufslots_consume_0(&result, ctx) == success && result == 1);
        auto one = run.stats();
        check(one.peak_bytes == 256 && one.process_pushes + one.native_pushes == 1);
        if (mode == EBI_RT_MODE_NONPREEMPTIVE)
            check(one.native_pushes == 1 && !one.process_allocations);
        else
            check(one.process_pushes == 1);
        Binary zero{};
        check(ebi_8_bufslots_snapshot_0(&zero, ctx) == success && zero.size == 256);
        check(std::all_of(zero.data, zero.data + zero.size, [](uint8_t b) { return !b; }));
        ebi_rt_v1_release_binary(&zero);
        check(ebi_8_bufslots_part_2(&zero, ctx, 256, 0) == success && !zero.size);
        ebi_rt_v1_release_binary(&zero);
        check(ebi_8_bufslots_part_2(&zero, ctx, 255, 2) == bounds && !zero.data && !zero.size);
        const uint8_t data[] = {1, 2, 3, 4, 5};
        check(ebi_8_bufslots_echo_1(&zero, ctx, data, 5) == noMatch && !zero.data);
        check(!run.stats().used_bytes);
        check(ebi_8_bufslots_echo_1(&copy, ctx, data, 4) == success && copy.size == 4);
        for (unsigned pass = 0; pass < 2; ++pass) {
            Binary b{};
            check(ebi_8_bufslots_duplicate_1(&b, ctx, data, 4) == success && b.size == 4);
            check(std::equal(b.data, b.data + b.size, Bytes{0, 0, 2, 3}.begin()));
            ebi_rt_v1_release_binary(&b);
            check(ebi_8_bufslots_failed_write_0(&b, ctx) == success && b.size == 4);
            check(std::equal(b.data, b.data + b.size, Bytes{0, 0, 9, 8}.begin()));
            ebi_rt_v1_release_binary(&b);
        }
    }
    // Snapshot ownership remains independent after slot reuse and context exit.
    check(std::equal(copy.data, copy.data + copy.size, Bytes{1, 2, 3, 4}.begin()));
    ebi_rt_v1_release_binary(&copy);
}
} // namespace

int main(int argc, char** argv) {
    check(argc == 3);
    for (auto mode : {EBI_RT_MODE_UNKNOWN, EBI_RT_MODE_NONPREEMPTIVE}) {
        arrays(mode, std::atoi(argv[1]));
        quotas(mode);
        buffers(mode, std::atoi(argv[2]));
    }
    std::puts("stack arrays and buffers passed");
}
