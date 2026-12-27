// Exercise all static arities with dynamic payloads, failures and projections.
#include "ebi_runtime.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

using I = int32_t;
using Ctx = ebi_rt_context;
using Row = std::array<I, 4>;
using Entry = I(I*, Ctx*, I, I, I, I, I);

extern "C" {
Entry ebi_6_matrix_all0_5, ebi_6_matrix_all1_5, ebi_6_matrix_all2_5, ebi_6_matrix_all3_5,
    ebi_6_matrix_all4_5;
Entry ebi_6_matrix_seq0_5, ebi_6_matrix_seq1_5, ebi_6_matrix_seq2_5, ebi_6_matrix_seq3_5,
    ebi_6_matrix_seq4_5;
Entry ebi_6_matrix_mixed_5, ebi_6_matrix_heterogeneous_5;
I ebi_6_matrix_ordinary_2(I*, Ctx*, I, I);
I ebi_6_matrix_empty_0(I*, Ctx*);
I ebi_6_matrix_bytes_all_0(I*, Ctx*);
I ebi_6_matrix_bytes_ap_0(I*, Ctx*);
I ebi_6_matrix_optional_3(I*, Ctx*, I, I, I);
I ebi_6_matrix_custom_4(I*, Ctx*, I, I, I, I);
I __real_ebi_rt_v1_alloc(ebi_rt_handle*, Ctx*, uint64_t);
}

namespace {
constexpr I badarith = 1, badarg = 2, trap = 7;
std::string events;
size_t fault;

// A failure at any allocation must stop evaluation right there and leave
// the caller's output slot untouched, even after an earlier Result error.
template <class... Args>
void probe(std::string_view trace, I expected, I value, I (*entry)(I*, Ctx*, Args...),
           Args... args) {
    for (fault = 0; fault <= trace.size(); ++fault) {
        Ctx* ctx{};
        assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 9, 9));
        events.clear();
        I slot[] = {52, 97, 61};
        const I status = entry(slot + 1, ctx, args...);
        const auto prefix = trace.substr(0, fault ? fault : trace.size());
        const I code = fault ? trap : expected;
        if (events != prefix || status != code || slot[1] != (code ? 97 : value)) {
            std::fprintf(stderr, "fault %zu, expected [%.*s] %d %d, got [%s] %d %d\n", fault,
                         int(prefix.size()), prefix.data(), code, code ? 97 : value, events.c_str(),
                         status, slot[1]);
            std::abort();
        }
        assert(slot[0] == 52 && slot[2] == 61);
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, ctx));
        const size_t completed = fault ? fault - 1 : trace.size();
        assert(stats.allocations == completed && stats.explicit_frees == completed &&
               stats.releases == completed);
        uint64_t bytes{};
        for (char marker : trace.substr(0, completed))
            bytes += marker - '0';
        assert(stats.zeroed_bytes == bytes && !stats.live_handles && !stats.charged_bytes &&
               !stats.active_blocks && !stats.copied_bytes);
        std::printf("%zu %s %d %d\n", fault, events.c_str(), status, slot[1]);
        ebi_rt_v1_context_destroy(ctx);
    }
}

void matrix(const Row& values, const Row& errors) {
    Entry* all[] = {ebi_6_matrix_all0_5, ebi_6_matrix_all1_5, ebi_6_matrix_all2_5,
                    ebi_6_matrix_all3_5, ebi_6_matrix_all4_5};
    Entry* seq[] = {ebi_6_matrix_seq0_5, ebi_6_matrix_seq1_5, ebi_6_matrix_seq2_5,
                    ebi_6_matrix_seq3_5, ebi_6_matrix_seq4_5};
    for (I n = 0; n <= 4; ++n) {
        auto trace = std::string_view("1234").substr(0, n);
        for (I mask = 0; mask < (1 << n); ++mask) {
            Row input = values;
            I first = 0;
            for (I i = 0; i < n; ++i) {
                if (mask & (1 << i)) {
                    input[i] = 11 + i;
                    if (!first)
                        first = errors[i];
                }
            }
            for (auto entry : {all[n], seq[n]})
                for (I pos = 0; pos < (n && !first ? n : 1); ++pos)
                    probe(trace, first, n ? values[pos] : 73, entry, input[0], input[1], input[2],
                          input[3], pos + 1);
        }
    }
    // Reversing the reasons separates first-error selection from numeric priority.
    for (auto entry : {all[4], seq[4]})
        probe("1234", errors[3], 0, entry, 14, 13, 12, 11, 1);

    // The nested pair occupies a single field and the boolean has its own width.
    for (auto entry : {ebi_6_matrix_mixed_5, ebi_6_matrix_heterogeneous_5}) {
        Row expected = {values[0], values[1], values[2] > 0, values[3]};
        for (I i = 0; i < 4; ++i)
            probe("3", 0, expected[i], entry, values[0], values[1], values[2], values[3], i + 1);
        probe("3", errors[2], 0, entry, values[0], values[1], values[2], 13, 1);
    }
}

void choice(const Row& errors) {
    // All three inputs precede pure (5) and each actual ap (6, 7 or 8).
    for (I mask = 0; mask < 8; ++mask) {
        std::string trace = "1235";
        I last = 0;
        Row input = {71, -16, 90};
        for (I i = 0; i < 3; ++i) {
            if (mask & (1 << i)) {
                input[i] = 11 + i;
                last = errors[i];
                trace += '7';
            } else
                trace += last ? '8' : '6';
        }
        for (I i = 0; i < (last ? 1 : 3); ++i)
            probe(trace, last, input[i], ebi_6_matrix_custom_4, input[0], input[1], input[2],
                  i + 1);
    }
    // The second ap throws despite an earlier error. The third input has
    // already been evaluated, but its ap must never execute.
    probe("123579", badarith, 0, ebi_6_matrix_custom_4, 11, 99, 13, 1);
    probe("123564", badarg, 0, ebi_6_matrix_custom_4, 7, 98, 99, 1);
    probe("12354", badarg, 0, ebi_6_matrix_custom_4, 98, 99, 98, 1);
    probe("12359", badarith, 0, ebi_6_matrix_custom_4, 99, 98, 99, 1);
}
} // namespace

extern "C" I __wrap_ebi_rt_v1_alloc(ebi_rt_handle* out, Ctx* ctx, uint64_t amount) {
    assert(amount >= 1 && amount <= 9);
    events.push_back(char('0' + amount));
    if (events.size() == fault)
        return EBI_RT_TRAP;
    return __real_ebi_rt_v1_alloc(out, ctx, amount);
}

int main(int argc, char** argv) {
    assert(argc == 5);
    Row errors{};
    for (int i = 0; i < 4; ++i)
        errors[i] = std::atoi(argv[i + 1]);
    matrix({INT32_MIN, 72, -17, INT32_MAX}, errors);
    matrix({91, INT32_MIN, INT32_MAX, -81}, errors);
    choice(errors);
    probe("1", errors[0], 0, ebi_6_matrix_ordinary_2, 11, 12);
    probe("12", errors[1], 0, ebi_6_matrix_ordinary_2, 3, 12);
    probe("12", 0, 4, ebi_6_matrix_ordinary_2, 7, 4);
    probe("", 0, 83, ebi_6_matrix_empty_0);
    probe("", 0, 7, ebi_6_matrix_bytes_all_0);
    probe("", 0, 8, ebi_6_matrix_bytes_ap_0);
    for (I x : {0, 41})
        for (I y : {0, -16})
            for (I pos : {1, 2})
                probe("", 0, x && y ? (pos == 1 ? x : y) : 0, ebi_6_matrix_optional_3, x, y, pos);
}
