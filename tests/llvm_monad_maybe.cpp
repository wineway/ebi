#include "variants/alloc_trace.hpp"

extern "C" {
I ebi_5_steps_direct_2(I*, Ctx*, I, I);
I ebi_5_steps_explicit_2(I*, Ctx*, I, I);
I ebi_5_steps_statement_2(I*, Ctx*, I, I);
I ebi_5_steps_field_2(I*, Ctx*, I, I);
I ebi_5_steps_chain_1(I*, Ctx*, I);
I ebi_5_steps_version_1(I*, Ctx*, I);
I ebi_5_steps_compare_2(I*, Ctx*, I, I);
I ebi_5_steps_shadow_2(I*, Ctx*, I, I);
I ebi_5_steps_repeated_2(I*, Ctx*, I, I);
I ebi_5_steps_plain_1(I*, Ctx*, I);
I ebi_5_steps_nested_1(I*, Ctx*, I);
I ebi_5_steps_keep_1(I*, Ctx*, I);
I ebi_5_steps_skipped_1(I*, Ctx*, I);
I ebi_5_steps_projected_1(I*, Ctx*, I);
}

int main(int argc, char** argv) {
    assert(argc == 6);
    std::string mode = argv[1];
    I missing = std::atoi(argv[2]), mismatch = std::atoi(argv[3]), later = std::atoi(argv[4]);
    bool repeat = mode == "repeat", redirect = mode == "redirect";
    I translated = std::atoi(argv[5]);
    std::string bind = mode == "standard" ? "" : "5";
    for (auto fn : {ebi_5_steps_direct_2, ebi_5_steps_explicit_2, ebi_5_steps_statement_2,
                    ebi_5_steps_field_2}) {
        run("73", mismatch, 0, fn, -1, 7);
        run("71", missing, 0, fn, 0, 7);
        run("71" + bind + (repeat ? "2323" : "23"), redirect ? translated : mismatch, 0, fn, 1, 7);
        run("71" + bind + (repeat ? "2424" : "24"), redirect ? translated : later, 0, fn, 2, 7);
        run("71" + bind + "24", 0, -7, fn, 42, -7);
        run("71" + bind + "24", 1, 0, fn, 2, 0);
    }
    for (auto fn : {ebi_5_steps_skipped_1, ebi_5_steps_projected_1})
        run("3", mismatch, 0, fn, 42);
    auto pass = "1" + bind;
    run(pass + pass + pass + pass, 0, 7, ebi_5_steps_chain_1, 7);
    run(pass, 0, 10, ebi_5_steps_version_1, 10);
    run(pass, 0, 7, ebi_5_steps_shadow_2, 10, 7);
    for (auto fn : {ebi_5_steps_compare_2, ebi_5_steps_repeated_2}) {
        run(pass, 0, 7, fn, 7, 7);
        run(pass + (repeat ? "33" : "3"), redirect ? translated : mismatch, 0, fn, 10, 7);
    }
    run(pass + "6", 0, 7, ebi_5_steps_plain_1, 7);
    run(pass, 0, 7, ebi_5_steps_nested_1, 7);
    run("1", 0, 7, ebi_5_steps_keep_1, 7);
    run("1", missing, 0, ebi_5_steps_keep_1, 0);
}
