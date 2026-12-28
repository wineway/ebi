// D19. Exercise real generated calls, with an optional second link that
// records every stack operation at the boundary of the runtime library.
#include "../llvm_frames.hpp"
#include "ebi_mailbox.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>

using Context = ebi_rt_context;
using Status = int32_t;
using Byte = uint8_t;
using Word = uint16_t;
extern "C" {
Status ebi_8_recovery_recover_4(Word*, Context*, Byte, Byte, Byte, Byte);
Status ebi_8_recovery_nested_3(Word*, Context*, Byte, Byte, Byte);
Status ebi_8_recovery_masked_3(Byte*, Context*, Byte, Byte, Byte);
Status ebi_8_recovery_parked_4(Word*, Context*, Byte, Byte, Byte, Byte);
Status ebi_8_recovery_layers_4(Word*, Context*, Byte, Byte, Byte, Byte);
Status ebi_8_recovery_chain_4(Word*, Context*, uint32_t, Byte, Byte, Byte);
}

namespace {
constexpr Status ok = 0, badarith = 1, noMatch = 3, limit = 12, waiting = EBI_RESUME_WAITING;
constexpr Byte x = 211, y = 67, unsetByte = 0xa5;
constexpr Word original = x * 256 + y, reversed = y * 256 + x, sum = x + y, unset = 0x5aa5;
const char* current{};
void check(bool condition, std::source_location loc = std::source_location::current()) {
    if (!condition) {
        std::fprintf(stderr, "catch check failed in %s at %s line %u\n", current,
                     loc.function_name(), loc.line());
        std::abort();
    }
}
} // namespace

#ifdef EBI_CATCH_AUDIT
// '+' is a successful push, '!' is a failed reservation. A pop records
// the actual bytes as O (original), R (reversed), ? (unwritten) or - (other).
static std::string events;
extern "C" {
Status __real_ebi_rt_v1_stack_push(void**, Context*, uint64_t, uint64_t, void*);
Status __real_ebi_rt_v1_stack_pop(Context*, void*);
Status __wrap_ebi_rt_v1_stack_push(void** out, Context* ctx, uint64_t size, uint64_t alignment,
                                   void* native) {
    check(size == 2 && alignment == 1);
    Status code = __real_ebi_rt_v1_stack_push(out, ctx, size, alignment, native);
    check(code == EBI_RT_OK || code == EBI_RT_SYSTEM_LIMIT);
    events += code == EBI_RT_OK ? '+' : '!';
    if (code == EBI_RT_OK)
        std::memset(*out, unsetByte, size);
    return code;
}
Status __wrap_ebi_rt_v1_stack_pop(Context* ctx, void* slot) {
    std::array<Byte, 2> bytes;
    std::memcpy(bytes.data(), slot, bytes.size());
    auto fields = bytes[0] * 256 + bytes[1];
    events += fields == original ? 'O' : fields == reversed ? 'R' : fields == 0xa5a5 ? '?' : '-';
    auto code = __real_ebi_rt_v1_stack_pop(ctx, slot);
    check(code == EBI_RT_OK);
    return code;
}
}
#endif

namespace {
struct Trial {
    Context* ctx{};
    Trial(const char* name, uint64_t mode, uint64_t quota) {
        current = name;
#ifdef EBI_CATCH_AUDIT
        events.clear();
#endif
        check(ebi_rt_v1_context_create(&ctx, EBI_RT_ABI_V1, 0, 1 << 20) == EBI_RT_OK);
        ebi_rt_stack_config config{quota, mode, 1 << 20, 1 << 20, 0};
        check(ebi_rt_v1_stack_configure(ctx, &config) == EBI_RT_OK);
    }
    ~Trial() { ebi_rt_v1_context_destroy(ctx); }
    Trial(const Trial&) = delete;
    Trial& operator=(const Trial&) = delete;

    ebi_rt_stack_stats stack() const {
        ebi_rt_stack_stats s{};
        check(ebi_rt_v1_stack_stats(&s, ctx) == EBI_RT_OK);
        check(!s.native_bytes && !s.sync_depth && s.sync_entries == s.sync_leaves);
        check(s.process_pushes == s.process_pops + s.frames && s.native_pushes == s.native_pops);
        check(!s.native_pushes || s.mode == EBI_RT_MODE_NONPREEMPTIVE);
        return s;
    }

    ebi_rt_mailbox_stats mail() const {
        ebi_rt_mailbox_stats m{};
        check(ebi_rt_v1_mailbox_stats(&m, ctx) == EBI_RT_OK);
        check(!m.saved_bytes && m.suspensions == m.pending + m.resumes + m.cancellations);
        return m;
    }

    void send(const char* atom) const { check(ebi_rt_v1_send_atom(ctx, atom) == EBI_RT_OK); }

    Status deliver(const char* atom, Word* out) const {
        const auto frames = parkedFrames(ctx, 1);
        std::thread sender([&] {
            send(atom);
            check(ebi_rt_v1_resume(out, ctx) == EBI_RESUME_NOT_OWNER);
        });
        sender.join();
        const auto m = mail();
        check(*out == unset && m.pending && m.queued == 1 && !m.saved_bytes);
        check(sameFrameStats(frames, frameStats(ctx)));
        return ebi_rt_v1_resume(out, ctx);
    }

