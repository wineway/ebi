#include "ebi/layout.hpp"
#include "ebi/driver.hpp"
#include "ebi/pipeline.hpp"

#include <array>
#include <iostream>

using namespace ebi;
namespace {
void expect(bool ok, const std::string& detail) {
    if (!ok)
        throw Error("layout test: " + detail);
}

struct Reference {
    std::string abi, triple;
    unsigned size, alignment, offset;
};
const Reference x86{"linux-x86_64", "x86_64-linux-gnu", 32, 16, 16};
const Reference s390{"linux-s390x", "s390x-linux-gnu", 24, 8, 8};

void compareC(const char* compiler, const Reference& reference, const fs::path& dir) {
    // No cross sysroot, linker or runnable target is required. Clang checks the
    // ABI of the actual C aggregate for both targets at compile time.
    auto file = dir / "layout.c";
    writeFile(file, "struct Pair { unsigned char first; unsigned __int128 second; };\n"
                    "_Static_assert(sizeof(struct Pair)==" +
                        std::to_string(reference.size) +
                        ",\"size\");\n"
                        "_Static_assert(_Alignof(struct Pair)==" +
                        std::to_string(reference.alignment) +
                        ",\"alignment\");\n"
                        "_Static_assert(__builtin_offsetof(struct Pair, second)==" +
                        std::to_string(reference.offset) + ",\"offset\");\n");
    std::vector<std::string> args{compiler, "-x", "c", "-std=c11", "-fsyntax-only", file.string()};
#ifdef __clang__
    args.insert(args.end(), {"-target", reference.triple});
#else
    // The GCC build uses its host C ABI. The two-ABI solver comparison below
    // is the same on both compiler builds.
    if (reference.abi != x86.abi)
        return;
#endif
    auto r = process(args);
    expect(r.status == 0, reference.abi + " C ABI: " + r.output);
}

RuntimeProgram compile(const fs::path& dir, const Reference& target,
                       const std::string& expression) {
    auto path = dir / "probe.ebi";
    writeFile(path, "-module(probe).\n-record(pair,{first :: u8(), second :: u128()}).\n"
                    "-layout(pair,c).\n-export([main/0]).\n-spec main() -> integer().\nmain() -> " +
                        expression + ".\n");
    Program source;
    source.layoutAbiName = target.abi;
    Options options;
    options.sources = {path};
    auto runtime = lower(checkProgram(source, options));
    expect(!runtime.layoutSubjects.empty(), "missing symbolic C record");
    auto t = runtime.layoutSubjects.front();
    auto layout = solveLayout(t.subject, layoutAbi(64, target.abi), t.loc);
    expect(layout.size == target.size && layout.alignment == target.alignment &&
               layout.offsets.at(1).second == target.offset,
           target.abi + " representation");
    return runtime;
}

TargetSpec descriptor(const Reference& target) {
    // The secondary ABI is a layout reference, without an AOT emitter.
    return {"probe-" + target.abi, "probe", "test-v1", 64, "ebi-v1", {}, target.abi};
}

void compareAliases(const fs::path& dir) {
    auto path = dir / "aliases.ebi";
    writeFile(path, "-module(aliases).\n"
                    "-type plain() :: {u8(),u32()}.\n"
                    "-type padded() :: plain().\n-layout(padded,native).\n"
                    "-type packed() :: plain().\n-layout(packed,packed).\n"
                    "-type same() :: packed().\n"
                    "-type independent() :: plain().\n-layout(independent,packed).\n");
    Program source;
    source.load({path});
    source.resolve();
    auto alias = [&](std::string name) {
        return source.resolveType("aliases", ty(K::Name, name));
    };
    auto plain = alias("plain"), padded = alias("padded"), packed = alias("packed");
    expect(equal(alias("same"), packed), "alias expansion lost layout identity");
    expect(!equal(packed, alias("independent")) && !equal(packed, padded) && !equal(padded, plain),
           "different layout declarations compare equal");
    expect(subtype(packed, padded) && subtype(padded, packed), "logical tuple domains changed");
    auto abi = layoutAbi(64);
    expect(solveLayout(packed, abi, {}).size == 5 && solveLayout(padded, abi, {}).size == 8,
           "packing lost while expanding an alias");
}

void constructorLayouts() {
    // Exercise the full ordinal boundaries without compiling a 65k-arm
    // program. The last arm contributes the maximum payload size.
    for (auto [count, bytes] : {std::pair{256, 1u}, {257, 2u}, {65536, 2u}, {65537, 4u}}) {
        std::vector<Layout> arms(count);
        arms.back() = {1, 1};
        auto layout = sumLayout(arms);
        expect(layout.alignment == bytes && layout.offsets.at(1).second == bytes &&
                   layout.size == 2 * bytes,
               "ordinal width or trailing padding");
        arms.back() = {16, 16};
        layout = sumLayout(arms);
        expect(layout.alignment == 16 && layout.offsets.at(1).second == 16 && layout.size == 32,
               "payload alignment");
        auto packed = sumLayout(arms, true);
        expect(packed.alignment == 1 && packed.offsets.at(1).second == bytes &&
                   packed.size == bytes + 16,
               "packed sum");
    }

    auto inner = ty(K::Union, {}, {atom("a"), atom("b")});
    auto outer = [&](Ty field) {
        return ty(K::Union, {}, {field, atom("a")});
    };
    auto nested = outer(inner);
    expect(layoutType(nested, LayoutView::Declared) == nested, "declared contract changed");
    auto view = layoutType(nested, LayoutView::Runtime);
    expect(view->args == Types{inner->args[0], inner->args[1], nested->args[1]},
           "instantiating a union reordered or dropped alternatives");
    auto explicitLayout = outer(withLayout(inner, std::make_shared<const LayoutSpec>()));
    expect(layoutType(explicitLayout, LayoutView::Runtime) == explicitLayout,
           "lost an explicit layout");
    auto restricted = outer(restrictUsage(inner, UsageLimit::NoCopyOrSend));
    view = layoutType(restricted, LayoutView::Runtime);
    expect(view->args[0]->usageLimit == UsageLimit::NoCopyOrSend &&
               view->args[1]->usageLimit == UsageLimit::NoCopyOrSend &&
               view->args[2]->usageLimit == UsageLimit::None,
           "lost a usage limit");
}

void compareProofs(const fs::path& dir) {
    auto path = dir / "proofs.ebi";
    auto compileProof = [&](const std::string& rhs) {
        writeFile(path, "-module(proofs).\n-record(pair,{first :: u8(),second :: u128()}).\n"
                        "-layout(pair,c).\n-proof([size/0]).\n"
                        "-spec size() -> ebi:eq(ebi:sizeof(#pair{})," +
                            rhs + ").\nsize() -> ebi:refl().\n");
        Program source;
        Options options;
        options.sources = {path};
        source.layoutAbiName = x86.abi;
        return lower(checkProgram(source, options));
    };
    auto invariant = compileProof("ebi:sizeof(#pair{})");
    expect(invariant.layoutIdentities.size() == 1 && invariant.layoutQueries.empty(),
           "missing target-independent sizeof reflexivity evidence");
    validateTargetLayouts(invariant, descriptor(x86));
    validateTargetLayouts(invariant, descriptor(s390));
    auto fixed = compileProof("32");
    expect(fixed.layoutIdentities.empty(), "a fixed layout proof was treated as reflexive");
    try {
        validateTargetLayouts(fixed, descriptor(s390));
        throw Error("accepted a target-dependent proof on the other ABI");
    } catch (const Error& err) {
        std::string_view message = err.what();
        for (auto part : {"E_LAYOUT_MISMATCH", "proofs.ebi:5:", "in type or proof", "32", "24"})
            expect(message.contains(part), err.what());
    }
}
} // namespace

