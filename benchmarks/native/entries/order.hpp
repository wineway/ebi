#pragma once

#include <cstddef>
#include <cstdint>

using Wide = __uint128_t;

struct Order {
    uint64_t id, price;
    uint32_t quantity;
    uint16_t flags;
    uint8_t side;
};

static_assert(sizeof(Order) == 24 && alignof(Order) == 8);
static_assert(offsetof(Order, id) == 0 && offsetof(Order, price) == 8 &&
              offsetof(Order, quantity) == 16 && offsetof(Order, flags) == 20 &&
              offsetof(Order, side) == 22);

// Link the same host object with exactly one implementation of this entry.
extern "C" uint32_t ebi_5_order_value_1(Wide* out, const Order* row);
