#include "ebi_runtime.h"

#include <sys/mman.h>

#include <array>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

using Ctx = ebi_rt_context;
using Status = int32_t;

extern "C" {
Status ebi_16_error_atoms_peer_signal_1(uint8_t*, Ctx*, uint8_t);
Status ebi_16_error_atoms_peer_tagged_1(uint8_t*, Ctx*, uint8_t);
Status ebi_16_error_atoms_peer_command_1(uint32_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_dispatch_1(uint8_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_known_0(uint8_t*, Ctx*);
Status ebi_11_error_atoms_miss_0(uint8_t*, Ctx*);
Status ebi_11_error_atoms_again_1(uint8_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_replace_1(uint8_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_cleaned_1(uint8_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_tagged_1(uint8_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_command_1(uint32_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_joined_1(uint8_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_empty_1(uint32_t*, Ctx*, uint8_t);
Status ebi_11_error_atoms_anonymous_1(uint32_t*, Ctx*, uint8_t);
}

namespace {
// The complete batch includes the catch-only reason 'unseen' at -7.
constexpr Status afterFailed = -1, quoted = -2, closed = -3, filterFirst = -4, mapSecond = -5,
                 rethrown = -6, waiting = -8;
constexpr Status badarith = 1, badarg = 2, systemLimit = 12;
enum Work { None, Mark, Drop, Cleanup };

template <class T, class... Params, class... Args>
void run(const std::string& name, Status (*fn)(T*, Ctx*, Params...), Status expected,
         uint32_t payload, Work work, Args... args) {
    Ctx* ctx{};
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 1, 1))
        throw std::runtime_error(name + " context");
    std::unique_ptr<Ctx, decltype(&ebi_rt_v1_context_destroy)> guard(ctx,
                                                                     ebi_rt_v1_context_destroy);
    const T sentinel = static_cast<T>(expected ? 0xcafebac5u : ~payload);
    T result = sentinel;
    auto status = fn(&result, ctx, args...);
    if (status != expected || result != (expected ? sentinel : payload))
        throw std::runtime_error(name + " status=" + std::to_string(status) +
                                 " result=" + std::to_string(result));
    ebi_rt_stats s{};
    const uint64_t allocations = work == Cleanup ? 2 : work != None;
    const bool implicit = work == Drop || work == Cleanup;
    const bool freed = work == Mark || work == Cleanup;
    if (ebi_rt_v1_stats(&s, ctx) || s.active_blocks || s.live_handles || s.charged_bytes ||
        s.active_bytes || s.exit_reclaims || s.allocations != allocations ||
        s.releases != allocations || s.implicit_drops != implicit || s.explicit_frees != freed ||
        s.snapshots || s.freezes || s.copied_bytes != (implicit ? allocations : 0))
        throw std::runtime_error(name + " cleanup");
}

// A sentinel detects writes. A guard page also detects accidental reads of
// an undelivered result, even if the caller would ignore its contents.
void unread(Status ordinary) {
    Ctx* ctx{};
    if (ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 1, 1))
        throw std::runtime_error("guard context");
    std::unique_ptr<Ctx, decltype(&ebi_rt_v1_context_destroy)> guard(ctx,
                                                                     ebi_rt_v1_context_destroy);
    auto* slot = static_cast<uint8_t*>(
        mmap(nullptr, sizeof(uint32_t), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (slot == MAP_FAILED)
        throw std::runtime_error("guard page");
    const bool correct =
        ebi_11_error_atoms_miss_0(slot, ctx) == filterFirst &&
        ebi_11_error_atoms_cleaned_1(slot, ctx, 1) == filterFirst &&
        ebi_11_error_atoms_replace_1(slot, ctx, 255) == afterFailed &&
        ebi_11_error_atoms_tagged_1(slot, ctx, 0) == ordinary &&
        ebi_11_error_atoms_tagged_1(slot, ctx, 2) == filterFirst &&
        ebi_11_error_atoms_command_1(reinterpret_cast<uint32_t*>(slot), ctx, 2) == filterFirst;
    if (munmap(slot, sizeof(uint32_t)) || !correct)
        throw std::runtime_error("guarded failure");
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 5)
        return 2;
    const Status mainTag = std::stoi(argv[1]), peerTag = std::stoi(argv[3]);
    const uint32_t mainOk = std::stoul(argv[2]), peerOk = std::stoul(argv[4]);
    run("known", ebi_11_error_atoms_known_0, 0, 22, None);
    run("miss", ebi_11_error_atoms_miss_0, filterFirst, 0, None);
    constexpr std::array<Status, 9> signal{mapSecond, filterFirst, badarg, badarith, systemLimit,
                                           rethrown,  waiting,     closed, quoted};
    constexpr std::array<unsigned, 5> caught{102, 101, 103, 104, 105};
    for (unsigned x = 0; x < 256; ++x) {
        const auto index = std::to_string(x);
        const Status raised = x < signal.size() ? signal[x] : 0;
        run("signal " + index, ebi_16_error_atoms_peer_signal_1, raised, x, None, x);
        run("dispatch " + index, ebi_11_error_atoms_dispatch_1, x < caught.size() ? 0 : raised,
            x < caught.size() ? caught[x] : x, None, x);
        run("again " + index, ebi_11_error_atoms_again_1,
            !x       ? rethrown
            : x == 5 ? 0
                     : raised,
            x == 5 ? 24 : x, None, x);
        run("replace " + index, ebi_11_error_atoms_replace_1, afterFailed, 0, None, x);
        run("cleaned " + index, ebi_11_error_atoms_cleaned_1, !x ? 0 : raised, !x ? 25 : x, Cleanup,
            x);
        run("joined " + index, ebi_11_error_atoms_joined_1, x < 2 ? raised : 0, x,
            x == 1 ? Mark : None, x);
        run("empty " + index, ebi_11_error_atoms_empty_1, 0, 0, None, x);
        run("anonymous " + index, ebi_11_error_atoms_anonymous_1, 0, 27, Drop, x);

        const Status direct = !x ? peerTag : x == 1 ? mapSecond : x == 2 ? filterFirst : 0;
        const Status wrapped = !x ? mainTag : x == 2 ? filterFirst : 0;
        run("peer tagged " + index, ebi_16_error_atoms_peer_tagged_1, direct, x, None, x);
        run("peer command " + index, ebi_16_error_atoms_peer_command_1, direct, peerOk, None, x);
        run("tagged " + index, ebi_11_error_atoms_tagged_1, wrapped, x == 1 ? 26 : x, None, x);
        run("command " + index, ebi_11_error_atoms_command_1, wrapped, mainOk, None, x);
    }
    unread(mainTag);
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
