// Physically reorder entire inputs before the clock. Reuse the record benchmark's
// compiled loop and measure the independent slice kernel over contiguous frames.
#include "cases.hpp"
#include <chrono>
#include <iostream>
#include <numeric>
#include <sched.h>
#include <string>
#include <vector>

#ifdef EBI_COUNT_EVENTS
#include "counters.hpp"
#endif

using namespace workload;
using Ns = std::int64_t;
using U32 = std::uint32_t;
constexpr size_t rows = 4096;
extern "C" Ns run_batch(const Input*, Answer*, size_t, Byte);
extern "C" int ebi_7_samples_sample_2(U32*, Byte, const U32*, Word);

struct Frame {
    std::array<U32, 5> data;
    Byte left;
    bool operator==(const Frame&) const = default;
};

struct Result {
    U32 value;
    int status;
    bool operator==(const Result&) const = default;
};

static void invoke(const Frame& in, Result& out, Byte length) {
    out.status = ebi_7_samples_sample_2(&out.value, in.left, in.data.data(), length);
}

extern "C" [[gnu::noinline]] Ns run_sample(const Frame* input, Result* output, size_t n,
                                           Byte length) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < n; ++i)
        invoke(input[i], output[i], length);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

using Board = std::array<Byte, 32>;
struct Request {
    Board data;
    Byte code;
    std::uint16_t n;
    Word value;
    bool operator==(const Request&) const = default;
};
struct Reply {
    Board data;
    int status;
    bool operator==(const Reply& rhs) const {
        for (size_t i = 0; i < data.size(); ++i)
            if (i != 3 && i != 11 && data[i] != rhs.data[i])
                return false;
        return status == rhs.status;
    }
};

extern "C" int ebi_5_press_run_4(void*, Byte, const void*, std::uint16_t, Word);
extern "C" [[gnu::noinline]] Ns run_press(const Request* input, Reply* output, size_t n, Byte) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        const auto& x = input[i];
        output[i].status =
            ebi_5_press_run_4(output[i].data.data(), x.code, x.data.data(), x.n, x.value);
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

extern "C" int ebi_4_late_read_2(U32*, Byte, const U32*, Word);
extern "C" [[gnu::noinline]] Ns run_late(const Frame* input, Result* output, size_t n,
                                         Byte length) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        const auto& x = input[i];
        output[i].status = ebi_4_late_read_2(&output[i].value, x.left, x.data.data(), length);
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}
struct Digest {
    Word value = 14695981039346656037ULL;
    void add(Word word) {
        for (unsigned i = 0; i < 8; ++i, word >>= 8)
            value = (value ^ Byte(word)) * 1099511628211ULL;
    }
};

static void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}

template <auto run, typename I, typename O>
static void measure(std::string_view order, Word seed, unsigned sweeps, Byte argument,
                    const std::vector<I>& base, const std::vector<O>& oracle, O sentinel,
                    const std::vector<Byte>& signatures, Digest source, Digest answers) {
    // Sorting independent shuffled labels gives the same bucket sizes as grouping.
    auto labels = signatures;
    Random rng(seed ^ 0x6f38bcd096bb9a23ULL);
    if (order == "placebo")
        std::shuffle(labels.begin(), labels.end(), rng);
    std::vector<size_t> permutation(rows);
    std::iota(permutation.begin(), permutation.end(), size_t{0});
    if (order == "alternating") {
        std::array<std::vector<size_t>, 2> groups;
        for (size_t j = 0; j < rows; ++j)
            groups.at(signatures[j]).push_back(j);
        for (size_t j = 0; j < rows; ++j)
            permutation[j] = groups[j % 2].at(j / 2);
    } else if (order != "original")
        std::stable_sort(permutation.begin(), permutation.end(),
                         [&](size_t i, size_t j) { return labels[i] < labels[j]; });

    std::vector<I> input(rows);
    std::vector<O> reference(rows), output(rows, sentinel);
    Digest layout;
    size_t runs = 0;
    for (size_t i = 0; i < rows; ++i) {
        const size_t j = permutation[i];
        layout.add(j);
        input[i] = base[j];
        reference[i] = oracle[j];
        runs += !i || signatures[j] != signatures[permutation[i - 1]];
    }
    const auto original = input;
    auto check = [&](size_t n) {
        for (size_t i = 0; i < n; ++i)
            require(output[i] == reference[i] && input[i] == original[i],
                    "result, status or input");
    };
    Ns first = 0, warmup = 0;
    std::vector<Ns> times;
    times.reserve(sweeps);
    if (!sweeps) {
        run(input.data(), output.data(), rows, argument);
        check(rows);
    } else {
        first = run(input.data(), output.data(), 1, argument);
        check(1);
        for (unsigned i = 0; i <= sweeps; ++i) {
            std::fill(output.begin(), output.end(), sentinel);
#ifdef EBI_COUNT_EVENTS
            if (i)
                begin_perf();
#endif
            const auto ns = run(input.data(), output.data(), rows, argument);
#ifdef EBI_COUNT_EVENTS
            if (i)
                end_perf();
#endif
            check(rows);
            if (i)
                times.push_back(ns);
            else
                warmup = ns;
        }
    }
    std::vector<O> recovered(rows);
    for (size_t i = 0; i < rows; ++i)
        recovered[permutation[i]] = output[i];
    require(recovered == oracle, "canonical results");
    std::cout << rows << ' ' << source.value << ' ' << answers.value << ' ' << layout.value << ' '
              << runs << ' ' << first << ' ' << warmup << ' ' << sched_getcpu();
    for (auto ns : times)
        std::cout << ' ' << ns;
    std::cout << '\n';
}

