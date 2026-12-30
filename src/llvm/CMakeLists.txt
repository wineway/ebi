find_package(LLVM 21.1 CONFIG REQUIRED)
if(NOT LLVM_PACKAGE_VERSION MATCHES "^21[.]1[.]" OR NOT TARGET LLVM)
    message(FATAL_ERROR "LLVM AOT requires the LLVM 21.1 shared library")
endif()
message(STATUS "Ebi AOT: LLVM ${LLVM_PACKAGE_VERSION} (${LLVM_DIR})")
add_library(ebi_llvm STATIC backend.cpp binding.cpp runtime_binding.cpp link_code.cpp lower.cpp operations.cpp integer_division.cpp control.cpp tail_calls.cpp reductions.cpp resources.cpp cells.cpp native_image.cpp cell_audit.cpp
    conditional_access.cpp if_conversion.cpp conditional_decisions.cpp unpredictable.cpp
    record_reuse.cpp record_reuse_ir.cpp record_reuse_chain_ir.cpp record_reuse_loop_ir.cpp record_reuse_lower.cpp
    transfers.cpp handoffs.cpp update_ir.cpp update_code.cpp update_descriptor.cpp update_report.cpp indices.cpp stack.cpp stack_arrays.cpp frame_audit.cpp stack_variants.cpp
    stack_contracts.cpp receive.cpp exceptions.cpp computation.cpp waiters.cpp wait_callbacks.cpp continuation.cpp resident.cpp invoke.cpp selection.cpp closure_fields.cpp
    host_integer.cpp list_lookup.cpp index_vectors.cpp sequences.cpp sequence_plan.cpp cell_segments.cpp processes.cpp
    cpu_dispatch.cpp entry_contracts.cpp lto_batch.cpp lto_engine.cpp pgo_engine.cpp integer_domain.cpp numeric_union.cpp
    variant_abi.cpp variant_audit.cpp argument_owners.cpp callback_variants.cpp variant_values.cpp variant_select.cpp variant_join.cpp variant_calls.cpp variant_fusion.cpp)
