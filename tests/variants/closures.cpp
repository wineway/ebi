// Drive both derived operations through live and inactive closure fields.
#include "ebi_runtime.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

using I = int32_t;
using B = uint8_t;
using Context = ebi_rt_context;
extern "C" {
I ebi_8_closures_map_option_3(I*, Context*, I, I, I);
I ebi_8_closures_ap_option_3(I*, Context*, I, I, I);
I ebi_8_closures_map_result_3(B*, Context*, I, I, I);
I ebi_8_closures_ap_result_3(B*, Context*, I, I, I);
I ebi_8_closures_twice_2(__int128*, Context*, I, I);
I ebi_8_closures_nested_2(B*, Context*, I, I);
I __real_ebi_rt_v1_alloc(ebi_rt_handle*, Context*, uint64_t);
}

namespace {
std::string events;
size_t failAt;
unsigned observations;

template <class T, class Run>
void probe(std::string_view trace, I status, int64_t expected, Run run) {
    for (failAt = 0; failAt <= trace.size(); ++failAt) {
        Context* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 8, 8));
        T result[] = {13, 99, 17};
        events.clear();
        const I code = run(result + 1, ctx);
        assert(code == (failAt ? 7 : status));
        assert(result[0] == 13 && result[1] == (code ? 99 : expected) && result[2] == 17);
        assert(events == trace.substr(0, failAt ? failAt : trace.size()));
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        const size_t completed = failAt ? failAt - 1 : trace.size();
        assert(stats.allocations == completed && stats.explicit_frees == completed &&
               stats.releases == completed);
        uint64_t zeroed{};
        for (char c : trace.substr(0, completed))
            zeroed += c - '0';
        assert(stats.zeroed_bytes == zeroed && !stats.copied_bytes && !stats.live_handles &&
               !stats.active_blocks && !stats.charged_bytes);
        ebi_rt_v1_context_destroy(ctx);
        ++observations;
    }
}
} // namespace

extern "C" I __wrap_ebi_rt_v1_alloc(ebi_rt_handle* out, Context* ctx, uint64_t size) {
    assert(size >= 1 && size <= 4);
    events.push_back(char('0' + size));
    if (failAt == events.size())
        return EBI_RT_TRAP;
    return __real_ebi_rt_v1_alloc(out, ctx, size);
}

int main(int argc, char** argv) {
    assert(argc == 3 || argc == 4);
    const bool reverse = argc == 4 && std::string_view(argv[3]) == "reverse";
    const bool nested = argc == 4 && std::string_view(argv[3]) == "nested-alloc";
    const I denied = std::atoi(argv[1]), missing = std::atoi(argv[2]);
    assert(denied != missing && denied >= 16 && missing >= 16);
    const std::pair<I, I> cases[] = {
        {0, 0}, {1, -2}, {-1, 1}, {1, 55}, {INT32_MIN, INT32_MAX}, {INT32_MAX, INT32_MIN}};
    for (auto [i, t] : cases) {
        // Two applications of the same lambda source with distinct bindings.
        probe<__int128>("", 0, 2 * (int64_t(i) - t), [&](auto* out, Context* c) {
            return ebi_8_closures_twice_2(out, c, i, t);
        });
        probe<B>(nested ? "113" : "13", 0, t > i,
                 [&](B* out, Context* c) { return ebi_8_closures_nested_2(out, c, i, t); });

        for (I flag : {0, 1, 2, 3, 4}) {
            bool noValue = flag == 0 || flag == 2;
            bool noFunction = flag == 2 || flag == 3;
            // Flag 2 fails in both arguments. The second is evaluated, then
            // the first failure is returned. Neither body may run.
            auto map = noValue ? "12" : "123";
            auto ap = noFunction ? "42" : noValue ? "12" : "123";
            I threshold = flag == 4 ? 0 : t == 55 ? -5 : t;
            probe<I>(map, 0, noValue ? -1 : i > t, [&](I* out, Context* c) {
                return ebi_8_closures_map_option_3(out, c, flag, i, t);
            });
            bool comparison = reverse && flag == 4 ? i < threshold : i > threshold;
            probe<I>(ap, 0, noFunction || noValue ? -1 : comparison, [&](I* out, Context* c) {
                return ebi_8_closures_ap_option_3(out, c, flag, i, t);
            });
            probe<B>(map, noValue ? missing : 0, i > t, [&](B* out, Context* c) {
                return ebi_8_closures_map_result_3(out, c, flag, i, t);
            });
            probe<B>(ap,
                     noFunction ? denied
                     : noValue  ? missing
                                : 0,
                     i > threshold, [&](B* out, Context* c) {
                         return ebi_8_closures_ap_result_3(out, c, flag, i, t);
                     });
        }
    }
    std::printf("%u observations\n", observations);
}
