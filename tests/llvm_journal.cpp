// The custom journal combines two counters in order. A derived ap
// combines its function with the mapped value, which includes pure.
#include "variants/alloc_trace.hpp"

using U = uint32_t;
using Entry = I(U*, Ctx*, U, U);

extern "C" {
Entry ebi_6_ledger_direct_2, ebi_6_ledger_explicit_2, ebi_6_ledger_statement_2,
    ebi_6_ledger_field_2, ebi_6_ledger_chain_2, ebi_6_ledger_direct_map_2, ebi_6_ledger_mapped_2,
    ebi_6_ledger_direct_ap_2, ebi_6_ledger_applied_2;
}

int main() {
    for (U n : {0u, 1u, 2u, 5u, 82u, UINT32_MAX})
        for (U d : {0u, 1u, 7u, 30u, UINT32_MAX}) {
            auto exercise = [&](Entry* fn, const char* events, U count, U value) {
                run<U>(events, value ? 0 : 1, value ? count / value : 0, fn, n, d);
            };
            for (auto fn : {ebi_6_ledger_direct_2, ebi_6_ledger_explicit_2,
                            ebi_6_ledger_statement_2, ebi_6_ledger_field_2, ebi_6_ledger_chain_2})
                exercise(fn, "152", n / 2 + d / 2, n / 4 + d / 2);
            for (auto fn : {ebi_6_ledger_direct_map_2, ebi_6_ledger_mapped_2})
                exercise(fn, "156", n / 2 + 4, n / 4 + d / 2);
            for (auto fn : {ebi_6_ledger_direct_ap_2, ebi_6_ledger_applied_2})
                exercise(fn, "1556", d / 2 + (n / 2 + 4) / 2, n / 4);
        }
}
