// Exercise the LLVM decision on verified IR, including shapes that the
// default pipeline normally simplifies before the Ebi pass runs.
#include "if_conversion.hpp"

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include <iostream>
#include <stdexcept>

namespace {
using namespace llvm;
using namespace ebi::aot;

void check(bool ok, const std::string& detail) {
    if (!ok)
        throw std::runtime_error(detail);
}

std::unique_ptr<Module> parse(LLVMContext& context, StringRef source) {
    SMDiagnostic error;
    auto m = parseAssemblyString(source, error, context);
    if (!m)
        error.print("conditional_access", errs());
    check(m && !verifyModule(*m, &errs()), "bad test input\n" + source.str());
    return m;
}

std::string replace(std::string source, StringRef before, StringRef after) {
    auto pos = source.find(before.str());
    check(pos != std::string::npos, "missing " + before.str());
    return source.replace(pos, before.size(), after.str());
}

std::string text(Module& m) {
    std::string result;
    raw_string_ostream out(result);
    m.print(out, nullptr);
    return result;
}

void mark(Module& m, ConditionalInputs& inputs) {
    for (auto& fn : m)
        for (auto& block : fn)
            if (auto* branch = dyn_cast<BranchInst>(block.getTerminator());
                branch && branch->isConditional())
                inputs.mark(*branch);
}

std::string expect(Module& m, bool changed, ConditionalInputs inputs = {}, bool optIn = true) {
    if (optIn)
        mark(m, inputs);
    auto before = text(m);
    auto applied = convertConditionalAccesses(m, inputs);
    check(!verifyModule(m, &errs()), "invalid result\n" + before);
    auto after = text(m);
    check(applied == changed && changed == (before != after),
          "unexpected decision\n" + before + "\n---\n" + after);
    return after;
}

constexpr auto loads = R"(
define i32 @read(i1 noundef %c, ptr %a, ptr %b) {
entry:
  br i1 %c, label %left, label %right
left:
  %x = load i32, ptr %a, align 1
  ret i32 %x
right:
  %y = load i32, ptr %b, align 1
  ret i32 %y
}
)";

constexpr auto stores = R"(
declare void @escape(ptr)
define void @write(i1 noundef %c, ptr noundef %dst, i64 %value, i64 %other) {
entry:
  %i = select i1 %c, i64 24, i64 0
  %target = getelementptr inbounds i8, ptr %dst, i64 %i
  %old = load i64, ptr %target, align 1
  br i1 %c, label %left, label %right
left:
  %p = getelementptr inbounds i8, ptr %dst, i64 24
  store i64 %value, ptr %p, align 1
  %q = getelementptr i8, ptr %dst, i32 27
  store i16 7, ptr %q, align 1
  store i8 3, ptr %dst, align 1
  ret void
right:
  store i64 %value, ptr %dst, align 1
  %r = getelementptr i8, ptr %dst, i32 2
  store i16 7, ptr %r, align 1
  store i8 3, ptr %dst, align 1
  ret void
}
)";

void bindings(LLVMContext& context) {
    for (bool whole : {false, true}) {
        auto input = replace(loads, "i1 noundef %c", "i1 noundef %c, i1 noundef %other");
        auto module = parse(context, input);
        auto& fn = *module->getFunction("read");
        auto* test = cast<BranchInst>(fn.getEntryBlock().getTerminator());
        IRBuilder<> ir(test);
        auto* both = ir.CreateAnd(fn.getArg(0), fn.getArg(1));
        if (whole)
            test->setCondition(both);
        ConditionalInputs facts;
        facts.mark(*test);
        facts.optimize(*module, [&] {
            // A replacement of the marked whole result carries its proof.
            // Retargeting only the branch to a different predicate does not.
            auto* replacement = ir.CreateSelect(fn.getArg(0), fn.getArg(1), ir.getFalse());
            if (whole)
                both->replaceAllUsesWith(replacement);
            else
                test->setCondition(replacement);
        });
        ConditionalInputs copy;
        auto cloned = facts.clone(*module, copy);
        expect(*cloned, whole, copy, false);
        expect(*module, whole, facts, false);
    }

    // Even two defined Boolean inputs in one caller are different uses.
    auto body = replace(loads, "define i32", "define internal i32") + R"(
define i32 @caller(i1 noundef %marked, i1 noundef %other, ptr %p, ptr %q) {
  %value = call i32 @read(i1 %marked, ptr %p, ptr %q)
  ret i32 %value
}
)";
    for (bool changed : {false, true}) {
        auto module = parse(context, body);
        auto* caller = module->getFunction("caller");
        ConditionalInputs facts;
        mark(*module, facts);
        facts.optimize(*module, [&] {
            if (changed)
                cast<CallInst>(caller->getEntryBlock().front()).setArgOperand(0, caller->getArg(1));
        });
        expect(*module, !changed, facts, false);
    }
}

