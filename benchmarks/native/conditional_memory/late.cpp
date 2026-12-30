// Compare two private checked-path loads that meet only after inlining.
#include <cstdint>
#include <cstring>
namespace {
using U32 = std::uint32_t;
#ifdef REUSE_NO_INLINE
[[gnu::noinline]]
#endif
U32 first(const unsigned char* ptr) {
    U32 value;
    std::memcpy(&value, ptr + 4, 4);
    return value;
}
#ifdef REUSE_NO_INLINE
[[gnu::noinline]]
#endif
U32 last(const unsigned char* ptr) {
    U32 value;
    std::memcpy(&value, ptr + 16, 4);
    return value;
}
} // namespace
extern "C" int ebi_4_late_read_2(U32* out, std::uint8_t left, const U32* data,
                                 std::uint64_t length) {
    if (!out || left > 1 || length > INT64_MAX / 4 || (!data && length) ||
        reinterpret_cast<std::uintptr_t>(data) > UINTPTR_MAX - length * 4)
        return 2;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data);
    U32 value = length > 4 ? (left ? first(bytes) : last(bytes)) : !left;
    std::memcpy(out, &value, 4);
    return 0;
}
