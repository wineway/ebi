#include "order.hpp"

// Match the generated leaf's public ABI, including both null checks.
extern "C" uint32_t ebi_5_order_value_1(Wide* out, const Order* row) {
    if (!out || !row)
        return 2;
    *out = Wide(row->price) * row->quantity;
    return 0;
}
