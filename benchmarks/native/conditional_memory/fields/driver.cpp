// The common driver permutes whole rows before timing and restores their
// original order to verify the complete output after each sweep.
#include "ordered.hpp"

#ifdef TRACKS
using U16 = std::uint16_t;
struct Frame {
    std::array<U32, 6> a;
    std::array<U16, 6> b;
    Byte choose;
    bool operator==(const Frame&) const = default;
};
struct Fields {
    U32 first;
    U16 middle;
    U32 last;
    bool operator==(const Fields&) const = default;
};
struct Result {
    Fields fields;
    int status;
    bool operator==(const Result&) const = default;
};
extern "C" int ebi_6_tracks_track_3(Fields*, Byte, const U32*, Word, const U16*, Word);

extern "C" [[gnu::noinline]] Ns run_track(const Frame* inputs, Result* outputs, size_t n,
                                          Byte len) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        const auto& in = inputs[i];
        outputs[i].status = ebi_6_tracks_track_3(&outputs[i].fields, in.choose, in.a.data(), len,
                                                 in.b.data(), in.b.size());
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}
#else
extern "C" Ns run_previous(const Input*, Answer*, size_t, Byte);
#endif

int main(int argc, char** argv) try {
    if (argc != 5)
        return 2;
    const std::string_view kind(argv[1]), order(argv[2]);
    const Word seed = std::stoull(argv[3]);
    const auto sweeps = std::stoul(argv[4]);
    require(sweeps <= 5000, "sweeps");
    require(order == "original" || order == "grouped" || order == "alternating" ||
                order == "placebo",
            "order");
    std::cout << sched_getcpu() << ' ';
    Random rng(seed);
    std::vector<Byte> labels(rows);
    std::fill_n(labels.begin(), rows / 2, 1);
    std::shuffle(labels.begin(), labels.end(), rng);
    Digest source, answers;
#ifdef TRACKS
    require(kind == "track" || kind == "short", "scenario");
    const Byte length = kind == "track" ? 6 : 5;
    std::vector<Frame> input(rows);
    std::vector<Result> oracle(rows);
    for (size_t i = 0; i < rows; ++i) {
        auto& v = input[i];
        source.add(length);
        source.add(v.choose = labels[i]);
        for (auto& x : v.a)
            source.add(x = U32(rng()));
        for (auto& y : v.b)
            source.add(y = U16(rng()));
        const Fields selected =
            v.choose ? Fields{v.a[1], v.b[3], v.a[2]} : Fields{v.a[0], v.b[2], v.a[5]};
        const auto& fields = oracle[i].fields = length == 6 ? selected : Fields{7, 9, 11};
        answers.add(fields.first);
        answers.add(fields.middle);
        answers.add(fields.last);
        answers.add(0);
    }
    measure<run_track>(order, seed, sweeps, length, input, oracle, Result{{1, 2, 3}, 13}, labels,
                       source, answers);
#else
    require(kind == "peel" || kind == "steady" || kind == "early", "scenario");
    const Byte count = kind == "peel" ? 1 : 8;
    Counts counts;
    std::vector<Input> input(rows);
    std::vector<Answer> oracle(rows);
    for (size_t i = 0; i < rows; ++i) {
        auto recipe = generate(Case(kind == "early" ? "early" : "retained", count), rng, i);
        const Byte side = labels[i];
        if (kind == "early") {
            // A full table fails on the first attempt. Match the same
            // starting side as the successful rows without introducing a hit.
            Byte miss = Byte(rng());
            const auto end = recipe.key.begin() + recipe.fill;
            while (table_oracle::home(miss) != side ||
                   std::find(recipe.key.begin(), end, miss) != end)
                ++miss;
            recipe.keys = (recipe.keys & ~Word(255)) | miss;
        } else {
            // The retained fixture fills four lanes on each side in turn.
            recipe.keys = 0;
            for (unsigned j = 0; j < count; ++j) {
                const auto key = recipe.key[2 * (rng() % 4) + side];
                require(table_oracle::home(key) == side, "unexpected placement");
                recipe.keys |= Word(key) << (8 * j);
            }
        }
        const auto& in = input[i] = initialize(recipe);
        const auto& out = oracle[i] = expected(Case("retained", count), in, counts);
        source.add(count);
        for (auto x : in.table)
            source.add(x);
        source.add(in.keys);
        source.add(in.values);
        answers.add(Word(out.status));
        for (auto x : out.words)
            answers.add(x);
    }
    require(!counts.inserted && !counts.crossed, "unexpected insertion or crossing");
    require(kind == "early" ? counts.failures == rows && !counts.hits
                            : !counts.failures && counts.hits == rows * count,
            "attempt count");
    measure<run_previous>(order, seed, sweeps, count, input, oracle, poison(), labels, source,
                          answers);
#endif
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
