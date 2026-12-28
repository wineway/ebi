// Compile this host once. Only the linked Ebi objects vary between runs.
#include <chrono>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" uint32_t ebi_8_shipment_quote_2(uint64_t*, uint16_t, uint16_t);

struct Order {
    uint16_t units, capacity;
};

struct Quote {
    uint64_t amount = UINT64_MAX;
    uint32_t status = UINT32_MAX;
};

// A stable symbol lets the driver inspect the loop in each linked executable.
extern "C" [[gnu::noinline]] int64_t run_batch(const Order* orders, Quote* quotes, size_t count) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (size_t i = 0; i < count; ++i) {
        quotes[i].status =
            ebi_8_shipment_quote_2(&quotes[i].amount, orders[i].units, orders[i].capacity);
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
}

namespace {
uint64_t mix(uint64_t hash, uint64_t value) {
    return (hash ^ value) * 1099511628211ULL;
}

uint64_t check(const Order* orders, const std::vector<Quote>& quotes) {
    uint64_t hash = 14695981039346656037ULL;
    for (size_t i = 0; i < quotes.size(); ++i) {
        const auto [units, capacity] = orders[i];
        const uint64_t extra = units < 1024 ? 0 : 61 * (units / capacity);
        if (quotes[i].status || quotes[i].amount != 37 * units + 125 + extra)
            throw std::runtime_error("incorrect quote at row " + std::to_string(i));
        hash = mix(hash, quotes[i].amount);
    }
    return hash;
}

void preflight(const Order* orders) {
    // Training never supplies zero capacity. Only the large order should fail.
    uint64_t total = UINT64_MAX;
    if (ebi_8_shipment_quote_2(&total, 1023, 0) || total != 37 * 1023 + 125 ||
        ebi_8_shipment_quote_2(&total, 1024, 0) != 1 || total != 37 * 1023 + 125 ||
        ebi_8_shipment_quote_2(nullptr, 1024, 1) != 2)
        throw std::runtime_error("incorrect boundary status or result slot");
    std::vector<Quote> warmup(4096);
    run_batch(orders, warmup.data(), warmup.size());
    check(orders, warmup);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 4)
        return 2;
    const std::string phase = argv[1];
    const bool train = phase == "train";
    std::mt19937_64 random(std::stoull(argv[2]));
    const size_t count = std::stoull(argv[3]);
    if ((!train && phase != "evaluate") || count < 4096)
        return 2;

    std::vector<Order> orders(count);
    std::vector<Quote> quotes(count);
    uint64_t inputs = 14695981039346656037ULL;
    size_t large = 0;
    for (auto& [units, capacity] : orders) {
        units = random() % 32 ? random() % 1024 : 1024 + random() % 64512;
        // Disjoint sets of (units, capacity) keep the same marginal distributions.
        capacity = 2 + 2 * (random() % 512) + ((units ^ train) & 1);
        large += units >= 1024;
        inputs = mix(inputs, uint64_t(units) << 16 | capacity);
    }
    if (!train)
        preflight(orders.data());
    const auto elapsed = run_batch(orders.data(), quotes.data(), count);
    const auto outputs = check(orders.data(), quotes);
    std::cout << count << ' ' << large << ' ' << inputs << ' ' << outputs << ' ' << elapsed << '\n';
}