void decisions(LLVMContext& context) {
    auto test = [&](std::string input, bool accept = false) {
        return expect(*parse(context, input), accept);
    };
    for (auto& source :
         {std::string(loads),
          replace(loads, "label %right", "label %right, !unpredictable !0") + "!0 = !{}\n",
          replace(loads, "label %right", "label %right, !ebi.unpredictable !0") +
              "!0 = distinct !{}\n"})
        expect(*parse(context, source), false, {}, false);
    auto load = test(loads, true);
    check(StringRef(load).contains("select i1 %c, ptr %a, ptr %b") &&
              load.find("load i32") == load.rfind("load i32"),
          load);
    // A prior, exactly matching access is reused. Stores with overlapping
    // ranges and a common last byte retain their order and original values.
    auto ordered = test(stores, true);
    auto first = ordered.find("store i64 %value, ptr %target, align 1");
    auto middle = ordered.find("select i1 %c, i32 27, i32 2");
    auto second = ordered.find("store i16 7");
    auto last = ordered.find("store i8 3, ptr %dst");
    check(first < middle && middle < second && second < last && last != std::string::npos &&
              !StringRef(ordered).contains("br i1"),
          ordered);
    for (auto& input :
         {replace(stores, "i64 24, i64 0", "i64 0, i64 24"),
          replace(stores, "ptr noundef %dst", "ptr %dst"),
          replace(stores, "  br i1", "  call void @escape(ptr %dst)\n  br i1"),
          replace(stores, "%target = getelementptr inbounds", "%target = getelementptr")}) {
        auto fresh = test(input, true);
        check(!StringRef(fresh).contains("store i64 %value, ptr %target") &&
                  StringRef(fresh).contains("select i1 %c, i64 24, i64 0"),
              fresh);
    }

    test(replace(loads, "ptr %b, align", "ptr %a, align"));
    test(replace(loads, "ptr %b, align", "ptr undef, align"));
    test(replace(loads, "ptr %b, align 1", "ptr %b, align 4"));
    test(replace(loads, "%x = load", "%x = load volatile"));
    test(replace(loads, "%x = load i32, ptr %a, align 1",
                 "%x = load atomic i32, ptr %a monotonic, align 4"));
    test(replace(loads, "ret i32 %y", "ret i32 0"));
    test(replace(loads, "ret i32 %x", "%z = add i32 %x, 1\n  ret i32 %x"));
    test(replace(loads, "label %right", "label %right, !prof !0") +
             "!0 = !{!\"branch_weights\", i32 1000000, i32 1}\n",
         true);
    test(replace(loads, "label %right", "label %right, !unknown !0") + "!0 = !{}\n");
    test(replace(loads, "%a, align 1", "%a, align 1, !nontemporal !0") + "!0 = !{i32 1}\n");
    test(replace(loads, "br i1 %c", "br i1 poison"));
    test(replace(loads, "br i1 %c", "br i1 undef"));
    test(replace(stores, "i1 noundef %c", "i1 %c"));
    test(replace(stores, "br i1 %c", "%bad = xor i1 %c, undef\n  br i1 %bad"));
    test(replace(stores, "br i1 %c", "%bad = trunc nuw i64 %value to i1\n  br i1 %bad"));
    test(replace(stores, "store i16 7, ptr %r", "store i8 7, ptr %r"));
    test(replace(stores, "store i16 7, ptr %r, align 1", ""));
    test(replace(stores, "store i64 %value, ptr %p", "store i64 %other, ptr %p"));
    test(replace(stores, "store i64 %value, ptr %p", "store volatile i64 %value, ptr %p"));
    test(replace(stores, "i32 27", "i64 27"));
    test(replace(stores, "i32 27", "i64 %value"));
    test(replace(stores, "%q = getelementptr", "%q = getelementptr inbounds"));
    test(replace(stores, "left:", "left:\n  call void @escape(ptr %dst)"));
    test(replace(stores, "ret void", "unreachable"));
    test(replace(stores, "ret void", "br label %right"));
    test(replace(stores, "left:", "left:\n  %tmp = load i8, ptr %dst"));
    test(replace(stores, "  store i16 7, ptr %q",
                 "  %addr = ptrtoint ptr %q to i64\n"
                 "  store i16 7, ptr %q"));
    test(replace(stores, "  store i16 7, ptr %q",
                 "  %same = icmp eq ptr %q, %dst\n"
                 "  br i1 %same, label %success, label %error\n"
                 "error:\n  ret void\nsuccess:\n  store i16 7, ptr %q"));
    auto lifetime = parse(context, stores);
    auto* entry = &lifetime->getFunction("write")->getEntryBlock();
    auto* local = IRBuilder<>(&entry->front()).CreateAlloca(Type::getInt8Ty(context));
    IRBuilder<>(&entry->getTerminator()->getSuccessor(0)->front()).CreateLifetimeEnd(local);
    expect(*lifetime, false);
}

