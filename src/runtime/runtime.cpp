#include "cells.hpp"
#include "ebi_runtime.h"
#include "initialized.hpp"
#include "mailbox_internal.hpp"
#include "stack_internal.hpp"
#include "tests/ebi_runtime_test.h"
#ifdef EBI_ENABLE_GC
#include "views_internal.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

namespace {
using Handle = ebi_rt_handle;
using Status = int32_t;
using Size = uint64_t;
using ebi::runtime::CellLayout;
using ebi::runtime::InitializedBytes;
enum class Kind : uint32_t { cell = 0, buffer = 1, arena = 2, child = 3 };
enum class Close { explicitFree, drop, freeze, arena, exit, take };
enum class Initial { zeroed, uninitialized, typed };

constexpr Size chunkSize = 64 * 1024;
constexpr auto lastSerial = UINT32_MAX >> 2;
std::atomic<uint64_t> nextOwner{1};

Kind kind(Handle h) {
    return static_cast<Kind>(h & 3);
}

// One physical allocation of payload storage per independent object.
// A retired entry can lose its quota charge while an operation still pins it.
struct Storage {
    ebi_rt_stats& counters;
    const Size capacity;
    // The payload may be written. Its backing allocation cannot be rebound.
    const std::unique_ptr<uint8_t[]> bytes;
#ifdef EBI_RT_TESTING
    const Size allocation = counters.allocations + 1;
#endif
    std::unique_ptr<const CellLayout> cell;

    Storage(ebi_rt_stats& stats, Size n) : counters(stats), capacity(n), bytes(new uint8_t[n]) {
        counters.active_bytes += capacity;
        ++counters.active_blocks;
        ++counters.allocations;
    }
    ~Storage() {
        counters.active_bytes -= capacity;
        --counters.active_blocks;
        ++counters.releases;
    }
};

struct Entry {
    const std::shared_ptr<Storage> block;
    const Size offset, length;
    Handle parent{}, previous{};
    Size cursor{};
    // Keep coverage pinned alongside the backing bytes during unlocked
    // transfers. Retirement cannot lend these facts to another handle.
    std::shared_ptr<InitializedBytes> initialized{};

    bool fits(Size start, Size n) const { return start <= length && n <= length - start; }
    Status checkRange(Size start, Size n) const {
        if (!fits(start, n))
            return EBI_RT_BOUNDS;
        if (initialized && !initialized->covers(start, n))
            return EBI_RT_BADARG;
        return EBI_RT_OK;
    }
    void commit(Size start, Size n) const {
        if (initialized)
            initialized->commit(start, n);
    }
    uint8_t* at(Size start) const { return block->bytes.get() + offset + start; }
};
} // namespace

struct ebi_rt_context {
    // The owner executes one data operation at a time. Exit/free can retire
    // handles while an operation holds a private pin, outside the table lock.
    std::mutex operation;
    std::mutex table;
    ebi::runtime::DataStack stack;
#ifdef EBI_ENABLE_GC
    ebi::runtime::ViewsSlot views;
#endif
    ebi::runtime::Mailbox mailbox;
    ebi_rt_stats stats{};
    ebi_rt_cell_stats cells{};
    std::map<Handle, Entry> live;
    uint32_t issued[4]{};
    uint32_t owner{};
    Size limit{};
    bool exited{};
    bool transferring{};

    bool idle() const {
#ifdef EBI_ENABLE_GC
        // A callback retains a pin even while the view heap is unlocked.
        if (views.active.use_count() > 1)
            return false;
#endif
        return !transferring;
    }
#ifdef EBI_RT_TESTING
    uint32_t faultPoint{}, hookPoint{};
    Status failure{};
    ebi_rt_test_hook hook{};
    void* user{};
#endif

    // Publication freezes process state even in the short interval before
    // the generated entry returns to process_leave.
    bool parked() const { return mailbox.pending(); }

    Status fault(uint32_t point) {
#ifdef EBI_RT_TESTING
        if (faultPoint == point) {
            faultPoint = 0;
            return failure;
        }
#else
        (void)point;
#endif
        return EBI_RT_OK;
    }

    // Arguments are process-private capabilities. A missing serial at or
    // below the high-water mark denotes a closed handle, without tombstones.
    Status validate(Handle h, Kind expected = Kind::buffer) const {
        if (stack.otherWorker() || parked())
            return EBI_RT_NOT_OWNER;
        const auto id = h >> 32;
        const auto serial = static_cast<uint32_t>(h) >> 2;
        const auto tag = static_cast<unsigned>(h & 3);
        if (!id || id >= nextOwner.load() || !serial ||
            (kind(h) != expected && !(expected == Kind::buffer && kind(h) == Kind::child)))
            return EBI_RT_BADARG;
        if (id != owner)
            return EBI_RT_NOT_OWNER;
        if (serial > issued[tag])
            return EBI_RT_BADARG;
        return live.contains(h) ? EBI_RT_OK : EBI_RT_CLOSED;
    }

