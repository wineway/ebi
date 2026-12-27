find_package(LLVM 21.1 CONFIG REQUIRED)
if(NOT LLVM_PACKAGE_VERSION MATCHES "^21[.]1[.]" OR NOT TARGET LLVM)
    message(FATAL_ERROR "LLVM AOT requires the LLVM 21.1 shared library")
endif()
message(STATUS "Ebi AOT: LLVM ${LLVM_PACKAGE_VERSION} (${LLVM_DIR})")
add_library(ebi_llvm STATIC backend.cpp binding.cpp runtime_binding.cpp link_code.cpp lower.cpp operations.cpp control.cpp reductions.cpp resources.cpp cells.cpp cell_audit.cpp
    transfers.cpp update_ir.cpp update_code.cpp update_descriptor.cpp update_report.cpp indices.cpp stack.cpp stack_arrays.cpp frame_audit.cpp stack_variants.cpp
    stack_contracts.cpp receive.cpp exceptions.cpp waiters.cpp continuation.cpp invoke.cpp selection.cpp)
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
        target_link_libraries(ebi_llvm PRIVATE ${CMAKE_DL_LIBS})
        set(EBI_NATIVE_BINDINGS ON PARENT_SCOPE)
    endif()
endif()
target_include_directories(ebi_llvm PRIVATE "${PROJECT_SOURCE_DIR}/include")
target_include_directories(ebi_llvm SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
target_compile_options(ebi_llvm PRIVATE -std=c++2c -Wall -Wextra -Wpedantic -Wshadow -Wno-missing-field-initializers)
# The driver and LLVM lowering share analyses. Re-scan the core
# for analyses used exclusively by the AOT lowering.
target_link_libraries(ebi_llvm PRIVATE LLVM ebi_core)
target_link_libraries(ebi_core PRIVATE ebi_llvm)
if(BUILD_TESTING)
    # Keep the performance baseline pinned even if the host compiler is GCC.
    find_program(EBI_BENCH_CLANG NAMES clang++-21 clang++ HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    find_program(EBI_OBJDUMP NAMES llvm-objdump-21 llvm-objdump HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
    target_compile_definitions(ebi_llvm PRIVATE EBI_BUILD_AOT_PROBE=1)
    add_executable(test_llvm_probe "${PROJECT_SOURCE_DIR}/tests/llvm_probe.cpp")
    target_include_directories(test_llvm_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_llvm_probe SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_llvm_probe PRIVATE ebi_core ebi_llvm LLVM)
    add_executable(test_frame_audit "${PROJECT_SOURCE_DIR}/tests/frame_audit.cpp")
    target_include_directories(test_frame_audit PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_include_directories(test_frame_audit SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
    target_link_libraries(test_frame_audit PRIVATE ebi_core ebi_llvm LLVM)
    add_test(NAME frame_audit COMMAND test_frame_audit "${PROJECT_SOURCE_DIR}/tests/frame_audit.ll")
endif()
if(EBI_SANITIZE)
    target_compile_options(ebi_llvm PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
endif()
