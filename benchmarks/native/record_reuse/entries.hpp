#pragma once

#include <cstdint>

// Link the same host object against exactly one implementation. The table
// uses six words. The result is six words or two consecutive six-word tables.
using Word = std::uint64_t;
using Byte = std::uint8_t;

extern "C" int ebi_5_reuse_batch_4(Word* out, Byte count, const Word* table, Word keys,
                                   Word values);
extern "C" int ebi_5_reuse_previous_4(Word* out, Byte count, const Word* table, Word keys,
                                      Word values);
