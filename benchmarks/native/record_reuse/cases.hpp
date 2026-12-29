#pragma once

#include "entries.hpp"
#include "table_oracle.hpp"

#include <algorithm>
#include <array>
#include <random>
#include <stdexcept>
#include <string_view>

namespace workload {
using table_oracle::Table;
using Random = std::mt19937_64;

struct Input {
    Table table{};
    Word keys{}, values{};
    bool operator==(const Input&) const = default;
};

struct Answer {
    std::array<Word, 12> words;
    int status;
    bool operator==(const Answer&) const = default;
};
static_assert(sizeof(Input) == 64 && sizeof(Table) == 48);

inline Answer poison() {
    Answer answer{};
    answer.words.fill(0xa5a5a5a5a5a5a5a5ULL);
    answer.status = 99;
    return answer;
}

struct Counts {
    Word hits{}, inserted{}, crossed{}, failures{};
};

struct Case {
    std::string_view name;
    Byte count;
    Case(std::string_view name, unsigned n) : name(name), count(n) {
        if (n > 8 ||
            (name != "overwrite" && name != "mixed" && name != "cross" && name != "full" &&
             name != "retained" && name != "early" && name != "abi") ||
            (name == "abi") != (n == 0))
            throw std::runtime_error("invalid workload or byte count");
    }
};

// Draw distinct keys for each home group by partial Fisher-Yates shuffle.
// Generate the operations separately from filling the initial table.
struct Pool {
    std::array<std::array<Byte, 256>, 2> keys{};
    std::array<unsigned, 2> size{};
    Pool() {
        for (unsigned i = 0; i < 256; ++i) {
            const unsigned home = table_oracle::home(Byte(i));
            keys[home][size[home]++] = Byte(i);
        }
    }
};

struct Recipe {
    std::array<Byte, 16> key{}, value{};
    unsigned fill{};
    Word keys{}, values{};
};

inline Recipe generate(Case scenario, Random& random, unsigned row) {
    static const Pool pool;
    auto keys = pool.keys;
    for (unsigned g = 0; g < 2; ++g)
        for (unsigned j = 0; j < 12; ++j)
            std::swap(keys[g][j], keys[g][j + random() % (pool.size[g] - j)]);

    const bool cross = scenario.name == "cross";
    const bool full = scenario.name == "full" || scenario.name == "early";
    const unsigned home = random() & 1;
    Recipe recipe;
    recipe.fill = cross ? 12 : full ? 16 : 8;
    for (unsigned i = 0; i < recipe.fill; ++i) {
        recipe.key[i] = cross ? keys[home][i] : keys[i % 2][i / 2];
        recipe.value[i] = Byte(random());
    }
    for (unsigned i = 0; i < scenario.count; ++i) {
        Byte key = recipe.key[random() % recipe.fill];
        if (cross)
            key = recipe.key[8 + random() % 4];
        else if (full && (scenario.name == "early" || i + 1 == scenario.count))
            key = keys[home][8]; // All sixteen slots occupied and this key is absent.
        else if (scenario.name == "mixed" && (row + i) % 2)
            key = keys[home ^ ((i / 2) & 1)][4 + i / 2];
        recipe.keys |= Word(key) << (8 * i);
        recipe.values |= Word(Byte(random())) << (8 * i);
    }
    return recipe;
}

inline Input initialize(const Recipe& recipe) {
    Input input{{}, recipe.keys, recipe.values};
    for (unsigned i = 0; i < recipe.fill; ++i)
        if (table_oracle::put(input.table, recipe.key[i], recipe.value[i]))
            throw std::runtime_error("invalid initial table");
    return input;
}

// The independent slot model determines attempted work and the complete
// answer. A failed batch publishes neither earlier successes nor a snapshot.
inline Answer expected(Case scenario, const Input& input, Counts& counts) {
    auto result = poison();
    auto current = input.table;
    auto previous = current;
    for (unsigned i = 0; i < scenario.count; ++i) {
        previous = current;
        const Byte key = table_oracle::lane(input.keys, i);
        const Byte value = table_oracle::lane(input.values, i);
        if (table_oracle::put(current, key, value)) {
            ++counts.failures;
            result.status = -1;
            return result;
        }
        if (previous[0] == current[0] && previous[3] == current[3])
            ++counts.hits;
        else
            ++counts.inserted;
        const unsigned other = 3 * (1 - table_oracle::home(key));
        for (unsigned j = 0; j < 8; ++j)
            if (table_oracle::lane(previous[other], j) >= 128 &&
                table_oracle::lane(previous[other + 1], j) == key)
                ++counts.crossed;
    }
    auto next = result.words.begin();
    if (scenario.name == "retained")
        next = std::copy(previous.begin(), previous.end(), next);
    std::copy(current.begin(), current.end(), next);
    result.status = 0;
    return result;
}
} // namespace workload