    Status publish(Handle* out, Kind type, Entry record, Initial initial) {
        if (initial == Initial::uninitialized && record.length) {
            if (auto error = fault(EBI_RT_TEST_INIT_BITS))
                return error;
            record.initialized = std::make_shared<InitializedBytes>(record.length);
        }
        if (auto error = fault(EBI_RT_TEST_PUBLISH))
            return error;
        auto& last = issued[static_cast<unsigned>(type)];
        // Exhaustion must never wrap a stale handle onto a new resource.
        if (last == lastSerial)
            return EBI_RT_SYSTEM_LIMIT;
        const Handle handle = (Handle(owner) << 32) | (Handle(last + 1) << 2) | unsigned(type);
        if (!live.emplace(handle, std::move(record)).second)
            return EBI_RT_TRAP;
        ++last;
        *out = handle;
        return EBI_RT_OK;
    }

    void retire(Handle root, Close reason) {
        auto it = live.find(root);
        auto child = it->second.previous;
        while (child) {
            auto current = live.find(child);
            child = current->second.previous;
            live.erase(current);
        }
        stats.charged_bytes -= it->second.length;
        live.erase(it);
        bool typed = kind(root) == Kind::cell;
        switch (reason) {
        case Close::take:
            ++cells.takes;
            break;
        case Close::explicitFree:
            if (typed)
                ++cells.frees;
            ++stats.explicit_frees;
            break;
        case Close::drop:
            if (typed)
                ++cells.drops;
            ++stats.implicit_drops;
            break;
        case Close::freeze:
            ++stats.freezes;
            break;
        case Close::arena:
            ++stats.arena_closes;
            break;
        case Close::exit:
            if (typed)
                ++cells.exit_reclaims;
            ++stats.exit_reclaims;
            break;
        }
    }
};

namespace {
using Context = ebi_rt_context;
using Lock = std::unique_lock<std::mutex>;

// All C entries contain C++ exceptions. Allocation failure before publication
// leaves the serial, quota and arena cursor unchanged.
template <typename F>
Status invoke(Context* ctx, F&& body) noexcept {
    if (!ctx)
        return EBI_RT_BADARG;
    try {
        return body();
    } catch (const std::bad_alloc&) {
        return EBI_RT_ENOMEM;
    } catch (...) {
        return EBI_RT_TRAP;
    }
}

// Storage pins are acquired under the table lock by the caller and released
// after the lock is reacquired. The owner lock prevents overlapping mutation.
void transfer(Context& ctx, Lock& table, uint32_t point, uint8_t* dst, const uint8_t* src, Size n) {
#ifdef EBI_RT_TESTING
    ebi_rt_test_hook hook = nullptr;
    void* user = nullptr;
    if (ctx.hookPoint == point) {
        ctx.hookPoint = 0;
        hook = ctx.hook;
        user = ctx.user;
    }
#else
    (void)point;
#endif
    ctx.transferring = true;
    table.unlock();
#ifdef EBI_RT_TESTING
    if (hook) {
        try {
            hook(user);
        } catch (...) {
            table.lock();
            ctx.transferring = false;
            throw;
        }
    }
#endif
    // A raw source of stack_write may be a subrange of the same slot.
    // Preserve memmove semantics across chunk boundaries as well.
    const auto from = reinterpret_cast<uintptr_t>(src);
    const auto to = reinterpret_cast<uintptr_t>(dst);
    const bool reverse = src && to > from && to - from < n;
    Size chunks = 0;
    for (Size done = 0; done < n;) {
        const Size count = std::min(chunkSize, n - done);
        const Size at = reverse ? n - done - count : done;
        if (src)
            std::memmove(dst + at, src + at, count);
        else
            std::memset(dst + done, 0, count);
        ++chunks;
        done += count;
        if (done < n)
            std::this_thread::yield();
    }
    table.lock();
    ctx.transferring = false;
    ctx.stats.chunks += chunks;
    (src ? ctx.stats.copied_bytes : ctx.stats.zeroed_bytes) += n;
}

// Low-level calls can also be made without a surrounding compiled entry.
// Pin their process slots across a chunked transfer and asynchronous exit.
template <typename F>
Status stackOperation(Context* ctx, F&& body) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->parked() || ctx->stack.otherWorker())
            return EBI_RT_NOT_OWNER;
        if (ctx->stack.protectedStack())
            return body(table);
        if (ctx->stack.foreign() || !ctx->idle())
            return EBI_RT_NOT_OWNER;
        // A real stack slot already establishes process ownership. An
        // invalid raw byte request cannot consume a fresh context's claim.
        if (!ctx->stack.isAssigned())
            return EBI_RT_BADARG;
        if (auto error = ctx->stack.processEnter())
            return error;
        struct Release {
            Context* owner;
            ~Release() {
                owner->stack.processLeave();
                if (owner->exited)
                    owner->stack.exit();
            }
        } release{ctx};
        return body(table);
    });
}

