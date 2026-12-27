#pragma once

#include "ebi/driver.hpp"

namespace ebi::rocq {
// Run in a private, empty load path. Limit both output and wall time,
// including the workers started by the proof tool.
Result runTool(const fs::path& directory, std::vector<std::string> args);
} // namespace ebi::rocq
