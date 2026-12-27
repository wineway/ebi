// A final synchronous borrow has work to do on both return edges.
#include "ebi_runtime.h"

#include <cassert>
#include <cstdlib>

extern "C" {
int32_t ebi_9_aa_editor_run_1(uint32_t*, ebi_rt_context*, uint8_t);
decltype(ebi_rt_v1_write) __real_ebi_rt_v1_write;
decltype(ebi_rt_v1_drop) __real_ebi_rt_v1_drop;
}
namespace {
unsigned writes, drops;
uint8_t expected;
bool inject;
ebi_rt_handle borrowed;
} // namespace

extern "C" int32_t __wrap_ebi_rt_v1_write(ebi_rt_context* c, ebi_rt_handle h, uint64_t offset,
                                          const uint8_t* value, uint64_t count) {
    assert(writes == drops && offset == 2 && count == 1 && *value == expected);
    borrowed = h;
    ++writes;
    return inject ? EBI_RT_TRAP : __real_ebi_rt_v1_write(c, h, offset, value, count);
}

extern "C" int32_t __wrap_ebi_rt_v1_drop(ebi_rt_context* c, ebi_rt_handle h) {
    assert(writes == drops + 1 && h == borrowed);
    for (uint64_t i = 0; i < 4; ++i) {
        uint8_t byte = 0xff;
        assert(!ebi_rt_v1_load_u8(&byte, c, h, i));
        assert(byte == (i == 2 && !inject ? expected : 0));
    }
    ++drops;
    return __real_ebi_rt_v1_drop(c, h);
}

int main(int argc, char** argv) {
    assert(argc == 2);
    auto ok = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10));
    ebi_rt_context* c{};
    assert(!ebi_rt_v1_context_create(&c, EBI_RT_ABI_V1, 4, 4));
    for (unsigned i = 0; i < 512; ++i) {
        expected = static_cast<uint8_t>(i / 2);
        inject = i % 2;
        constexpr uint32_t sentinel = 0xdeadbeef;
        uint32_t result = sentinel;
        auto status = ebi_9_aa_editor_run_1(&result, c, expected);
        assert(status == (inject ? 7 : 0) && result == (inject ? sentinel : ok));
        ebi_rt_stats stats{};
        assert(!ebi_rt_v1_stats(&stats, c));
        assert(writes == i + 1 && drops == writes && stats.implicit_drops == drops);
        assert(!stats.live_handles && !stats.charged_bytes && stats.allocations == stats.releases);
    }
    ebi_rt_v1_context_destroy(c);
}
