// The same checked external ABI as sample/2 in tests/conditional_memory/samples.ebi.
// Keep the byte alignment of the ordinary Ebi entry, including its result slot.
#include <cstdint>
#include <cstring>

extern "C" int ebi_7_samples_sample_2(std::uint32_t* out, std::uint8_t left,
                                      const std::uint32_t* data, std::uint64_t length) {
    if (!out || left > 1 || length > INT64_MAX / 4 || (!data && length) ||
        reinterpret_cast<std::uintptr_t>(data) > UINTPTR_MAX - length * 4)
        return 2;
    std::uint32_t value = left ? 0 : 1;
    if (length > 4) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(data);
        std::memcpy(&value, bytes + (left ? 4 : 16), sizeof value);
    }
    std::memcpy(out, &value, sizeof value);
    return 0;
}
