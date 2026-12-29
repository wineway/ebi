#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using Byte = std::uint8_t;
using Word = std::uint16_t;
using Scalar = int(Word*, Byte, Byte);

struct Row {
    Byte mark;
    std::uint32_t item;
    Word tail;
    bool operator==(const Row&) const = default;
};
static_assert(offsetof(Row, item) == 4 && offsetof(Row, tail) == 8 && sizeof(Row) == 12);

extern "C" {
extern Scalar ebi_4_word_latest_2, ebi_4_word_both_2, ebi_4_word_swapped_2;
extern Scalar ebi_4_live_latest_2, ebi_4_live_both_2, ebi_4_live_saved_2, ebi_4_live_alias_old_2;
extern Scalar ebi_5_lanes_saved_2, ebi_5_lanes_alias_old_2, ebi_5_lanes_joined_2,
    ebi_5_lanes_branch_2, ebi_5_lanes_pending_2, ebi_5_lanes_repeated_2, ebi_5_lanes_captured_2,
    ebi_5_lanes_caught_2, ebi_5_lanes_cleanup_2, ebi_5_lanes_kept_2, ebi_5_lanes_delivered_2,
    ebi_5_lanes_reversed_2;
int ebi_5_lanes_chained_2(Row*, Byte, Byte);
int ebi_5_lanes_shadow_2(Row*, Byte, Byte);
int ebi_5_lanes_checked_2(Row*, Byte, Byte);
int ebi_5_lanes_rescued_2(Row*, Byte, Byte);
int ebi_5_lanes_from_host_2(Row*, const Row*, Byte);
}

static void scalar(const char* name, Scalar* fn, Byte a, Byte b, Word expected) {
    Word value = ~expected;
    int status = fn(&value, a, b);
    if (status || value != expected) {
        std::fprintf(stderr, "%s(%u,%u) returned status %d, value %u, expected %u\n", name,
                     unsigned(a), unsigned(b), status, unsigned(value), unsigned(expected));
        std::exit(1);
    }
}

static void record(const char* name, Byte a, Byte b, int status, Row expected, auto call) {
    Row value;
    std::memset(&value, 0xa5, sizeof(value));
    unsigned char original[sizeof(value)];
    std::memcpy(original, &value, sizeof(value));
    const int actual = call(&value);
    // On success compare logical values only. Failure must leave every byte intact.
    if (actual != status ||
        (status ? std::memcmp(&value, original, sizeof(value)) != 0 : value != expected)) {
        std::fprintf(stderr,
                     "%s(%u,%u) returned status %d and {%u,%u,%u}, expected %d and "
                     "{%u,%u,%u} or untouched output on failure\n",
                     name, unsigned(a), unsigned(b), actual, unsigned(value.mark), value.item,
                     unsigned(value.tail), status, unsigned(expected.mark), expected.item,
                     unsigned(expected.tail));
        std::exit(1);
    }
}

static void exercise(Byte a, Byte b) {
    const Word pair = 256 * a + b;
    scalar("word:latest", ebi_4_word_latest_2, a, b, b);
    scalar("word:both", ebi_4_word_both_2, a, b, pair);
    scalar("word:swapped", ebi_4_word_swapped_2, a, b, pair);
    scalar("live:latest", ebi_4_live_latest_2, a, b, b);
    scalar("live:both", ebi_4_live_both_2, a, b, pair);
    scalar("live:saved", ebi_4_live_saved_2, a, b, pair);
    scalar("live:alias_old", ebi_4_live_alias_old_2, a, b, pair);
    scalar("lanes:saved", ebi_5_lanes_saved_2, a, b, pair);
    scalar("lanes:alias_old", ebi_5_lanes_alias_old_2, a, b, pair);
    scalar("lanes:joined", ebi_5_lanes_joined_2, a, b, b % 2 ? 256 * 79 + b : pair);
    scalar("lanes:branch", ebi_5_lanes_branch_2, a, b, b % 2 ? pair : b);
    scalar("lanes:pending", ebi_5_lanes_pending_2, a, b, pair);
    scalar("lanes:captured", ebi_5_lanes_captured_2, a, b, pair);
    scalar("lanes:caught", ebi_5_lanes_caught_2, a, b, b ? b : a);
    scalar("lanes:cleanup", ebi_5_lanes_cleanup_2, a, b, b);

    scalar("lanes:kept", ebi_5_lanes_kept_2, a, b, 256 * b + a);
    scalar("lanes:delivered", ebi_5_lanes_delivered_2, a, b, a);
    scalar("lanes:reversed", ebi_5_lanes_reversed_2, a, b, b % 2 ? pair : 256 * 79 + b);

    const Byte mark = 255 - a;
    const Word tail = 256 + a;
    scalar("lanes:repeated", ebi_5_lanes_repeated_2, a, b, 256 * mark + b);
    record("lanes:chained", a, b, 0, {mark, 255u - b, tail},
           [&](Row* out) { return ebi_5_lanes_chained_2(out, a, b); });

    record("lanes:shadow", a, b, 0, {b, tail, tail},
           [&](Row* out) { return ebi_5_lanes_shadow_2(out, a, b); });

    // The division precedes badarg, even when both operands are zero.
    const int error = !b ? 1 : !a ? 2 : 0;
    const Row expected = error ? Row{} : Row{mark, unsigned(a) + b, Word(60000 / b)};
    record("lanes:checked", a, b, error, expected,
           [&](Row* out) { return ebi_5_lanes_checked_2(out, a, b); });

    record("lanes:rescued", a, b, 0, error ? Row{mark, a, tail} : expected,
           [&](Row* out) { return ebi_5_lanes_rescued_2(out, a, b); });

    Row input{mark, 0xffff0000u + a, tail};
    const Row saved = input;
    record("lanes:from_host", a, b, 0, {mark, b, tail},
           [&](Row* out) { return ebi_5_lanes_from_host_2(out, &input, b); });
    if (input != saved) {
        std::fprintf(stderr, "lanes:from_host modified its input at (%u,%u)\n", unsigned(a),
                     unsigned(b));
        std::exit(1);
    }
}

int main() {
    for (unsigned a = 0; a < 256; ++a)
        for (unsigned b = 0; b < 256; ++b)
            exercise(a, b);

    static constexpr Row frozen{93, 0xfbadcafe, 65535};
    record("lanes:from_host", 93, 1, 0, {93, 1, 65535},
           [](Row* out) { return ebi_5_lanes_from_host_2(out, &frozen, 1); });
    record("lanes:from_host", 0, 0, 2, {},
           [](Row* out) { return ebi_5_lanes_from_host_2(out, nullptr, 0); });
    std::puts("PASS 24 entries x 65,536 byte pairs");
}
