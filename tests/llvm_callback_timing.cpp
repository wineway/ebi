#include "variants/alloc_trace.hpp"

using U = uint32_t;
using Entry = I(U*, Ctx*, U);
extern "C" {
Entry ebi_4_late_run_1, ebi_4_late_direct_1, ebi_4_late_explicit_1, ebi_4_late_field_1,
    ebi_4_late_ignored_1, ebi_4_late_twice_1, ebi_4_late_reused_1, ebi_4_late_shared_1;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    bool delayed = std::string(argv[1]) == "delayed";
    for (U n : {0u, 7u, 42u, UINT32_MAX}) {
        U result = n == 7 ? 11 : n;
        // 3 validates, 6 builds the failure job, 5 forces it.
        // 4 separates construction and use, 2 separates consecutive uses.
        std::string validation = n == 7 ? "36" : "3";
        std::string create = (delayed ? "" : validation) + "4";
        std::string force = (delayed ? validation : "") + (n == 7 ? "5" : "");
        for (auto fn :
             {ebi_4_late_run_1, ebi_4_late_explicit_1, ebi_4_late_direct_1, ebi_4_late_field_1})
            run<U>(create + force, 0, result, fn, n);
        run<U>(create, 0, 42, ebi_4_late_ignored_1, n);
        run<U>(create + force + "2" + force, 0, result, ebi_4_late_twice_1, n);
        run<U>(n == 7 ? "6525" : "2", 0, result, ebi_4_late_reused_1, n);
        run<U>(n == 7 ? "651" : "2", 0, n == 7 ? 1 : 2, ebi_4_late_shared_1, n);
    }
}
