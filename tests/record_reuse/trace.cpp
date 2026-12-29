// Trace only the generated Linux x86-64 fixtures linked into this executable.
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <ucontext.h>
#include <unistd.h>

using Word = unsigned long;
using Byte = unsigned char;
struct Tray;
using Live = int(std::uint16_t*, Byte, Byte);
using Weave = int(Tray*, Byte, Byte);
static_assert(sizeof(Word) == 8);
extern "C" {
extern Live ebi_4_live_latest_2, ebi_4_live_saved_2, ebi_4_live_both_2, ebi_4_live_alias_old_2;
extern Weave ebi_5_weave_woven_2, ebi_5_weave_selector_2, ebi_5_weave_index_2;
extern Weave ebi_5_weave_version_2, ebi_5_weave_late_2;
int ebi_6_probes_step_3(Word*, const Word*, Byte, Byte);
int measure(Word*, Word, Word, Word, Word);
void finished();
}

// Enter the test function with its normal register arguments and stack
// alignment. The first trap is at its entry and the last at its return.
asm(R"(
    .text
    .type measure,@function
measure:
    subq $8, %rsp
    pushfq
    orq $256, (%rsp)
    popfq
    callq *%r8
finished:
    addq $8, %rsp
    retq
    .size measure,.-measure
)");

// The single-step handler writes only to the bounded lock-free buffer and
// the signal-safe cursor. Decode the samples after returning to the host.
static constexpr int indices[] = {REG_RIP, REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RDI,
                                  REG_RSI, REG_RBP, REG_RSP, REG_R8,  REG_R9,  REG_R10,
                                  REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
static_assert(std::atomic<Word>::is_always_lock_free);
static std::atomic<Word> rows[2048][std::size(indices)];
static volatile std::sig_atomic_t used;

static void step(int, siginfo_t* info, void* context) {
    auto* regs = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
    if (info->si_code != TRAP_TRACE)
        _exit(3);
    if (regs[REG_RIP] == reinterpret_cast<greg_t>(finished)) {
        regs[REG_EFL] &= ~256;
        return;
    }
    const int i = used;
    if (i >= int(std::size(rows)))
        _exit(4);
    for (unsigned j = 0; j < std::size(indices); ++j)
        rows[i][j].store(regs[indices[j]], std::memory_order_relaxed);
    used = i + 1;
}

static void run(auto* fn, Word a, Word b, Word c = 0) {
    Word out[6];
    std::memset(out, 0xa5, sizeof(out));
    used = 0;
    int status = measure(out, a, b, c, reinterpret_cast<Word>(fn));
    std::printf("case %d", status);
    for (auto word : out)
        std::printf(" %lx", word);
    std::puts("");
    for (int i = 0; i < used; ++i) {
        for (auto& reg : rows[i])
            std::printf("%lx ", reg.load(std::memory_order_relaxed));
        std::puts("");
    }
}

int main(int argc, char** argv) {
    struct sigaction action{};
    action.sa_sigaction = step;
    action.sa_flags = SA_SIGINFO;
    if (sigaction(SIGTRAP, &action, nullptr)) {
        std::perror("sigaction(SIGTRAP)");
        return 1;
    }
    if ((argc - 1) % 8)
        return 2;
    for (auto* fn :
         {ebi_4_live_latest_2, ebi_4_live_saved_2, ebi_4_live_both_2, ebi_4_live_alias_old_2})
        run(fn, 19, 207);
    for (auto* fn : {ebi_5_weave_woven_2, ebi_5_weave_selector_2, ebi_5_weave_index_2,
                     ebi_5_weave_version_2, ebi_5_weave_late_2})
        for (Word s : {0, 1})
            for (Word b : {0, 1, 2})
                run(fn, s, b);
    for (int i = 1; i < argc; i += 8) {
        Word input[8];
        for (int j = 0; j < 8; ++j)
            input[j] = std::strtoul(argv[i + j], nullptr, 16);
        run(ebi_6_probes_step_3, reinterpret_cast<Word>(input), input[6], input[7]);
    }
}
