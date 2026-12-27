#pragma once

#include "ebi_runtime.h"

#include <memory>

namespace ebi::runtime {
struct Views;
struct ViewsSlot {
    std::shared_ptr<Views> active;
};

enum class ViewAccess { Use, Create, Inspect, Collect, Info };

// Acquire the context table before the heap lock. A call that pins an
// object must release both locks before invoking user or compiled code.
int32_t accessViews(ebi_rt_context* ctx, ViewAccess access, const std::shared_ptr<Views>& initial,
                    std::shared_ptr<Views>& out, uint32_t& owner, uint64_t& limit);
void exitViews(ViewsSlot& slot);
} // namespace ebi::runtime