Status create(Handle* out, Context* ctx, Size size, Kind type, Initial initial) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (!out)
            return EBI_RT_BADARG;
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->stack.otherWorker() || ctx->parked())
            return EBI_RT_NOT_OWNER;
        if (size > ctx->limit || size > std::numeric_limits<std::ptrdiff_t>::max())
            return EBI_RT_SYSTEM_LIMIT;
        if (size > ctx->stats.quota - ctx->stats.charged_bytes)
            return EBI_RT_ENOMEM;
        if (auto error = ctx->fault(EBI_RT_TEST_ALLOC))
            return error;
        auto block = std::make_shared<Storage>(ctx->stats, size);
        if (initial == Initial::zeroed)
            transfer(*ctx, table, EBI_RT_TEST_ALLOC, block->bytes.get(), nullptr, size);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (size > ctx->stats.quota - ctx->stats.charged_bytes)
            return EBI_RT_ENOMEM;
        if (auto error = ctx->publish(out, type, {block, 0, size}, initial))
            return error;
        ctx->stats.charged_bytes += size;
        return EBI_RT_OK;
    });
}

Status createChild(Handle* out, Context* ctx, Handle arena, Size n, Initial initial) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (auto error = ctx->validate(arena, Kind::arena))
            return error;
        if (!out)
            return EBI_RT_BADARG;
        auto& root = ctx->live.at(arena);
        if (n > root.length - root.cursor)
            return EBI_RT_ENOMEM;
        if (auto error = ctx->fault(EBI_RT_TEST_ARENA_ALLOC))
            return error;
        // The arena was zeroed once on open. Even though each range is
        // fresh, only a zeroed request is allowed to rely on those bytes.
        Entry child{root.block, root.cursor, n, arena, root.previous};
        if (auto error = ctx->publish(out, Kind::child, std::move(child), initial))
            return error;
        root.previous = *out;
        root.cursor += n;
        return EBI_RT_OK;
    });
}

Status closeHandle(Context* ctx, Handle h, Close reason) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        auto expected = reason == Close::arena ? Kind::arena : Kind::buffer;
        if (reason == Close::drop && kind(h) == Kind::cell)
            expected = Kind::cell;
        if (auto error = ctx->validate(h, expected))
            return reason == Close::drop && error == EBI_RT_CLOSED ? EBI_RT_OK : error;
        if (kind(h) == Kind::child)
            return EBI_RT_BADARG;
        ctx->retire(h, reason);
        return EBI_RT_OK;
    });
}

enum class CellOp { load, store, take, free };

Status accessCell(Context* ctx, Handle h, const ebi_rt_cell_type* type, CellOp op,
                  void* out = nullptr, const void* value = nullptr) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (auto error = ctx->validate(h, Kind::cell))
            return error;
        if (!type)
            return EBI_RT_BADARG;
        if (type->version != EBI_RT_CELL_ABI)
            return EBI_RT_ABI_MISMATCH;
        auto block = ctx->live.at(h).block;
        auto& layout = *block->cell;
        if (type->size != block->capacity || !layout.matches(*type))
            return EBI_RT_BADARG;
        if (op == CellOp::free) {
            ctx->retire(h, Close::explicitFree);
        } else if (op == CellOp::store) {
            if (!layout.fits(value))
                return EBI_RT_BADARG;
            if (auto error = ctx->fault(EBI_RT_TEST_CELL_STORE))
                return error;
            ctx->stats.copied_bytes += layout.copy(block->bytes.get(), value);
            ++ctx->cells.stores;
        } else {
            if (!out && type->size)
                return EBI_RT_BADARG;
            // Keep the storage pinned past the point of ownership transfer.
            bool take = op == CellOp::take;
            if (take)
                ctx->retire(h, Close::take);
            if (auto error = ctx->fault(take ? EBI_RT_TEST_CELL_TAKE : EBI_RT_TEST_CELL_LOAD))
                return error;
            ctx->stats.copied_bytes += layout.copy(out, block->bytes.get());
            if (!take)
                ++ctx->cells.loads;
        }
        return EBI_RT_OK;
    });
}

