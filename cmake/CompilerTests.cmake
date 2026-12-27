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
foreach(suite backend drops heap_updates maybe_names update_contracts initialization interfaces
        callbacks effects effect_resources effect_purity effect_interfaces origins tuples
        frontend_contracts contracts records numbers arrays slice_loans generics
        generic_resources tuple_expansion specialize derive)
    ebi_test(${suite} "${suite}.py")
endforeach()
set(publication_probe)
if(EBI_ENABLE_RUNTIME)
    set(publication_probe "$<TARGET_FILE:test_llvm_probe>")
    ebi_test(retained_cells retained_cells.py)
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
ebi_test(array_abi array_abi.py "${CMAKE_CXX_COMPILER}")

if(EBI_TEST_ROCQ)
    foreach(suite static dependent proofs examples)
        add_test(NAME ${suite} COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/test.py" ${suite} "$<TARGET_FILE:ebi>")
        set_tests_properties(${suite} PROPERTIES TIMEOUT 900 ENVIRONMENT "${compiler_env}" LABELS "rocq")
    endforeach()
    foreach(suite obligations fin_domains fin_projections indexed_entries field_evidence)
        ebi_test(${suite} "${suite}.py")
        set_tests_properties(${suite} PROPERTIES TIMEOUT 1800 LABELS "rocq")
    endforeach()
    ebi_test(llvm_aot_proofs llvm_aot.py ${aot_tools} --proofs-only)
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
    foreach(case stack_arrays views receive await yield cooperate reschedule after catch slots layers)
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
    set_tests_properties(stack_measurement PROPERTIES TIMEOUT 120)
    add_test(NAME llvm_resources COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/llvm_resources.py" "$<TARGET_FILE:ebi>"
        "$<TARGET_FILE:test_llvm_probe>" "${CMAKE_CXX_COMPILER}" "${EBI_OBJDUMP}"
        "$<TARGET_FILE:ebi_runtime_faults>" "${EBI_SANITIZE}" "$<TARGET_FILE:ebi_runtime>"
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
        add_test(NAME runtime_review COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime_review.py")
        set_tests_properties(runtime_review PROPERTIES TIMEOUT 420 SKIP_RETURN_CODE 77
            ENVIRONMENT "DEBUGINFOD_URLS=")
        ebi_test(runtime_binding runtime_binding.py "$<TARGET_FILE:ebi_runtime>" "$<TARGET_FILE:test_llvm_probe>")
        if(EBI_TEST_IRIS)
            foreach(case bytes u8 u32 record batch)
                ebi_test(verified_update_${case} verified_updates.py "$<TARGET_FILE:ebi_runtime>"
                    "${PROJECT_BINARY_DIR}/src/llvm/runtime_identity.hpp" "${case}")
                set_tests_properties(verified_update_${case} PROPERTIES LABELS "iris"
                    TIMEOUT 1800 SKIP_RETURN_CODE 77)
            endforeach()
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
    set_property(TEST llvm_cells llvm_updates llvm_resources llvm_stack stack_measurement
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