    void parked(Status status, unsigned frames, unsigned completed) const {
        check(status == waiting);
        auto m = mail();
        check(m.pending && !m.saved_bytes && m.resumes == completed && m.receives == completed);
        const auto resident = parkedFrames(ctx, 1);
        check(resident.pushes == 1);
        auto s = stack();
        check(s.frames == frames && s.used_bytes == 2 * frames && !s.native_pushes);
        Word untouched = unset;
        check(ebi_rt_v1_resume(&untouched, ctx) == waiting && untouched == unset);
        check(mail().suspensions == m.suspensions && stack().process_pushes == s.process_pushes);
        check(sameFrameStats(resident, frameStats(ctx)));
    }

    void finish(Status status, Word value, Status expected, Word result, std::string_view trace,
                unsigned messages = 0, unsigned waits = 0, unsigned cancelled = 0) const {
        check(status == expected && value == result);
        auto s = stack();
        auto m = mail();
        uint64_t depth = 0, peak = 0, pushes = 0, failures = 0;
        for (auto event : trace) {
            if (event == '+') {
                ++pushes;
                peak = std::max(peak, ++depth);
            } else if (event == '!') {
                ++failures;
            } else {
                check(depth > 0);
                --depth;
            }
        }
        auto f = releasedFrames(ctx, cancelled);
        check(depth == cancelled && s.exit_reclaims == cancelled);
        check(s.process_pushes + s.native_pushes == pushes && s.peak_bytes == 2 * peak);
        check(s.limit_failures == failures && !s.used_bytes && !s.frames);
        check(s.process_allocations == s.process_releases);
        check(!m.pending && !m.saved_bytes && !m.queued && m.sends == messages);
        check(m.receives == messages && m.suspensions == waits && m.cancellations == cancelled);
        ebi_rt_stats resources{};
        check(ebi_rt_v1_stats(&resources, ctx) == EBI_RT_OK && !resources.allocations);
#ifdef EBI_CATCH_AUDIT
        if (events != trace)
            std::cerr << "got " << events << ", expected " << trace << '\n';
        check(events == trace);
#endif
        std::cout << current << ' ' << s.mode << ' ' << status << ' ' << value << ' '
                  << s.process_pushes << ' ' << s.native_pushes << ' ' << s.peak_bytes << ' '
                  << s.limit_failures << ' ' << s.exit_reclaims << ' ' << m.receives << ' '
                  << m.suspensions << ' ' << m.resumes << ' ' << m.cancellations << ' '
                  << f.peak_bytes << ' ' << f.pushes << ' ' << f.pops << ' ' << f.exit_reclaims
                  << '\n';
    }
};

void synchronous(uint64_t mode) {
    auto recover = [&](const char* name, unsigned quota, Byte before, Byte after, Status expected,
                       Word result, std::string_view trace) {
        Trial t(name, mode, quota);
        Word out = unset;
        auto code = ebi_8_recovery_recover_4(&out, t.ctx, x, y, before, after);
        t.finish(code, out, expected, result, trace);
    };
    recover("success", 6, 1, 1, ok, reversed, "+++RRO");
    recover("before_write", 6, 0, 1, ok, sum, "+++?R++OOO");
    recover("after_write", 6, 1, 0, ok, sum, "+++RR++OOO");
    recover("slot_short", 5, 0, 0, ok, original, "++!R+OO");
    recover("retry_exact", 4, 1, 1, ok, original, "++!R+OO");
    recover("retry_short", 3, 1, 1, limit, unset, "+!!O");
    recover("outer_short", 1, 1, 1, limit, unset, "!");

    auto nested = [&](const char* name, Byte a, Byte b, Byte c, Word result) {
        Trial t(name, mode, 2);
        Word out = unset;
        auto code = ebi_8_recovery_nested_3(&out, t.ctx, a, b, c);
        t.finish(code, out, ok, result, "+-");
    };
    nested("nested_success", 4, 3, 1, 21);
    nested("nested_catch", 0, 3, 1, 7);
    nested("handler_throws", 0, 0, 1, 256);
    nested("after_throws", 4, 3, 0, 263);
    nested("after_handler_throws", 0, 3, 0, 259);

    auto masked = [&](const char* name, Byte a, Byte b, Byte c, Status expected, Byte result) {
        Trial t(name, mode, 0);
        Byte out = unsetByte;
        auto code = ebi_8_recovery_masked_3(&out, t.ctx, a, b, c);
        t.finish(code, out, expected, result, "");
    };
    masked("masked_success", 1, 4, 1, ok, 21);
    masked("skip_handler", 1, 0, 1, ok, 72);
    masked("unmatched", 0, 0, 1, noMatch, unsetByte);
    masked("after_replaces_match", 0, 4, 0, ok, 72);

    auto chain = [&](const char* name, unsigned n, Byte d, unsigned quota, Word result,
                     std::string_view trace) {
        Trial t(name, mode, quota);
        Word out = unset;
        auto code = ebi_8_recovery_chain_4(&out, t.ctx, n, x, y, d);
        t.finish(code, out, ok, result, trace);
    };
    chain("once", 1, 1, 4, original, "++OO");
    chain("many", 10000, 1, 4, reversed, "++RO");
    chain("long_success", 100000, 1, 4, reversed, "++RO");
    chain("long_fault", 100000, 0, 4, sum, "++?O");
    chain("long_short", 100000, 0, 3, 74, "+!O");
}

void delivery(uint64_t mode) {
    enum class Path { parked, queued, nested };
    auto run = [&](const char* name, unsigned quota, Byte n, Byte finish, const char* body,
                   const char* handler, Status expected, Word result, std::string_view trace,
                   Path path = Path::parked) {
        Trial t(name, mode, quota);
        bool cancel = expected == EBI_RESUME_CLOSED;
        if (path == Path::queued) {
            t.send(body);
            t.send(handler);
        }
        Word first = unset, second = unset, last = unset;
        auto entry = path == Path::nested ? ebi_8_recovery_layers_4 : ebi_8_recovery_parked_4;
        auto code = entry(&first, t.ctx, x, y, n, finish);
        unsigned messages = (body != nullptr) + (handler != nullptr);
        if (path == Path::queued) {
            t.finish(code, first, expected, result, trace, messages);
            return;
        }
        if (body) {
            t.parked(code, 2, 0);
            check(first == unset);
            code = t.deliver(body, &second);
            check(first == unset);
        }
        if (handler || cancel) {
            t.parked(code, path == Path::nested ? 2 : 1, body != nullptr);
            check(second == unset);
            if (cancel) {
                check(ebi_rt_v1_context_exit(t.ctx) == EBI_RT_OK);
                code = ebi_rt_v1_resume(&last, t.ctx);
            } else {
                code = t.deliver(handler, &last);
            }
            check(first == unset && second == unset);
        } else {
            last = second;
        }
        t.finish(code, last, expected, result, trace, messages, messages + cancel, cancel);
    };
    run("body_success", 6, 1, 1, "build", nullptr, ok, reversed, "+++RRO");
    run("body_after_fails", 6, 1, 0, "build", nullptr, noMatch, unset, "+++RRO");
    run("body_match", 6, 0, 1, "mismatch", nullptr, noMatch, unset, "++RO");
    run("body_divide", 6, 0, 1, "divide", "retry", ok, original, "++RO");
    run("guard_raise", 6, 0, 1, "guarded", "retry", ok, original, "++RO");
    run("guard_queued", 6, 0, 1, "guarded", "retry", ok, original, "++RO", Path::queued);
    run("guard_after", 6, 0, 0, "guarded", "retry", noMatch, unset, "++RO");
    run("guard_short", 6, 0, 1, "checked", nullptr, ok, y, "++RO");
    run("guard_false", 6, 255, 1, "guarded", nullptr, ok, y, "++RO");
    run("guard_true", 6, 1, 1, "guarded", nullptr, ok, x, "++RO");
    run("select_first", 6, 1, 1, "select", nullptr, ok, x, "++RO");
    run("select_second", 6, 2, 1, "select", nullptr, ok, y, "++RO");
    run("select_miss", 6, 3, 1, "select", nullptr, INT32_MIN, unset, "++RO");
    run("select_handle", 6, 0, 1, "select", "matched", ok, original, "++RO");
    run("select_queued", 6, 0, 1, "select", "matched", ok, original, "++RO", Path::queued);
    run("select_after", 6, 0, 0, "select", "matched", noMatch, unset, "++RO");
    run("body_slot_after", 6, 0, 1, "build", "retry", ok, original, "+++RRO");
    run("body_slot_short", 5, 0, 1, "build", "quota", ok, sum, "++!RO");
    run("body_temp_short", 3, 1, 1, nullptr, "quota", ok, sum, "+!O");
    run("handler_fault", 6, 0, 1, "build", "again", badarith, unset, "+++RRO");
    run("handler_after_fails", 6, 0, 0, "build", "retry", noMatch, unset, "+++RRO");
    run("replace_fault", 6, 0, 0, "divide", "again", noMatch, unset, "++RO");
    run("cancel_handler", 6, 0, 1, "build", nullptr, EBI_RESUME_CLOSED, unset, "+++RR");
    run("queued", 6, 0, 1, "build", "retry", ok, original, "+++RRO", Path::queued);
    run("stage_body", 4, 2, 1, "stage", nullptr, ok, 42, "++RO", Path::nested);
    run("stage_inner", 4, 0, 1, "stage", "inner_ok", ok, reversed, "++RO", Path::nested);
    run("stage_fault", 4, 0, 1, "stage", "inner_fault", ok, original, "++R+OO", Path::nested);
    run("stage_after", 4, 0, 0, "stage", "inner_ok", ok, original, "++R+OO", Path::nested);
}
} // namespace

int main() {
    for (auto mode : {EBI_RT_MODE_PREEMPTIVE, EBI_RT_MODE_NONPREEMPTIVE}) {
        synchronous(mode);
        delivery(mode);
    }
}
