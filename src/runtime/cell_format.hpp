#pragma once

#include <cstdint>
#include <string_view>

namespace ebi::runtime {
// An ordinal is zero-based. The largest constructor number fixes its width.
constexpr unsigned tagBytes(uint64_t alternatives) {
    return alternatives <= 256 ? 1 : alternatives <= 65536 ? 2 : 4;
}

// Each scalar has its own code, even when the target gives two types the
// same size. The code, never the host C++ type of an argument, fixes width.
struct CellScalar {
    std::string_view name;
    char code;
    uint8_t bytes;
};
inline constexpr CellScalar cellScalars[] = {
    {"u8", '1', 1},    {"u16", '2', 2},   {"u32", '4', 4}, {"u64", '8', 8}, {"u128", 'Q', 16},
    {"usize", 'S', 8}, {"i8", 'b', 1},    {"i16", 'h', 2}, {"i32", 'i', 4}, {"i64", 'l', 8},
    {"i128", 'q', 16}, {"isize", 's', 8}, {"f32", 'f', 4}, {"f64", 'd', 8},
};
} // namespace ebi::runtime
