#include "permissions/cell_trace.hpp"

extern "C" {
Entry ebi_6_higher_raw_1, ebi_6_higher_mapped_1, ebi_6_higher_applied_1, ebi_6_higher_anonymous_1,
    ebi_6_higher_read_1, ebi_6_higher_temporary_1, ebi_6_higher_direct_1, ebi_11_permissions_run_1,
    ebi_6_errors_run_1, ebi_6_errors_success_1, ebi_6_errors_failure_1;
}

int main(int argc, char** argv) {
    assert(argc == 2);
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
