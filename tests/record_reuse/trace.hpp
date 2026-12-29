// Single-step only the generated Linux x86-64 fixtures linked into this executable.
// Include in one translation unit of each standalone, single-threaded trace host.
#pragma once

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <ucontext.h>
#include <unistd.h>

namespace record_trace {
using Word = unsigned long;
static_assert(sizeof(Word) == 8);

extern "C" {
int record_trace_measure(Word*, Word, Word, Word, Word, Word, Word);
void record_trace_finished();
}

// Enter the test function with its normal register arguments and stack
// alignment. Argument seven holds the entry address. The first trap is at
// its entry and the last at its return.
asm(R"(
    .text
    .type record_trace_measure,@function
record_trace_measure:
    subq $8, %rsp
    pushfq
    orq $256, (%rsp)
    popfq
    callq *16(%rsp)
record_trace_finished:
    addq $8, %rsp
    retq
    .size record_trace_measure,.-record_trace_measure
)");

// The single-step handler writes only to the bounded lock-free buffer and
// the signal-safe cursor. Decode the samples after returning to the host.
static constexpr int indices[] = {REG_RIP, REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RDI,
                                  REG_RSI, REG_RBP, REG_RSP, REG_R8,  REG_R9,  REG_R10,
                                  REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
static_assert(std::atomic<Word>::is_always_lock_free);
static std::atomic<Word> rows[16384][std::size(indices)];
static volatile std::sig_atomic_t used;

static void step(int, siginfo_t* info, void* context) {
    auto* regs = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
    if (info->si_code != TRAP_TRACE)
        _exit(3);
    if (regs[REG_RIP] == reinterpret_cast<greg_t>(record_trace_finished)) {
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

static void install() {
    struct sigaction action{};
    action.sa_sigaction = step;
    action.sa_flags = SA_SIGINFO;
    if (sigaction(SIGTRAP, &action, nullptr)) {
        std::perror("sigaction(SIGTRAP)");
        std::exit(1);
    }
}

static void run(auto* fn, Word* out, unsigned words, Word a, Word b, Word c = 0, Word d = 0,
                Word e = 0) {
    used = 0;
    int status = record_trace_measure(out, a, b, c, d, e, reinterpret_cast<Word>(fn));
    std::printf("case %d", status);
    for (unsigned i = 0; i < words; ++i)
        std::printf(" %lx", out[i]);
    std::puts("");
    for (int i = 0; i < used; ++i) {
        for (auto& reg : rows[i])
            std::printf("%lx ", reg.load(std::memory_order_relaxed));
        std::puts("");
    }
}

} // namespace record_trace
