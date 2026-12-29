// One process, one implementation, one prescribed workload. The driver
// checks these same timed loops in the final linked disassembly.
#include "cases.hpp"

#include <chrono>
#include <cstdio>
#include <iostream>
#include <sched.h>
#include <string>
#include <vector>

using namespace workload;
using Clock = std::chrono::steady_clock;
using Ns = std::int64_t;

static Ns elapsed(Clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

template <auto entry>
[[gnu::always_inline]] static inline void invoke(const Input& in, Answer& out, Byte n) {
    out.status = entry(out.words.data(), n, in.table.data(), in.keys, in.values);
}

extern "C" [[gnu::noinline]] Ns run_batch(const Input* in, Answer* out, size_t rows, Byte n) {
    const auto start = Clock::now();
    for (size_t i = 0; i < rows; ++i)
        invoke<ebi_5_reuse_batch_4>(in[i], out[i], n);
    return elapsed(start);
}

extern "C" [[gnu::noinline]] Ns run_previous(const Input* in, Answer* out, size_t rows, Byte n) {
    const auto start = Clock::now();
    for (size_t i = 0; i < rows; ++i)
        invoke<ebi_5_reuse_previous_4>(in[i], out[i], n);
    return elapsed(start);
}

// Hash only the defined fields, with an explicit low-byte-first encoding.
struct Digest {
    Word value = 14695981039346656037ULL;
    void add(Word word) {
        for (unsigned i = 0; i < 8; ++i) {
            value = (value ^ Byte(word)) * 1099511628211ULL;
            word >>= 8;
        }
    }
};

int main(int argc, char** argv) try {
    if (argc != 6)
        return 2;
    const Case scenario(argv[1], std::stoul(argv[2]));
    Random random(std::stoull(argv[3]));
    const size_t rows = std::stoul(argv[4]);
    const unsigned sweeps = std::stoul(argv[5]);
    if (!rows || rows % 2)
        return 2;
    const int cpu = sched_getcpu();
    const bool retained = scenario.name == "retained";
    const auto measure = retained ? run_previous : run_batch;
    std::vector<Recipe> recipes(rows);
    std::vector<Input> inputs(rows);
    std::vector<Answer> reference(rows), output(rows, poison());
    Counts counts;
    Digest source, answers;
    auto start = Clock::now();
    for (size_t i = 0; i < rows; ++i)
        recipes[i] = generate(scenario, random, i);
    const Ns prepare = elapsed(start);
    start = Clock::now();
    for (size_t i = 0; i < rows; ++i)
        inputs[i] = initialize(recipes[i]);
    const Ns init = elapsed(start);
    const auto original = inputs;
    start = Clock::now();
    for (size_t i = 0; i < rows; ++i) {
        const auto& in = inputs[i];
        reference[i] = expected(scenario, in, counts);
        source.add(scenario.count);
        for (Word word : in.table)
            source.add(word);
        source.add(in.keys);
        source.add(in.values);
        answers.add(Word(reference[i].status));
        for (Word word : reference[i].words)
            answers.add(word);
    }
    const Ns oracle = elapsed(start);
    Ns checked = 0;
    auto verify = [&](size_t n) {
        const auto begin = Clock::now();
        for (size_t i = 0; i < n; ++i)
            if (output[i] != reference[i] || inputs[i] != original[i])
                throw std::runtime_error("incorrect result, status or input at row " +
                                         std::to_string(i));
        checked += elapsed(begin);
    };

    // A zero-sweep invocation runs the full semantic check without timing any entry.
    Ns first = 0, warmup = 0;
    std::vector<Ns> samples;
    if (!sweeps) {
        for (size_t i = 0; i < rows; ++i) {
            if (retained)
                invoke<ebi_5_reuse_previous_4>(inputs[i], output[i], scenario.count);
            else
                invoke<ebi_5_reuse_batch_4>(inputs[i], output[i], scenario.count);
        }
        verify(rows);
    } else {
        first = measure(inputs.data(), output.data(), 1, scenario.count);
        verify(1);
        samples.reserve(sweeps);
        for (unsigned sweep = 0; sweep <= sweeps; ++sweep) {
            std::fill(output.begin(), output.end(), poison());
            const auto ns = measure(inputs.data(), output.data(), rows, scenario.count);
            verify(rows);
            if (sweep)
                samples.push_back(ns);
            else
                warmup = ns;
        }
    }
    std::cout << cpu << ' ' << sched_getcpu() << ' ' << rows << ' ' << source.value << ' '
              << answers.value << ' ' << counts.hits << ' ' << counts.inserted << ' '
              << counts.crossed << ' ' << counts.failures << ' ' << prepare << ' ' << init << ' '
              << oracle << ' ' << checked << ' ' << first << ' ' << warmup;
    for (Ns ns : samples)
        std::cout << ' ' << ns;
    std::cout << '\n';
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
