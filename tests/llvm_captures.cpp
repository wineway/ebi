#include "permissions/cell_trace.hpp"

extern "C" {
Entry ebi_8_captures_reader_1, ebi_8_captures_writer_1, ebi_8_captures_keep_take_1,
    ebi_8_captures_borrowed_1, ebi_8_captures_unused_1, ebi_8_captures_ignored_1,
    ebi_8_captures_deferred_1, ebi_8_captures_unwind_1, ebi_8_captures_nested_1,
    ebi_8_captures_chain_1, ebi_8_captures_delayed_run_1, ebi_8_captures_fields_1,
    ebi_8_captures_temporary_1, ebi_8_captures_before_entry_1, ebi_8_captures_make_late_1,
    ebi_8_captures_factories_1, ebi_8_captures_factory_read_1, ebi_8_captures_factory_take_1,
    ebi_8_captures_factory_borrow_1, ebi_8_captures_named_1, ebi_8_captures_argument_1,
    ebi_8_captures_repeated_1, ebi_8_captures_scoped_1, ebi_8_captures_pending_1,
    ebi_8_captures_recovered_1;
int32_t ebi_8_captures_mixed_2(Word*, Context*, uint8_t, Word);
int32_t ebi_8_captures_conditional_2(Word*, Context*, uint8_t, Word);
using Branch = int32_t(Word*, Context*, uint8_t, Word);
Branch ebi_8_captures_selected_2, ebi_8_captures_skipped_2, ebi_8_captures_read_or_write_2,
    ebi_8_captures_delivery_2, ebi_8_captures_selected_owner_2, ebi_8_captures_joined_2,
    ebi_8_captures_alternative_2, ebi_8_captures_published_2, ebi_8_captures_inside_2,
    ebi_8_captures_paired_2, ebi_8_captures_exposed_2, ebi_8_captures_shadow_2,
    ebi_8_captures_guarded_2;
}

