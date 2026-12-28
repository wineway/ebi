// Exercise the generated object without a runtime or a scheduler. Guard pages
// make a growing call stack fail even if stack painting misses a sparse store.
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

using Byte = uint8_t;
using Pair = std::array<Byte, 2>;

extern "C" {
int32_t ebi_5_alpha_even_1(Byte*, uint32_t);
int32_t ebi_5_tails_even_1(Byte*, uint32_t);
int32_t ebi_5_tails_left_1(Byte*, uint32_t);
int32_t ebi_5_tails_swap_3(Byte*, uint32_t, Byte, Byte);
int32_t ebi_5_tails_via_1(Byte*, uint32_t);
int32_t ebi_5_tails_handler_1(Byte*, uint32_t);
int32_t ebi_5_tails_turn_7(Pair*, uint32_t, Byte, Byte, Byte, Byte, Byte, Byte);
int32_t ebi_5_tails_first_2(Byte*, uint32_t, const Pair*);
int32_t ebi_5_tails_lookup_2(Byte*, uint32_t, const Pair*);
int32_t ebi_5_tails_rotate_3(Byte*, uint32_t, const Pair*, const Pair*);
int32_t ebi_5_tails_exchange_3(Byte*, uint32_t, const Pair*, const Pair*);
int32_t ebi_5_tails_tagged_1(Byte*, uint32_t);
int32_t ebi_5_tails_negate_2(double*, uint32_t, double);
int32_t ebi_5_tails_wide_1(uint16_t*, Byte);
int32_t ebi_5_tails_step_2(int32_t*, uint32_t, int32_t);
int32_t ebi_5_tails_protected_2(int32_t*, uint32_t, int32_t);
int32_t ebi_5_tails_cleanup_2(int32_t*, uint32_t, int32_t);
int32_t ebi_5_tails_decision_2(int32_t*, uint32_t, int32_t);
}

namespace {
void check(bool ok) {
    if (!ok)
        std::abort();
}

struct Trial {
    uint32_t n;
    int32_t zero;
};

void* run(void* data) {
    auto [n, zero] = *static_cast<Trial*>(data);
    bool odd = n % 2;
    Byte out = 255;
    check(!ebi_5_tails_even_1(&out, n) && out == !odd);
    out = 255;
    check(!ebi_5_alpha_even_1(&out, n) && out == !odd);
    out = 255;
    check(!ebi_5_tails_left_1(&out, n) && out == !odd);
    check(!ebi_5_tails_via_1(&out, n) && out == (odd ? 29 : 11));
    check(!ebi_5_tails_swap_3(&out, n, 3, 9) && out == (odd ? 9 : 3));

    Pair pair{};
    check(!ebi_5_tails_turn_7(&pair, n, 1, 2, 3, 4, 5, 6));
    check(pair[odd] == 1 + n % 6 && pair[!odd] == 1 + (n + 5) % 6);
    const Pair input{14, 23};
    check(!ebi_5_tails_first_2(&out, n, &input) && out == input[odd]);
    check(!ebi_5_tails_lookup_2(&out, n, &input) && out == input[!odd]);

    const Pair a{1, 2}, b{3, 4};
    check(!ebi_5_tails_exchange_3(&out, n, &a, &b) && out == (odd ? 3 : 1));
    check(!ebi_5_tails_rotate_3(&out, n, &a, &b) && out == (odd ? b : a)[(n / 2) % 2]);

    // Neither a normal error tag nor an uncaught exception delivers a value.
    out = 255;
    check(ebi_5_tails_tagged_1(&out, n) == (odd ? zero : 0) && out == (odd ? 255 : 4));
    out = 255;
    check(ebi_5_tails_handler_1(&out, n) == (odd ? 0 : 2) && out == (odd ? 42 : 255));
    double value = 42.0;
    check(!ebi_5_tails_negate_2(&value, n, -0.0) && value == 0.0 && std::signbit(value) == !odd);
    int32_t result = -1;
    check(ebi_5_tails_step_2(&result, n, 6) == (odd ? 2 : 0));
    check(result == (odd ? -1 : (n % 4 ? 7 : 6)));
    return nullptr;
}

void continuations() {
    uint16_t wide = 0xa55a;
    check(!ebi_5_tails_wide_1(&wide, 73) && wide == 73);
    int32_t out = -1;
    // Argument failure must win over the exception the next entry would raise.
    check(ebi_5_tails_step_2(&out, 1, 0) == 1 && out == -1);
    check(!ebi_5_tails_protected_2(&out, 1, 6) && out == 8);
    for (auto fn : {ebi_5_tails_cleanup_2, ebi_5_tails_decision_2}) {
        out = -1;
        check(fn(&out, 0, 6) == 2 && out == -1);
        check(fn(&out, 0, 0) == 1 && out == -1);
        check(fn(&out, 1, 0) == 1 && out == -1);
        check(!fn(&out, 1, 6) && out == 6);
    }
}
} // namespace

int main(int argc, char** argv) {
    check(argc == 2);
    auto zero = std::atoi(argv[1]);
    continuations();

    constexpr size_t bytes = 256 * 1024;
    const auto page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* mem = static_cast<Byte*>(
        mmap(nullptr, bytes + 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(mem != MAP_FAILED);
    auto* start = mem + page;
    check(!mprotect(start, bytes, PROT_READ | PROT_WRITE));
    pthread_attr_t attr;
    check(!pthread_attr_init(&attr) && !pthread_attr_setstack(&attr, start, bytes));
    for (uint32_t n : {0, 1, 2, 3, 6, 7, 10'000, 100'000, 1'000'000, 1'000'001}) {
        std::memset(start, 0xa5, bytes);
        Trial trial{n, zero};
        pthread_t worker;
        check(!pthread_create(&worker, &attr, run, &trial) && !pthread_join(worker, nullptr));
        // Measure after the join. The high-water mark includes pthread startup.
        auto* edge = start;
        while (edge < start + bytes && *edge == 0xa5)
            ++edge;
        std::printf("%u %zu\n", n, static_cast<size_t>(start + bytes - edge));
    }
    check(!pthread_attr_destroy(&attr));
    check(!munmap(mem, bytes + 2 * page));
}
