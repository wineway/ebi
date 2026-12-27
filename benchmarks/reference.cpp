// Standalone C++ semantic controls. Never time the text protocol.
#include <bit>
#include <cfenv>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using std::size_t;
using std::uint16_t;
using std::uint32_t;
using std::uint64_t;
using std::uint8_t;
using Wide = unsigned __int128;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

namespace {
#ifdef EBI_REFERENCE_TRACE
struct Work {
    uint64_t checked{}, multiplies{}, additions{}, headerBytes{};
} work;
#define COUNT(field, n) (work.field += (n))
#else
#define COUNT(field, n) ((void)0)
#endif

struct Order {
    uint64_t id, price;
    uint32_t quantity;
    uint16_t flags;
    uint8_t side;
};

[[gnu::noinline]] Wide price_of(const Order& order) {
    COUNT(multiplies, 1);
    return Wide(order.price) * Wide(order.quantity);
}

[[gnu::noinline]] Wide batch(std::span<const Order> orders) {
    Wide checksum = 0;
    for (const auto& order : orders) {
        checksum += price_of(order); // Only the batch checksum wraps, modulo 2^128.
        COUNT(additions, 1);
    }
    return checksum;
}

[[gnu::noinline]] uint64_t sum32(std::span<const uint32_t> values) {
    // The driver checks the length bound up front.
    uint64_t acc = 0;
    for (auto x : values) {
        acc += uint64_t(x);
        COUNT(additions, 1);
    }
    return acc;
}

struct Dot {
    const char* error;
    uint32_t bits{};
};

[[gnu::noinline]] Dot dot(std::span<const float> a, std::span<const float> b) {
    if (a.size() != b.size())
        return {"length"};
    for (auto values : {a, b}) {
        for (float x : values) {
            COUNT(checked, 1);
            if (!std::isfinite(x))
                return {"nonfinite"};
        }
    }
    float acc = 0.0f;
    for (size_t i = 0; i < a.size(); ++i) {
        const float product = a[i] * b[i];
        COUNT(multiplies, 1);
        if (!std::isfinite(product))
            return {"badarith"};
        acc += product;
        COUNT(additions, 1);
        if (!std::isfinite(acc))
            return {"badarith"};
    }
    return {nullptr, std::bit_cast<uint32_t>(acc)};
}

struct Frame {
    const char* error;
    std::span<const uint8_t> payload{};
};

[[gnu::noinline]] Frame parse(std::span<const uint8_t> input, size_t cap) {
    if (input.size() < 2)
        return {"header"};
    const size_t n = (size_t(input[0]) << 8) | size_t(input[1]);
    COUNT(headerBytes, 2);
    if (n > cap)
        return {"limit"};
    if (n > input.size() - 2)
        return {"truncated"};
    return {nullptr, input.subspan(2, n)};
}

#ifndef EBI_REFERENCE_LIBRARY
struct Invalid {};

// Parse one fixture per line. A bogus element count cannot allocate a vector larger than
// the row, and unsigned fields reject negative values and overflow before conversion.
struct Row {
    std::string_view rest;
    std::string_view token() {
        if (rest.empty())
            throw Invalid{};
        const auto split = rest.find(' ');
        const auto word = rest.substr(0, split);
        rest = split == rest.npos ? std::string_view{} : rest.substr(split + 1);
        return word;
    }
    template <class T>
    T read() {
        const auto s = token();
        T n{};
        const auto end = s.data() + s.size();
        const auto [stop, status] = std::from_chars(s.data(), end, n);
        if (status != std::errc{} || stop != end)
            throw Invalid{};
        return n;
    }
    size_t count() {
        const auto n = read<size_t>();
        if (n > rest.size())
            throw Invalid{};
        return n;
    }
    Order order() {
        return {read<uint64_t>(), read<uint64_t>(), read<uint32_t>(), read<uint16_t>(),
                read<uint8_t>()};
    }
    std::vector<float> floats(size_t n) {
        std::vector<float> values(n);
        for (auto& x : values)
            x = std::bit_cast<float>(read<uint32_t>());
        return values;
    }
};

std::string halves(Wide value) {
    return std::to_string(uint64_t(value >> 64)) + " " + std::to_string(uint64_t(value));
}

std::string evaluate(Row& row) {
    const auto op = row.token();
    if (op == "layout") {
        return std::to_string(sizeof(Order)) + " " + std::to_string(alignof(Order)) + " " +
               std::to_string(offsetof(Order, id)) + " " + std::to_string(offsetof(Order, price)) +
               " " + std::to_string(offsetof(Order, quantity)) + " " +
               std::to_string(offsetof(Order, flags)) + " " + std::to_string(offsetof(Order, side));
    }
    if (op == "order")
        return halves(price_of(row.order()));
    if (op == "batch") {
        std::vector<Order> values(row.count());
        for (auto& order : values)
            order = row.order();
        return halves(batch(values));
    }
    if (op == "sum") {
        const auto n = row.count();
        if (n > UINT64_MAX / UINT32_MAX)
            throw Invalid{};
        std::vector<uint32_t> values(n);
        for (auto& x : values)
            x = row.read<uint32_t>();
        return std::to_string(sum32(values));
    }
    if (op == "dot") {
        const auto n = row.count();
        const auto m = row.count();
        const auto a = row.floats(n);
        const auto b = row.floats(m);
        const auto result = dot(a, b);
        return result.error ? result.error : std::to_string(result.bits);
    }
    if (op == "parse") {
        const auto cap = row.read<size_t>();
        std::vector<uint8_t> bytes(row.count());
        for (auto& x : bytes)
            x = row.read<uint8_t>();
        const auto frame = parse(bytes, cap);
        if (frame.error)
            return frame.error;
        if (bytes.size() < 2 || frame.payload.data() != bytes.data() + 2 ||
            frame.payload.size() > bytes.size() - 2)
            throw Invalid{};
        const auto consumed = frame.payload.size() + 2;
        return "ok 2 " + std::to_string(frame.payload.size()) + " " + std::to_string(consumed) +
               " " + std::to_string(bytes.size() - consumed);
    }
    throw Invalid{};
}
#endif
} // namespace

#ifndef EBI_REFERENCE_LIBRARY
int main() {
    if (std::fegetround() != FE_TONEAREST) {
        std::cerr << "expected round-to-nearest\n";
        return 3;
    }
    std::ios::sync_with_stdio(false);
    std::string line;
    size_t number = 0;
    while (std::getline(std::cin, line)) {
        ++number;
        try {
            Row row{line};
            const auto answer = evaluate(row);
            if (!row.rest.empty() || line.ends_with(' '))
                throw Invalid{};
            std::cout << answer << '\n';
#ifdef EBI_REFERENCE_TRACE
            std::cerr << work.checked << ' ' << work.multiplies << ' ' << work.additions << ' '
                      << work.headerBytes << '\n';
            work = {};
#endif
        } catch (const Invalid&) {
            std::cerr << "invalid fixture row " << number << '\n';
            return 2;
        }
    }
    return std::cin.bad() || !std::cout ? 1 : 0;
}
#endif
