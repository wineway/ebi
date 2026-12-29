#include "../llvm_frames.hpp"

#include <array>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <type_traits>

struct Item {
    uint8_t tag;
    int32_t number;
    uint8_t byte;
    uint8_t flag;
};

static_assert(sizeof(Item) == 12 && alignof(Item) == 4);

using Context = ebi_rt_context;

extern "C" int32_t ebi_14_aggregate_wait_hold_2(Item*, Context*, const Item*, uint8_t);
extern "C" int32_t ebi_14_aggregate_wait_read_2(int32_t*, Context*, const Item*, uint8_t);
extern "C" int32_t ebi_14_aggregate_wait_wrap_2(Item*, Context*, const Item*, uint8_t);

struct alignas(4) Entry {
    std::array<uint8_t, 12> bytes{};
    bool operator==(const Entry&) const = default;
};

extern "C" int32_t ebi_14_aggregate_wait_through_3(Entry*, Context*, uint8_t, const Entry*,
                                                   const Entry*);
extern "C" int32_t ebi_14_aggregate_wait_produce_4(Entry*, Context*, uint8_t, uint32_t, uint8_t,
                                                   uint8_t);

void records(int32_t badarg) {
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 4096, 4096));
    Entry sentinel;
    sentinel.bytes.fill(0xa5);
    for (uint8_t flag : {0, 1}) {
        Entry wide{{0, 0, 0, 0, 0x44, 0x33, 0x22, 0x11, flag}};
        Entry compact{{1, 0, 0, 0, 255, flag}};
        for (uint8_t b : {0, 1}) {
            auto expected = b ? wide : compact;
            auto out = sentinel;
            assert(!ebi_14_aggregate_wait_through_3(&out, ctx, b, &wide, &compact));
            assert(out == expected);
            out = sentinel;
            assert(!ebi_14_aggregate_wait_produce_4(&out, ctx, b, 0x11223344, 255, flag));
            assert(out == expected);
        }
        // Validate the active fields even in the unused argument. The
        // failed input cannot allocate a cell or publish part of a result.
        auto out = sentinel;
        compact.bytes[5] = 2;
        assert(ebi_14_aggregate_wait_through_3(&out, ctx, 1, &wide, &compact) == badarg);
        assert(out == sentinel);
    }
    ebi_rt_stats stats{};
    assert(!ebi_rt_v1_stats(&stats, ctx));
    assert(stats.allocations == 8 && stats.releases == 8 && !stats.exit_reclaims);
    assert(!stats.charged_bytes && !stats.active_blocks && !stats.live_handles);
    ebi_rt_v1_context_destroy(ctx);
}

template <typename T>
void exercise(int32_t (*call)(T*, Context*, const Item*, uint8_t), Item input, uint8_t divisor,
              T expected, int32_t status) {
    Context* ctx{};
    assert(!ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 0));
    T out, resumed;
    std::memset(&out, 0xA5, sizeof(out));
    std::memset(&resumed, 0xA5, sizeof(resumed));
    unsigned char sentinel[sizeof(T)];
    std::memcpy(sentinel, &out, sizeof(T));
    assert(call(&out, ctx, &input, divisor) == EBI_RESUME_WAITING);
    assert(!std::memcmp(&out, sentinel, sizeof(out)));
    const auto frames = parkedFrames(ctx, 2);
    // The host no longer supplies storage for the live value. Neither
    // another wait nor resumption may read the old argument address.
    std::memset(&input, 0xFF, sizeof(input));
    assert(ebi_rt_v1_resume(&resumed, ctx) == EBI_RESUME_WAITING);
    assert(!std::memcmp(&resumed, sentinel, sizeof(resumed)));
    assert(sameFrameStats(frames, parkedFrames(ctx, 2)));
    assert(ebi_rt_v1_send_atom(ctx, "ready") == EBI_RT_OK);
    assert(ebi_rt_v1_resume(&resumed, ctx) == status);
    assert(!std::memcmp(&out, sentinel, sizeof(out)));
    if (status)
        assert(!std::memcmp(&resumed, sentinel, sizeof(resumed)));
    else if constexpr (std::is_same_v<T, Item>) {
        assert(resumed.tag == expected.tag && resumed.number == expected.number);
        assert(resumed.byte == expected.byte && resumed.flag == expected.flag);
    } else
        assert(resumed == expected);
    releasedFrames(ctx);
    ebi_rt_v1_context_destroy(ctx);
}

int main(int argc, char** argv) {
    assert(argc == 4);
    records(std::atoi(argv[3]));
    int32_t rejected = std::atoi(argv[1]), badarith = std::atoi(argv[2]);
    for (Item item : {Item{}, Item{1, INT32_MIN, 255, 1}, Item{1, 42, 77, 0}}) {
        auto number = !item.tag ? -1 : item.flag ? item.number : item.byte;
        for (uint8_t divisor : {0, 1}) {
            int32_t status = divisor ? 0 : badarith;
            exercise(ebi_14_aggregate_wait_hold_2, item, divisor, item, status);
            exercise(ebi_14_aggregate_wait_read_2, item, divisor, number, status);
            exercise(ebi_14_aggregate_wait_wrap_2, item, divisor, item,
                     status || item.tag ? status : rejected);
        }
    }
}
