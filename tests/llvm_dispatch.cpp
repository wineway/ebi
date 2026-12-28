#include "variants/alloc_trace.hpp"

using Entry = I(I*, Ctx*, I, I);
extern "C" {
Entry ebi_8_dispatch_direct_2, ebi_8_dispatch_explicit_2, ebi_8_dispatch_field_2,
    ebi_8_dispatch_statement_2, ebi_8_dispatch_owned_2, ebi_8_dispatch_distinct_2,
    ebi_8_dispatch_guarded_2, ebi_8_dispatch_unwrapped_2, ebi_8_dispatch_shared_2;
}

int main(int argc, char** argv) {
    assert(argc == 4);
    I translated = std::atoi(argv[1]), miss = std::atoi(argv[2]);
    // Input, callback maker, shared mark, then two independent calls.
    for (auto fn : {ebi_8_dispatch_direct_2, ebi_8_dispatch_unwrapped_2, ebi_8_dispatch_explicit_2,
                    ebi_8_dispatch_field_2, ebi_8_dispatch_statement_2}) {
        run("12", 1, 0, fn, 0, 0);
        run("12", 1, 0, fn, 42, 0);
        run("125", translated, 0, fn, 0, 7);
        run("1254", 1, 0, fn, 1, 7);
        for (I n : {-1, 42, INT32_MAX})
            run("12544", 0, n, fn, n, 7);
    }
    run("212", 1, 0, ebi_8_dispatch_owned_2, 0, 0);
    run("21253", translated, 0, ebi_8_dispatch_owned_2, 0, 7);
    run("21254", 1, 0, ebi_8_dispatch_owned_2, 1, 7);
    run("2125443", 0, 42, ebi_8_dispatch_owned_2, 42, 7);
    run("123", std::atoi(argv[3]), 0, ebi_8_dispatch_shared_2, 0, 7);
    run("124", 1, 0, ebi_8_dispatch_shared_2, 1, 7);
    run("1243", 0, 42, ebi_8_dispatch_shared_2, 42, 7);
    run("16", translated, 0, ebi_8_dispatch_distinct_2, 0, 7);
    run("15", 0, 7, ebi_8_dispatch_distinct_2, 42, 7);
    run("15", translated, 0, ebi_8_dispatch_guarded_2, 0, 7);
    run("15", 0, 7, ebi_8_dispatch_guarded_2, 42, 7);
    run("1", miss, 0, ebi_8_dispatch_guarded_2, -1, 7);
}
