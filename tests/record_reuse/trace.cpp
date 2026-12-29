#include "trace.hpp"
#include <cstdint>
#include <cstring>

using record_trace::Word;
using Byte = unsigned char;
struct Tray;
using Live = int(std::uint16_t*, Byte, Byte);
using Weave = int(Tray*, Byte, Byte);
extern "C" {
extern Live ebi_4_live_latest_2, ebi_4_live_saved_2, ebi_4_live_both_2, ebi_4_live_alias_old_2;
extern Weave ebi_5_weave_woven_2, ebi_5_weave_selector_2, ebi_5_weave_index_2;
extern Weave ebi_5_weave_version_2, ebi_5_weave_late_2;
int ebi_6_probes_step_3(Word*, const Word*, Byte, Byte);
}

static void run(auto* fn, Word a, Word b, Word c = 0) {
    Word out[6];
    std::memset(out, 0xa5, sizeof(out));
    record_trace::run(fn, out, std::size(out), a, b, c);
}

int main(int argc, char** argv) {
    record_trace::install();
    if ((argc - 1) % 8)
        return 2;
    for (auto* fn :
         {ebi_4_live_latest_2, ebi_4_live_saved_2, ebi_4_live_both_2, ebi_4_live_alias_old_2})
        run(fn, 19, 207);
    for (auto* fn : {ebi_5_weave_woven_2, ebi_5_weave_selector_2, ebi_5_weave_index_2,
                     ebi_5_weave_version_2, ebi_5_weave_late_2})
        for (Word s : {0, 1})
            for (Word b : {0, 1, 2})
                run(fn, s, b);
    for (int i = 1; i < argc; i += 8) {
        Word input[8];
        for (int j = 0; j < 8; ++j)
            input[j] = std::strtoul(argv[i + j], nullptr, 16);
        run(ebi_6_probes_step_3, reinterpret_cast<Word>(input), input[6], input[7]);
    }
}
