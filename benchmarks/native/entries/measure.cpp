#include "order.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// Dynamic inputs retain negative values and one-past-maximum values even for u64.
struct Dynamic {
    std::string_view tag;
    size_t count;
    std::array<__int128_t, 5> fields;
};

struct Answer {
    Wide result;
    uint32_t status;
};

using Expected = std::array<unsigned char, 20>;
static_assert(std::endian::native == std::endian::little);
static_assert(alignof(Wide) == 16 && offsetof(Answer, status) == 16);

extern "C" [[gnu::noinline]] uint32_t convert_order(Wide* out, const Dynamic* source) {
    if (!out || !source || source->tag != "order" || source->count != 5)
        return 2;
    const auto& x = source->fields;
    if (x[0] < 0 || x[0] > UINT64_MAX || x[1] < 0 || x[1] > UINT64_MAX || x[2] < 0 ||
        x[2] > UINT32_MAX || x[3] < 0 || x[3] > UINT16_MAX || x[4] < 0 || x[4] > UINT8_MAX)
        return 2;
    const Order row{uint64_t(x[0]), uint64_t(x[1]), uint32_t(x[2]), uint16_t(x[3]), uint8_t(x[4])};
    return ebi_5_order_value_1(out, &row);
}

template <auto entry, class T>
[[gnu::always_inline]] inline int64_t batch(const T* input, Answer* output, size_t count) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < count; ++i)
        output[i].status = entry(&output[i].result, &input[i]);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

extern "C" [[gnu::noinline]] int64_t run_direct(const Order* input, Answer* output, size_t count) {
    return batch<ebi_5_order_value_1>(input, output, count);
}

extern "C" [[gnu::noinline]] int64_t run_dynamic(const Dynamic* input, Answer* output,
                                                 size_t count) {
    return batch<convert_order>(input, output, count);
}

namespace {
Dynamic expand(const Order& row) {
    return {"order", 5, {row.id, row.price, row.quantity, row.flags, row.side}};
}

void preflight() {
    constexpr Order sample{7, 125, 4, 0, 1};
    constexpr Order top{UINT64_MAX, UINT64_MAX, UINT32_MAX, UINT16_MAX, UINT8_MAX};
    constexpr Wide sentinel = ~Wide{0};
    auto valid = [&](Order row, Wide expected) {
        const auto source = expand(row);
        Wide direct = sentinel, dynamic = sentinel;
        if (ebi_5_order_value_1(&direct, &row) || convert_order(&dynamic, &source) ||
            direct != expected || dynamic != expected)
            throw std::runtime_error("incorrect wide product");
    };
    valid({}, 0);
    valid(sample, 500);
    valid({3, uint64_t{1} << 63, 2, 1, 255}, Wide{1} << 64);
    valid(top, (Wide{0xfffffffe} << 64) | 0xffffffff00000001ULL);

    Wide out = sentinel;
    const auto source = expand(sample);
    if (ebi_5_order_value_1(nullptr, &sample) != 2 || ebi_5_order_value_1(&out, nullptr) != 2 ||
        out != sentinel || convert_order(nullptr, &source) != 2 ||
        convert_order(&out, nullptr) != 2 || out != sentinel)
        throw std::runtime_error("incorrect null argument handling");
    auto reject = [&](Dynamic bad) {
        if (convert_order(&out, &bad) != 2 || out != sentinel)
            throw std::runtime_error("invalid dynamic order affected the result");
    };
    reject({"other", 5, source.fields});
    reject({"order", 4, source.fields});
    reject({"order", 6, source.fields});
    constexpr unsigned widths[] = {64, 64, 32, 16, 8};
    for (size_t i = 0; i < source.fields.size(); ++i) {
        auto bad = source;
        bad.fields[i] = -1;
        reject(bad);
        bad.fields[i] = __int128_t{1} << widths[i];
        reject(bad);
    }
}

template <typename T>
std::vector<T> readRows(const char* path, size_t count) {
    std::ifstream file(path, std::ios::binary);
    std::vector<T> rows(count);
    if (!file.read(reinterpret_cast<char*>(rows.data()), count * sizeof(T)) || file.peek() != EOF)
        throw std::runtime_error("unexpected input size");
    return rows;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 6)
        return 2;
    std::string_view path = argv[1];
    const size_t count = std::stoull(argv[4]), passes = std::stoull(argv[5]);
    if ((path != "direct" && path != "dynamic") || !count || !passes)
        return 2;
    preflight();
    auto inputs = readRows<Order>(argv[2], count);
    auto expected = readRows<Expected>(argv[3], count);
    std::vector<Dynamic> dynamic;
    if (path == "dynamic") {
        dynamic.reserve(count);
        for (const auto& row : inputs)
            dynamic.push_back(expand(row));
    }

    std::vector<Answer> outputs(count);
    std::vector<int64_t> samples;
    // The first sweep warms the selected path. Validate every sweep, including
    // the warmup, against the full results computed independently in Python.
    for (size_t i = 0; i <= passes; ++i) {
        std::fill(outputs.begin(), outputs.end(), Answer{~Wide{0}, UINT32_MAX});
        const auto ns = path == "direct" ? run_direct(inputs.data(), outputs.data(), count)
                                         : run_dynamic(dynamic.data(), outputs.data(), count);
        for (size_t j = 0; j < count; ++j)
            if (std::memcmp(&outputs[j], expected[j].data(), sizeof(Expected)))
                throw std::runtime_error("incorrect result at row " + std::to_string(j));
        samples.push_back(ns);
    }
    std::cout << count;
    for (auto ns : samples)
        std::cout << ' ' << ns;
    std::cout << '\n';
}
