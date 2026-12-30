# The standard suite uses the compiler, the native host and the pinned LLVM
# tools. Enable EBI_TEST_ROCQ to also check generated proofs in the kernel.
set(compiler_env "${proof_env};EBI_CXX=${CMAKE_CXX_COMPILER};EBI_TEST_ROCQ=${EBI_TEST_ROCQ}"
    "EBI_TEST_RUNTIME=$<BOOL:${EBI_ENABLE_RUNTIME}>" "DEBUGINFOD_URLS=")

function(ebi_test name script)
    add_test(NAME ${name} COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/${script}" "$<TARGET_FILE:ebi>" ${ARGN})
    set_tests_properties(${name} PROPERTIES TIMEOUT 240 ENVIRONMENT "${compiler_env}")
endfunction()

add_test(NAME frontend COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/test.py" frontend "$<TARGET_FILE:ebi>")
set_tests_properties(frontend PROPERTIES TIMEOUT 240 ENVIRONMENT "${compiler_env}")
foreach(suite backend drops heap_updates maybe_names update_contracts initialization interfaces memory_replay
        callbacks callback_forwarding payload_permissions closure_permissions
        effects effect_resources effect_purity effect_interfaces origins tuples
        frontend_contracts contracts module_contracts interface_encoding
        aggregate_types llvm_aggregate_types records record_partial_move monad_maybe numbers
        numeric_comparisons llvm_numeric_comparisons
        numeric_division llvm_numeric_division llvm_integer_division llvm_guards pattern_coverage llvm_patterns
        arrays slice_loans slice_intervals mutable_slices
        mutable_slice_interfaces generics
        generic_resources generic_consistency tuple_expansion specialize derive)
    ebi_test(${suite} "${suite}.py")
endforeach()
ebi_test(llvm_exception_values llvm_exception_values.py "${EBI_OBJDUMP}")
ebi_test(llvm_numeric_union llvm_numeric_union.py)
ebi_test(llvm_integer_domains llvm_integer_domains.py "${EBI_OBJDUMP}")
set(aggregate_host)
if(EBI_ENABLE_RUNTIME)
    set(aggregate_host "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
endif()
ebi_test(llvm_aggregates llvm_aggregates.py "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}" ${aggregate_host})
ebi_test(llvm_record_reuse llvm_record_reuse.py "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}")
ebi_test(record_reuse_table record_reuse_table.py "${EBI_BENCH_CLANG}")
ebi_test(llvm_record_loops llvm_record_loops.py "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}")
ebi_test(record_reuse_loops record_reuse_loops.py "${EBI_BENCH_CLANG}")
ebi_test(record_reuse_replay record_reuse_replay.py "$<TARGET_FILE:test_llvm_probe>" "${EBI_OBJDUMP}")
set(publication_probe)
if(EBI_ENABLE_RUNTIME)
    set(publication_probe "$<TARGET_FILE:test_llvm_probe>")
    ebi_test(retained_cells retained_cells.py)
    ebi_test(llvm_generic_consistency llvm_generic_consistency.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_module_contracts llvm_module_contracts.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_record_partial_move llvm_record_partial_move.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_record_flow llvm_record_flow.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_record_paths llvm_record_paths.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_captures llvm_captures.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "$<TARGET_FILE:test_llvm_probe>"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_payload_permissions llvm_payload_permissions.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${EBI_OBJDUMP}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_retry_field llvm_retry_field.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${EBI_OBJDUMP}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_callback_timing llvm_callback_timing.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${EBI_OBJDUMP}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_monad_maybe llvm_monad_maybe.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}" "${EBI_OBJDUMP}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_handoffs llvm_handoffs.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "$<TARGET_FILE:test_llvm_probe>"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(transfers transfers.py "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
endif()
ebi_test(target_publication target_publication.py ${publication_probe})
if(EBI_ENABLE_RUNTIME)
    ebi_test(placement_gc placement_gc.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-placement-gc" "$<BOOL:${EBI_ENABLE_GC}>"
        "${CMAKE_EXE_LINKER_FLAGS}")
else()
    ebi_test(placement_gc placement_gc.py)
endif()

set(aot_tools "${EBI_BENCH_CLANG}" "$<TARGET_FILE:test_llvm_probe>" "${EBI_OBJDUMP}")
ebi_test(llvm_aot llvm_aot.py ${aot_tools})
ebi_test(llvm_tail_calls llvm_tail_calls.py "${EBI_OBJDUMP}")
ebi_test(llvm_lto llvm_lto.py "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}" "${EBI_LLVM_DIS}")
ebi_test(llvm_lto_dispatch llvm_lto_dispatch.py "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}" "${EBI_LLVM_DIS}")
# Preserve the empty last argument on hosts without the optional training runtime.
add_test(NAME llvm_pgo COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/llvm_pgo.py" "$<TARGET_FILE:ebi>" "${CMAKE_CXX_COMPILER}"
    "${EBI_OBJDUMP}" "${EBI_PROFDATA}" "${EBI_PROFILE_RUNTIME}")
add_test(NAME llvm_dispatch_profile COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/llvm_dispatch_profile.py" "$<TARGET_FILE:ebi>" "${CMAKE_CXX_COMPILER}"
    "${EBI_OBJDUMP}" "${EBI_PROFDATA}" "${EBI_PROFILE_RUNTIME}" "${EBI_LLVM_DIS}")
add_test(NAME llvm_conditional_memory COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/llvm_conditional_memory.py" "$<TARGET_FILE:ebi>"
    "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}" "$<TARGET_FILE:test_llvm_probe>" "${EBI_LLVM_DIS}"
    "${EBI_PROFDATA}" "${EBI_PROFILE_RUNTIME}")
set_tests_properties(llvm_pgo llvm_dispatch_profile llvm_conditional_memory
    PROPERTIES TIMEOUT 240 ENVIRONMENT "${compiler_env}")
if(EBI_PROFILE_RUNTIME)
    set(cpu_profile_tools "${EBI_PROFDATA}" "${EBI_PROFILE_RUNTIME}")
    set(pgo_measure_command "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/benchmarks/native/pgo/measure.py" --smoke
        --ebi "$<TARGET_FILE:ebi>" --cxx "${CMAKE_CXX_COMPILER}" --objdump "${EBI_OBJDUMP}"
        --profdata "${EBI_PROFDATA}" --runtime "${EBI_PROFILE_RUNTIME}")
    add_test(NAME pgo_measurement COMMAND ${pgo_measure_command}
        --output "${PROJECT_BINARY_DIR}/pgo-measurement")
    add_test(NAME pgo_dispatch_measurement COMMAND ${pgo_measure_command} --dispatch
        --output "${PROJECT_BINARY_DIR}/pgo-dispatch-measurement")
    set_tests_properties(pgo_measurement pgo_dispatch_measurement PROPERTIES
        TIMEOUT 240 ENVIRONMENT "${compiler_env}")
endif()
ebi_test(llvm_cpu_dispatch llvm_cpu_dispatch.py "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}"
    "${PROJECT_BINARY_DIR}/aot-cpu-dispatch")
ebi_test(llvm_cpu_features llvm_cpu_features.py "${EBI_BENCH_CLANG}" ${cpu_profile_tools})
ebi_test(llvm_entry_contracts llvm_entry_contracts.py "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}"
    "${PROJECT_BINARY_DIR}/aot-entry-contracts")
ebi_test(llvm_entry_helpers llvm_entry_helpers.py "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}"
    "${PROJECT_BINARY_DIR}/aot-entry-helpers")
add_test(NAME entry_measurement COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/benchmarks/native/entries/measure.py" --smoke
    --ebi "$<TARGET_FILE:ebi>" --cxx "${EBI_BENCH_CLANG}" --objdump "${EBI_OBJDUMP}"
    --output "${PROJECT_BINARY_DIR}/entry-measurement")
set_tests_properties(entry_measurement PROPERTIES TIMEOUT 180 ENVIRONMENT "${compiler_env}")
add_test(NAME record_reuse_measurement COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/benchmarks/native/record_reuse/measure.py" --smoke
    --ebi "$<TARGET_FILE:ebi>" --cxx "${EBI_BENCH_CLANG}" --objdump "${EBI_OBJDUMP}")
set_tests_properties(record_reuse_measurement PROPERTIES TIMEOUT 240 ENVIRONMENT "${compiler_env}")
add_test(NAME conditional_memory_measurement COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/benchmarks/native/conditional_memory/compare.py" --smoke
    --ebi "$<TARGET_FILE:ebi>" --cxx "${EBI_BENCH_CLANG}" --objdump "${EBI_OBJDUMP}")
set_tests_properties(conditional_memory_measurement PROPERTIES TIMEOUT 240 ENVIRONMENT "${compiler_env}")
add_test(NAME cpu_measurement COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/benchmarks/native/dispatch.py" --smoke
    --ebi "$<TARGET_FILE:ebi>" --cxx "${CMAKE_CXX_COMPILER}" --objdump "${EBI_OBJDUMP}"
    --output "${PROJECT_BINARY_DIR}/cpu-measurement")
set_tests_properties(cpu_measurement PROPERTIES TIMEOUT 180 ENVIRONMENT "${compiler_env}")
ebi_test(array_abi array_abi.py "${CMAKE_CXX_COMPILER}")
ebi_test(llvm_host_integer llvm_host_integer.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:test_llvm_probe>")
ebi_test(variant_local variant_local.py "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}")
ebi_test(variant_abi variant_abi.py "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}")
add_executable(test_variant_shapes tests/variant_shapes.cpp)
target_link_libraries(test_variant_shapes PRIVATE ebi_core)
add_test(NAME variant_shapes COMMAND test_variant_shapes "${PROJECT_SOURCE_DIR}/tests/variants")
if(EBI_ENABLE_RUNTIME)
    ebi_test(variant_bind variant_bind.py "${EBI_BENCH_CLANG}" "${EBI_OBJDUMP}"
        "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-variant-bind"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(variant_edges variant_edges.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-variant-edges" --objdump "${EBI_OBJDUMP}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_write_at rocq_write_at.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-write-at" --probe "$<TARGET_FILE:test_llvm_probe>"
        --faults "$<TARGET_FILE:ebi_runtime_faults>" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_read_at rocq_read_at.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-read-at" --probe "$<TARGET_FILE:test_llvm_probe>"
        --faults "$<TARGET_FILE:ebi_runtime_faults>" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_write_mut rocq_write_mut.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-write-mut" --probe "$<TARGET_FILE:test_llvm_probe>"
        --faults "$<TARGET_FILE:ebi_runtime_faults>" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_slice_put rocq_slice_put.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-slice-put" --probe "$<TARGET_FILE:test_llvm_probe>"
        --faults "$<TARGET_FILE:ebi_runtime_faults>" "${CMAKE_EXE_LINKER_FLAGS}")
    foreach(suite llvm_error_atoms llvm_sequences)
        ebi_test(${suite} "${suite}.py" "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
            "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    endforeach()
    ebi_test(llvm_cell_after rocq_cell_after.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-cell-after" --probe "$<TARGET_FILE:test_llvm_probe>"
        --faults "$<TARGET_FILE:ebi_runtime_faults>" "${CMAKE_EXE_LINKER_FLAGS}")
endif()

if(EBI_TEST_ROCQ)
    foreach(suite static dependent proofs examples)
        add_test(NAME ${suite} COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/test.py" ${suite} "$<TARGET_FILE:ebi>")
        set_tests_properties(${suite} PROPERTIES TIMEOUT 900 ENVIRONMENT "${compiler_env}" LABELS "rocq")
    endforeach()
    # The dependent corpus invokes the kernel separately for every model,
    # native build and evidence replay, even when caches are warm.
    set_tests_properties(dependent PROPERTIES TIMEOUT 2400)
    foreach(suite obligations fin_domains fin_projections indexed_entries field_evidence)
        ebi_test(${suite} "${suite}.py")
        set_tests_properties(${suite} PROPERTIES TIMEOUT 1800 LABELS "rocq")
    endforeach()
    ebi_test(llvm_aot_proofs llvm_aot.py ${aot_tools} --proofs-only)
    ebi_test(specialize_indices specialize_indices.py)
    ebi_test(llvm_index_specialization llvm_index_specialization.py
        "${CMAKE_CXX_COMPILER}" "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(specialize_indices llvm_index_specialization
        PROPERTIES LABELS "rocq" TIMEOUT 1800)
    ebi_test(guarded_indices llvm_host_integer.py "${CMAKE_CXX_COMPILER}" --proofs)
    set_tests_properties(guarded_indices PROPERTIES LABELS "rocq" TIMEOUT 1800)
    ebi_test(interface_proofs interfaces.py --proofs-only)
    add_test(NAME layout_proofs COMMAND test_layout --proofs)
    set_tests_properties(layout_proofs PROPERTIES ENVIRONMENT "${compiler_env}")
    set_tests_properties(llvm_aot_proofs interface_proofs layout_proofs
        PROPERTIES TIMEOUT 900 LABELS "rocq")
    # These suites add proof checks to the ordinary frontend assertions.
    set_tests_properties(frontend_contracts origins effect_resources records
        PROPERTIES TIMEOUT 900)
endif()

if(EBI_ENABLE_RUNTIME)
    ebi_test(llvm_closures llvm_closures.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_tuple_expansion llvm_tuple_expansion.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(llvm_closures llvm_tuple_expansion PROPERTIES TIMEOUT 300)
    ebi_test(llvm_mutable_slices llvm_mutable_slices.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}"
        --probe "$<TARGET_FILE:test_llvm_probe>")
    add_test(NAME placement_stack COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/placement_stack.py" "$<TARGET_FILE:ebi>"
        "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(placement_stack PROPERTIES TIMEOUT 180 ENVIRONMENT "DEBUGINFOD_URLS=")
    add_test(NAME placement_slices COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/placement_slices.py" "$<TARGET_FILE:ebi>"
        "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(placement_slices PROPERTIES TIMEOUT 180 ENVIRONMENT "DEBUGINFOD_URLS=")
    add_test(NAME placement_memory COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/placement_memory.py" "$<TARGET_FILE:ebi>"
        "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(placement_memory PROPERTIES TIMEOUT 180 ENVIRONMENT "DEBUGINFOD_URLS=")
    ebi_test(placement_interfaces placement_interfaces.py "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
    add_test(NAME llvm_stack COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/llvm_stack.py" "$<TARGET_FILE:ebi>"
        "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-stack" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_resident llvm_resident.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "${PROJECT_BINARY_DIR}/aot-resident"
        "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(llvm_resident PROPERTIES TIMEOUT 240)
    ebi_test(llvm_recursive_waits llvm_recursive_waits.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_runtime>" "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}"
        "${PROJECT_BINARY_DIR}/aot-recursive-waits" "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_stack_routes llvm_stack_routes.py "$<TARGET_FILE:ebi_processes>"
        "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}"
        "${PROJECT_BINARY_DIR}/aot-stack-routes" "${CMAKE_EXE_LINKER_FLAGS}")
    foreach(case stack_arrays views receive self_send await yield cooperate reschedule after catch exception_waits slots layers)
        set(driver ebi)
        if(case STREQUAL "views")
            set(driver test_llvm_probe)
        endif()
        string(REPLACE "_" "-" directory "${case}")
        add_test(NAME llvm_${case} COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/llvm_${case}.py" "$<TARGET_FILE:${driver}>"
            "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}"
            "${PROJECT_BINARY_DIR}/aot-${directory}" "${CMAKE_EXE_LINKER_FLAGS}")
        set_tests_properties(llvm_${case} PROPERTIES TIMEOUT 240)
    endforeach()
    set_property(TEST llvm_views APPEND PROPERTY ENVIRONMENT
        "EBI_TEST_GC=$<BOOL:${EBI_ENABLE_GC}>")
    set_tests_properties(llvm_stack PROPERTIES TIMEOUT 240)
    add_test(NAME llvm_wait_graph COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/llvm_wait_graph.py" "$<TARGET_FILE:ebi>"
        "${PROJECT_BINARY_DIR}/aot-wait-graph")
    set_tests_properties(llvm_wait_graph PROPERTIES TIMEOUT 240)
    add_test(NAME stack_contracts COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/stack_contracts.py" "$<TARGET_FILE:test_llvm_probe>"
        "${EBI_BENCH_CLANG}" "${PROJECT_BINARY_DIR}/aot-stack-contracts")
    set_tests_properties(stack_contracts PROPERTIES TIMEOUT 120)
    add_test(NAME stack_measurement COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/benchmarks/native/stack/measure.py" --smoke
        --ebi "$<TARGET_FILE:ebi>" --cxx "${CMAKE_CXX_COMPILER}" --objdump "${EBI_OBJDUMP}"
        --runtime "$<TARGET_FILE:ebi_runtime>" --sanitize "${EBI_SANITIZE}"
        --output "${PROJECT_BINARY_DIR}/stack-measurement"
        "--link-flags=${CMAKE_EXE_LINKER_FLAGS}")
    add_test(NAME stack_calls COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/benchmarks/native/stack/calls.py" --smoke
        --ebi "$<TARGET_FILE:ebi>" --cxx "${CMAKE_CXX_COMPILER}" --objdump "${EBI_OBJDUMP}"
        --runtime "$<TARGET_FILE:ebi_runtime>" --sanitize "${EBI_SANITIZE}"
        --output "${PROJECT_BINARY_DIR}/stack-calls"
        "--link-flags=${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(stack_measurement stack_calls PROPERTIES TIMEOUT 120)
    add_test(NAME llvm_resources COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/llvm_resources.py" "$<TARGET_FILE:ebi>"
        "$<TARGET_FILE:test_llvm_probe>" "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "$<TARGET_FILE:ebi_runtime>"
        "${CMAKE_EXE_LINKER_FLAGS}")
    ebi_test(llvm_processes llvm_processes.py "${CMAKE_CXX_COMPILER}"
        "$<TARGET_FILE:ebi_processes>" "$<TARGET_FILE:ebi_runtime>" "${EBI_ENABLE_GC}"
        "${EBI_SANITIZE}" "$<IF:$<BOOL:${EBI_NATIVE_BINDINGS}>,ON,OFF>" "${CMAKE_EXE_LINKER_FLAGS}")
    set_tests_properties(llvm_processes PROPERTIES TIMEOUT 600)
    ebi_test(llvm_cell_waits llvm_cell_waits.py "$<TARGET_FILE:test_llvm_probe>"
        "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>" "${EBI_SANITIZE}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    add_test(NAME llvm_cells COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/llvm_cells.py" "$<TARGET_FILE:ebi>"
        "$<TARGET_FILE:test_llvm_probe>" "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}"
        "$<TARGET_FILE:ebi_runtime>" "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    find_program(EBI_LLC NAMES llc-21 llc HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    add_test(NAME llvm_updates COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/llvm_updates.py" "$<TARGET_FILE:ebi>"
        "$<TARGET_FILE:test_llvm_probe>" "${CMAKE_CXX_COMPILER}" "${EBI_LLC}"
        "${EBI_OBJDUMP}" "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}"
        "${CMAKE_EXE_LINKER_FLAGS}")
    if(EBI_NATIVE_BINDINGS)
        ebi_test(standalone standalone.py "$<TARGET_FILE:ebi_runtime>" "${CMAKE_CXX_COMPILER}")
        ebi_test(standalone_runtime standalone_runtime.py "${CMAKE_CXX_COMPILER}"
            "$<TARGET_FILE:ebi_runtime>" "${EBI_ENABLE_GC}")
        set_tests_properties(standalone standalone_runtime PROPERTIES TIMEOUT 600)
        add_test(NAME runtime_review COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime_review.py")
        set_tests_properties(runtime_review PROPERTIES TIMEOUT 420 SKIP_RETURN_CODE 77
            ENVIRONMENT "DEBUGINFOD_URLS=")
        ebi_test(runtime_binding runtime_binding.py "$<TARGET_FILE:ebi_runtime>" "$<TARGET_FILE:test_llvm_probe>")
        if(EBI_TEST_IRIS)
            foreach(case bytes offset u8 u32 record batch)
                ebi_test(verified_update_${case} verified_updates.py "$<TARGET_FILE:ebi_runtime>"
                    "${PROJECT_BINARY_DIR}/src/llvm/runtime_identity.hpp" "${case}")
                set_tests_properties(verified_update_${case} PROPERTIES LABELS "iris"
                    TIMEOUT 1800 SKIP_RETURN_CODE 77)
            endforeach()
            ebi_test(verified_multi_update verified_batch.py "$<TARGET_FILE:ebi_runtime>")
            set_tests_properties(verified_multi_update PROPERTIES LABELS "iris"
                TIMEOUT 1800 SKIP_RETURN_CODE 77)
        endif()
        ebi_test(linked_updates linked_updates.py "$<TARGET_FILE:test_llvm_probe>"
            "$<TARGET_FILE:ebi_runtime>" "$<TARGET_FILE:ebi_runtime_faults>")
        ebi_test(recheck_linked recheck_linked.py "$<TARGET_FILE:ebi_runtime>")
        if(EBI_TEST_ROCQ)
            ebi_test(rocq_recheck_linked recheck_linked.py "$<TARGET_FILE:ebi_runtime>" --proof)
            set_tests_properties(rocq_recheck_linked PROPERTIES TIMEOUT 600 LABELS "rocq")
        endif()
        ebi_test(linked_batch linked_batch.py "$<TARGET_FILE:ebi_runtime>" "$<TARGET_FILE:test_llvm_probe>")
    endif()
    # These checks inspect local artifacts only. Avoid remote symbol lookups.
    set_tests_properties(llvm_cells llvm_updates PROPERTIES TIMEOUT 180)
    set_tests_properties(llvm_resources PROPERTIES TIMEOUT 240)
    set_property(TEST llvm_cells llvm_updates llvm_resources llvm_stack stack_measurement stack_calls
        APPEND PROPERTY ENVIRONMENT "DEBUGINFOD_URLS=")
    ebi_test(native_library native_library.py "${CMAKE_CXX_COMPILER}" "$<TARGET_FILE:ebi_runtime>"
        "${EBI_SANITIZE}" "${CMAKE_EXE_LINKER_FLAGS}")
endif()

foreach(analysis suspension stack_plan)
    add_executable(test_${analysis} tests/${analysis}.cpp)
    target_link_libraries(test_${analysis} PRIVATE ebi_core)
    add_test(NAME ${analysis} COMMAND test_${analysis} "${PROJECT_SOURCE_DIR}/tests/${analysis}.ebi")
endforeach()
add_executable(test_flow tests/flow.cpp)
target_link_libraries(test_flow PRIVATE ebi_core)
add_test(NAME control_flow COMMAND test_flow "${PROJECT_SOURCE_DIR}/tests/flow_demo.ebi")
add_executable(test_number_ranges tests/number_ranges.cpp)
target_link_libraries(test_number_ranges PRIVATE ebi_core)
add_test(NAME number_ranges COMMAND test_number_ranges)
add_executable(test_layout tests/layout.cpp)
target_link_libraries(test_layout PRIVATE ebi_core)
add_test(NAME layout_abi COMMAND test_layout "${EBI_BENCH_CLANG}")
add_executable(test_backend tests/backend.cpp)
target_link_libraries(test_backend PRIVATE ebi_core)
add_test(NAME backend_order COMMAND test_backend)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    add_test(NAME benchmark_reference COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/benchmarks/verify.py" --cxx "${CMAKE_CXX_COMPILER}"
        --report "${PROJECT_BINARY_DIR}/benchmark-reference.json")
    set_tests_properties(benchmark_reference PROPERTIES TIMEOUT 90)
endif()
