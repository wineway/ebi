// The order driver provides the identical permutation, timing and recovery checks.
#include "ordered.hpp"

using U16 = std::uint16_t;
extern "C" int ebi_6_stereo_read_6(U32*, U32, U16, U16, U16, U16, const U32*, Word);
struct Frame {
    std::array<U32, 5> data;
    U32 phase;
    U16 mode, direct, mirror, mono;
    bool operator==(const Frame&) const = default;
};
struct Result {
    U32 value;
    int status;
    bool operator==(const Result&) const = default;
};
extern "C" [[gnu::noinline]] Ns run_stereo(const Frame* input, Result* output, size_t n,
                                           Byte length) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        const auto& v = input[i];
        output[i].status = ebi_6_stereo_read_6(&output[i].value, v.phase, v.mode, v.direct,
                                               v.mirror, v.mono, v.data.data(), length);
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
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

    require(kind == "stereo" || kind == "phase" || kind == "bypass", "scenario");
    std::vector<Frame> base(rows);
    std::vector<Result> oracle(rows);
    std::fill_n(signatures.begin(), rows / 2, 1);
    std::shuffle(signatures.begin(), signatures.end(), rng);
    for (size_t i = 0; i < rows; ++i) {
        auto& v = base[i];
        const U32 bits = U32(rng());
        const U32 left = signatures[i];
        const U32 high = kind == "stereo" ? 1 : kind == "phase" ? bits >> 31 : left;
        v.phase = (high << 31) | (bits & 0x7fffffffU);
        v.mode = kind == "bypass" ? 1 : 0;
        v.direct = high == left ? 5 : 0;
        v.mirror = 7;
        v.mono = 11;
        source.add(v.phase);
        source.add(v.mode);
        source.add(v.direct);
        source.add(v.mirror);
        source.add(v.mono);
        for (auto& x : v.data) {
            x = U32(rng());
            source.add(x);
        }
        oracle[i] = {v.data[left ? 1 : 4], 0};
        answers.add(oracle[i].value);
        answers.add(0);
    }
    measure<run_stereo>(order, seed, sweeps, 5, base, oracle, Result{0xfeedbeefU, 13}, signatures,
                        source, answers);
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
