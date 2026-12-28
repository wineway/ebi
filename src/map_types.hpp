#pragma once

#include "ebi/types.hpp"

namespace ebi {
bool mapKeysOverlap(const Ty& a, const Ty& b);
// The type of a lookup on success. A missing key has no successful value.
// A field type by itself does not imply that the key is present.
Ty mapValueType(const Ty& domain, const Ty& key);
Ty mapWithFields(const Ty& source, const Types& writes);
bool mapSubtype(const Ty& actual, const Ty& expected);
bool mapUnionCovers(const Ty& actual, const Types& alternatives);
Ty intersectMaps(const Ty& a, const Ty& b);
} // namespace ebi
