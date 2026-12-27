# Retain the actual target object with the compiler, including after install.
file(READ "${OBJECT}" bytes HEX)
file(READ "${PROCESSES}" scheduler HEX)
if(NOT bytes MATCHES "^7f454c46" OR NOT scheduler MATCHES "^213c617263683e0a")
    message(FATAL_ERROR "Standalone execution requires an ELF startup object and process archive")
endif()
string(REGEX REPLACE "(..)" "0x\\1," values "${bytes}")
string(REGEX REPLACE "(..)" "0x\\1," process_bytes "${scheduler}")
file(CONFIGURE OUTPUT "${OUTPUT}" CONTENT [=[
#pragma once

namespace ebi::aot::pinned {
inline constexpr unsigned char startup[] = {@values@};
inline constexpr unsigned char processes[] = {@process_bytes@};
}
]=] @ONLY)
