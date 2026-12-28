#include "../llvm_frames.hpp"

#include <initializer_list>

using Number = __int128_t;
using Entry = int32_t(Number*, ebi_rt_context*, uint32_t);
extern "C" {
Entry ebi_15_receive_failure_timed_1, ebi_15_receive_failure_untimed_1;
}

// Fail before registration changes the mailbox. Every completing parent
// must enter its own handler and add the N saved by that activation.
static unsigned attempts;
extern "C" int32_t __wrap_ebi_rt_v1_receive_frame(uint32_t*, ebi_rt_context*, const char* const*,
                                                  uint32_t, uint64_t, const void*, uint64_t,
                                                  ebi_rt_resume_fn) {
    ++attempts;
    return EBI_RT_SYSTEM_LIMIT;
}

int main() {
    constexpr unsigned depth = 17;
    for (auto entry : {ebi_15_receive_failure_timed_1, ebi_15_receive_failure_untimed_1}) {
        ebi_rt_context* ctx{};
        if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0))
            return 1;
        attempts = 0;
        Number out = -1;
        auto status = entry(&out, ctx, depth);
        for (unsigned i = 1; i <= depth; ++i) {
            if (status != EBI_RESUME_WAITING || out != -1 || attempts)
                return 2;
            parkedFrames(ctx, i);
            status = ebi_rt_v1_resume(&out, ctx);
        }
        if (status || attempts != depth || out != 11 + depth * (depth + 1) / 2)
            return 3;
        releasedFrames(ctx);
        ebi_rt_v1_context_destroy(ctx);
    }
}
