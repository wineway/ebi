#pragma once

#include "ebi_mailbox.h"

#include <chrono>
#include <list>
#include <memory>
#include <optional>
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
        std::unique_ptr<Chunk[]> state;
        uint64_t bytes;
        ebi_rt_complete_fn complete;
        void* slot;
        Chunk scalar{};

        void* childOut() { return slot ? slot : scalar.data; }
    };
    struct Parents {
        // The nearest caller comes first. Splicing never relocates a scalar
        // result, and does not allocate after child execution has started.
        std::list<Parent> frames;
        uint64_t bytes{};
        void append(Parents& rest) noexcept {
            frames.splice(frames.end(), rest.frames);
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
        ebi_rt_resume_fn resume;
        std::list<Message>::iterator unread;
        Parents parents;
    };
    std::list<Message> messages;
    std::optional<Continuation> saved;
    ebi_rt_mailbox_stats stats{};
    bool aborted{};

    bool pending() const { return saved.has_value(); }
    void exit() noexcept;
};

void abortResume(ebi_rt_context* ctx) noexcept;
void abortInvoke(ebi_rt_context* ctx) noexcept;

enum class MailboxOperation { send, stats, suspend, resume, invoke };
using MailboxAction = int32_t (*)(Mailbox&, void*);
int32_t accessMailbox(ebi_rt_context* ctx, MailboxOperation operation, MailboxAction action,
                      void* data, const void* slot = nullptr);
} // namespace ebi::runtime
