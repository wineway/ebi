#include "mailbox_internal.hpp"

#include <cstddef>
#include <cstring>
#include <iterator>
#include <span>
#include <utility>

namespace ebi::runtime {
void Mailbox::exit() noexcept {
    stats.exit_discards += messages.size();
    stats.cancellations += pending();
    stats.queued = stats.pending = stats.saved_bytes = 0;
    saved.reset();
    messages.clear();
}
} // namespace ebi::runtime

namespace {
using namespace ebi::runtime;
using Clock = Mailbox::Clock;
using Operation = MailboxOperation;

template <class F>
int32_t access(ebi_rt_context* ctx, Operation operation, F action, const void* slot = nullptr) {
    return accessMailbox(
        ctx, operation,
        [](Mailbox& box, void* arg) -> int32_t { return (*static_cast<F*>(arg))(box); }, &action,
        slot);
}

constexpr auto width = sizeof(Mailbox::Chunk);
constexpr auto maxBytes = static_cast<uint64_t>(PTRDIFF_MAX) - (width - 1);
std::unique_ptr<Mailbox::Chunk[]> copyState(const void* state, uint64_t bytes) {
    if (!bytes)
        return {};
    auto data = std::make_unique_for_overwrite<Mailbox::Chunk[]>((bytes + width - 1) / width);
    std::memcpy(data.get(), state, bytes);
    return data;
}

// All fallible copies precede publication. Only stable process-owned
// pointers may be captured inside the input state.
int32_t park(Mailbox& box, ebi_rt_pending_kind kind, const void* state, uint64_t bytes,
             ebi_rt_resume_fn resume, std::span<const char* const> patterns = {},
             uint64_t timeout = 0, Clock::time_point start = {}) {
    Mailbox::Continuation saved{kind, {}, timeout, start, {}, resume, box.messages.end(), {}};
    saved.atoms.reserve(patterns.size());
    for (const auto* atom : patterns)
        saved.atoms.emplace_back(atom);
    saved.state = copyState(state, bytes);
    box.saved.emplace(std::move(saved));
    box.stats.pending = 1;
    box.stats.saved_bytes = bytes;
    ++box.stats.suspensions;
    return EBI_RT_WAITING;
}

// Compare elapsed time, avoiding conversion or addition of an unbounded
// millisecond count to a signed time_point. All arrivals are serialized.
bool expired(Clock::time_point start, uint64_t timeout, Clock::time_point now) {
    if (timeout == UINT64_MAX || now < start)
        return false;
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start);
    return static_cast<uint64_t>(elapsed.count()) >= timeout;
}

template <class Atoms>
bool selectMessage(Mailbox& box, const Atoms& atoms, uint32_t& index) {
    auto it = box.pending() ? box.saved->unread : box.messages.begin();
    // First choose the oldest matching message, then its first matching
    // clause. Messages arriving after a parked deadline stay in the queue.
    for (; it != box.messages.end(); ++it) {
        if (box.pending() && expired(box.saved->start, box.saved->timeout, it->arrival))
            break;
        for (uint32_t i = 0; i < atoms.size(); ++i) {
            if (it->atom != atoms[i])
                continue;
            box.messages.erase(it);
            ++box.stats.receives;
            --box.stats.queued;
            index = i;
            return true;
        }
    }
    if (box.pending())
        box.saved->unread = it;
    return false;
}

int32_t resumeStatus(int32_t status) {
    switch (status) {
    case EBI_RT_WAITING:
        return EBI_RESUME_WAITING;
    case EBI_RT_BADARG:
        return EBI_RESUME_BADARG;
    case EBI_RT_NOT_OWNER:
        return EBI_RESUME_NOT_OWNER;
    case EBI_RT_CLOSED:
        return EBI_RESUME_CLOSED;
    default:
        return EBI_RESUME_TRAP;
    }
}

