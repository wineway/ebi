#include "../runtime/mailbox_internal.hpp"
#include "ebi_processes.h"
#ifdef EBI_ENABLE_GC
#include "ebi_views.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <thread>

namespace {
using Context = ebi_rt_context;
using Status = int32_t;
using Pid = uint64_t;

template <class Action>
Status checked(Action action) noexcept {
    try {
        return action();
    } catch (const std::bad_alloc&) {
        return EBI_RT_ENOMEM;
    } catch (...) {
        return EBI_RT_TRAP;
    }
}

struct Destroy {
    void operator()(Context* ctx) const { ebi_rt_v1_context_destroy(ctx); }
};

using Child = std::unique_ptr<Context, Destroy>;

struct alignas(16) Slot {
    unsigned char bytes[16];
};
using Capture = std::unique_ptr<Slot[]>;

struct Process {
    const Pid pid;
    Context* const ctx;
    Child child;
    ebi_rt_start_fn start{};
    Capture state;
    uint64_t saved{};
    Slot slots[2];
    Process* next{};
    bool queued{};

    Process(Pid id, Context* root) : pid(id), ctx(root) {}
    Process(Pid id, Child owner, ebi_rt_start_fn entry, Capture copy)
        : pid(id), ctx(owner.get()), child(std::move(owner)), start(entry), state(std::move(copy)) {
    }

    // Rotate on a saved suspension, never on a poll with no delivery.
    Slot* output() { return &slots[saved & 1]; }
};

// One serial scheduler loop per invocation, on the caller's initial fiber.
// The high half of every immutable PID names the owning fiber using the
// runtime's non-reusable root serial. The low half is local and consecutive.
// No queue, process or continuation is published to another scheduler.
class SystemFiber;
thread_local SystemFiber* active{};

class SystemFiber {
    const uint32_t generation;
    const ebi_process_config config;
    Process root;
    std::map<Pid, Process> children;
    Pid last;
    Process* current{};
    Process* first{};
    Process* tail{};
    ebi_process_stats stats{};
    bool closed{};

    bool local(const Process& p) const { return active == this && (p.pid >> 32) == generation; }

    Status configure(Context* ctx) const {
        if (auto status = ebi_rt_v1_stack_configure(ctx, &config.stack))
            return status;
#ifdef EBI_ENABLE_GC
        return ebi_rt_v1_view_set_quota(ctx, config.quota);
#else
        return EBI_RT_OK;
#endif
    }

    // Nodes have stable addresses. Once the process is published, queuing
    // and rescheduling it require no further storage.
    Status enqueue(Process& p) {
        if (!local(p) || p.queued || closed)
            return EBI_RT_TRAP;
        p.next = nullptr;
        p.queued = true;
        if (tail)
            tail->next = &p;
        else
            first = &p;
        tail = &p;
        return EBI_RT_OK;
    }

    Process& dequeue() {
        auto& p = *first;
        first = p.next;
        p.next = nullptr;
        p.queued = false;
        if (!first)
            tail = nullptr;
        return p;
    }

    Status retire(Process& p) {
        if (!local(p))
            return EBI_RT_NOT_OWNER;
        ebi_rt_stats memory{};
        ebi_rt_cell_stats cell{};
        ebi_rt_stack_stats stack{};
        ebi_rt_frame_stats frame{};
        ebi_rt_mailbox_stats mail{};
        if (ebi_rt_v1_context_exit(p.ctx) || ebi_rt_v1_stats(&memory, p.ctx) ||
            ebi_rt_v1_cell_stats(&cell, p.ctx) || ebi_rt_v1_stack_stats(&stack, p.ctx) ||
            ebi_rt_v1_frame_stats(&frame, p.ctx) || ebi_rt_v1_mailbox_stats(&mail, p.ctx))
            return EBI_RT_TRAP;
        if (memory.live_handles || memory.active_blocks || memory.active_bytes ||
            memory.charged_bytes || stack.used_bytes || stack.frames || stack.sync_depth ||
            stack.native_reserved || stack.work_reserved || mail.pending || mail.saved_bytes ||
            mail.queued || frame.used_bytes || frame.frames || frame.pushes != frame.pops)
            return EBI_RT_TRAP;
        stats.child_allocations += memory.allocations;
        stats.child_releases += memory.releases;
        stats.child_exit_reclaims += memory.exit_reclaims;
        stats.child_cell_exit_reclaims += cell.exit_reclaims;
        stats.child_stack_exit_reclaims += stack.exit_reclaims;
        stats.child_frame_pushes += frame.pushes;
        stats.child_frame_pops += frame.pops;
        stats.child_frame_exit_reclaims += frame.exit_reclaims;
        stats.child_frame_peak_bytes = std::max(stats.child_frame_peak_bytes, frame.peak_bytes);
        stats.child_mailbox_cancellations += mail.cancellations;
        stats.child_mailbox_exit_discards += mail.exit_discards;
        stats.child_suspensions += mail.suspensions;
        stats.child_resumes += mail.resumes;
#ifdef EBI_ENABLE_GC
        ebi_rt_view_stats views{};
        if (ebi_rt_v1_view_stats(&views, p.ctx) || views.roots || views.objects ||
            views.active_bytes || views.pins)
            return EBI_RT_TRAP;
        stats.child_view_collections += views.collections;
        stats.child_view_reclaimed_objects += views.reclaimed_objects;
#endif
        return EBI_RT_OK;
    }

