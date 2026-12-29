#pragma once

#include "cell_format.hpp"
#include "ebi_runtime.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ebi::runtime {
// A descriptor is decoded once, before publication. The owner may outlive
// the compiled unit that supplied the strings. No access retains a caller
// pointer, allocates scratch storage, or parses the descriptor again.
class CellLayout {
    static constexpr unsigned maxDepth = 256;

    struct Cursor {
        std::string_view text;

        bool take(std::string_view prefix) {
            if (!text.starts_with(prefix))
                return false;
            text.remove_prefix(prefix.size());
            return true;
        }
        bool number(uint64_t& value) {
            if (text.empty())
                return false;
            auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc{} || (end - text.data() > 1 && text.front() == '0'))
                return false;
            text.remove_prefix(end - text.data());
            return true;
        }
        bool atom(std::string_view& bytes) {
            bytes = text.substr(0, text.find_first_not_of("0123456789abcdef"));
            text.remove_prefix(bytes.size());
            return bytes.size() % 2 == 0;
        }
        bool qualified(std::string_view& module, std::string_view& name) {
            return atom(module) && !module.empty() && take(".") && atom(name);
        }
        bool component(std::string_view& bytes) {
            uint64_t length{};
            if (!number(length) || !take("_") || !length || length > text.size())
                return false;
            bytes = text.substr(0, length);
            text.remove_prefix(length);
            return true;
        }
    };

    struct Node {
        static constexpr uint64_t limit = std::numeric_limits<std::ptrdiff_t>::max();
        char kind{};
        bool contiguous{true};
        uint32_t alignment{1};
        uint64_t offset{}, size{}, count{}, payload{};
        std::vector<Node> children;

        static uint64_t roundUp(uint64_t n, uint32_t alignment) {
            return (n + alignment - 1) & ~uint64_t(alignment - 1);
        }
        bool scalar() const { return kind != '(' && kind != '{' && kind != '['; }

        // One node per declaration field or constructor, independent of the
        // number of elements of an array. Check arithmetic before advancing.
        bool parse(Cursor& shape, unsigned depth = 0) {
            auto& text = shape.text;
            if (text.empty() || depth > maxDepth)
                return false;
            kind = text.front();
            text.remove_prefix(1);
            if (kind == '(' || kind == '{') {
                const char end = kind == '(' ? ')' : '}';
                while (!text.empty() && text.front() != end) {
                    auto& child = children.emplace_back();
                    if (!child.parse(shape, depth + 1))
                        return false;
                    alignment = std::max(alignment, child.alignment);
                    if (kind == '(') {
                        child.offset = roundUp(size, child.alignment);
                        if (child.offset > limit - child.size)
                            return false;
                        contiguous &= child.contiguous && child.offset == size;
                        size = child.offset + child.size;
                    } else {
                        if (child.kind != '(')
                            return false;
                        size = std::max(size, child.size);
                    }
                }
                if (text.empty())
                    return false;
                text.remove_prefix(1);
                if (kind == '{') {
                    if (children.empty() || children.size() > UINT32_MAX)
                        return false;
                    contiguous = false;
                    count = tagBytes(children.size());
                    payload = roundUp(count, alignment);
                    alignment = std::max(alignment, static_cast<uint32_t>(count));
                    if (size > limit - payload)
                        return false;
                    size += payload;
                }
            } else if (kind == '[') {
                auto& element = children.emplace_back();
                if (!shape.number(count) || !shape.take(":") || !element.parse(shape, depth + 1) ||
                    !element.scalar() || !shape.take("]") || count > limit / element.size)
                    return false;
                alignment = element.alignment;
                size = count * element.size;
            } else {
                for (const auto& scalar : cellScalars)
                    if (scalar.code == kind)
                        size = alignment = scalar.bytes;
                if (!size)
                    return false;
            }
            contiguous &= size % alignment == 0;
            size = roundUp(size, alignment);
            return size <= limit;
        }

        // Plain scalar fields need no separate name. Each shape code
        // already fixes the exact machine type, including signedness.
        bool fieldsMatch(Cursor& id, unsigned depth, bool record) const {
            for (size_t i = 0; i < children.size(); ++i) {
                const auto& field = children[i];
                Cursor next = id;
                uint64_t index{};
                if (!next.take(":") || !next.number(index) || index != i + record) {
                    if (!field.scalar())
                        return false;
                    continue;
                }
                std::string_view child;
                if (!next.take(".") || !next.component(child) ||
                    (field.scalar() && child.find('@') == std::string_view::npos) ||
                    !field.named({child}, depth + 1))
                    return false;
                id = next;
            }
            return true;
        }

        bool constructorsMatch(Cursor& id, unsigned depth) const {
            std::set<std::string_view> tags;
            for (const auto& arm : children) {
                std::string_view tag, child;
                bool tuple = id.take(":t");
                if ((!tuple && !id.take(":a")) || !id.atom(tag) || !tags.insert(tag).second ||
                    !id.take(".") || !id.component(child) ||
                    (!tuple && (!arm.children.empty() || child != "tuple")) ||
                    !arm.named({child}, depth + 1, tag))
                    return false;
            }
            return true;
        }

        // Read each identity in lockstep with the corresponding shape.
        // Even phantom type parameters have their own complete descriptor.
        bool named(Cursor id, unsigned depth = 0, std::optional<std::string_view> tag = {}) const {
            if (depth > maxDepth)
                return false;
            std::string_view module, name, child;
            bool record = false, nominal = false;
            uint64_t parameters = 0;
            if (kind == '(') {
                record = id.take("record.");
                if (record) {
                    if (!id.qualified(module, name) || (tag && name != *tag))
                        return false;
                    std::set<std::string_view> fields;
                    for (size_t i = 0; i < children.size(); ++i)
                        if (!id.take(".") || !id.atom(child) || !fields.insert(child).second)
                            return false;
                } else if (!id.take("tuple"))
                    return false;
                if (!fieldsMatch(id, depth, record))
                    return false;
            } else if (kind == '[') {
                uint64_t length{};
                if (!id.take("array.") || !id.number(length) || length != count || !id.take(".") ||
                    !id.component(child) || child.find('@') != std::string_view::npos ||
                    !children.front().named({child}, depth + 1))
                    return false;
            } else if (kind == '{') {
                if (!id.take("sum"))
                    return false;
                nominal = id.take(".");
                if (nominal) {
                    if (!id.qualified(module, name))
                        return false;
                    while (id.take(".")) {
                        std::string_view format;
                        if (!id.component(child) || !id.take("-") || !id.component(format))
                            return false;
                        Node parameter;
                        Cursor shape{format};
                        if (!parameter.parse(shape, depth + 1) || !shape.text.empty() ||
                            !parameter.named({child}, depth + 1))
                            return false;
                        ++parameters;
                    }
                }
                if (!constructorsMatch(id, depth))
                    return false;
            } else {
                for (const auto& format : cellScalars)
                    if (kind == format.code && !id.take(format.name))
                        return false;
            }
            if (id.take("@")) {
                std::string_view owner, alias;
                uint64_t arity{};
                if (record || tag || !id.qualified(owner, alias) || !id.take(".") ||
                    !id.number(arity) ||
                    (nominal && (module != owner || name != alias || arity != parameters)))
                    return false;
            } else if (nominal)
                return false;
            return id.text.empty();
        }

        template <typename T>
        static T read(const uint8_t* bytes) {
            T value;
            std::memcpy(&value, bytes, sizeof(T));
            return value;
        }
        uint32_t tag(const uint8_t* bytes) const {
            return count == 1 ? *bytes : count == 2 ? read<uint16_t>(bytes) : read<uint32_t>(bytes);
        }
        bool valid(const uint8_t* data) const {
            if (!size)
                return true;
            if (kind == '{') {
                auto index = tag(data);
                return index < children.size() && children[index].valid(data + payload);
            }
            if (kind == '(') {
                for (const auto& child : children)
                    if (!child.valid(data + child.offset))
                        return false;
            } else if (kind == '[') {
                auto& item = children.front();
                if (item.kind == 'f' || item.kind == 'd')
                    for (uint64_t i = 0; i < count; ++i)
                        if (!item.valid(data + i * item.size))
                            return false;
            } else if (kind == 'f') {
                return (read<uint32_t>(data) & 0x7f800000u) != 0x7f800000u;
            } else if (kind == 'd') {
                return (read<uint64_t>(data) & 0x7ff0000000000000ull) != 0x7ff0000000000000ull;
            }
            return true;
        }

        // Both locks remain held from validation through commit. Never read
        // padding from a host value or copy an inactive alternative.
        uint64_t copy(uint8_t* dest, const uint8_t* source) const {
            if (!size)
                return 0;
            // Only products with no padding or overlapping alternatives
            // can use the same bulk transfer as raw machine elements.
            if (contiguous) {
                std::memcpy(dest, source, size);
                return size;
            }
            uint64_t logical{}, end{};
            auto pad = [&](uint64_t next) {
                if (end < next)
                    std::memset(dest + end, 0, next - end);
            };
            auto field = [&](const Node& child, uint64_t start) {
                pad(start);
                logical += child.copy(dest + start, source + start);
                end = start + child.size;
            };
            if (kind == '(') {
                for (const auto& child : children)
                    field(child, child.offset);
            } else {
                auto index = tag(source);
                std::memcpy(dest, source, count);
                logical = end = count;
                field(children[index], payload);
            }
            pad(size);
            return logical;
        }
    };

    Node root;
    std::string identity, encoding;

public:
    bool initialize(const ebi_rt_cell_type& t) {
        if (!t.identity || !t.shape || !std::has_single_bit(t.alignment) ||
            t.alignment > alignof(std::max_align_t) || t.size > Node::limit)
            return false;
        Cursor format{t.shape};
        if (!root.parse(format) || !format.text.empty() || root.size != t.size ||
            root.alignment != t.alignment || !root.named({t.identity}))
            return false;
        identity = t.identity;
        encoding = t.shape;
        return true;
    }

    bool matches(const ebi_rt_cell_type& t) const {
        return t.identity && t.shape && root.size == t.size && root.alignment == t.alignment &&
               identity == t.identity && encoding == t.shape;
    }
    bool fits(const void* value) const {
        return (!root.size || value) && root.valid(static_cast<const uint8_t*>(value));
    }
    uint64_t copy(void* dest, const void* source) const {
        return root.copy(static_cast<uint8_t*>(dest), static_cast<const uint8_t*>(source));
    }
};
} // namespace ebi::runtime
