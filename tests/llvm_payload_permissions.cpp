#include "permissions/cell_trace.hpp"

using Match = int32_t(Word*, Context*, Word, uint8_t);
using Forward = int32_t(Word*, Context*, Word, Word, uint8_t);
extern "C" {
Forward ebi_7_passing_consume_3, ebi_7_passing_mutual_3, ebi_7_passing_shared_3,
    ebi_7_passing_write_3, ebi_7_passing_guarded_3;
Entry ebi_7_passing_miss_1;
Entry ebi_5_exits_last_1, ebi_5_exits_bound_1, ebi_5_exits_reference_1, ebi_5_exits_change_1,
    ebi_5_exits_failed_1, ebi_5_exits_exceptional_1, ebi_5_exits_mixed_1, ebi_5_exits_buffered_1;
Match ebi_6_routes_mixed_2, ebi_6_routes_shared_2, ebi_6_routes_optional_2, ebi_6_routes_repeat_2,
    ebi_6_routes_skip_2, ebi_6_routes_declared_2, ebi_6_routes_joined_2, ebi_6_routes_dynamic_2,
    ebi_6_routes_nested_2, ebi_6_routes_dispatched_2, ebi_6_routes_narrowed_2,
    ebi_6_routes_relayed_2, ebi_6_routes_unwind_2, ebi_6_routes_captured_2, ebi_6_routes_selected_2,
    ebi_6_routes_explicit_2, ebi_6_routes_plain_2, ebi_6_routes_forwarded_2, ebi_6_routes_limited_2,
    ebi_6_routes_matched_2, ebi_6_routes_grouped_2, ebi_6_routes_inspected_2;
int32_t ebi_6_routes_paired_2(Word*, Context*, Word, Word);
Match ebi_4_pats_owned_2, ebi_4_pats_borrowed_2, ebi_4_pats_both_2;
Match ebi_5_panic_owned_2, ebi_5_panic_borrowed_2, ebi_5_panic_both_2;
Entry ebi_6_higher_raw_1, ebi_6_higher_mapped_1, ebi_6_higher_applied_1, ebi_6_higher_anonymous_1,
    ebi_6_higher_read_1, ebi_6_higher_temporary_1, ebi_6_higher_direct_1, ebi_11_permissions_run_1,
    ebi_6_errors_run_1, ebi_6_errors_success_1, ebi_6_errors_failure_1;
}

static void borrowedExits(int trap, int raised, int missing) {
    for (auto entry : {ebi_5_exits_last_1, ebi_5_exits_bound_1, ebi_5_exits_reference_1}) {
        fault(entry, EBI_RT_TEST_CELL_LOAD, trap);
        for (Word n : {0u, 1u, 42u, UINT32_MAX})
            exercise(entry, {1, 1, 0, 0, "1"}, 0, n, n);
    }
    fault(ebi_5_exits_change_1, EBI_RT_TEST_CELL_STORE, trap);
    exercise(ebi_5_exits_change_1, {1, 1, 1, 0, "1"}, 0, 17, 42u);
    exercise(ebi_5_exits_mixed_1, {2, 1, 0, 1, "1", 8}, 0, 42, 42u);
    exercise(ebi_5_exits_failed_1, {1, 1, 0, 0, "1"}, 0, 42, 42u);
    exercise(ebi_5_exits_failed_1, {1, 1, 0, 0, "1"}, missing, 0, 0u);
    exercise(ebi_5_exits_exceptional_1, {1, 1, 0, 0, "1"}, raised, 0, 42u);

    Context* ctx{};
    drops.clear();
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 1, 1));
    Word out{};
    assert(!ebi_5_exits_buffered_1(&out, ctx, 1) && out == 42);
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_stats(&stats, ctx));
    assert(drops == "1" && stats.allocations == 1 && stats.releases == 1 && stats.snapshots == 1);
    assert(!stats.charged_bytes && !stats.live_handles && !stats.exit_reclaims);
    ebi_rt_v1_context_destroy(ctx);
}

int main(int argc, char** argv) {
    assert(argc == 6);
    const int clause = std::atoi(argv[4]);
    const int mismatch = std::atoi(argv[2]);
    const int raised = std::atoi(argv[3]);
    const int trap = std::atoi(argv[1]);
    borrowedExits(trap, raised, std::atoi(argv[5]));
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
        exercise(ebi_6_routes_paired_2, {2, 1, 0, 2, "", 8}, 0, n, n, ~n);
        for (unsigned swap : {0u, 1u}) {
            for (auto entry :
                 {ebi_6_routes_declared_2, ebi_6_routes_narrowed_2, ebi_6_routes_relayed_2})
                exercise(entry, {1, !swap, 0, 1, ""}, 0, n, n, swap);
            // On read, C stays with the caller and is released after D.
            const Trace selectedArm{2, !swap, 0, swap, swap ? "2" : "21", 8};
            for (auto entry : {ebi_6_routes_joined_2, ebi_6_routes_dynamic_2, ebi_6_routes_nested_2,
                               ebi_6_routes_dispatched_2})
                exercise(entry, selectedArm, 0, n, n, swap);
            exercise(ebi_6_routes_unwind_2, selectedArm, raised, 0, n, swap);
            // The callback always reads. Only the give arm takes its
            // environment and releases C before the caller releases D.
            for (auto entry :
                 {ebi_6_routes_captured_2, ebi_6_routes_selected_2, ebi_6_routes_explicit_2})
                exercise(entry, {2, 1, 0, 0, swap ? "12" : "21", 8}, 0, n, n, swap);
            const bool passed = (n == 0) == (swap != 0);
            for (auto entry : {ebi_6_routes_plain_2, ebi_6_routes_forwarded_2})
                exercise(entry, {2, 1, 0, 0, passed ? "12" : "21", 8}, 0, n, n, swap);
            // Two known read tags exclude give. The matched case proves
            // the same fact after binding a tuple with all three tags.
            for (auto entry : {ebi_6_routes_limited_2, ebi_6_routes_inspected_2})
                exercise(entry, {2, 2, 0, 0, "21", 8}, 0, n, n, swap);
            exercise(ebi_6_routes_matched_2, {2, swap ? 1u : 2u, 0, 0, swap ? "12" : "21", 8}, 0, n,
                     n, swap);
            exercise(ebi_6_routes_grouped_2, {2, !swap, 0, 1, "2", 8}, 0, n, n, swap);
            // Identical field offsets on distinct tags can require a
            // different transfer. On the skipped arm the callee still owns C.
            exercise(ebi_6_routes_mixed_2, {1, !swap, 0, swap, swap ? "" : "1"}, 0, n, n, swap);
            exercise(ebi_6_routes_shared_2, {1, 1, swap, 1, ""}, 0, swap ? 17 : n, n, swap);
            exercise(ebi_6_routes_optional_2, {1, 0, 0, swap, swap ? "" : "1"}, 0, swap ? n : 9, n,
                     swap);
            // Only the matching closure runs. The other tag's second
            // invocation has no bearing on the single-use capture.
            exercise(ebi_6_routes_repeat_2, {1, swap ? 0u : 2u, 0, swap, swap ? "" : "1"}, 0, n, n,
                     swap);
            exercise(ebi_6_routes_skip_2, {1, 0, 0, !swap, swap ? "1" : ""}, 0, swap ? 3 : n, n,
                     swap);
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