    Status invoke(Process& p, ebi_process_entry entry, Status& result) {
        if (p.saved)
            result = ebi_rt_v1_resume(p.output(), p.ctx);
        else if (&p == &root)
            result = entry(p.output(), p.ctx);
        else {
            // An internal child entry has no public process wrapper.
            if (auto status = ebi_rt_v1_process_enter(p.ctx))
                return status;
            try {
                result = p.start(p.output(), p.ctx, p.state.get());
            } catch (...) {
                result = EBI_RESUME_TRAP;
            }
            p.state.reset();
            return ebi_rt_v1_process_leave(p.ctx);
        }
        return EBI_RT_OK;
    }

    Status schedule(ebi_process_entry entry) {
        size_t stalled{};
        if (auto status = enqueue(root))
            return status;
        for (;;) {
            if (!first || !first->queued || !local(*first))
                return EBI_RT_TRAP;
            auto& p = dequeue();
            Status result{};
            current = &p;
            auto call = invoke(p, entry, result);
            current = nullptr;
            if (call)
                return call;
            uint32_t kind{};
            if (auto status = ebi_rt_v1_pending_kind(&kind, p.ctx))
                return status;
            if (result != EBI_RESUME_WAITING) {
                if (kind != EBI_RT_PENDING_NONE)
                    return EBI_RT_TRAP;
                ++stats.turns;
                if (&p == &root) {
                    stats.status = result;
                    return EBI_RT_OK;
                }
                if (auto status = retire(p))
                    return status;
                if (result)
                    ++stats.failed;
                else
                    ++stats.completed;
                children.erase(p.pid);
                stalled = 0;
                continue;
            }

            ebi_rt_mailbox_stats mail{};
            if ((kind != EBI_RT_PENDING_RECEIVE && kind != EBI_RT_PENDING_YIELD) ||
                ebi_rt_v1_mailbox_stats(&mail, p.ctx) || mail.pending != 1 || !mail.suspensions ||
                mail.suspensions - 1 != mail.resumes)
                return EBI_RT_TRAP;
            if (mail.suspensions == p.saved) {
                // The runtime owns the original receive deadline and cursor.
                // Sleep only after a complete pass without a runnable member.
                if (kind != EBI_RT_PENDING_RECEIVE)
                    return EBI_RT_TRAP;
                ++stats.empty_polls;
                if (auto status = enqueue(p))
                    return status;
                if (++stalled == children.size() + 1) {
                    ++stats.idle_rounds;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    stalled = 0;
                }
                continue;
            }
            if (mail.resumes != p.saved)
                return EBI_RT_TRAP;
            stalled = 0;
            ++stats.turns;
            p.saved = mail.suspensions;
            if (&p == &root && p.saved == config.cancel_after) {
                stats.status = EBI_RESUME_WAITING;
                return EBI_RT_OK;
            }
#ifdef EBI_ENABLE_GC
            ebi_rt_view_stats views{};
            if (auto status = ebi_rt_v1_view_stats(&views, p.ctx))
                return status;
            if (views.roots)
                if (auto status = ebi_rt_v1_view_collect(p.ctx))
                    return status;
#endif
            if (kind == EBI_RT_PENDING_YIELD && children.empty())
                std::this_thread::yield();
            if (auto status = enqueue(p))
                return status;
        }
    }

public:
    SystemFiber(uint32_t serial, Context* ctx, const ebi_process_config& limits)
        : generation(serial), config(limits), root((Pid(serial) << 32) | 1, ctx), last(root.pid) {
        stats.fiber = generation;
        stats.peak = 1;
        active = this;
    }

    ~SystemFiber() {
        // Keep the owner installed through cleanup, including setup failures
        // and exceptions escaping a foreign root entry.
        current = first = tail = nullptr;
        children.clear();
        if (!closed)
            ebi::runtime::abortResume(root.ctx);
        active = nullptr;
    }