// These inspections neither transfer ownership nor expose a payload address.
// Keep both locks through the check and any scalar access.
template <class F>
Status inspectBuffer(Context* ctx, Handle h, F inspect) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (auto error = ctx->validate(h))
            return error;
        return inspect(ctx->live.at(h));
    });
}

Status snapshot(ebi_rt_binary* out, Context* ctx, Handle h, Size offset, Size n, bool freeze) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (auto error = ctx->validate(h))
            return error;
        if (!out || (freeze && kind(h) == Kind::child))
            return EBI_RT_BADARG;
        auto entry = ctx->live.at(h);
        if (freeze) {
            n = entry.length;
            ctx->retire(h, Close::freeze);
        }
        if (auto error = entry.checkRange(offset, n))
            return error;
        const auto point = freeze ? EBI_RT_TEST_FREEZE : EBI_RT_TEST_READ;
        if (auto error = ctx->fault(point))
            return freeze ? EBI_RT_TRAP : error;
        std::unique_ptr<uint8_t[]> data(n ? new (std::nothrow) uint8_t[n] : nullptr);
        if (n && !data)
            return freeze ? EBI_RT_TRAP : EBI_RT_ENOMEM;
        transfer(*ctx, table, point, data.get(), entry.at(offset), n);
        *out = {data.release(), n};
        ++ctx->stats.snapshots;
        return EBI_RT_OK;
    });
}
} // namespace

namespace ebi::runtime {
int32_t leaveProcess(ebi_rt_context* ctx, int32_t* result) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!ctx->idle())
            return EBI_RT_NOT_OWNER;
        if (ctx->mailbox.aborted && ctx->stack.inProcess() && !ctx->stack.otherWorker()) {
            ctx->stack.abortResume();
            return EBI_RT_OK;
        }
        if (result) {
            // A leaf resumption needs no separate locked transition to
            // finish an empty caller chain. Validate publication here.
            const bool waiting = *result == EBI_RESUME_WAITING;
            if (ctx->exited && waiting)
                *result = EBI_RESUME_CLOSED;
            else if (ctx->parked() != waiting)
                return EBI_RT_TRAP;
        }
        if (!ctx->exited && !ctx->parked() && !ctx->stack.foreign() &&
            ctx->stack.frameCursor()->frame)
            return EBI_RT_BADARG;
        const auto status = ctx->stack.processLeave();
        if (ctx->exited && !status)
            ctx->stack.exit();
        return status;
    });
}

void abortResume(ebi_rt_context* ctx) noexcept {
    ebi_rt_v1_context_exit(ctx);
    invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        ctx->stack.abortResume();
        return EBI_RT_OK;
    });
}

void abortInvoke(ebi_rt_context* ctx) noexcept {
    // Other generated frames may still use their stack slots as this
    // synchronous call returns. Delay forced unwinding until process_leave.
    ebi_rt_v1_context_exit(ctx);
    invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        ctx->mailbox.aborted = true;
        return EBI_RT_OK;
    });
}

int32_t accessMailbox(ebi_rt_context* ctx, MailboxOperation operation, MailboxAction action,
                      void* data, const void* slot, const void* frame, uint64_t frameBytes,
                      const Mailbox::Parent* parent) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited && operation != MailboxOperation::stats)
            return EBI_RT_CLOSED;
        if (operation == MailboxOperation::suspend || operation == MailboxOperation::invoke) {
            if (!ctx->stack.inProcess() || ctx->stack.otherWorker())
                return EBI_RT_NOT_OWNER;
            if (ctx->stack.stats().sync_depth || !ctx->idle())
                return EBI_RT_BADARG;
            // An exiting callback can retire the whole stack. Never read a
            // trailer until the context and execution interval are checked.
            if (parent) {
                slot = parent->slot;
                if (!ctx->mailbox.pending()) {
                    frame = parent->frame();
                    frameBytes = parent->frameBytes;
                    const auto* destination = parent->next ? parent->next->slot : nullptr;
                    if (destination && ctx->stack.check(destination, 0, 0) != EBI_RT_OK)
                        return EBI_RT_BADARG;
                }
            }
            if (slot && ctx->stack.check(slot, 0, 0) != EBI_RT_OK)
                return EBI_RT_BADARG;
            if ((frame || frameBytes) && !ctx->stack.currentFrame(frame, frameBytes))
                return EBI_RT_BADARG;
        }
        if (operation != MailboxOperation::resume)
            return action(ctx->mailbox, data);
        if (ctx->stack.foreign() || !ctx->idle())
            return EBI_RT_NOT_OWNER;
        if (!ctx->stack.isAssigned())
            return EBI_RT_BADARG;
        if (const auto& wait = ctx->mailbox.saved) {
            if (wait->frame && !ctx->stack.currentFrame(wait->frame, wait->frameBytes))
                return EBI_RT_BADARG;
            const auto* caller = wait->parents.first;
            if (caller && caller->slot && ctx->stack.check(caller->slot, 0, 0) != EBI_RT_OK)
                return EBI_RT_BADARG;
        }
        if (auto error = ctx->stack.processEnter())
            return error;
        // The successful resume action removes a continuation atomically.
        // Only that case transfers the worker to the unlocked callback.
        try {
            const auto status = action(ctx->mailbox, data);
            if (status)
                ctx->stack.processLeave();
            return status;
        } catch (...) {
            ctx->stack.processLeave();
            throw;
        }
    });
}