// Resume and synchronous invoke use the same completion path. The leaf
// writes a private result. Only the last complete receives the host out.
int32_t finish(void* out, ebi_rt_context* ctx, Mailbox::Parents& parents, int32_t result) {
    auto& frames = parents.frames;
    for (;;) {
        const bool waiting = result == EBI_RESUME_WAITING;
        auto status = access(
            ctx, Operation::invoke,
            [&](Mailbox& box) noexcept {
                if (box.pending() != waiting)
                    return EBI_RT_TRAP;
                if (waiting) {
                    box.stats.saved_bytes += parents.bytes;
                    box.saved->parents.append(parents);
                }
                return EBI_RT_OK;
            },
            frames.empty() ? nullptr : frames.front().slot);
        if (status == EBI_RT_CLOSED) {
            // A final callback may already have published a successful
            // result. A concurrent exit must not change it into an error.
            if ((!waiting && frames.empty()) || result == EBI_RESUME_TRAP)
                return result;
            return EBI_RESUME_CLOSED;
        }
        if (status != EBI_RT_OK) {
            // A callback broke the ownership or suspension protocol. Its
            // continuation cannot safely run without the missing frames.
            abortInvoke(ctx);
            return EBI_RESUME_TRAP;
        }
        if (waiting || frames.empty())
            return result;
        auto& parent = frames.front();
        auto* destination = frames.size() == 1 ? out : std::next(frames.begin())->childOut();
        result = parent.complete(destination, ctx, parent.state.get(), parent.childOut(), result);
        // A waiting complete has already captured its new state. Retain
        // only the callers that have not run yet.
        parents.bytes -= parent.bytes;
        frames.pop_front();
    }
}
} // namespace

int32_t ebi_rt_v1_send_atom(ebi_rt_context* ctx, const char* atom) {
    if (!atom)
        return EBI_RT_BADARG;
    return access(ctx, Operation::send, [&](Mailbox& box) {
        auto& message = box.messages.emplace_back(Mailbox::Message{atom, {}});
        message.arrival = Clock::now();
        if (box.pending() && box.saved->kind == EBI_RT_PENDING_RECEIVE &&
            box.saved->unread == box.messages.end())
            box.saved->unread = std::prev(box.messages.end());
        ++box.stats.queued;
        ++box.stats.sends;
        return EBI_RT_OK;
    });
}

int32_t ebi_rt_v1_mailbox_stats(ebi_rt_mailbox_stats* out, ebi_rt_context* ctx) {
    if (!out)
        return EBI_RT_BADARG;
    return access(ctx, Operation::stats, [&](Mailbox& box) {
        *out = box.stats;
        return EBI_RT_OK;
    });
}

int32_t ebi_rt_v1_pending_kind(uint32_t* out, ebi_rt_context* ctx) {
    if (!out)
        return EBI_RT_BADARG;
    return access(ctx, Operation::stats, [&](Mailbox& box) {
        *out = box.pending() ? box.saved->kind : EBI_RT_PENDING_NONE;
        return EBI_RT_OK;
    });
}

int32_t ebi_rt_v1_receive(uint32_t* index, ebi_rt_context* ctx, const char* const* atoms,
                          uint32_t count, uint64_t timeout_ms, const void* state, uint64_t bytes,
                          ebi_rt_resume_fn resume) {
    if (!index || !resume || (count && !atoms) || (bytes && !state))
        return EBI_RT_BADARG;
    if (bytes > maxBytes)
        return EBI_RT_SYSTEM_LIMIT;
    std::span<const char* const> patterns(atoms, count);
    for (const auto* atom : patterns)
        if (!atom)
            return EBI_RT_BADARG;
    return access(ctx, Operation::suspend, [&](Mailbox& box) -> int32_t {
        if (box.pending())
            return EBI_RT_BADARG;
        auto start = Clock::now();
        if (selectMessage(box, patterns, *index))
            return EBI_RT_OK;
        if (expired(start, timeout_ms, Clock::now())) {
            ++box.stats.timeouts;
            *index = count;
            return EBI_RT_OK;
        }

        return park(box, EBI_RT_PENDING_RECEIVE, state, bytes, resume, patterns, timeout_ms, start);
    });
}

