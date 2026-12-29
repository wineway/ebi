#pragma once

#include "ebi/layout.hpp"

namespace ebi::aot {
// Pointer-passed values and typed cells have recursively laid out fields.
// Private scalar-slot variants use VariantLayout instead. The field index
// within a sum refers to its constructor ordinal, including empty arms.
struct NativeImage {
    enum Kind { Scalar, Constant, Tuple, Sum, Array } kind;
    Ty type;
    Layout layout;
    std::vector<NativeImage> fields;
    Types arms;
};

enum class ImageUse { Call, Cell };
enum class ImageSource {
    Entry,    // The host supplied only the active fields. Validate the value.
    Argument, // A checked argument can still have uninitialized padding.
    Prepared, // A successful producer initialized the whole image.
    Snapshot  // The cell runtime initialized the whole image.
};
} // namespace ebi::aot
