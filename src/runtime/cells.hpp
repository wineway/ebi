#pragma once

#include "ebi_runtime.h"

#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

namespace ebi::runtime {
// Kept with the allocation. Code supplying the descriptor may be unloaded
// while a checked owner is still live, so do not retain its pointers.
struct CellLayout {
    uint32_t alignment;
    std::string identity, widths;
    explicit CellLayout(const ebi_rt_cell_type& t)
        : alignment(t.alignment), identity(t.identity), widths(t.widths) {}

    static uint64_t aligned(uint64_t offset, uint64_t a) { return (offset + a - 1) & ~(a - 1); }

    static bool identityMatches(std::string_view name, std::string_view format, uint32_t align) {
        if (name == "u8")
            return format == "1" && align == 1;
        if (name == "u32")
            return format == "4" && align == 4;
        if (!name.starts_with("record."))
            return false;
        name.remove_prefix(7);
        if (name.empty() || name.front() == '.')
            return false;
        size_t parts = 1;
        bool half = false;
        for (char c : name) {
            if (c == '.') {
                if (half)
                    return false;
                ++parts;
            } else {
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                    return false;
                half = !half;
            }
        }
        return !half && parts == format.size() + 2; // module, tag, fields
    }

    static bool valid(const ebi_rt_cell_type& t) {
        if (!t.identity || !*t.identity || !t.widths || !std::has_single_bit(t.alignment) ||
            t.alignment > alignof(std::max_align_t) ||
            t.size > uint64_t(std::numeric_limits<std::ptrdiff_t>::max()))
            return false;
        if (!identityMatches(t.identity, t.widths, t.alignment))
            return false;
        uint64_t end{};
        for (char c : std::string_view(t.widths)) {
            if (c != '1' && c != '4')
                return false;
            auto width = unsigned(c - '0');
            end = aligned(end, width) + width;
            if (t.alignment < width || end > t.size)
                return false;
        }
        return aligned(end, t.alignment) == t.size;
    }

    bool matches(const ebi_rt_cell_type& t) const {
        return t.identity && t.widths && t.alignment == alignment && identity == t.identity &&
               widths == t.widths;
    }

    static bool fits(std::string_view format, const uint32_t* values) {
        if (!values && !format.empty())
            return false;
        for (size_t i = 0; i < format.size(); ++i)
            if (format[i] == '1' && values[i] > UINT8_MAX)
                return false;
        return true;
    }

    // Callers hold both locks across a complete logical operation. After
    // validation no field access can allocate or fail partway through a store.
    template <class F>
    uint64_t each(F field) const {
        uint64_t end{}, logical{};
        for (size_t i = 0; i < widths.size(); ++i) {
            auto width = unsigned(widths[i] - '0');
            auto start = aligned(end, width);
            field(i, start, width);
            end = start + width;
            logical += width;
        }
        return logical;
    }
    uint64_t store(uint8_t* dest, const uint32_t* values) const {
        return each([&](size_t i, uint64_t offset, unsigned width) {
            if (width == 1)
                dest[offset] = static_cast<uint8_t>(values[i]);
            else
                std::memcpy(dest + offset, values + i, sizeof(uint32_t));
        });
    }
    uint64_t load(uint32_t* values, const uint8_t* source) const {
        return each([&](size_t i, uint64_t offset, unsigned width) {
            if (width == 1)
                values[i] = source[offset];
            else
                std::memcpy(values + i, source + offset, sizeof(uint32_t));
        });
    }
};
} // namespace ebi::runtime
