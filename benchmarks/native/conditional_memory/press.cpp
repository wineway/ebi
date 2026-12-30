// Match the unaligned host ABI and publish only complete fields on success.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
using Byte = std::uint8_t;
using Half = std::uint16_t;
using U32 = std::uint32_t;
using Word = std::uint64_t;
struct Lane {
    Half n;
    Byte id;
    U32 count;
};
struct Board {
    Lane lanes[2];
    Word total[2];
};
struct Sensor {
    Byte id;
    Half n;
    Word total;
    U32 count;
};
static_assert(sizeof(Lane) == 8 && sizeof(Board) == 32 && offsetof(Lane, count) == 4);
#ifdef REUSE_NO_INLINE
#define HELPER [[gnu::noinline]]
#else
#define HELPER
#endif
template <typename T>
void copy(Byte* dst, const Byte* src, unsigned at) {
    std::memcpy(dst + at, src + at, sizeof(T));
}
void fields(void* dst, const void* src) {
    auto* out = static_cast<Byte*>(dst);
    auto* in = static_cast<const Byte*>(src);
    for (unsigned j = 0; j < 2; ++j) {
        copy<Half>(out, in, j * 8);
        copy<Byte>(out, in, j * 8 + 2);
        copy<U32>(out, in, j * 8 + 4);
        copy<Word>(out, in, j * 8 + 16);
    }
}
HELPER Board seed(const void* input) {
    Board board;
    fields(&board, input);
    return board;
}
HELPER Sensor channel(bool left, const Board& board) {
    const auto& lane = board.lanes[!left];
    return {lane.id, lane.n, board.total[!left], lane.count};
}
HELPER void commit(const Sensor& sample, bool left, Board& board) {
    auto& lane = board.lanes[!left];
    lane.n = sample.n;
    lane.count = sample.count;
    board.total[!left] = sample.total;
}
HELPER void revise(Byte code, Board& board, Half n, Word value) {
    bool left = code & 1;
    auto sample = channel(left, board);
    sample.n = code & 2 ? n : n ^ 65535;
    sample.total = code & 2 ? value : value ^ 255;
    sample.count = code & 2 ? code : code ^ 255;
    commit(sample, left, board);
}
} // namespace
extern "C" int ebi_5_press_run_4(void* out, Byte code, const void* input, Half n, Word value) {
    if (!out || !input)
        return 2;
    auto board = seed(input);
    revise(code, board, n, value);
    fields(out, &board);
    return 0;
}
extern "C" int ebi_5_press_batch_4(void* out, U32 n, const void* input, Half k, Word v) {
    if (!out || !input)
        return 2;
    Board board;
    fields(&board, input);
    while (n) {
        revise(n & 3, board, k, v);
        --n;
    }
    fields(out, &board);
    return 0;
}
