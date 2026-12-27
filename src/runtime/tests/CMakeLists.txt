# Runtime-only tests are independent of the compiler.
function(ebi_runtime_test name source)
    add_executable(test_${name} ${source})
    target_link_libraries(test_${name} PRIVATE ebi_runtime_faults)
    target_compile_features(test_${name} PRIVATE cxx_std_20)
    target_compile_options(test_${name} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
    add_test(NAME ${name} COMMAND test_${name} ${ARGN})
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endfunction()

ebi_runtime_test(native_resources resources.cpp "${CMAKE_CURRENT_BINARY_DIR}/resource-events.jsonl")
if(EBI_ENABLE_GC)
    ebi_runtime_test(native_views views.cpp)
endif()
ebi_runtime_test(native_mailbox mailbox.cpp "${CMAKE_CURRENT_BINARY_DIR}/mailbox-events.json")
ebi_runtime_test(native_resident resident.cpp "${CMAKE_CURRENT_BINARY_DIR}/resident-events.jsonl")
ebi_runtime_test(native_stack stack.cpp "${CMAKE_CURRENT_BINARY_DIR}/stack-events.jsonl")
if(EBI_SANITIZE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # The native branch intentionally validates pointers against the physical
    # pthread stack. Keep ASan redzones, but don't move test slots to FakeStack.
    target_compile_options(test_native_stack PRIVATE -fsanitize-address-use-after-return=never)
endif()

enable_language(C)
function(ebi_c_probe target library)
    add_executable(${target} c_abi.c ${ARGN})
    target_compile_features(${target} PRIVATE c_std_11)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wstrict-prototypes)
    target_link_libraries(${target} PRIVATE ${library})
    set_target_properties(${target} PROPERTIES LINKER_LANGUAGE CXX)
endfunction()

ebi_c_probe(test_native_abi ebi_runtime)
add_test(NAME native_abi COMMAND test_native_abi)

# The process runtime has no LLVM dependency. When LLVM 21's standalone tools
# are installed, also compile, link, audit and run real System V ELF callers.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    if(CMAKE_NM)
        add_test(NAME native_gc_symbols COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}"
            "-DGC=${EBI_ENABLE_GC}" "-DPRODUCTION=$<TARGET_FILE:ebi_runtime>"
            "-DTESTING=$<TARGET_FILE:ebi_runtime_faults>" "-DHOST=$<TARGET_FILE:test_native_abi>"
            "-DTEST_HOST=$<TARGET_FILE:test_native_resources>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/gc_symbols.cmake")
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        add_executable(test_native_invoke invoke.c invoke_allocations.cpp)
        target_link_libraries(test_native_invoke PRIVATE ebi_runtime)
        target_compile_features(test_native_invoke PRIVATE c_std_11 cxx_std_20)
        target_compile_options(test_native_invoke PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
        target_link_options(test_native_invoke PRIVATE "LINKER:--wrap=_Znam" "LINKER:--wrap=_Znwm")
        add_test(NAME native_invoke COMMAND test_native_invoke)
    endif()
    # The ucontext probe intentionally changes stacks. ASan does not
    # generally support makecontext/swapcontext, so keep it in normal builds.
    if(NOT EBI_SANITIZE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        include(CheckCXXSourceCompiles)
        check_cxx_source_compiles("#include <ucontext.h>
            int main() {
                ucontext_t a{}, b{};
                makecontext(&a, []{}, 0);
                return getcontext(&b) || swapcontext(&b, &a);
            }" EBI_RT_HAS_UCONTEXT)
    endif()
    if(NOT EBI_SANITIZE AND EBI_RT_HAS_UCONTEXT)
        add_executable(test_native_stack_bounds stack_bounds.cpp)
        target_link_libraries(test_native_stack_bounds PRIVATE ebi_runtime)
        target_compile_features(test_native_stack_bounds PRIVATE cxx_std_20)
        target_compile_options(test_native_stack_bounds PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
        target_link_options(test_native_stack_bounds PRIVATE "LINKER:--wrap=pthread_getattr_np")
        add_test(NAME native_stack_bounds COMMAND test_native_stack_bounds
            "${CMAKE_CURRENT_BINARY_DIR}/stack-bounds.json")
        set_tests_properties(native_stack_bounds PROPERTIES TIMEOUT 60)
    endif()
    find_program(EBI_RT_OPT opt-21)
    find_program(EBI_RT_LLC llc-21)
    find_program(EBI_RT_OBJDUMP llvm-objdump-21)
    find_program(EBI_RT_NM llvm-nm-21)
    find_package(Python3 3.10 QUIET COMPONENTS Interpreter)
    if(EBI_RT_OPT AND EBI_RT_LLC AND EBI_RT_OBJDUMP AND EBI_RT_NM AND Python3_Interpreter_FOUND)
        set(probe "${CMAKE_CURRENT_SOURCE_DIR}/interop.ll")
        foreach(level 0 3)
            set(prefix "${CMAKE_CURRENT_BINARY_DIR}/interop-O${level}")
            add_custom_command(OUTPUT "${prefix}.ll" "${prefix}.o"
                COMMAND "${EBI_RT_OPT}" -S "-passes=default<O${level}>" "${probe}" -o "${prefix}.ll"
                COMMAND "${EBI_RT_LLC}" "-O=${level}" -filetype=obj "${prefix}.ll" -o "${prefix}.o"
                DEPENDS "${probe}" VERBATIM)
            set(target test_native_llvm_O${level})
            ebi_c_probe(${target} ebi_runtime_faults "${prefix}.o")
            target_compile_definitions(${target} PRIVATE EBI_TEST_LLVM=1)
            add_test(NAME native_llvm_O${level} COMMAND "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/audit.py" "${EBI_RT_NM}" "${EBI_RT_OBJDUMP}"
                "${probe}" "${prefix}.ll" "${prefix}.o" "$<TARGET_FILE:${target}>"
                "$<TARGET_FILE:ebi_runtime>" "${prefix}.json")
        endforeach()
        add_test(NAME native_abi_mutations COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/mutations.py" "${probe}" "${EBI_RT_OPT}"
            "${EBI_RT_LLC}" "${EBI_RT_OBJDUMP}" "${CMAKE_CURRENT_BINARY_DIR}/mutations.json")
        # These probes inspect local symbols and instructions only. External
        # debuginfod lookups can block objdump even for an unstripped binary.
        set_tests_properties(native_llvm_O0 native_llvm_O3 native_abi_mutations PROPERTIES
            TIMEOUT 90 ENVIRONMENT "DEBUGINFOD_URLS=")
    else()
        message(STATUS "Native LLVM ABI probes unavailable (LLVM 21 tools and Python 3.10 required)")
    endif()
endif()
