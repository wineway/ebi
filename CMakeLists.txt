cmake_minimum_required(VERSION 3.28)
project(ebi VERSION 0.2.0 LANGUAGES CXX)
include(CTest)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(EBI_SANITIZE "Enable ASan and UBSan" OFF)
option(EBI_ENABLE_RUNTIME "Build the V1 native resource C ABI" ON)
option(EBI_TEST_ROCQ "Test Rocq verification using the locked toolchain" OFF)
option(EBI_TEST_IRIS "Include the experimental Iris memory model and Rocq tests" OFF)
set(EBI_ROCQ_ROOT "" CACHE PATH "Directory of the pinned Ebi Rocq toolchain")
if(EBI_TEST_IRIS)
    set(EBI_TEST_ROCQ ON)
endif()
if(EBI_ROCQ_ROOT)
    get_filename_component(EBI_ROCQ_ROOT "${EBI_ROCQ_ROOT}" ABSOLUTE)
    set(EBI_ROCQ "${EBI_ROCQ_ROOT}/bin/rocq")
    set(EBI_ROCQCHK "${EBI_ROCQ_ROOT}/bin/rocqchk")
else()
    find_program(EBI_ROCQ rocq)
    find_program(EBI_ROCQCHK rocqchk)
endif()
find_library(GMPXX gmpxx REQUIRED)
find_library(GMP gmp REQUIRED)
foreach(tool ROCQ ROCQCHK)
    if(NOT EBI_${tool})
        string(TOLOWER "${tool}" EBI_${tool})
    endif()
    message(STATUS "EBI_${tool} = ${EBI_${tool}}")
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    src/rocq/Arithmetic.v src/rocq/Vectors.v src/rocq/Reserve.v src/rocq/ReserveAudit.v
    src/rocq/ReadPermissions.v src/rocq/Storage.v src/rocq/StorageAudit.v)
file(READ src/rocq/Arithmetic.v ROCQ_ARITHMETIC)
file(READ src/rocq/Vectors.v ROCQ_VECTORS)
file(READ src/rocq/Reserve.v ROCQ_RESERVE)
file(READ src/rocq/ReserveAudit.v ROCQ_RESERVE_AUDIT)
file(READ src/rocq/ReadPermissions.v ROCQ_READ_PERMISSIONS)
file(READ src/rocq/Storage.v ROCQ_STORAGE_MODEL)
string(CONCAT ROCQ_STORAGE "${ROCQ_READ_PERMISSIONS}" "\n" "${ROCQ_STORAGE_MODEL}")
# Keep each embedded C++ literal below the translation limit. Document::add
# supplies the newline before each section, preserving the exact Gallina text.
string(REPLACE "\nSection " ")ebi\",\n    R\"ebi(Section " ROCQ_STORAGE_PARTS "${ROCQ_STORAGE}")
file(READ src/rocq/StorageAudit.v ROCQ_STORAGE_AUDIT)
configure_file(cmake/rocq_config.hpp.in generated/ebi/rocq_config.hpp @ONLY)
configure_file(cmake/config.hpp.in generated/ebi/config.hpp @ONLY)

add_library(ebi_core STATIC
    src/process.cpp src/lexer.cpp src/parser.cpp src/program.cpp
    src/types.cpp src/map_types.cpp src/checker.cpp src/comparisons.cpp
    src/patterns.cpp src/pattern_coverage.cpp src/conditional.cpp src/maybe.cpp
    src/verification.cpp src/rocq.cpp src/rocq_pure.cpp src/rocq_memory.cpp src/rocq_storage.cpp src/rocq_process.cpp
    src/rocq_vectors.cpp src/rocq_tuples.cpp src/rocq_model.cpp src/rocq_families.cpp src/rocq_payload.cpp
    src/rocq_laws.cpp src/rocq_tuple_all.cpp
    src/erase.cpp src/flow.cpp src/suspension.cpp src/stack_plan.cpp
    src/interface.cpp src/pipeline.cpp
    src/callbacks.cpp src/effects.cpp src/effect_resources.cpp src/origins.cpp src/backend.cpp src/contracts.cpp src/updates.cpp src/heap_interface.cpp src/obligations.cpp
    src/layout.cpp src/heap.cpp src/numbers.cpp src/records.cpp src/ownership.cpp src/owner_origins.cpp
    src/arrays.cpp src/slice_loans.cpp src/initialization_values.cpp src/initialization.cpp
    src/generics.cpp src/generic_resources.cpp src/permissions.cpp src/local_results.cpp
    src/tuple_expansion.cpp src/specialize.cpp src/derive.cpp src/variants.cpp)
target_include_directories(ebi_core PUBLIC include "${PROJECT_BINARY_DIR}/generated")
target_link_libraries(ebi_core PUBLIC "${GMPXX}" "${GMP}")
target_compile_options(ebi_core PUBLIC -std=c++2c -Wall -Wextra -Wpedantic -Wshadow -Wno-missing-field-initializers)
if(EBI_SANITIZE)
    target_compile_options(ebi_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(ebi_core PUBLIC -fsanitize=address,undefined)
endif()
add_executable(ebi src/main.cpp)
target_link_libraries(ebi PRIVATE ebi_core)
if(EBI_ENABLE_RUNTIME)
    add_subdirectory(src/runtime)
    add_subdirectory(src/processes)
endif()
add_subdirectory(src/llvm)
install(TARGETS ebi RUNTIME DESTINATION bin)

if(BUILD_TESTING)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    include(cmake/ProofTests.cmake)
    include(cmake/CompilerTests.cmake)
endif()