int main(int argc, char** argv) try {
    if (argc != 5)
        return 2;
    const std::string_view kind(argv[1]), order(argv[2]);
    const Word seed = std::stoull(argv[3]);
    const unsigned long sweeps = std::stoul(argv[4]);
    require(sweeps <= 5000, "sweeps");
    require(order == "original" || order == "grouped" || order == "placebo" ||
                order == "alternating",
            "order");
    std::cout << sched_getcpu() << ' ';
    Random rng(seed);
    std::vector<Byte> signatures(rows);
    Digest source, answers;
    if (kind == "overwrite" || kind == "early" || kind == "single") {
        const Byte count = kind == "single" ? 1 : 8;
        const Case scenario(kind == "single" ? "overwrite" : kind, count);
        Counts counts;
        std::vector<Input> base(rows);
        std::vector<Answer> oracle(rows);
        for (size_t i = 0; i < rows; ++i) {
            const auto& in = base[i] = initialize(generate(scenario, rng, i));
            const auto& out = oracle[i] = expected(scenario, in, counts);
            source.add(count);
            for (auto word : in.table)
                source.add(word);
            source.add(in.keys);
            source.add(in.values);
            answers.add(Word(out.status));
            for (auto word : out.words)
                answers.add(word);
            for (unsigned j = 0; j < count; ++j)
                signatures[i] |= table_oracle::home(table_oracle::lane(in.keys, j)) << j;
        }
        if (kind == "early")
            require(counts.failures == rows && !counts.hits && !counts.inserted,
                    "expected one failed attempt per call");
        else
            require(counts.hits == count * rows && !counts.failures && !counts.crossed &&
                        !counts.inserted,
                    "expected home hits");
        measure<run_batch>(order, seed, sweeps, count, base, oracle, poison(), signatures, source,
                           answers);
    } else if (kind == "press" || kind == "call") {
        std::vector<Request> base(rows);
        std::vector<Reply> oracle(rows);
        std::fill_n(signatures.begin(), rows / 2, 1);
        std::shuffle(signatures.begin(), signatures.end(), rng);
        for (size_t i = 0; i < rows; ++i) {
            auto& x = base[i];
            for (auto& b : x.data) {
                b = Byte(rng());
                source.add(b);
            }
            x.code = (Byte(rng()) & 254) | signatures[i];
            x.n = std::uint16_t(rng());
            x.value = rng();
            source.add(x.code);
            source.add(x.n);
            source.add(x.value);
            auto& y = oracle[i];
            y.data = x.data;
            auto put = [&](size_t off, unsigned width, Word v) {
                for (unsigned j = 0; j < width; ++j)
                    y.data.at(off + j) = Byte(v >> (j * 8));
            };
            const auto offset = signatures[i] ? 0u : 8u;
            put(offset, 2, x.code & 2 ? x.n : x.n ^ 65535);
            put(offset + 4, 4, x.code & 2 ? x.code : x.code ^ 255);
            put(offset + 16, 8, x.code & 2 ? x.value : x.value ^ 255);
            for (auto b : y.data)
                answers.add(b);
            y.status = 0;
            answers.add(0);
        }
        Reply sentinel{};
        sentinel.status = 99;
        sentinel.data.fill(0xa5);
        measure<run_press>(order, seed, sweeps, 0, base, oracle, sentinel, signatures, source,
                           answers);
    } else {
        require(kind == "late" || kind == "sample" || kind == "guard", "kind");
        const Byte length = kind == "guard" ? 4 : 5;
        if (!sweeps) {
            U32 value = 7;
            require(ebi_7_samples_sample_2(nullptr, 0, nullptr, 0) == 2 &&
                        ebi_7_samples_sample_2(&value, 2, nullptr, 0) == 2 &&
                        ebi_7_samples_sample_2(&value, 1, nullptr, 1) == 2 && value == 7 &&
                        ebi_7_samples_sample_2(&value, 0, nullptr, 0) == 0 && value == 1,
                    "sample entry checks");
        }
        std::vector<Frame> base(rows);
        std::vector<Result> oracle(rows);
        std::fill_n(signatures.begin(), rows / 2, 1);
        std::shuffle(signatures.begin(), signatures.end(), rng);
        for (size_t i = 0; i < rows; ++i) {
            auto& in = base[i];
            in.left = signatures[i];
            source.add(length);
            source.add(in.left);
            for (auto& x : in.data) {
                x = U32(rng());
                source.add(x);
            }
            const U32 value = length == 4 ? U32(!in.left) : in.data.at(in.left ? 1 : 4);
            oracle[i] = {value, 0};
            answers.add(value);
            answers.add(0);
        }
        if (kind == "late")
            measure<run_late>(order, seed, sweeps, length, base, oracle, Result{0xa5a5a5a5, 99},
                              signatures, source, answers);
        else
            measure<run_sample>(order, seed, sweeps, length, base, oracle, Result{0xa5a5a5a5, 99},
                                signatures, source, answers);
    }
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