int32_t ebi_rt_v1_yield(ebi_rt_context* ctx, const void* state, uint64_t bytes,
                        ebi_rt_resume_fn resume) {
    if (!resume || (bytes && !state))
        return EBI_RT_BADARG;
    if (bytes > maxBytes)
        return EBI_RT_SYSTEM_LIMIT;
    return access(ctx, Operation::suspend, [&](Mailbox& box) -> int32_t {
        if (box.pending())
            return EBI_RT_BADARG;
        return park(box, EBI_RT_PENDING_YIELD, state, bytes, resume);
    });
}

int32_t ebi_rt_v1_invoke(void* out, ebi_rt_context* ctx, void* slot, const void* state,
                         uint64_t bytes, ebi_rt_start_fn start, ebi_rt_complete_fn complete) {
    if (!out || !start || !complete || (bytes && !state))
        return EBI_RESUME_BADARG;
    Mailbox::Parents parents;
    auto status = access(
        ctx, Operation::invoke,
        [&](Mailbox& box) {
            if (box.pending())
                return EBI_RT_BADARG;
            if (bytes > maxBytes)
                return EBI_RT_SYSTEM_LIMIT;
            // Reserve every fallible component before entering the child. On
            // failure this local list stays empty and the source is still live.
            auto copy = copyState(state, bytes);
            auto& parent = parents.frames.emplace_back();
            parent.slot = slot;
            parent.state = std::move(copy);
            parent.bytes = parents.bytes = bytes;
            parent.complete = complete;
            return EBI_RT_OK;
        },
        slot);
    try {
        int32_t result;
        if (status == EBI_RT_SYSTEM_LIMIT || status == EBI_RT_ENOMEM) {
            result = complete(out, ctx, state, nullptr, EBI_RESUME_SYSTEM_LIMIT);
        } else if (status == EBI_RT_OK) {
            auto& parent = parents.frames.front();
            result = start(parent.childOut(), ctx, parent.state.get());
        } else {
            return resumeStatus(status);
        }
        return finish(out, ctx, parents, result);
    } catch (...) {
        abortInvoke(ctx);
        return EBI_RESUME_TRAP;
    }
}

int32_t ebi_rt_v1_resume(void* out, ebi_rt_context* ctx) {
    if (!out)
        return EBI_RESUME_BADARG;
    uint32_t selected{};
    std::unique_ptr<Mailbox::Chunk[]> state;
    ebi_rt_resume_fn continuation{};
    Mailbox::Parents parents;
    auto status = access(ctx, Operation::resume, [&](Mailbox& box) noexcept {
        if (!box.pending())
            return EBI_RT_BADARG;
        auto& wait = *box.saved;
        if (wait.kind == EBI_RT_PENDING_RECEIVE && !selectMessage(box, wait.atoms, selected)) {
            if (!expired(wait.start, wait.timeout, Clock::now()))
                return EBI_RT_WAITING;
            selected = static_cast<uint32_t>(wait.atoms.size());
            ++box.stats.timeouts;
        }
        continuation = wait.resume;
        state = std::move(wait.state);
        parents.append(wait.parents);
        box.saved.reset();
        box.stats.pending = box.stats.saved_bytes = 0;
        ++box.stats.resumes;
        return EBI_RT_OK;
    });
    if (status != EBI_RT_OK)
        return resumeStatus(status);

    // The old continuation is detached and the context table is unlocked.
    // The worker retains the process interval across arbitrary generated
    // code, including a second receive with a different saved state.
    int32_t result;
    try {
        auto* destination = parents.frames.empty() ? out : parents.frames.front().childOut();
        result = continuation(destination, ctx, state.get(), selected);
        result = finish(out, ctx, parents, result);
    } catch (...) {
        // A foreign unwind violates the callback ABI. Retire resources
        // instead of leaving a partially executed continuation resumable.
        abortResume(ctx);
        return EBI_RESUME_TRAP;
    }
    if (ebi_rt_v1_process_leave(ctx) != EBI_RT_OK) {
        abortResume(ctx);
        return EBI_RESUME_TRAP;
    }
    return result;
}
