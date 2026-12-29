// Exercise long runs on a small fixed stack before recording short runs.
#include "trace.hpp"
#include <cstdint>
#include <cstring>
#include <pthread.h>

using record_trace::Word;
using Count = std::uint32_t;
struct Tray {
    std::uint16_t first;
    Count middle;
    std::uint16_t last;

    bool operator==(const Tray&) const = default;
};
static_assert(sizeof(Tray) == 12);

struct Panel {
    std::uint16_t low, high;
    Count upper, lower;
};
static_assert(sizeof(Panel) == 12);

extern "C" {
int ebi_5_turns_advance_2(Tray*, Count, const Tray*);
int ebi_5_turns_exchange_3(Tray*, Count, const Tray*, const Tray*);
int ebi_5_turns_ring_4(Tray*, Count, const Tray*, const Tray*, const Tray*);
int ebi_5_turns_checked_4(Tray*, Count, const Tray*, Count, Count);
int ebi_4_zero_other_3(Tray*, Count, const Tray*, const Tray*);
int ebi_6_meters_act_3(Panel*, Count, const Panel*, std::uint8_t);
int ebi_7_batches_batch_4(Word*, std::uint8_t, const Word*, Word, Word);
int ebi_7_batches_alternate_5(Word*, std::uint8_t, const Word*, const Word*, Word, Word);
}

static constexpr Tray inputs[] = {{5, 101, 11}, {6, 202, 22}, {7, 303, 33}};

static void* longRun(void*) {
    constexpr Count n = 1'000'001;
    for (unsigned count : {1, 2, 3}) {
        Tray expected = inputs[n % count], out{};
        // The final first record saw exactly the positive multiples of count.
        for (Count i = n; i; --i)
            if (i % count == 0)
                expected.middle = 33 * expected.middle + i;
        int result;
        if (count == 1)
            result = ebi_5_turns_advance_2(&out, n, inputs);
        else if (count == 2)
            result = ebi_5_turns_exchange_3(&out, n, inputs, inputs + 1);
        else
            result = ebi_5_turns_ring_4(&out, n, inputs, inputs + 1, inputs + 2);
        if (result || out != expected)
            std::abort();
    }
    return nullptr;
}

static void run(auto* fn, auto... args) {
    Word out[6];
    std::memset(out, 0xa5, sizeof(out));
    record_trace::run(fn, out, std::size(out), args...);
}

int main(int argc, char** argv) {
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, 128 * 1024) ||
        pthread_create(&thread, &attr, longRun, nullptr) || pthread_join(thread, nullptr) ||
        pthread_attr_destroy(&attr))
        return 1;
    if ((argc - 1) % 10)
        return 2;
    record_trace::install();
    const auto a = reinterpret_cast<Word>(inputs);
    const auto b = reinterpret_cast<Word>(inputs + 1);
    const auto c = reinterpret_cast<Word>(inputs + 2);
    for (Word n : {0, 1, 7, 13}) {
        run(ebi_5_turns_advance_2, n, a);
        run(ebi_5_turns_exchange_3, n, a, b);
        run(ebi_5_turns_ring_4, n, a, b, c);
        run(ebi_4_zero_other_3, n, a, b);
    }
    run(ebi_5_turns_exchange_3, 8, a, a);
    run(ebi_5_turns_checked_4, 0, a, 0, 0);
    run(ebi_5_turns_checked_4, 7, a, 3, 3);
    run(ebi_5_turns_checked_4, 7, a, 3, 4);
    static constexpr Panel panel{5, 6, 101, 202};
    for (Word n : {0, 1, 2, 7})
        for (Word selector : {0, 1})
            run(ebi_6_meters_act_3, n, reinterpret_cast<Word>(&panel), selector);
    for (int i = 1; i < argc; i += 10) {
        Word args[10];
        for (int j = 0; j < 10; ++j)
            args[j] = std::strtoul(argv[i + j], nullptr, 16);
        const auto table = reinterpret_cast<Word>(args + 4);
        if (args[0] == 1)
            run(ebi_7_batches_batch_4, args[1], table, args[2], args[3]);
        else {
            static constexpr Word distinct[6] = {128, 0, 211};
            const auto right = args[1] ? table : reinterpret_cast<Word>(distinct);
            run(ebi_7_batches_alternate_5, args[1], table, right, args[2], args[3]);
        }
    }
}
