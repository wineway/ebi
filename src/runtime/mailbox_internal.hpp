#pragma once

#include "ebi_mailbox.h"

#include <chrono>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ebi::runtime {
struct Mailbox {
    using Clock = std::chrono::steady_clock;
    struct Message {
        std::string atom;
        Clock::time_point arrival;
    };
    struct alignas(16) Chunk {
        unsigned char data[16];
    };
    struct Parent {
        Parent* next;
        const void* state;
        uint64_t frameBytes;
        ebi_rt_complete_fn complete;
        void* slot;
        const void* outer;
        Chunk scalar;
        void* childOut() { return slot ? slot : scalar.data; }
        const void* frame() const { return frameBytes ? state : nullptr; }
    };
    struct HostParent {
        Parent link{};
        std::unique_ptr<Chunk[]> copy;
        uint64_t bytes{};
    };
    struct Parents {
        // The nearest caller comes first. Generated links live in frame
        // trailers. Only legacy host callbacks own detached state copies.
        Parent* first{};
        Parent* last{};
        std::list<HostParent> hosts;
        uint64_t bytes{};
        void append(Parents& rest) noexcept {
            if (!rest.first)
                return;
            if (last)
                last->next = rest.first;
            else
                first = rest.first;
            last = rest.last;
            rest.first = rest.last = nullptr;
            hosts.splice(hosts.end(), rest.hosts);
            bytes += rest.bytes;
            rest.bytes = 0;
        }
    };
    struct Continuation {
        ebi_rt_pending_kind kind;
        std::vector<std::string> atoms;
        uint64_t timeout;
        Clock::time_point start;
        std::unique_ptr<Chunk[]> state;
        const void* frame;
        uint64_t frameBytes;
        ebi_rt_resume_fn resume;
        std::list<Message>::iterator unread;
        Parents parents;
        std::span<const char* const> literals;

        Continuation(ebi_rt_pending_kind reason, uint64_t delay, Clock::time_point started,
                     const void* storage, uint64_t bytes, ebi_rt_resume_fn callback,
                     std::list<Message>::iterator next) noexcept
            : kind(reason), timeout(delay), start(started), frame(storage), frameBytes(bytes),
              resume(callback), unread(next) {}
    };
    std::list<Message> messages;
    std::optional<Continuation> saved;
    const void* activeCaller{};
    ebi_rt_mailbox_stats stats{};
    bool aborted{};

    bool pending() const { return saved.has_value(); }
    void exit() noexcept;
};

int32_t leaveProcess(ebi_rt_context* ctx, int32_t* result);
void abortResume(ebi_rt_context* ctx) noexcept;
void abortInvoke(ebi_rt_context* ctx) noexcept;

enum class MailboxOperation { send, stats, suspend, resume, invoke };
using MailboxAction = int32_t (*)(Mailbox&, void*);
int32_t accessMailbox(ebi_rt_context* ctx, MailboxOperation operation, MailboxAction action,
                      void* data, const void* slot = nullptr, const void* frame = nullptr,
                      uint64_t frameBytes = 0, const Mailbox::Parent* parent = nullptr);
} // namespace ebi::runtime
