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
    activeCaller = nullptr;
    messages.clear();
}
} // namespace ebi::runtime

namespace {
using namespace ebi::runtime;
using Clock = Mailbox::Clock;
using Operation = MailboxOperation;

template <class F>
int32_t access(ebi_rt_context* ctx, Operation operation, F action, const void* slot = nullptr,
               const void* frame = nullptr, uint64_t frameBytes = 0,
               const Mailbox::Parent* parent = nullptr) {
    return accessMailbox(
        ctx, operation,
        [](Mailbox& box, void* arg) -> int32_t { return (*static_cast<F*>(arg))(box); }, &action,
        slot, frame, frameBytes, parent);
}

struct Input {
    const void* data;
    uint64_t bytes;
    bool resident;

    bool valid() const { return resident ? data && bytes : data || !bytes; }
    const void* frame() const { return resident ? data : nullptr; }
    uint64_t frameBytes() const { return resident ? bytes : 0; }
    uint64_t copiedBytes() const { return resident ? 0 : bytes; }
};

static_assert(sizeof(Mailbox::Parent) == EBI_RT_FRAME_CALL_BYTES);
static_assert(alignof(Mailbox::Parent) == EBI_RT_FRAME_ALIGNMENT);
static_assert(offsetof(Mailbox::Parent, scalar) + EBI_RT_FRAME_RESULT_BYTES ==
              sizeof(Mailbox::Parent));
static_assert(sizeof(Mailbox::Chunk) == EBI_RT_FRAME_RESULT_BYTES);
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
int32_t park(Mailbox& box, ebi_rt_pending_kind kind, Input input, ebi_rt_resume_fn resume,
             std::span<const char* const> patterns = {}, uint64_t timeout = 0,
             Clock::time_point start = {}) {
    std::vector<std::string> atoms;
    std::unique_ptr<Mailbox::Chunk[]> state;
    if (!input.resident) {
        atoms.reserve(patterns.size());
        for (const auto* atom : patterns)
            atoms.emplace_back(atom);
        state = copyState(input.data, input.bytes);
    }
    auto& saved = box.saved.emplace(kind, timeout, start, input.frame(), input.frameBytes(), resume,
                                    box.messages.end());
    if (input.resident)
        saved.literals = patterns;
    else {
        saved.atoms = std::move(atoms);
        saved.state = std::move(state);
    }
    box.stats.pending = 1;
    box.stats.saved_bytes = input.copiedBytes();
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
    for (;;) {
        const bool waiting = result == EBI_RESUME_WAITING;
        // A parked child may still have its own frame above the caller.
        auto* parent = parents.first;
        auto* caller = waiting ? nullptr : parent;
        auto status = access(
            ctx, Operation::invoke,
            [&](Mailbox& box) noexcept {
                if (box.pending() != waiting)
                    return EBI_RT_TRAP;
                if (waiting) {
                    box.stats.saved_bytes += parents.bytes;
                    box.saved->parents.append(parents);
                } else if (caller && caller->frameBytes) {
                    if (box.activeCaller != caller->state)
                        return EBI_RT_TRAP;
                    box.activeCaller = caller->outer;
                }
                return EBI_RT_OK;
            },
            nullptr, nullptr, 0, parent);
        if (status == EBI_RT_CLOSED) {
            // A final callback may already have published a successful
            // result. A concurrent exit must not change it into an error.
            if ((!waiting && !parent) || result == EBI_RESUME_TRAP)
                return result;
            return EBI_RESUME_CLOSED;
        }
        if (status != EBI_RT_OK) {
            // A callback broke the ownership or suspension protocol. Its
            // continuation cannot safely run without the missing frames.
            abortInvoke(ctx);
            return EBI_RESUME_TRAP;
        }
        if (waiting || !parent)
            return result;
        // Unlink before the callback. It may immediately reuse the same
        // trailer for a second child, or reclaim the entire activation.
        parents.first = parent->next;
        if (!parents.first)
            parents.last = nullptr;
        auto* destination = parents.first ? parents.first->childOut() : out;
        const bool host = !parent->frameBytes;
        result = parent->complete(destination, ctx, parent->state, parent->childOut(), result);
        if (host) {
            parents.bytes -= parents.hosts.front().bytes;
            parents.hosts.pop_front();
        }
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

namespace {
int32_t receive(uint32_t* index, ebi_rt_context* ctx, const char* const* atoms, uint32_t count,
                uint64_t timeout_ms, Input input, ebi_rt_resume_fn resume) {
    if (!index || !resume || (count && !atoms) || !input.valid())
        return EBI_RT_BADARG;
    if (input.copiedBytes() > maxBytes)
        return EBI_RT_SYSTEM_LIMIT;
    std::span<const char* const> patterns(atoms, count);
    for (const auto* atom : patterns)
        if (!atom)
            return EBI_RT_BADARG;
    return access(
        ctx, Operation::suspend,
        [&](Mailbox& box) -> int32_t {
            if (box.pending() || (input.resident && box.activeCaller == input.data))
                return EBI_RT_BADARG;
            // Preserve the deadline before scanning the queue. Neither a
            // zero timeout nor an infinite wait needs a clock reading.
            const bool timed = timeout_ms && timeout_ms != UINT64_MAX;
            auto start = timed ? Clock::now() : Clock::time_point{};
            if (count && selectMessage(box, patterns, *index))
                return EBI_RT_OK;
            if (!timeout_ms || (timed && expired(start, timeout_ms, Clock::now()))) {
                ++box.stats.timeouts;
                *index = count;
                return EBI_RT_OK;
            }

            return park(box, EBI_RT_PENDING_RECEIVE, input, resume, patterns, timeout_ms, start);
        },
        nullptr, input.frame(), input.frameBytes());
}

int32_t yield(ebi_rt_context* ctx, Input input, ebi_rt_resume_fn resume) {
    if (!resume || !input.valid())
        return EBI_RT_BADARG;
    if (input.copiedBytes() > maxBytes)
        return EBI_RT_SYSTEM_LIMIT;
    return access(
        ctx, Operation::suspend,
        [&](Mailbox& box) -> int32_t {
            if (box.pending() || (input.resident && box.activeCaller == input.data))
                return EBI_RT_BADARG;
            return park(box, EBI_RT_PENDING_YIELD, input, resume);
        },
        nullptr, input.frame(), input.frameBytes());
}

int32_t invoke(void* out, ebi_rt_context* ctx, void* slot, Input input, ebi_rt_start_fn start,
               ebi_rt_complete_fn complete, void* writableFrame = nullptr) {
    if (!out || !start || !complete || !input.valid())
        return EBI_RESUME_BADARG;
    Mailbox::Parents parents;
    auto status = access(
        ctx, Operation::invoke,
        [&](Mailbox& box) {
            if (box.pending() || (input.resident && box.activeCaller == input.data))
                return EBI_RT_BADARG;
            if (input.copiedBytes() > maxBytes)
                return EBI_RT_SYSTEM_LIMIT;
            Mailbox::Parent* link;
            if (input.resident) {
                if (input.bytes < sizeof(ebi_rt_frame_link) + sizeof(Mailbox::Parent))
                    return EBI_RT_BADARG;
                auto* end = static_cast<uint8_t*>(writableFrame) + input.bytes;
                link = std::construct_at(
                    reinterpret_cast<Mailbox::Parent*>(end - sizeof(Mailbox::Parent)));
                link->state = input.data;
                link->frameBytes = input.bytes;
                link->outer = box.activeCaller;
                box.activeCaller = input.data;
            } else {
                // All fallible legacy reservations precede child execution.
                auto copy = copyState(input.data, input.bytes);
                auto& host = parents.hosts.emplace_back();
                host.copy = std::move(copy);
                host.bytes = parents.bytes = input.bytes;
                link = &host.link;
                link->state = host.copy.get();
            }
            link->slot = slot;
            link->complete = complete;
            parents.first = parents.last = link;
            return EBI_RT_OK;
        },
        slot, input.frame(), input.frameBytes());
    try {
        int32_t result;
        if (status == EBI_RT_SYSTEM_LIMIT || status == EBI_RT_ENOMEM) {
            result = complete(out, ctx, input.data, nullptr, EBI_RESUME_SYSTEM_LIMIT);
        } else if (status == EBI_RT_OK) {
            result = start(parents.first->childOut(), ctx, parents.first->state);
        } else {
            return resumeStatus(status);
        }
        return finish(out, ctx, parents, result);
    } catch (...) {
        abortInvoke(ctx);
        return EBI_RESUME_TRAP;
    }
}
} // namespace

int32_t ebi_rt_v1_receive(uint32_t* index, ebi_rt_context* ctx, const char* const* atoms,
                          uint32_t count, uint64_t timeout_ms, const void* state, uint64_t bytes,
                          ebi_rt_resume_fn resume) {
    return receive(index, ctx, atoms, count, timeout_ms, {state, bytes, false}, resume);
}

int32_t ebi_rt_v1_receive_frame(uint32_t* index, ebi_rt_context* ctx, const char* const* atoms,
                                uint32_t count, uint64_t timeout_ms, const void* frame,
                                uint64_t bytes, ebi_rt_resume_fn resume) {
    return receive(index, ctx, atoms, count, timeout_ms, {frame, bytes, true}, resume);
}

int32_t ebi_rt_v1_yield(ebi_rt_context* ctx, const void* state, uint64_t bytes,
                        ebi_rt_resume_fn resume) {
    return yield(ctx, {state, bytes, false}, resume);
}

int32_t ebi_rt_v1_yield_frame(ebi_rt_context* ctx, const void* frame, uint64_t bytes,
                              ebi_rt_resume_fn resume) {
    return yield(ctx, {frame, bytes, true}, resume);
}

int32_t ebi_rt_v1_invoke(void* out, ebi_rt_context* ctx, void* slot, const void* state,
                         uint64_t bytes, ebi_rt_start_fn start, ebi_rt_complete_fn complete) {
    return invoke(out, ctx, slot, {state, bytes, false}, start, complete);
}

int32_t ebi_rt_v1_invoke_frame(void* out, ebi_rt_context* ctx, void* slot, void* frame,
                               uint64_t bytes, ebi_rt_start_fn start, ebi_rt_complete_fn complete) {
    return invoke(out, ctx, slot, {frame, bytes, true}, start, complete, frame);
}

int32_t ebi_rt_v1_resume(void* out, ebi_rt_context* ctx) {
    if (!out)
        return EBI_RESUME_BADARG;
    uint32_t selected{};
    std::unique_ptr<Mailbox::Chunk[]> state;
    const void* frame{};
    ebi_rt_resume_fn continuation{};
    Mailbox::Parents parents;
    auto status = access(ctx, Operation::resume, [&](Mailbox& box) noexcept {
        if (!box.pending())
            return EBI_RT_BADARG;
        auto& wait = *box.saved;
        if (wait.kind == EBI_RT_PENDING_RECEIVE) {
            const bool matched = wait.frame ? selectMessage(box, wait.literals, selected)
                                            : selectMessage(box, wait.atoms, selected);
            if (!matched) {
                if (wait.timeout == UINT64_MAX || !expired(wait.start, wait.timeout, Clock::now()))
                    return EBI_RT_WAITING;
                selected =
                    static_cast<uint32_t>(wait.frame ? wait.literals.size() : wait.atoms.size());
                ++box.stats.timeouts;
            }
        }
        continuation = wait.resume;
        state = std::move(wait.state);
        frame = wait.frame;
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
        auto* destination = parents.first ? parents.first->childOut() : out;
        result = continuation(destination, ctx, frame ? frame : state.get(), selected);
        if (parents.first)
            result = finish(out, ctx, parents, result);
    } catch (...) {
        // A foreign unwind violates the callback ABI. Retire resources
        // instead of leaving a partially executed continuation resumable.
        abortResume(ctx);
        return EBI_RESUME_TRAP;
    }
    if (leaveProcess(ctx, &result) != EBI_RT_OK) {
        abortResume(ctx);
        return EBI_RESUME_TRAP;
    }
    return result;
}
