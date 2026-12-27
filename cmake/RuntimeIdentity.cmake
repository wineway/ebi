# The archive identity supports ordinary linking in every configuration.
# The update capability additionally needs an independent implementation check.
file(SHA256 "${RUNTIME}" hash)
file(SIZE "${RUNTIME}" size)
set(reviewed false)
set(source "")
set(profile "")
set(reason "requires the reviewed Linux x86-64 clang++-21 Release configuration without extra flags")
if(REVIEW AND CXX STREQUAL "/usr/bin/clang++-21")
    # Do not inherit compiler search paths, Python packages or launchers.
    execute_process(
        COMMAND /usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C
            /usr/bin/python3 -I -B -S "${CMAKE_CURRENT_LIST_DIR}/ReviewRuntime.py"
            "${SOURCE}" "${BUILD}" "${OBJECTS}" "${RUNTIME}" "${hash}" "${GC}"
        RESULT_VARIABLE result OUTPUT_VARIABLE evidence ERROR_VARIABLE error
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
    string(LENGTH "${evidence}" length)
    if(result STREQUAL "0" AND length EQUAL 64 AND evidence MATCHES "^[a-f0-9]+$")
        set(reviewed true)
        set(source "${evidence}")
        string(CONCAT profile "Linux x86-64 Ubuntu clang++-21 21.1.8 (6ubuntu1) Release "
            "-O3 -DNDEBUG -std=gnu++20 -fPIC -Wall -Wextra -Wpedantic -Wshadow "
            "EBI_ENABLE_GC=${GC} llvm-ar-21 llvm-ranlib-21")
        set(reason "")
    elseif(result STREQUAL "1" AND error MATCHES "^[-a-zA-Z0-9_./ +]+$")
        set(reason "${error}")
    else()
        set(reason "reviewed production runtime reproduction unavailable")
    endif()
endif()
file(CONFIGURE OUTPUT "${OUTPUT}" CONTENT [=[
#pragma once

#define EBI_UPDATE_REVIEW_V1 1

namespace ebi::aot::pinned {
inline constexpr char runtime[] = "@hash@";
inline constexpr unsigned long long size = @size@;
inline constexpr char compiler[] = R"ebi(@CXX@)ebi";
inline constexpr bool reviewedUpdates = @reviewed@;
inline constexpr char reviewedSource[] = "@source@";
inline constexpr char reviewedProfile[] = "@profile@";
inline constexpr char reviewFailure[] = "@reason@";
}
]=] @ONLY)
