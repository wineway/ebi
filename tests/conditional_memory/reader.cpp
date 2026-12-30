// Uninstrumented caller for the independent link and profile paths.
#include <cstdint>

extern "C" int ebi_7_samples_sample_2(uint32_t*, uint8_t, const uint32_t*, uint64_t);

int main(int argc, char**) {
    const uint32_t data[] = {77, 0x80706050U, 22, 0, 400001};
    for (unsigned i = 0; i < 2048; ++i) {
        uint32_t out = 0xfeedbeef;
        // A deliberately biased training profile must not veto an explicit opt-in.
        auto flag = uint8_t(argc > 1 ? i > 1 : (i & 1));
        unsigned count = i % 7 ? 5 : 1;
        auto expected = count == 5 ? data[flag ? 1 : 4] : 1U - flag;
        if (ebi_7_samples_sample_2(&out, flag, data, count) || out != expected)
            return 1;
        if (ebi_7_samples_sample_2(&out, 3, data, count) != 2 || out != expected)
            return 2;
    }
    return 0;
}
