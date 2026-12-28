#include "permissions/cell_trace.hpp"

using Match = int32_t(Word*, Context*, Word, uint8_t);
using Forward = int32_t(Word*, Context*, Word, Word, uint8_t);
extern "C" {
Forward ebi_7_passing_consume_3, ebi_7_passing_mutual_3, ebi_7_passing_shared_3,
    ebi_7_passing_write_3, ebi_7_passing_guarded_3;
Entry ebi_7_passing_miss_1;
Match ebi_4_pats_owned_2, ebi_4_pats_borrowed_2, ebi_4_pats_both_2;
Match ebi_5_panic_owned_2, ebi_5_panic_borrowed_2, ebi_5_panic_both_2;
Entry ebi_6_higher_raw_1, ebi_6_higher_mapped_1, ebi_6_higher_applied_1, ebi_6_higher_anonymous_1,
    ebi_6_higher_read_1, ebi_6_higher_temporary_1, ebi_6_higher_direct_1, ebi_11_permissions_run_1,
    ebi_6_errors_run_1, ebi_6_errors_success_1, ebi_6_errors_failure_1;
}

int main(int argc, char** argv) {
    assert(argc == 5);
    const int clause = std::atoi(argv[4]);
    const int mismatch = std::atoi(argv[2]);
    const int raised = std::atoi(argv[3]);
    const int trap = std::atoi(argv[1]);
    for (auto entry : {ebi_6_higher_raw_1, ebi_6_higher_direct_1, ebi_6_higher_applied_1,
                       ebi_6_higher_mapped_1, ebi_6_higher_anonymous_1, ebi_6_errors_failure_1}) {
        fault(entry, EBI_RT_TEST_CELL_TAKE, trap);
        for (Word n : {0u, 1u, 42u, UINT32_MAX})
            exercise(entry, {1, 0, 0, 1, ""}, 0, n, n);
    }
    for (auto entry : {ebi_6_errors_run_1, ebi_6_errors_success_1, ebi_6_higher_temporary_1})
        fault(entry, EBI_RT_TEST_CELL_LOAD, trap);
    for (unsigned point : {EBI_RT_TEST_CELL_LOAD, EBI_RT_TEST_CELL_STORE, EBI_RT_TEST_CELL_TAKE})
        fault(ebi_11_permissions_run_1, point, trap);
    for (Word n : {0u, 1u, 42u, UINT32_MAX}) {
        exercise(ebi_7_passing_miss_1, {1, 0, 0, 1, ""}, clause, 0, n);
        for (unsigned swap : {0u, 1u}) {
            auto other = ~n;
            auto selected = swap ? other : n;
            for (auto entry :
                 {ebi_7_passing_consume_3, ebi_7_passing_mutual_3, ebi_7_passing_guarded_3})
                exercise(entry, {2, 0, 0, 1, swap ? "1" : "2", 8}, 0, selected, n, other, swap);
            exercise(ebi_7_passing_shared_3, {2, 1, 0, 0, "21", 8}, 0, selected, n, other, swap);
            exercise(ebi_7_passing_write_3, {2, 0, 1, 1, "2", 8}, 0, swap ? n : 7u, n, other, swap);
        }
        exercise(ebi_4_pats_owned_2, {1, 0, 0, 1, ""}, 0, n, n, 1);
        exercise(ebi_4_pats_owned_2, {1, 0, 0, 0, "1"}, mismatch, 0, n, 0);
        exercise(ebi_4_pats_borrowed_2, {1, 1, 0, 1, ""}, 0, n, n, 1);
        exercise(ebi_4_pats_borrowed_2, {1, 0, 0, 1, ""}, mismatch, 0, n, 0);
        exercise(ebi_4_pats_both_2, {2, 0, 0, 2, "", 8}, 0, n, n, 1);
        exercise(ebi_4_pats_both_2, {2, 0, 0, 0, "21", 8}, mismatch, 0, n, 0);
        exercise(ebi_5_panic_owned_2, {1, 0, 0, 1, ""}, 0, n, n, 1);
        exercise(ebi_5_panic_owned_2, {1, 0, 0, 0, "1"}, raised, 0, n, 0);
        exercise(ebi_5_panic_borrowed_2, {1, 1, 0, 1, ""}, 0, n, n, 1);
        exercise(ebi_5_panic_borrowed_2, {1, 0, 0, 0, "1"}, raised, 0, n, 0);
        exercise(ebi_5_panic_both_2, {2, 0, 0, 2, "", 8}, 0, n, n, 1);
        exercise(ebi_5_panic_both_2, {2, 0, 0, 0, "21", 8}, raised, 0, n, 0);
        exercise(ebi_6_higher_read_1, {1, 1, 0, 1, ""}, 0, n, n);
        exercise(ebi_6_higher_temporary_1, {2, 1, 0, 1, "1"}, 0, n, n);
        exercise(ebi_11_permissions_run_1, {2, 4, 2, 2, ""}, 0, 8, n);
        exercise(ebi_6_errors_success_1, {1, 1, 0, 0, "1"}, 0, n, n);
        if (n)
            exercise(ebi_6_errors_run_1, {1, 1, 0, 0, "1"}, 0, n, n);
        else
            exercise(ebi_6_errors_run_1, {1, 0, 0, 1, ""}, 0, n, n);
    }
}