constexpr auto merge = R"(
define i32 @pair(i1 noundef %ok, i1 noundef %flag, ptr %base, ptr %out) {
entry:
  br i1 %ok, label %choose, label %done
choose:
  br i1 %flag, label %yes, label %no
yes:
  %left = getelementptr i8, ptr %base, i64 8
  %x = load i32, ptr %left, align 1
  br label %done
no:
  %y = load i32, ptr %base, align 1
  br label %done
done:
  %result = phi i32 [ -7, %entry ], [ %x, %yes ], [ %y, %no ]
  %status = phi i32 [ -1, %entry ], [ 0, %yes ], [ 0, %no ]
  br i1 %flag, label %one, label %two
one:
  store i32 %result, ptr %out, align 1
  br label %end
two:
  store i32 %result, ptr %base, align 1
  br label %end
end:
  ret i32 %status
}
)";

void joins(LLVMContext& context) {
    auto joined = expect(*parse(context, merge), true);
    check(StringRef(joined).contains("select i1 %flag, i64 8, i64 0") &&
              StringRef(joined).contains("select i1 %flag, ptr %out, ptr %base") &&
              StringRef(joined).contains("[ -1, %entry ], [ 0, %choose ]") &&
              StringRef(joined).contains("[ -7, %entry ]") &&
              StringRef(joined).contains("br i1 %ok"),
          joined);
    // An incompatible first pair does not prevent a later independent pair.
    auto changed = replace(merge, "[ 0, %no ]", "[ 1, %no ]");
    auto kept = expect(*parse(context, changed), true);
    check(StringRef(kept).contains("br i1 %flag, label %yes") &&
              StringRef(kept).contains("[ 1, %no ]"),
          kept);
    constexpr auto cycle = R"(
define i32 @cycle(i1 noundef %seed, i1 noundef %again, ptr %a, ptr %b) {
entry:
  br label %head
head:
  %flip = phi i1 [ %seed, %entry ], [ %next, %join ]
  br i1 %flip, label %yes, label %no
yes:
  %x = load i32, ptr %a, align 1
  br label %join
no:
  %y = load i32, ptr %b, align 1
  br label %join
join:
  %v = phi i32 [ %x, %yes ], [ %y, %no ]
  %next = xor i1 %flip, true
  br i1 %again, label %head, label %end
end:
  ret i32 %v
}
)";
    expect(*parse(context, cycle), true);
    expect(*parse(context, replace(cycle, "[ %next, %join ]", "[ undef, %join ]")), false);
    expect(*parse(context, replace(cycle, "i1 noundef %seed", "i1 %seed")), false);
    auto loop = replace(loads, "br i1 %c",
                        "br label %again\nagain:\n  %next = phi i1 [ %c, %entry ],"
                        " [ false, %left ], [ true, %right ]\n  br i1 %next");
    loop = replace(loop, "ret i32 %x", "br label %again");
    loop = replace(loop, "ret i32 %y", "br label %again");
    expect(*parse(context, loop), false);
    auto status = replace(stores, "define void", "define i32");
    status = replace(status, "ret void", "ret i32 0");
    status = replace(status, "ret void", "ret i32 1");
    expect(*parse(context, status), false);
    expect(*parse(context, replace(status, "ret i32 1", "ret i32 0")), true);
}