#ifdef EBI_ENABLE_GC
int32_t accessViews(ebi_rt_context* ctx, ViewAccess access, const std::shared_ptr<Views>& initial,
                    std::shared_ptr<Views>& out, uint32_t& owner, uint64_t& limit) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->stack.otherWorker())
            return EBI_RT_NOT_OWNER;
        // A retained frame may contain any registered root. Keep the
        // set stable from publication until the worker takes it back.
        if (ctx->mailbox.pending() && (access == ViewAccess::Use || access == ViewAccess::Create))
            return EBI_RT_NOT_OWNER;
        if (!ctx->exited && !ctx->views.active)
            ctx->views.active = initial;
        out = ctx->views.active;
        owner = ctx->owner;
        limit = ctx->limit;
        return ctx->exited ? EBI_RT_CLOSED : EBI_RT_OK;
    });
}
#endif
} // namespace ebi::runtime

extern "C" {
uint32_t ebi_rt_abi_version() {
    return EBI_RT_ABI_V1;
}

#ifdef EBI_ENABLE_GC
Status ebi_rt_v1_view_stats(ebi_rt_view_stats* out, Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        if (!out)
            return EBI_RT_BADARG;
        Lock table(ctx->table);
        ebi::runtime::inspectViews(*out, ctx->views);
        return EBI_RT_OK;
    });
}
#endif

Status ebi_rt_v1_context_create(Context** out, uint32_t version, Size quota, Size limit) {
    if (version != EBI_RT_ABI_V1)
        return EBI_RT_ABI_MISMATCH;
    if (!out)
        return EBI_RT_BADARG;
    auto ctx = std::unique_ptr<Context>(new (std::nothrow) Context);
    if (!ctx)
        return EBI_RT_ENOMEM;
    if (!ctx->stack.hasCreator())
        return EBI_RT_SYSTEM_LIMIT;
    auto owner = nextOwner.load();
    do {
        if (owner > UINT32_MAX)
            return EBI_RT_SYSTEM_LIMIT;
    } while (!nextOwner.compare_exchange_weak(owner, owner + 1));
    ctx->owner = static_cast<uint32_t>(owner);
    ctx->limit = limit;
    ctx->stats.quota = quota;
    *out = ctx.release();
    return EBI_RT_OK;
}

Status ebi_rt_v1_stats(ebi_rt_stats* out, Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!out)
            return EBI_RT_BADARG;
        *out = ctx->stats;
        out->live_handles = ctx->live.size();
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_set_quota(Context* ctx, Size quota) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->stack.otherWorker())
            return EBI_RT_NOT_OWNER;
        if (quota < ctx->stats.charged_bytes)
            return EBI_RT_BADARG;
        ctx->stats.quota = quota;
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_context_exit(Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->stack.foreign() || ctx->stack.otherWorker())
            return EBI_RT_NOT_OWNER;
        ctx->exited = true;
        ctx->mailbox.exit();
        ctx->stack.exit();
#ifdef EBI_ENABLE_GC
        ebi::runtime::exitViews(ctx->views);
#endif
        while (!ctx->live.empty()) {
            const auto& [id, record] = *ctx->live.begin();
            ctx->retire(record.parent ? record.parent : id, Close::exit);
        }
        return EBI_RT_OK;
    });
}

void ebi_rt_v1_context_destroy(Context* ctx) {
    if (ebi_rt_v1_context_exit(ctx) == EBI_RT_OK)
        delete ctx;
}

Status ebi_rt_v1_stack_stats(ebi_rt_stack_stats* out, Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!out)
            return EBI_RT_BADARG;
        *out = ctx->stack.stats();
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_frame_stats(ebi_rt_frame_stats* out, Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!out)
            return EBI_RT_BADARG;
        // While running, generated code is the only writer and does not
        // acquire the table lock on each push or pop.
        if (ctx->stack.inProcess() && ctx->stack.foreign())
            return EBI_RT_NOT_OWNER;
        *out = ctx->stack.frameCursor()->stats;
        return EBI_RT_OK;
    });
}