int main(int argc, char** argv) {
    assert(argc == 3);
    int arithmetic = std::atoi(argv[1]);
    int trap = std::atoi(argv[2]);
    fault(ebi_8_captures_reader_1, EBI_RT_TEST_CELL_LOAD, trap);
    fault(ebi_8_captures_writer_1, EBI_RT_TEST_CELL_STORE, trap);
    fault(ebi_8_captures_deferred_1, EBI_RT_TEST_CELL_TAKE, trap);
    fault(ebi_8_captures_factory_read_1, EBI_RT_TEST_CELL_LOAD, trap);
    fault(ebi_8_captures_factory_take_1, EBI_RT_TEST_CELL_TAKE, trap);
    fault(ebi_8_captures_named_1, EBI_RT_TEST_CELL_TAKE, trap);
    fault(ebi_8_captures_argument_1, EBI_RT_TEST_CELL_TAKE, trap);
    fault(ebi_8_captures_scoped_1, EBI_RT_TEST_CELL_LOAD, trap);
    fault(ebi_8_captures_recovered_1, EBI_RT_TEST_CELL_LOAD, trap);
    for (Word n : {0u, 1u, 42u, UINT32_MAX}) {
        exercise(ebi_8_captures_inside_2, {2, 4, 0, 1, "2", 8}, 0, n, 1, n);
        exercise(ebi_8_captures_inside_2, {2, 2, 2, 1, "2", 8}, 0, n, 0, n);
        for (unsigned b : {0, 1}) {
            exercise(ebi_8_captures_paired_2, {1, 1, 0, 1, ""}, 0, b ? n : 17, b, n);
            exercise(ebi_8_captures_exposed_2, {1, 1, 0, 0, "1"}, 0, b ? n : 17, b, n);
            exercise(ebi_8_captures_shadow_2, {1, 0, 0, b, b ? "" : "1"}, 0, b ? n : 7, b, n);
            exercise(ebi_8_captures_guarded_2, {0, 0, 0, 0, ""}, 0, b ? (n ? 1 : 2) : 3, b, n);
        }
        exercise(ebi_8_captures_scoped_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_pending_1, {2, n ? 4u : 0u, 0, 0, "21", 8}, n ? 0 : arithmetic, n,
                 n);
        // A failed body releases its cell before the handler allocates
        // another one, so the single-cell quota must suffice in all cases.
        exercise(ebi_8_captures_recovered_1, {n ? 1u : 2u, n != 1, 0, 0, n ? "1" : "12"},
                 n == 1 ? arithmetic : 0, n ? n : 17, n);
        exercise(ebi_8_captures_named_1, {1, 0, 0, n == 42, n == 42 ? "" : "1"}, 0,
                 n == 42  ? n
                 : n == 1 ? 21
                          : 17,
                 n);
        exercise(ebi_8_captures_argument_1, {1, 0, 0, 1, ""}, 0, n ? 17 : 0, n);
        exercise(ebi_8_captures_repeated_1, {1, n > 1, 0, 1, ""}, 0, n, n);
        for (auto* fn :
             {ebi_8_captures_selected_2, ebi_8_captures_delivery_2, ebi_8_captures_published_2}) {
            exercise(fn, {2, 0, 0, 1, "2", 8}, 0, n, 1, n);
            exercise(fn, {2, 0, 0, 1, "1", 8}, 0, 17, 0, n);
        }
        exercise(ebi_8_captures_skipped_2, {2, 0, 0, 0, "12", 8}, 0, n, 1, n);
        exercise(ebi_8_captures_skipped_2, {2, 0, 0, 0, "21", 8}, 0, n, 0, n);
        exercise(ebi_8_captures_read_or_write_2, {1, 2, 0, 1, ""}, 0, n, 1, n);
        exercise(ebi_8_captures_read_or_write_2, {1, 2, 2, 1, ""}, 0, 17, 0, n);
        exercise(ebi_8_captures_selected_owner_2, {2, 0, 0, 1, "2", 8}, 0, n, 1, n);
        exercise(ebi_8_captures_selected_owner_2, {2, 1, 0, 0, "21", 8}, 0, 17, 0, n);
        exercise(ebi_8_captures_joined_2, {2, 0, 0, 2, "", 8}, 0, 17, 1, n);
        exercise(ebi_8_captures_joined_2, {2, 1, 0, 1, "2", 8}, 0, n, 0, n);
        exercise(ebi_8_captures_alternative_2, {1, 0, 0, 1, ""}, 0, n, 1, n);
        exercise(ebi_8_captures_alternative_2, {1, 1, 0, 0, "1"}, 0, n, 0, n);
        exercise(ebi_8_captures_factories_1, {2, 0, 0, 2, "", 8}, 0, n, n);
        exercise(ebi_8_captures_factory_read_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_factory_take_1, {1, 0, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_factory_borrow_1, {1, 1, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_reader_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_writer_1, {1, 0, 2, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_mixed_2, {3, 1, 1, 3, "", 12}, 0, n, 1, n);
        exercise(ebi_8_captures_mixed_2, {3, 0, 0, 2, "3", 12}, 0, 0, 0, n);
        exercise(ebi_8_captures_keep_take_1, {1, 0, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_borrowed_1, {1, 2, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_unused_1, {1, 0, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_conditional_2, {1, 0, 0, 1, ""}, 0, n, 1, n);
        exercise(ebi_8_captures_conditional_2, {1, 1, 0, 0, "1"}, 0, n, 0, n);
        exercise(ebi_8_captures_deferred_1, {1, 0, 0, 1, ""}, 0, n, n);
        exercise(ebi_8_captures_nested_1, {1, 2, 0, 1, ""}, 0, n, n);
        if (n)
            exercise(ebi_8_captures_unwind_1, {1, 0, 0, 1, ""}, 0, n, n);
        else
            exercise(ebi_8_captures_unwind_1, {1, 0, 0, 0, "1"}, arithmetic, 0, n);
        exercise(ebi_8_captures_chain_1, {3, 1, 0, 1, "12"}, 0, n, n);
        exercise(ebi_8_captures_delayed_run_1, {1, 2, 0, 0, "1"}, 0, n, n);
        exercise(ebi_8_captures_fields_1, {3, 1, 1, 3, "", 12}, 0, n, n);
        exercise(ebi_8_captures_ignored_1, {2, 0, 0, 1, "1"}, 0, n, n);
        exercise(ebi_8_captures_temporary_1, {3, 2, 0, 1, "12"}, 0, n, n);
        exercise(ebi_8_captures_before_entry_1, {1, 0, 0, !!n, n ? "" : "1"}, n ? 0 : arithmetic, n,
                 n);
        exercise(ebi_8_captures_make_late_1, {1, !!n, 0, 0, "1"}, n ? 0 : arithmetic, n, n);
    }
}
