#pragma once

#include "ebi/driver.hpp"

namespace ebi {
// The caller supplies a fresh Program and keeps it alive until lowering.
// Lowering requires the resulting verification token.
Verified checkProgram(Program& program, const Options& options);
} // namespace ebi
