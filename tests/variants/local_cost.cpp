// Negative controls for the object-code checks. Both implement the same
// scalar ABI and successful result as local_direct:choose/3.
#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C" uint32_t spill_tag(void* out, int32_t flag, int32_t i, int32_t j) {
    if (!out)
        return 2;
    volatile bool tag = flag != 0;
    int32_t result = tag ? i : j;
    std::memcpy(out, &result, sizeof(result));
    return 0;
}

extern "C" uint32_t allocate_tuple(void* out, int32_t flag, int32_t i, int32_t j) {
    if (!out)
        return 2;
    struct Pair {
        int32_t tag, payload;
    };
    auto* pair = static_cast<volatile Pair*>(std::malloc(sizeof(Pair)));
    if (!pair)
        return 11;
    pair->tag = flag != 0;
    pair->payload = i;
    int32_t result = pair->tag ? pair->payload : j;
    std::free(const_cast<Pair*>(pair));
    std::memcpy(out, &result, sizeof(result));
    return 0;
}