int main(int argc, char** argv) try {
    TempDir tmp;
    if (argc == 2 && std::string_view(argv[1]) == "--proofs") {
        compareProofs(tmp.path());
        return 0;
    }
    expect(argc == 2, "expected the configured C++ compiler");
    constructorLayouts();
    compareAliases(tmp.path());
    for (auto& target : {x86, s390}) {
        compareC(argv[1], target, tmp.path());
        auto internal = compile(tmp.path(), target, "1");
        const auto other = descriptor(target.abi == x86.abi ? s390 : x86);
        validateTargetLayouts(internal, other);
        auto same = compile(tmp.path(), target, "ebi:offsetof(#pair{},first)");
        validateTargetLayouts(same, other);
        for (std::string op : {"sizeof(#pair{})", "alignof(#pair{})", "offsetof(#pair{},second)"}) {
            auto source = compile(tmp.path(), target, "ebi:" + op);
            auto selected = descriptor(target);
            validateTargetLayouts(source, selected);
            try {
                validateTargetLayouts(source, other);
                throw Error("accepted differing observable layouts");
            } catch (const Error& err) {
                std::string_view message = err.what();
                for (auto part : {"E_LAYOUT_MISMATCH", "probe.ebi:6:", "observable", other.layoutAbi.c_str(), "test-v1"})
                    expect(message.contains(part), err.what());
            }
        }
    }
    std::cout << "C ABI layout and observable query checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
