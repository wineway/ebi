// The same scalar representation can have observable pure/bind effects.
// Exercise both ABIs on identical inputs, injecting a trap at every mark.
#if EFFECTS
#include "variants/alloc_trace.hpp"
using Entry = I(uint8_t*, Ctx*, I);
#else
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
using I = int32_t;
using Entry = I(uint8_t*, I);
#endif

extern "C" {
Entry ebi_13_identity_cost_direct_1, ebi_13_identity_cost_via_hkt_1,
    ebi_13_identity_cost_explicit_1, ebi_13_identity_cost_statement_1, ebi_13_identity_cost_field_1,
    ebi_13_identity_cost_mapped_1, ebi_13_identity_cost_applied_1,
    ebi_13_identity_cost_argument_1, ebi_13_identity_cost_result_1, ebi_13_identity_cost_joined_1,
    ebi_13_identity_cost_guarded_1, ebi_13_identity_cost_mixed_1;
#if EFFECTS
Entry ebi_13_identity_cost_direct_ap_1;
#endif
}

int main(int argc, char** argv) {
    assert(argc > 1);
    for (int i = 1; i < argc; ++i) {
        auto x = static_cast<I>(std::strtol(argv[i], nullptr, 10));
        for (auto fn : {ebi_13_identity_cost_direct_1, ebi_13_identity_cost_via_hkt_1,
                        ebi_13_identity_cost_explicit_1, ebi_13_identity_cost_statement_1,
                        ebi_13_identity_cost_field_1, ebi_13_identity_cost_mapped_1,
                        ebi_13_identity_cost_applied_1, ebi_13_identity_cost_argument_1,
                        ebi_13_identity_cost_result_1, ebi_13_identity_cost_joined_1,
                        ebi_13_identity_cost_guarded_1, ebi_13_identity_cost_mixed_1}) {
#if EFFECTS
            const char* events = fn == ebi_13_identity_cost_applied_1 ? "6556" : "656";
            if (fn == ebi_13_identity_cost_mixed_1 && !x)
                events = "56";
            run<uint8_t>(events, 0, x > 0, fn, x);
#else
            uint8_t result = 0xa5;
            assert(fn(nullptr, x) == 2);
            assert(fn(&result, x) == 0 && result == (x > 0));
#endif
        }
#if EFFECTS
        run<uint8_t>("6556", 0, x > 0, ebi_13_identity_cost_direct_ap_1, x);
#endif
    }
}
