// Same C++ kernels as the reference protocol, with no text parsing or tracing.
#define EBI_REFERENCE_LIBRARY
#include "../reference.cpp"

#include <array>
#include <chrono>
#include <random>
#include <stdexcept>
#include <xmmintrin.h>

extern "C" unsigned ebi_11_bench_order_value_1(void*, const Order*);
extern "C" unsigned ebi_9_bench_sum_sum_1(void*, const uint32_t*, uint64_t);
extern "C" unsigned ebi_9_bench_f32_dot_2(void*, const float*, uint64_t, const float*, uint64_t);
extern "C" unsigned ebi_11_bench_parse_parse_2(void*, const uint8_t*, uint64_t, uint64_t);

namespace {
using Clock = std::chrono::steady_clock;
static_assert(sizeof(Order) == 24 && alignof(Order) == 8 && offsetof(Order, price) == 8 &&
              offsetof(Order, quantity) == 16 && offsetof(Order, side) == 22);

struct View {
    const uint8_t* data;
    uint64_t length;
    bool operator==(const View&) const = default;
};

template <typename T>
struct Answer {
    T result;
    unsigned status;
};

template <bool Ebi, typename T, typename F>
[[gnu::noinline]] int64_t measure(std::vector<Answer<T>>& out, F kernel) {
    const auto start = Clock::now();
    for (size_t i = 0; i < out.size(); ++i) {
        // Neither compiler can hoist a repeated call across this boundary.
        asm volatile("" ::: "memory");
        out[i].status = kernel.template operator()<Ebi>(i, out[i].result);
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

// The hash is only an observation of the answers. Verification checks every
// raw result and every status, including source pointers, outside the timer.
uint64_t observed(Wide x) {
    return uint64_t(x >> 64) ^ uint64_t(x);
}
uint64_t observed(View x) {
    return x.length;
}

uint64_t fingerprint(std::span<const std::byte> bytes, uint64_t hash = 14695981039346656037ULL) {
    for (const auto byte : bytes)
        hash = (hash ^ uint8_t(byte)) * 1099511628211ULL;
    return hash;
}

template <typename T, typename F>
void pair(std::string_view path, size_t calls, size_t length, uint64_t inputs,
          std::mt19937_64& random, F kernel) {
    const bool ebiFirst = random() & 1;
    std::vector<Answer<T>> cpp(calls), ebi(calls);
    auto check = [&] {
        uint64_t checksum = 0;
        for (size_t i = 0; i < calls; ++i) {
            if (ebi[i].status || cpp[i].status || ebi[i].result != cpp[i].result)
                throw std::runtime_error(std::string(path) + " mismatch at " + std::to_string(i));
            checksum = (checksum ^ observed(cpp[i].result)) * 1099511628211ULL;
        }
        return checksum;
    };

    measure<false>(cpp, kernel);
    measure<true>(ebi, kernel);
    const uint64_t warmup = check();
    int64_t a, b;
    if (ebiFirst) {
        b = measure<true>(ebi, kernel);
        a = measure<false>(cpp, kernel);
    } else {
        a = measure<false>(cpp, kernel);
        b = measure<true>(ebi, kernel);
    }
    if (check() != warmup || a <= 0 || b <= 0)
        throw std::runtime_error("unstable result or invalid clock");
    std::cout << path << ' ' << calls << ' ' << length << ' ' << (ebiFirst ? "ebi" : "cpp") << ' '
              << a << ' ' << b << ' ' << inputs << ' ' << warmup << '\n';
}

void orders(std::mt19937_64& random) {
    std::vector<Order> inputs(65536);
    for (auto& item : inputs)
        item = {random(), random(), uint32_t(random()), uint16_t(random()), uint8_t(random())};
    uint64_t hash = fingerprint({});
    for (const auto& row : inputs) {
        // Exclude the one trailing byte of structure padding.
        hash = fingerprint(std::as_bytes(std::span(&row, 1)).first(23), hash);
    }
    pair<Wide>("order", inputs.size(), 1, hash, random, [&]<bool Ebi>(size_t i, Wide& value) {
        if constexpr (Ebi)
            return ebi_11_bench_order_value_1(&value, &inputs[i]);
        value = price_of(inputs[i]);
        return 0U;
    });
}

void sums(std::mt19937_64& random, size_t count, size_t calls) {
    constexpr size_t windows = 64;
    std::vector<uint32_t> data(count + windows);
    for (auto& x : data)
        x = uint32_t(random());
    if (count > UINT64_MAX / UINT32_MAX)
        throw std::runtime_error("sum length outside the C++ precondition");
    auto hash = fingerprint(std::as_bytes(std::span(data)));
    pair<uint64_t>("sum", calls, count, hash, random, [&]<bool Ebi>(size_t i, uint64_t& value) {
        const auto* p = data.data() + i % windows;
        if constexpr (Ebi)
            return ebi_9_bench_sum_sum_1(&value, p, count);
        value = sum32({p, count});
        return 0U;
    });
}

void dots(std::mt19937_64& random) {
    constexpr size_t count = 4096, windows = 64;
    std::vector<float> xs(count + windows), ys(count + windows);
    for (auto* values : {&xs, &ys})
        for (float& x : *values)
            x = float(int(random() % 65537) - 32768) / 32768.0f;
    auto hash = fingerprint(std::as_bytes(std::span(xs)));
    hash = fingerprint(std::as_bytes(std::span(ys)), hash);
    pair<uint32_t>("dot", 256, count, hash, random, [&]<bool Ebi>(size_t i, uint32_t& value) {
        const auto* p = xs.data() + i % windows;
        const auto* q = ys.data() + i % windows;
        if constexpr (Ebi)
            return ebi_9_bench_f32_dot_2(&value, p, count, q, count);
        const auto answer = dot({p, count}, {q, count});
        value = answer.bits;
        return unsigned(answer.error != nullptr);
    });
}

void frames(std::mt19937_64& random) {
    constexpr size_t bytes = 512, cap = bytes - 2;
    std::vector<std::array<uint8_t, bytes>> inputs(1024);
    for (auto& frame : inputs) {
        const auto length = random() % (cap + 1);
        frame[0] = uint8_t(length >> 8);
        frame[1] = uint8_t(length);
    }
    auto hash = fingerprint(std::as_bytes(std::span(inputs)));
    pair<View>("parse", 65536, 1, hash, random, [&]<bool Ebi>(size_t i, View& value) {
        const auto& frame = inputs[i % inputs.size()];
        if constexpr (Ebi)
            return ebi_11_bench_parse_parse_2(&value, frame.data(), bytes, cap);
        const auto answer = parse(frame, cap);
        value = {answer.payload.data(), answer.payload.size()};
        return unsigned(answer.error != nullptr);
    });
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2 || std::fegetround() != FE_TONEAREST || (_mm_getcsr() & 0xe040))
        return 2;
    std::mt19937_64 random(std::stoull(argv[1]));
    orders(random);
    sums(random, 0, 65536);
    sums(random, 64, 16384);
    sums(random, 4096, 256);
    sums(random, 1048576, 4);
    dots(random);
    frames(random);
}
