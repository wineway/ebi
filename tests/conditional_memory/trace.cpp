// Trace the actual linked target with an unaligned host slice. The Python
// oracle derives expected fields and access ranges from each call's inputs.
#include "../record_reuse/trace.hpp"

#include <array>
#include <cstdint>

using namespace record_trace;
extern "C" {
int ebi_4_late_read_2(void*, uint8_t, void*, Word);
int ebi_7_samples_sample_2(void*, uint8_t, void*, Word);
int ebi_7_samples_reverse_2(void*, uint8_t, void*, Word);
int ebi_7_samples_first_2(void*, uint8_t, void*, Word);
int ebi_7_samples_paired_3(void*, uint8_t, void*, Word, void*, Word);
int ebi_7_samples_ratio_3(void*, uint8_t, void*, Word, uint32_t);
int ebi_7_samples_finish_4(void*, uint8_t, void*, Word, uint32_t, uint8_t);
int ebi_5_press_run_4(void*, uint8_t, void*, uint16_t, Word);
int ebi_5_press_batch_4(void*, uint32_t, void*, uint16_t, Word);
}

int main() {
    install();
    static std::array<uint8_t, 129> bytes;
    for (unsigned i = 0; i < bytes.size(); ++i)
        bytes[i] = i * 37 + 11;
    const auto original = bytes;
    Word ptr = reinterpret_cast<Word>(bytes.data() + 1);
    // The result occupies at most four words. The fifth is a canary.
    auto trace = [&](auto* fn, Word flag, Word addr, Word n, Word d = 0, Word k = 0) {
        Word out[5];
        for (auto& word : out)
            word = 0xa5a5a5a5a5a5a5a5UL;
        run(fn, out, 5, flag, addr, n, d, k);
        if (bytes != original)
            std::abort();
    };
    for (Word flag : {0, 1}) {
        for (Word n : {0, 1, 4, 5, 6, 11, 12}) {
            trace(ebi_7_samples_sample_2, flag, ptr, n);
            trace(ebi_4_late_read_2, flag, ptr, n);
            trace(ebi_7_samples_reverse_2, flag, ptr, n);
            trace(ebi_7_samples_first_2, flag, ptr, n);
        }
        // Overlapping windows, equal addresses and a selected or unused
        // empty slice. No successful access needs a second probe.
        trace(ebi_7_samples_paired_3, flag, ptr, 6, ptr + 4, 5);
        trace(ebi_7_samples_paired_3, flag, ptr, 6, ptr, 5);
        trace(ebi_7_samples_paired_3, flag, ptr, 2, 0, 0);
        trace(ebi_7_samples_paired_3, flag, 0, 0, ptr, 5);
        for (Word n : {1, 5})
            for (Word d : {0, 7}) {
                trace(ebi_7_samples_ratio_3, flag, ptr, n, d);
                trace(ebi_7_samples_finish_4, flag, ptr, n, d, 1);
                trace(ebi_7_samples_finish_4, flag, ptr, n, d, 0);
            }
    }
    trace(ebi_7_samples_sample_2, 2, ptr, 5);
    trace(ebi_7_samples_sample_2, 1, ptr, ~Word{0});
    trace(ebi_7_samples_sample_2, 1, 0, 5);
    trace(ebi_7_samples_sample_2, 0, 0, 0);
    for (Word code : {0, 1, 2, 3, 254, 255}) {
        trace(ebi_5_press_run_4, code, ptr, 0xa512, 0xabcd01234567ef89UL);
        trace(ebi_5_press_batch_4, code & 7, ptr, 0x1357, 0x876543219abcdef0UL);
    }
}