constexpr auto initialized = R"(
declare void @alias(ptr)
define void @outer(ptr %src, ptr %dst, ptr %other) {
entry:
  %slot = alloca { i8, i32 }
  %a = load i8, ptr %src
  %field = getelementptr i8, ptr %src, i64 4
  %b = load i32, ptr %field, align 1
  store i8 %a, ptr %slot
  %s = getelementptr i8, ptr %slot, i64 4
  store i32 %b, ptr %s, align 1
  call void @inner(ptr %slot, ptr %dst, ptr %other)
  ret void
}
define internal void @inner(ptr %p, ptr %dst, ptr %other) {
entry:
  %offset = getelementptr i8, ptr %p, i64 4
  %x = load i32, ptr %offset, align 1
  %c = icmp ne i32 %x, 0
  br i1 %c, label %yes, label %no
yes:
  store i8 3, ptr %dst
  ret void
no:
  store i8 3, ptr %other
  ret void
}
)";

void provenance(LLVMContext& context) {
    auto* fields = StructType::get(Type::getInt8Ty(context), Type::getInt32Ty(context));
    auto apply = [&](std::string source, bool accepted) {
        auto module = parse(context, source);
        ConditionalInputs inputs, cloned;
        inputs.note(*module->getFunction("outer")->getArg(0), fields);
        inputs.note(*module->getFunction("inner")->getArg(0), fields);
        auto copy = inputs.clone(*module, cloned);
        expect(*copy, false, inputs);
        expect(*copy, accepted, cloned);
    };
    apply(initialized, true);
    apply(replace(initialized, "store i8 %a, ptr %slot", ""), false);
    apply(replace(initialized, "store i32 %b", "store i32 undef"), false);
    apply(replace(initialized, "store i32 %b", "store i16 1"), false);
    apply(replace(initialized, "i8, ptr %p, i64 4", "i8, ptr %p, i64 1"), false);
    apply(replace(initialized, "  call void @inner",
                  "  call void @alias(ptr %slot)\n"
                  "  call void @inner"),
          false);
    apply(replace(initialized, "  %x = load", "  call void @alias(ptr %p)\n  %x = load"), false);
    apply(replace(initialized, "  %x = load", "  store i8 0, ptr %offset\n  %x = load"), false);
    apply(replace(initialized, "  %b = load", "  store i8 0, ptr %field\n  %b = load"), false);
    apply(replace(initialized, "@inner(ptr %slot", "@inner(ptr %src"), false);

    auto m = parse(context, replace(loads, "i1 noundef %c", "i1 %c"));
    auto* fn = m->getFunction("read");
    ConditionalInputs facts;
    facts.note(*fn->getArg(0));
    mark(*m, facts);
    check(!convertConditionalAccesses(*m, facts, [](auto&) { return true; }), "ignored exclusion");
    ConditionalInputs copy;
    auto other = facts.clone(*m, copy);
    expect(*other, false, facts, false);
    expect(*other, true, copy, false);
    auto moved = parse(context, replace(loads, "i1 noundef %c", "i1 %c"));
    auto* source = moved->getFunction("read");
    ConditionalInputs original;
    original.note(*source->getArg(0));
    auto* renamed = Function::Create(source->getFunctionType(), Function::ExternalLinkage,
                                     "replacement", *moved);
    renamed->stealArgumentListFrom(*source);
    renamed->splice(renamed->end(), source);
    expect(*moved, false, original);

    auto* old = fn->getArg(0);
    old->replaceAllUsesWith(UndefValue::get(old->getType()));
    expect(*m, false, facts);
    fn->eraseFromParent();
    auto fresh = parse(context, replace(loads, "i1 noundef %c", "i1 %c"));
    expect(*fresh, false, facts);
}
} // namespace

int main() try {
    llvm::LLVMContext context;
    bindings(context);
    decisions(context);
    joins(context);
    provenance(context);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