    Status run(void* out, uint32_t width, ebi_process_entry entry, ebi_process_stats* report) {
        if (auto status = configure(root.ctx))
            return status;
        if (auto status = schedule(entry))
            return status;
        // The root has stopped. Retire even children that never got a first
        // turn. On a driver failure the owning pointers also close all contexts.
        first = tail = nullptr;
        for (auto& [_, p] : children) {
            if (auto status = retire(p))
                return status;
            ++stats.stopped;
        }
        children.clear();
        if (auto status = ebi_rt_v1_context_exit(root.ctx))
            return status;
        closed = true;
        if (!stats.status)
            std::memcpy(out, root.output(), width);
        *report = stats;
        return EBI_RT_OK;
    }

    bool owns(Context* sender) const {
        return current && local(*current) && current->ctx == sender;
    }

    Pid self() const { return current->pid; }

    Status spawn(Pid* out, const void* state, uint64_t bytes, ebi_rt_start_fn start) {
        if (bytes > EBI_PROCESS_MAX_CAPTURE || children.size() + 1 >= config.max_processes ||
            uint32_t(last) == UINT32_MAX)
            return EBI_RT_SYSTEM_LIMIT;
        Capture copy;
        if (bytes) {
            copy =
                std::make_unique_for_overwrite<Slot[]>((bytes + sizeof(Slot) - 1) / sizeof(Slot));
            std::memcpy(copy.get(), state, bytes);
        }
        Context* raw{};
        if (auto status = ebi_rt_v1_context_create(&raw, EBI_RT_ABI_V1, config.quota, config.quota))
            return status;
        Child child(raw);
        uint32_t serial{};
        if (auto status = ebi_rt_v1_process_claim(&serial, raw))
            return status;
        if (auto status = configure(raw))
            return status;
        const auto id = last + 1;
        auto it = children.try_emplace(id, id, std::move(child), start, std::move(copy)).first;
        if (auto status = enqueue(it->second)) {
            children.erase(it);
            return status;
        }
        last = id;
        ++stats.spawned;
        stats.peak = std::max<uint64_t>(stats.peak, children.size() + 1);
        *out = id;
        return EBI_RT_OK;
    }

    Status send(Pid id, const char* atom) {
        if (!uint32_t(id) || !(id >> 32))
            return EBI_RT_BADARG;
        if ((id >> 32) != generation)
            return EBI_RT_NOT_OWNER;
        if (id > last)
            return EBI_RT_BADARG;
        Context* recipient = root.ctx;
        if (id != root.pid) {
            auto it = children.find(id);
            if (it == children.end()) {
                ++stats.discarded;
                return EBI_RT_OK;
            }
            recipient = it->second.ctx;
        }
        if (auto status = ebi_rt_v1_send_atom(recipient, atom))
            return status;
        ++stats.sent;
        return EBI_RT_OK;
    }
};
} // namespace

extern "C" {
int32_t ebi_process_v1_run(void* out, uint32_t width, Context* root, ebi_process_entry start,
                           const ebi_process_config* config, ebi_process_stats* stats) {
    if (!out || !root || !start || !config || !stats || !width || width > sizeof(Slot) ||
        (width & (width - 1)) || !config->max_processes ||
        config->max_processes > EBI_PROCESS_MAX_LIMIT)
        return EBI_RT_BADARG;
    if (active)
        return EBI_RT_NOT_OWNER;
    return checked([&]() -> Status {
        uint32_t serial{};
        if (auto status = ebi_rt_v1_process_claim(&serial, root))
            return status;
        SystemFiber owner(serial, root, *config);
        return owner.run(out, width, start, stats);
    });
}

int32_t ebi_rt_v1_self_pid(Pid* out, Context* sender) {
    if (!out || !sender)
        return EBI_RT_BADARG;
    if (!active || !active->owns(sender))
        return EBI_RT_NOT_OWNER;
    *out = active->self();
    return EBI_RT_OK;
}

int32_t ebi_rt_v1_spawn(Pid* out, Context* sender, const void* state, uint64_t bytes,
                        ebi_rt_start_fn start) {
    if (!out || !sender || (bytes && !state) || !start)
        return EBI_RT_BADARG;
    if (!active || !active->owns(sender))
        return EBI_RT_NOT_OWNER;
    return checked([&] { return active->spawn(out, state, bytes, start); });
}

int32_t ebi_rt_v1_send_pid(Context* sender, Pid pid, const char* atom) {
    if (!sender || !atom)
        return EBI_RT_BADARG;
    if (!active || !active->owns(sender))
        return EBI_RT_NOT_OWNER;
    return active->send(pid, atom);
}
}