if(EBI_ENABLE_RUNTIME)
    target_compile_definitions(ebi_llvm PRIVATE EBI_WITH_RUNTIME=1)
    if(EBI_ENABLE_GC)
        target_compile_definitions(ebi_llvm PRIVATE EBI_WITH_GC=1)
    endif()
    if(NOT EBI_SANITIZE AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
       CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$" AND NOT CMAKE_CROSSCOMPILING)
        set(binding_header "${CMAKE_CURRENT_BINARY_DIR}/runtime_identity.hpp")
        # Only the independently reviewed, single-configuration toolchain
        # qualifies for the update guarantees. Keep ordinary linking available.
        set(review_runtime OFF)
        if(CMAKE_BUILD_TYPE STREQUAL "Release" AND NOT CMAKE_CONFIGURATION_TYPES AND
           CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
           CMAKE_CXX_COMPILER_VERSION VERSION_EQUAL "21.1.8" AND
           CMAKE_CXX_COMPILER STREQUAL "/usr/bin/clang++-21" AND
           CMAKE_AR STREQUAL "/usr/bin/llvm-ar-21" AND
           CMAKE_RANLIB STREQUAL "/usr/bin/llvm-ranlib-21" AND
           CMAKE_CXX_FLAGS STREQUAL "" AND CMAKE_CXX_FLAGS_RELEASE STREQUAL "-O3 -DNDEBUG" AND
           NOT CMAKE_STATIC_LINKER_FLAGS AND NOT CMAKE_STATIC_LINKER_FLAGS_RELEASE)
            set(review_runtime ON)
            foreach(property IN ITEMS CXX_COMPILER_LAUNCHER RULE_LAUNCH_COMPILE RULE_LAUNCH_LINK
                    INTERPROCEDURAL_OPTIMIZATION INTERPROCEDURAL_OPTIMIZATION_RELEASE
                    STATIC_LIBRARY_OPTIONS STATIC_LIBRARY_FLAGS STATIC_LIBRARY_FLAGS_RELEASE)
                get_target_property(runtime_option ebi_runtime "${property}")
                if(runtime_option)
                    set(review_runtime OFF)
                endif()
            endforeach()
        endif()
        get_target_property(runtime_source ebi_runtime SOURCE_DIR)
        get_target_property(runtime_build ebi_runtime BINARY_DIR)
        # Repeat content checks even for in-place replacements with an older
        # timestamp. file(CONFIGURE) preserves the header on unchanged builds.
        add_custom_target(ebi_runtime_identity BYPRODUCTS "${binding_header}"
            COMMAND "${CMAKE_COMMAND}" "-DRUNTIME=$<TARGET_FILE:ebi_runtime>"
                "-DCXX=${CMAKE_CXX_COMPILER}" "-DOUTPUT=${binding_header}"
                "-DREVIEW=${review_runtime}" "-DGC=$<IF:$<BOOL:${EBI_ENABLE_GC}>,ON,OFF>"
                "-DSOURCE=${runtime_source}" "-DBUILD=${PROJECT_BINARY_DIR}"
                "-DOBJECTS=${runtime_build}/CMakeFiles/ebi_runtime.dir"
                -P "${PROJECT_SOURCE_DIR}/cmake/RuntimeIdentity.cmake"
            DEPENDS "$<TARGET_FILE:ebi_runtime>" "${PROJECT_SOURCE_DIR}/cmake/RuntimeIdentity.cmake"
            VERBATIM)
        set_property(TARGET ebi_runtime_identity PROPERTY ADDITIONAL_CLEAN_FILES
            "${PROJECT_BINARY_DIR}/CMakeFiles/ebi-runtime-review")
        add_dependencies(ebi_llvm ebi_runtime_identity)
        target_sources(ebi_llvm PRIVATE "${binding_header}")
        target_include_directories(ebi_llvm PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_definitions(ebi_llvm PRIVATE EBI_NATIVE_BINDINGS=1)
        # The launcher is a separate object, never a member of the reviewed
        # runtime archive. An installed compiler carries its own startup code.
        add_library(ebi_startup OBJECT ../standalone/runner.cpp)
        target_include_directories(ebi_startup PRIVATE "${runtime_source}" "../processes")
        target_compile_features(ebi_startup PRIVATE cxx_std_20)
        target_compile_options(ebi_startup PRIVATE -fPIE -Wall -Wextra -Wpedantic -Wshadow)
        if(EBI_ENABLE_GC)
            target_compile_definitions(ebi_startup PRIVATE EBI_ENABLE_GC=1)
        endif()
        set(startup_header "${CMAKE_CURRENT_BINARY_DIR}/startup_object.hpp")
        add_custom_command(OUTPUT "${startup_header}"
            COMMAND "${CMAKE_COMMAND}" "-DOBJECT=$<TARGET_OBJECTS:ebi_startup>"
                "-DPROCESSES=$<TARGET_FILE:ebi_processes>"
                "-DOUTPUT=${startup_header}" -P "${PROJECT_SOURCE_DIR}/cmake/EmbedStartup.cmake"
            DEPENDS ebi_startup "$<TARGET_OBJECTS:ebi_startup>" ebi_processes
                "${PROJECT_SOURCE_DIR}/cmake/EmbedStartup.cmake"
            VERBATIM)
        target_sources(ebi_llvm PRIVATE "${startup_header}" standalone.cpp standalone_image.cpp)
        target_link_libraries(ebi_llvm PRIVATE ${CMAKE_DL_LIBS})
        set(EBI_NATIVE_BINDINGS ON PARENT_SCOPE)
    endif()
endif()
target_include_directories(ebi_llvm PRIVATE "${PROJECT_SOURCE_DIR}/include" "../runtime")
target_include_directories(ebi_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
target_compile_options(ebi_llvm PRIVATE -std=c++2c -Wall -Wextra -Wpedantic -Wshadow -Wno-missing-field-initializers)
# The driver and LLVM lowering share analyses. Re-scan the core
# for analyses used exclusively by the AOT lowering.
target_link_libraries(ebi_llvm PRIVATE LLVM ebi_core)
target_link_libraries(ebi_core PRIVATE ebi_llvm)
if(BUILD_TESTING)
    # Keep the performance baseline pinned even if the host compiler is GCC.
    find_program(EBI_BENCH_CLANG NAMES clang++-21 clang++ HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    find_program(EBI_PROFDATA NAMES llvm-profdata-21 llvm-profdata HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    set(EBI_PROFILE_RUNTIME "" CACHE FILEPATH "LLVM 21 x86-64 profile runtime for training tests")
    if(NOT EBI_PROFILE_RUNTIME)
        execute_process(COMMAND "${EBI_BENCH_CLANG}" --print-file-name=libclang_rt.profile-x86_64.a
            OUTPUT_VARIABLE profile_library OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(IS_ABSOLUTE "${profile_library}" AND EXISTS "${profile_library}")
            set(EBI_PROFILE_RUNTIME "${profile_library}" CACHE FILEPATH "LLVM profile runtime" FORCE)
        endif()
    elseif(NOT EXISTS "${EBI_PROFILE_RUNTIME}")
        message(FATAL_ERROR "EBI_PROFILE_RUNTIME does not exist: ${EBI_PROFILE_RUNTIME}")
    endif()
    find_program(EBI_LLVM_DIS NAMES llvm-dis-21 llvm-dis HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    find_program(EBI_OBJDUMP NAMES llvm-objdump-21 llvm-objdump HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    target_compile_definitions(ebi_llvm PRIVATE EBI_BUILD_AOT_PROBE=1)
    add_executable(test_llvm_probe "${PROJECT_SOURCE_DIR}/tests/llvm_probe.cpp")
    target_include_directories(test_llvm_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_llvm_probe SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_llvm_probe PRIVATE ebi_core ebi_llvm LLVM)
    add_executable(test_conditional_access "${PROJECT_SOURCE_DIR}/tests/conditional_access.cpp")
    target_include_directories(test_conditional_access PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_conditional_access SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_conditional_access PRIVATE ebi_llvm LLVM)
    add_test(NAME conditional_access COMMAND test_conditional_access)
    add_executable(test_record_reuse_evidence "${PROJECT_SOURCE_DIR}/tests/record_reuse_evidence.cpp"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/countdown.cpp")
    target_include_directories(test_record_reuse_evidence PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_record_reuse_evidence SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_record_reuse_evidence PRIVATE ebi_core ebi_llvm LLVM)
    add_test(NAME record_reuse_evidence COMMAND test_record_reuse_evidence
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/word.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/lanes.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/live.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/cascade.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/wide.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/weave.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/turns.ebi"
        "${PROJECT_SOURCE_DIR}/tests/record_reuse/rotations.ebi")
    add_executable(test_frame_audit "${PROJECT_SOURCE_DIR}/tests/frame_audit.cpp")
    target_include_directories(test_frame_audit PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_frame_audit SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_frame_audit PRIVATE ebi_core ebi_llvm LLVM)
    add_test(NAME frame_audit COMMAND test_frame_audit "${PROJECT_SOURCE_DIR}/tests/frame_audit.ll")
    add_executable(test_variant_audit "${PROJECT_SOURCE_DIR}/tests/variant_audit.cpp")
    target_include_directories(test_variant_audit PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_variant_audit SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_variant_audit PRIVATE ebi_core ebi_llvm LLVM)
    add_test(NAME variant_audit COMMAND test_variant_audit)
    add_executable(test_sequence_plan "${PROJECT_SOURCE_DIR}/tests/sequence_plan.cpp")
    target_include_directories(test_sequence_plan PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(test_sequence_plan PRIVATE ebi_core)
    add_test(NAME sequence_plan COMMAND test_sequence_plan)
endif()
if(EBI_SANITIZE)
    target_compile_options(ebi_llvm PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
endif()