ebi_rt_frame_cursor* ebi_rt_v1_frame_cursor(Context* ctx) {
    // The immutable owner is checked first. Only that owner can change
    // the interval, publish a wait, retire the process or use the cursor.
    if (!ctx || ctx->stack.foreign() || !ctx->stack.inProcess() || ctx->exited ||
        ctx->mailbox.pending() || ctx->stack.stats().sync_depth || !ctx->idle())
        return nullptr;
    return ctx->stack.frameCursor();
}

Status ebi_rt_v1_frame_grow(Context* ctx, Size bytes) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (!ebi_rt_v1_frame_cursor(ctx))
            return EBI_RT_NOT_OWNER;
        return ctx->stack.grow(bytes, ctx->fault(EBI_RT_TEST_FRAME_GROW));
    });
}

Status ebi_rt_v1_frame_shrink(Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (!ebi_rt_v1_frame_cursor(ctx))
            return EBI_RT_NOT_OWNER;
        return ctx->stack.shrink();
    });
}

Status ebi_rt_v1_stack_configure(Context* ctx, const ebi_rt_stack_config* config) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!config)
            return EBI_RT_BADARG;
        return ctx->exited ? EBI_RT_CLOSED : ctx->stack.configure(*config);
    });
}

Status ebi_rt_v1_process_claim(uint32_t* serial, Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!serial)
            return EBI_RT_BADARG;
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (!ctx->idle() || !ctx->stack.claim())
            return EBI_RT_NOT_OWNER;
        *serial = ctx->owner;
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_process_enter(Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->stack.foreign())
            return EBI_RT_NOT_OWNER;
        if (ctx->parked() && !ctx->stack.inProcess())
            return EBI_RT_WAITING;
        return ctx->idle() ? ctx->stack.processEnter() : EBI_RT_NOT_OWNER;
    });
}

Status ebi_rt_v1_process_leave(Context* ctx) {
    return ebi::runtime::leaveProcess(ctx, nullptr);
}

Status ebi_rt_v1_sync_enter(Context* ctx, Size nativeBytes, Size work) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->stack.foreign())
            return EBI_RT_NOT_OWNER;
        // A live caller frame survives the synchronous callee. Registration
        // and cursor mutation remain forbidden until the grant ends.
        return ctx->stack.enter(nativeBytes, work, ctx->idle() && !ctx->mailbox.pending(),
                                ctx->fault(EBI_RT_TEST_SYNC_ENTER));
    });
}

Status ebi_rt_v1_sync_leave(Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited && !ctx->stack.stats().sync_depth)
            return EBI_RT_CLOSED;
        if (!ctx->idle())
            return EBI_RT_NOT_OWNER;
        const auto status = ctx->stack.leave();
        if (ctx->exited && !status)
            ctx->stack.exit();
        return status;
    });
}

Status ebi_rt_v1_stack_push(void** out, Context* ctx, Size size, Size alignment, void* nativeSlot) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->stack.foreign() || ctx->parked() || (!ctx->stack.isAssigned() && !ctx->idle()))
            return EBI_RT_NOT_OWNER;
        return ctx->stack.push(out, size, alignment, nativeSlot,
                               ctx->fault(EBI_RT_TEST_STACK_PUSH));
    });
}

Status ebi_rt_v1_stack_pop(Context* ctx, void* slot) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (ctx->exited && !ctx->stack.protectedStack())
            return EBI_RT_CLOSED;
        if (ctx->parked() || ctx->transferring)
            return EBI_RT_NOT_OWNER;
        return ctx->stack.pop(slot);
    });
}

