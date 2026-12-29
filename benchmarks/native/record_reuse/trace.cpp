// This executable is separate from the timing host and links the same kernel object.
#include "trace.hpp"
#include "cases.hpp"

#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    if (argc != 5)
        return 2;
    const workload::Case scenario(argv[1], std::stoul(argv[2]));
    workload::Random random(std::stoull(argv[3]));
    const auto recipe = workload::generate(scenario, random, std::stoul(argv[4]));
    const auto input = workload::initialize(recipe);
    const auto original = input;
    workload::Counts counts;
    const auto answer = workload::expected(scenario, input, counts);
    const bool retained = scenario.name == "retained";
    const unsigned words = retained ? 12 : 6;
    std::printf("%lu %lu %lu %lu %d", counts.hits, counts.inserted, counts.crossed, counts.failures,
                answer.status);
    for (unsigned i = 0; i < words; ++i)
        std::printf(" %lx", answer.words[i]);
    std::puts("");
    auto out = workload::poison();
    record_trace::install();
    record_trace::run(retained ? ebi_5_reuse_previous_4 : ebi_5_reuse_batch_4, out.words.data(),
                      words, scenario.count, reinterpret_cast<Word>(input.table.data()), input.keys,
                      input.values);
    return input == original && out.words == answer.words ? 0 : 1;
}
