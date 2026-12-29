#include "permissions/cell_trace.hpp"

extern "C" {
Entry ebi_7_delayed_run_1, ebi_7_delayed_ignored_1, ebi_7_delayed_read_1, ebi_7_delayed_guard_1,
    ebi_7_delayed_record_1, ebi_7_delayed_skipped_1;
}

int main(int argc, char** argv) {
    assert(argc == 3);
    auto trap = std::atoi(argv[1]), arithmetic = std::atoi(argv[2]);
    fault(ebi_7_delayed_run_1, EBI_RT_TEST_CELL_TAKE, trap);
    fault(ebi_7_delayed_read_1, EBI_RT_TEST_CELL_LOAD, trap);
    for (Word n : {0u, 1u, 42u, UINT32_MAX}) {
        exercise(ebi_7_delayed_run_1, {1, 0, 0, 1, ""}, 0, n, n);
        exercise(ebi_7_delayed_ignored_1, {1, 0, 0, 0, "1"}, 0, 42, n);
        exercise(ebi_7_delayed_read_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_7_delayed_guard_1, {1, 0, 0, !!n, n ? "" : "1"}, n ? 0 : arithmetic, n, n);
        exercise(ebi_7_delayed_record_1, {2, 0, 0, 2, "", 8}, 0, n, n);
        exercise(ebi_7_delayed_skipped_1, {2, 0, 0, 0, "21", 8}, 0, 42, n);
    }
}
