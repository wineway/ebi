#include "ebi/pipeline.hpp"

#include "ebi/arrays.hpp"
#include "ebi/callbacks.hpp"
#include "ebi/checker.hpp"
#include "ebi/contracts.hpp"
#include "ebi/effects.hpp"
#include "ebi/generic_resources.hpp"
#include "ebi/verification.hpp"
#include "ebi/interface.hpp"

namespace ebi {
Verified checkProgram(Program& program, const Options& options) {
    program.normalizationCache = options.normalizationCache;
    program.partialSpecialization = options.partialSpecialization;
    if (options.target) {
        const auto& spec = options.target->spec;
        program.wordBits = spec.logicalWordBits;
        program.layoutAbiName = spec.layoutAbi;
    }
    // An existing checked package in the publication directory may
    // reference this module even during an object-only rebuild.
    if (!program.packages)
        program.packages = std::make_shared<InterfaceState>();
    program.packages->collect = options.emitInterface;
    program.packages->publishing = options.action == "build" || options.emitInterface;
    program.search = options.include;
    program.load(options.sources);
    validateModelInputs(options, program.loadedFiles);
    program.resolve();
    Checker(program).run();
    checkGenericUsage(program);
    auto graph = checkCallbacks(program);
    checkContracts(program);
    checkSlices(program);
    checkInitialization(program);
    inferEffects(program, graph);
    verifyInterfaces(program, options.requiredInterfaces);
    const VerificationUnit unit(program, options);
    return Verified(program, verify(unit, options));
}
} // namespace ebi
