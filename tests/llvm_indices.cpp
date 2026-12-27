// Ordinary LLVM callers supply only surviving arguments. Exercise actual System V
// wide integer parameters, including arguments which spill to the caller stack.
#include <cstdint>
#include <iostream>
#include <stdexcept>

using Nat = unsigned __int128;
extern "C" {
uint32_t ebi_11_indexed_abi_less_2(Nat*, Nat, Nat);
uint32_t ebi_11_indexed_abi_same_2(Nat*, Nat, Nat);
uint32_t ebi_11_indexed_abi_next_2(Nat*, Nat, Nat);
uint32_t ebi_11_indexed_abi_square_2(Nat*, Nat, Nat);
uint32_t ebi_11_indexed_abi_pair_3(Nat*, Nat, Nat, Nat);
uint32_t ebi_11_indexed_abi_rev_3(Nat*, Nat, Nat, Nat);
uint32_t ebi_11_indexed_abi_any_4(Nat*, Nat, Nat, Nat, Nat);
uint32_t ebi_11_indexed_abi_proof_1(Nat*, Nat);
uint32_t ebi_11_indexed_abi_never_0(Nat*);
uint32_t ebi_11_indexed_abi_live_equal_2(Nat*, Nat, Nat);
uint32_t ebi_11_indexed_abi_at_zero_1(Nat*, Nat);
uint32_t ebi_11_indexed_abi_zero_first_1(Nat*, Nat);
uint32_t ebi_11_indexed_abi_positive_1(Nat*, Nat);
uint32_t ebi_11_indexed_abi_positive_first_1(Nat*, Nat);
uint32_t ebi_11_indexed_abi_fixed_ok_0(Nat*);
uint32_t ebi_11_indexed_abi_fixed_bad_0(Nat*);
}

int main() try {
    unsigned checks{};
    auto check = [&](const char* name, bool valid, Nat expected, auto fn, auto... args) {
        Nat out = 777;
        auto status = fn(&out, args...);
        if (status != (valid ? 0u : 2u) || out != (valid ? expected : Nat(777)))
            throw std::runtime_error(name);
        ++checks;
    };
    for (unsigned n = 0; n <= 4; ++n) {
        for (unsigned i = 0; i <= 5; ++i) {
            check("fin", i < n, i, ebi_11_indexed_abi_less_2, n, i);
            check("same", i == n, i, ebi_11_indexed_abi_same_2, n, i);
            check("live equality", i == n, i, ebi_11_indexed_abi_live_equal_2, n, i);
            check("add", i < n + 1, i, ebi_11_indexed_abi_next_2, n, i);
            check("mul", i < n * n, i, ebi_11_indexed_abi_square_2, n, i);
            for (unsigned m = 0; m <= 4; ++m) {
                check("union", i < n || i < m, i, ebi_11_indexed_abi_pair_3, n, m, i);
                check("rev", i < n || i < m, i, ebi_11_indexed_abi_rev_3, n, m, i);
                for (unsigned k = 0; k <= 4; ++k)
                    check("three arms", i < n || i < m || i < k, i, ebi_11_indexed_abi_any_4, n, m,
                          k, i);
            }
        }
        check("premise", n >= 1, n, ebi_11_indexed_abi_proof_1, n);
        check("erased zero", n == 0, n, ebi_11_indexed_abi_at_zero_1, n);
        check("zero first", n == 0, n, ebi_11_indexed_abi_zero_first_1, n);
        check("alias", n >= 1, n, ebi_11_indexed_abi_positive_1, n);
        check("alias first", n >= 1, n, ebi_11_indexed_abi_positive_first_1, n);
    }
    check("empty domain", false, 0, ebi_11_indexed_abi_never_0);
    check("fixed index", true, 17, ebi_11_indexed_abi_fixed_ok_0);
    check("fixed conflict", false, 0, ebi_11_indexed_abi_fixed_bad_0);
    constexpr Nat max = ~Nat(0);
    check("wide add", true, max, ebi_11_indexed_abi_next_2, max, max);
    check("wide mul", true, max, ebi_11_indexed_abi_square_2, max, max);
    check("wide union", true, max - 1, ebi_11_indexed_abi_pair_3, 1, max, max - 1);
    check("wide reject", false, 0, ebi_11_indexed_abi_rev_3, max, 1, max);
    constexpr Nat high = Nat(1) << 64;
    check("wide equality", true, max, ebi_11_indexed_abi_live_equal_2, max, max);
    check("high half differs", false, 0, ebi_11_indexed_abi_live_equal_2, 0, high);
    check("high half is nonzero", false, 0, ebi_11_indexed_abi_at_zero_1, high);
    check("wide alias", true, high, ebi_11_indexed_abi_positive_first_1, high);
    std::cout << checks << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << "indexed entry check failed: " << e.what() << '\n';
    return 1;
}
