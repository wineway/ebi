#include "ebi_runtime.h"

#include <charconv>
#include <cstdio>
#include <string_view>

// Declared in the generated relay.abi.json, including the result-slot type.
extern "C" uint32_t ebi_5_relay_main_0(ebi_rt_binary*, ebi_rt_context*);

int main(int argc, char** argv) {
    uint64_t quota = 1024;
    if (argc == 2) {
        std::string_view value(argv[1]);
        auto end = value.data() + value.size();
        auto [last, error] = std::from_chars(value.data(), end, quota);
        if (error != std::errc{} || last != end) return 2;
    } else if (argc > 2) {
        return 2;
    }
    ebi_rt_context* context{};
    if (ebi_rt_v1_context_create(&context, EBI_RT_ABI_V1, quota, 1024)) return 1;
    ebi_rt_binary result{};
    auto status = ebi_5_relay_main_0(&result, context);
    ebi_rt_stats stats{};
    // Check before context exit, which would reclaim any leaked handles.
    bool clean = !ebi_rt_v1_stats(&stats, context) && !stats.live_handles &&
                 !stats.charged_bytes && !stats.active_blocks;
    ebi_rt_v1_context_destroy(context);
    if (status != 0) {
        std::fprintf(stderr, "Ebi status %u\n", status);
        return clean ? 1 : 3;
    }
    // A frozen snapshot is independent of its originating context.
    bool written = std::fwrite(result.data, 1, result.size, stdout) == result.size;
    ebi_rt_v1_release_binary(&result);
    return clean && written ? 0 : 3;
}
