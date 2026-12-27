#include "ebi_runtime.h"

#include <charconv>
#include <cstddef>
#include <cstdio>
#include <string_view>

// heap_demo.abi.json describes the result slot for heap_demo:main/0.
struct SwapResult {
    uint32_t before;
    uint32_t after;
};
static_assert(sizeof(SwapResult) == 8 && alignof(SwapResult) == 4);
static_assert(offsetof(SwapResult, before) == 0 && offsetof(SwapResult, after) == 4);
extern "C" uint32_t ebi_9_heap_demo_main_0(SwapResult*, ebi_rt_context*);

int main(int argc, char** argv) {
    uint64_t quota = 4;
    if (argc == 2) {
        std::string_view text(argv[1]);
        const auto end = text.data() + text.size();
        auto [last, error] = std::from_chars(text.data(), end, quota);
        if (error != std::errc{} || last != end) return 2;
    } else if (argc != 1) {
        return 2;
    }

    ebi_rt_context* context{};
    if (ebi_rt_v1_context_create(&context, EBI_RT_ABI_V1, quota, 4) != EBI_RT_OK) {
        std::fputs("Cannot create the Ebi resource context\n", stderr);
        return 3;
    }
    SwapResult result{};
    const auto status = ebi_9_heap_demo_main_0(&result, context);

    // Context destruction would reclaim outstanding resources and hide leaks.
    ebi_rt_stats stats{};
    const auto read = ebi_rt_v1_stats(&stats, context);
    ebi_rt_v1_context_destroy(context);
    if (read != EBI_RT_OK || stats.charged_bytes || stats.live_handles || stats.active_blocks) {
        std::fputs("Resource cleanup check failed\n", stderr);
        return 3;
    }
    if (status != 0) {
        // Decode tagged errors using the module's atoms table.
        std::fprintf(stderr, "Ebi status %u\n", status);
        return 1;
    }
    std::printf("{ok,{%u,%u}}\n", result.before, result.after);
    return 0;
}
