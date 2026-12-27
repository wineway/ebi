#pragma once

#include "ebi/rocq.hpp"

namespace ebi::rocq {
// Generate the evaluation only in the independent audit module. A model
// value never participates in checking an assumption or a declaration.
std::string modelQuery(const Document& model);
std::string decodeModel(const Document& model, const std::vector<std::string>& rows,
                        size_t& cursor);
} // namespace ebi::rocq