Status ebi_rt_v1_stack_read(ebi_rt_binary* out, Context* ctx, const void* slot, Size offset,
                            Size n) {
    return stackOperation(ctx, [&](Lock& table) -> Status {
        if (!out)
            return EBI_RT_BADARG;
        if (auto error = ctx->stack.check(slot, offset, n))
            return error;
        if (auto error = ctx->fault(EBI_RT_TEST_READ))
            return error;
        auto data = std::unique_ptr<uint8_t[]>(n ? new uint8_t[n] : nullptr);
        transfer(*ctx, table, EBI_RT_TEST_READ, data.get(),
                 static_cast<const uint8_t*>(slot) + offset, n);
        *out = {data.release(), n};
        ++ctx->stats.snapshots;
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_stack_write(Context* ctx, void* slot, Size offset, const uint8_t* data, Size n) {
    return stackOperation(ctx, [&](Lock& table) -> Status {
        if (n && !data)
            return EBI_RT_BADARG;
        if (auto error = ctx->stack.check(slot, offset, n))
            return error;
        if (auto error = ctx->fault(EBI_RT_TEST_WRITE))
            return error;
        transfer(*ctx, table, EBI_RT_TEST_WRITE, static_cast<uint8_t*>(slot) + offset, data, n);
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_stack_copy(Context* ctx, const void* src, Size so, void* dst, Size target,
                            Size n) {
    return stackOperation(ctx, [&](Lock& table) -> Status {
        const auto from = ctx->stack.check(src, so, n);
        const auto to = ctx->stack.check(dst, target, n);
        if (src == dst || from == EBI_RT_BADARG || to == EBI_RT_BADARG)
            return EBI_RT_BADARG;
        if (from || to)
            return from ? from : to;
        if (auto error = ctx->fault(EBI_RT_TEST_COPY))
            return error;
        transfer(*ctx, table, EBI_RT_TEST_COPY, static_cast<uint8_t*>(dst) + target,
                 static_cast<const uint8_t*>(src) + so, n);
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_cell_stats(ebi_rt_cell_stats* out, Context* ctx) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!out)
            return EBI_RT_BADARG;
        *out = ctx->cells;
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_cell_alloc(Handle* out, Context* ctx, const ebi_rt_cell_type* type,
                            const void* value) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (!out || !type)
            return EBI_RT_BADARG;
        if (ctx->exited)
            return EBI_RT_CLOSED;
        if (ctx->stack.otherWorker() || ctx->parked())
            return EBI_RT_NOT_OWNER;
        if (type->version != EBI_RT_CELL_ABI)
            return EBI_RT_ABI_MISMATCH;
        // Establish both quota bounds before allocating metadata or
        // traversing an array. No charge is visible before publication.
        Size size = type->size;
        if (size > ctx->limit)
            return EBI_RT_SYSTEM_LIMIT;
        if (size > ctx->stats.quota - ctx->stats.charged_bytes)
            return EBI_RT_ENOMEM;
        auto layout = std::make_unique<CellLayout>();
        if (!layout->initialize(*type) || !layout->fits(value))
            return EBI_RT_BADARG;
        if (auto error = ctx->fault(EBI_RT_TEST_ALLOC))
            return error;
        auto block = std::make_shared<Storage>(ctx->stats, size);
        block->cell = std::move(layout);
        if (auto error = ctx->fault(EBI_RT_TEST_CELL_INIT))
            return error;
        ctx->stats.copied_bytes += block->cell->copy(block->bytes.get(), value);
        if (auto error = ctx->publish(out, Kind::cell, {block, 0, size}, Initial::typed))
            return error;
        ctx->stats.charged_bytes += size;
        ++ctx->cells.allocations;
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_cell_load(void* out, Context* ctx, Handle h, const ebi_rt_cell_type* type) {
    return accessCell(ctx, h, type, CellOp::load, out);
}

Status ebi_rt_v1_cell_store(Context* ctx, Handle h, const ebi_rt_cell_type* type,
                            const void* value) {
    return accessCell(ctx, h, type, CellOp::store, nullptr, value);
}

Status ebi_rt_v1_cell_take(void* out, Context* ctx, Handle h, const ebi_rt_cell_type* type) {
    return accessCell(ctx, h, type, CellOp::take, out);
}

Status ebi_rt_v1_cell_free(Context* ctx, Handle h, const ebi_rt_cell_type* type) {
    return accessCell(ctx, h, type, CellOp::free);
}

Status ebi_rt_v1_alloc(Handle* out, Context* ctx, Size n) {
    return create(out, ctx, n, Kind::buffer, Initial::zeroed);
}

Status ebi_rt_v1_alloc_uninit(Handle* out, Context* ctx, Size n) {
    return create(out, ctx, n, Kind::buffer, Initial::uninitialized);
}

Status ebi_rt_v1_arena_open(Handle* out, Context* ctx, Size capacity) {
    return create(out, ctx, capacity, Kind::arena, Initial::zeroed);
}

Status ebi_rt_v1_arena_alloc(Handle* out, Context* ctx, Handle arena, Size n) {
    return createChild(out, ctx, arena, n, Initial::zeroed);
}

Status ebi_rt_v1_arena_alloc_uninit(Handle* out, Context* ctx, Handle arena, Size n) {
    return createChild(out, ctx, arena, n, Initial::uninitialized);
}

Status ebi_rt_v1_require_initialized(Context* ctx, Handle h) {
    return inspectBuffer(ctx, h,
                         [](const Entry& entry) { return entry.checkRange(0, entry.length); });
}

Status ebi_rt_v1_check_range(Context* ctx, Handle h, Size offset, Size n) {
    return inspectBuffer(ctx, h, [&](const Entry& entry) { return entry.checkRange(offset, n); });
}

Status ebi_rt_v1_load_u8(uint8_t* out, Context* ctx, Handle h, Size offset) {
    return inspectBuffer(ctx, h, [&](const Entry& entry) -> Status {
        if (!out)
            return EBI_RT_BADARG;
        if (auto error = entry.checkRange(offset, 1))
            return error;
        if (auto error = ctx->fault(EBI_RT_TEST_READ))
            return error;
        *out = *entry.at(offset);
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_read(ebi_rt_binary* out, Context* ctx, Handle h, Size offset, Size n) {
    return snapshot(out, ctx, h, offset, n, false);
}

Status ebi_rt_v1_write(Context* ctx, Handle h, Size offset, const uint8_t* bytes, Size n) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        if (auto error = ctx->validate(h))
            return error;
        if (n && !bytes)
            return EBI_RT_BADARG;
        auto entry = ctx->live.at(h);
        if (!entry.fits(offset, n))
            return EBI_RT_BOUNDS;
        if (auto error = ctx->fault(EBI_RT_TEST_WRITE))
            return error;
        transfer(*ctx, table, EBI_RT_TEST_WRITE, entry.at(offset), bytes, n);
        entry.commit(offset, n);
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_copy(Context* ctx, Handle src, Size so, Handle dst, Size target, Size n) {
    return invoke(ctx, [&]() -> Status {
        Lock operation(ctx->operation);
        Lock table(ctx->table);
        // Validate both operands at each level of the error priority order.
        const auto from = ctx->validate(src);
        const auto to = ctx->validate(dst);
        for (auto code : {EBI_RT_BADARG, EBI_RT_NOT_OWNER, EBI_RT_CLOSED})
            if (from == code || to == code)
                return code;
        if (src == dst)
            return EBI_RT_BADARG;
        auto a = ctx->live.at(src);
        auto b = ctx->live.at(dst);
        if (!b.fits(target, n))
            return EBI_RT_BOUNDS;
        if (auto error = a.checkRange(so, n))
            return error;
        if (auto error = ctx->fault(EBI_RT_TEST_COPY))
            return error;
        // Distinct children of one arena occupy disjoint cursor intervals.
        transfer(*ctx, table, EBI_RT_TEST_COPY, b.at(target), a.at(so), n);
        b.commit(target, n);
        return EBI_RT_OK;
    });
}

Status ebi_rt_v1_free(Context* ctx, Handle h) {
    return closeHandle(ctx, h, Close::explicitFree);
}
Status ebi_rt_v1_drop(Context* ctx, Handle h) {
    return closeHandle(ctx, h, Close::drop);
}
Status ebi_rt_v1_arena_close(Context* ctx, Handle h) {
    return closeHandle(ctx, h, Close::arena);
}

Status ebi_rt_v1_freeze(ebi_rt_binary* out, Context* ctx, Handle h) {
    return snapshot(out, ctx, h, 0, 0, true);
}

void ebi_rt_v1_release_binary(ebi_rt_binary* result) {
    if (result) {
        delete[] result->data;
        *result = {};
    }
}

#ifdef EBI_RT_TESTING
Status ebi_rt_test_storage(Size* allocation, Context* ctx, Handle h) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!allocation)
            return EBI_RT_BADARG;
        if (auto error = ctx->validate(h, kind(h) == Kind::cell ? Kind::cell : Kind::buffer))
            return error;
        *allocation = ctx->live.at(h).block->allocation;
        return EBI_RT_OK;
    });
}

Status ebi_rt_test_fail_next(Context* ctx, uint32_t point, Status status) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (point < EBI_RT_TEST_ALLOC || point > EBI_RT_TEST_FRAME_GROW || status < EBI_RT_ENOMEM ||
            status > EBI_RT_TRAP)
            return EBI_RT_BADARG;
        ctx->faultPoint = point;
        ctx->failure = status;
        return EBI_RT_OK;
    });
}

Status ebi_rt_test_before_bytes(Context* ctx, uint32_t point, ebi_rt_test_hook hook, void* user) {
    return invoke(ctx, [&]() -> Status {
        Lock table(ctx->table);
        if (!hook || point < EBI_RT_TEST_ALLOC || point > EBI_RT_TEST_FREEZE)
            return EBI_RT_BADARG;
        ctx->hookPoint = point;
        ctx->hook = hook;
        ctx->user = user;
        return EBI_RT_OK;
    });
}
#endif
} // extern "C"
