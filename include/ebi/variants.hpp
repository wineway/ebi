#pragma once

#include "ebi/types.hpp"

namespace ebi {
struct Function;

// A bare atom and a one-element tuple have different logical shapes.
// A tuple's fields omit its literal tag.
struct VariantAlternative {
    std::string tag;
    bool tuple{};
    Types fields;
};

struct VariantShape {
    std::vector<VariantAlternative> alternatives;
    // The resolved constructor identity is independent of the value domain.
    Ty application;
};

// The head test also works on an alias instantiated with a type variable.
// Only variantShape checks the complete, closed set of alternatives.
std::optional<VariantAlternative> variantAlternative(const Ty& type);
std::optional<VariantShape> variantShape(const Ty& type);

enum class VariantOp { Construct, Switch, Project };

struct VariantEdge {
    size_t clause{};
    unsigned pattern{}, binding{};
    std::vector<size_t> alternatives;
    Ty narrowed;
};

struct VariantAnnotation {
    VariantOp op;
    VariantShape shape;
    unsigned source{}; // Evaluated subject's valueId.
    std::optional<size_t> alternative; // Zero-based, only when established.
    unsigned field{}; // One-based tuple position, including the tag.
    std::vector<VariantEdge> edges;
};

using VariantAnnotations = std::map<unsigned, std::shared_ptr<const VariantAnnotation>>;
VariantAnnotations analyzeVariants(const Function& function);
std::string describeVariant(const VariantAnnotation& annotation);
} // namespace ebi
