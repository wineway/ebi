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

// LLVM has already selected the two guarded reads. Only the final stores
// carry an Ebi opt-in, and each read contributes to its own stored value.
constexpr auto offsets = R"(
target datalayout = "e-p:64:64"
declare void @alias(ptr)
define void @update(i1 noundef %write, i1 noundef %read, i1 noundef %guard,
                    ptr %base, ptr %other) {
entry:
  %head = select i1 %read, i64 16, i64 0
  %a = getelementptr i8, ptr %base, i64 %head
  %x = load i32, ptr %a, align 1
  br i1 %guard, label %checked, label %failed
checked:
  %tail = select i1 %read, i64 28, i64 12
  %b = getelementptr i8, ptr %base, i64 %tail
  %y = load i32, ptr %b, align 1
  br i1 %write, label %yes, label %no
yes:
  %p = getelementptr i8, ptr %base, i64 16
  store i32 %x, ptr %p, align 1
  %q = getelementptr i8, ptr %base, i64 28
  store i32 %y, ptr %q, align 1
  ret void
no:
  store i32 %x, ptr %base, align 1
  %r = getelementptr i8, ptr %base, i64 12
  store i32 %y, ptr %r, align 1
  ret void
failed:
  ret void
}
)";

void sharedOffsets(LLVMContext& context) {
    auto* layout = StructType::get(context, SmallVector<Type*, 8>(8, Type::getInt32Ty(context)));
    auto apply = [&](const std::string& source, bool known = true) {
        auto module = parse(context, source);
        ConditionalInputs facts;
        auto* fn = module->getFunction("update");
        if (known)
            facts.note(*fn->getArg(3), layout);
        for (auto& block : *fn)
            if (auto* test = dyn_cast<BranchInst>(block.getTerminator());
                test && test->isConditional() && test->getCondition() == fn->getArg(0))
                facts.mark(*test);
        return expect(*module, true, facts, false);
    };
    expect(*parse(context, offsets), false, {}, false);
    auto normal = apply(offsets);
    auto guard = normal.find("br i1 %guard, label %checked, label %failed");
    auto add = normal.find("add i64 %head, 12");
    auto load = normal.find("%y = load");
    auto store = normal.find("select i1 %write, i64 16, i64 0");
    check(guard < add && add < load && load < store && store != std::string::npos &&
              !StringRef(normal).contains("i64 28, i64 12") &&
              normal.find("add i64", store) != std::string::npos,
          normal);
    // Reverse the loads, keeping each value associated with its original
    // field. Subtraction must stay on the guard's successful edge.
    auto descending = replace(offsets, "%head = select i1 %read, i64 16, i64 0",
                              "%head = select i1 %read, i64 28, i64 12");
    descending = replace(descending, "%tail = select i1 %read, i64 28, i64 12",
                         "%tail = select i1 %read, i64 16, i64 0");
    descending = replace(descending, "%x = load", "%y = load");
    descending = replace(descending, "%y = load i32, ptr %b", "%x = load i32, ptr %b");
    auto down = apply(descending);
    auto sub = down.find("sub i64 %head, 12");
    check(down.find("br i1 %guard, label %checked, label %failed") < sub &&
              sub < down.find("%x = load") && !StringRef(down).contains("%tail = select"),
          down);

    // The physical order of the reads and the order of the write payloads
    // can disagree. Both displacements must retain the dominating index.
    auto backward = replace(offsets, "%tail = select", R"(
  %mid = select i1 %read, i64 20, i64 4
  %m = getelementptr i8, ptr %base, i64 %mid
  %v = load i32, ptr %m, align 1
  %tail = select)");
    backward = replace(backward, "  store i32 %x, ptr %p, align 1", "");
    backward = replace(backward, "  store i32 %x, ptr %base, align 1", "");
    backward = replace(backward, "  ret void", R"(  %u = getelementptr i8, ptr %base, i64 20
  store i32 %v, ptr %u, align 1
  store i32 %x, ptr %p, align 1
  ret void)");
    backward = replace(backward, "%r, align 1", R"(%r, align 1
  %w = getelementptr i8, ptr %base, i64 4
  store i32 %v, ptr %w, align 1
  store i32 %x, ptr %base, align 1)");
    auto three = apply(backward);
    check(StringRef(three).contains("add i64 %head, 4") &&
              StringRef(three).contains("add i64 %head, 12") &&
              StringRef(three).count("sub i64") == 2,
          three);
    // The same two marked writes can still combine. An independently
    // unproved read, decision or alias prevents factoring the input offsets.
    auto separate = [&](std::string source, bool known = true) {
        auto result = apply(source, known);
        check(StringRef(result).contains("%tail = select") &&
                  !StringRef(result).contains("add i64 %head,") &&
                  !StringRef(result).contains("sub i64 %head,") &&
                  !StringRef(result).contains("br i1 %write"),
              result);
    };
    separate(offsets, false);
    separate(
        replace(descending, "%tail = select", "call void @alias(ptr %base)\n  %tail = select"));
    separate(replace(descending, "i64 16, i64 0", "i64 16, i64 1"));
    for (auto [from, to] : {
             std::pair{"i1 noundef %read", "i1 %read"},
             {"%tail = select i1 %read", "%tail = select i1 %guard"},
             {"i64 28, i64 12", "i64 12, i64 28"},
             {"i64 28, i64 12", "i64 28, i64 13"},
             {"ptr %base, i64 %tail", "ptr %other, i64 %tail"},
             {"%b = getelementptr i8", "%b = getelementptr i32"},
             {"%b = getelementptr i8", "%b = getelementptr inbounds i8"},
             {"%y = load i32, ptr %b, align 1", "%y = load i32, ptr %b, align 4"},
             {"%y = load i32", "%y = load volatile i32"},
             {"%y = load i32, ptr %b, align 1", "%y = load atomic i32, ptr %b monotonic, align 4"},
             {"%y = load", "%copy = ptrtoint ptr %b to i64\n  %y = load"},
             {"%tail = select", "call void @alias(ptr %base)\n  %tail = select"},
             {"%tail = select", "store i8 0, ptr %other\n  %tail = select"},
             {"%tail = select", "fence seq_cst\n  %tail = select"},
             {"%y = load", "%use = add i64 %tail, 1\n  %y = load"},
             {"%x = load", "%last = getelementptr i8, ptr %base, i64 %head\n  %x = load"},
             {"label %checked, label %failed", "label %one, label %two\n"
                                               "one: br label %checked\ntwo: br label %checked"},
         })
        separate(replace(offsets, from, to));
    // A sorted pair of sibling blocks still lacks dominance. Both reads
    // contribute to their respective stores through different PHI edges.
    auto siblings =
        replace(offsets, "entry:", "entry:\n  br i1 %guard, label %one, label %checked\none:");
    siblings = replace(siblings, "%x = load", "%rawX = load");
    siblings = replace(siblings, "%y = load", "%rawY = load");
    siblings = replace(siblings, "br i1 %guard, label %checked, label %failed", "br label %join");
    separate(replace(siblings, "br i1 %write", R"(br label %join
join:
  %x = phi i32 [ %rawX, %one ], [ 0, %checked ]
  %y = phi i32 [ 0, %one ], [ %rawY, %checked ]
  br i1 %write)"));
    separate(replace(offsets, "i64 28, i64 12", "i64 28, i64 12, !custom !0") + "!0 = !{}\n");
    separate(replace(offsets, "%tail = select",
                     "%tmp = alloca i8\n  call void @llvm.lifetime.end.p0(i64 1, ptr %tmp)\n  "
                     "%tail = select") +
             "declare void @llvm.lifetime.end.p0(i64, ptr)\n");
    auto crossed = replace(replace(offsets, "i32 %y, ptr %q", "i32 %x, ptr %q"), "i32 %y, ptr %r",
                           "i32 %x, ptr %r");
    separate(crossed);
    for (auto* value : {"undef", "poison"}) {
        auto input = replace(offsets, "select i1 %read", std::string("select i1 ") + value);
        separate(replace(input, "select i1 %read", std::string("select i1 ") + value));
    }
    auto checkSeparateStores = [&](const std::string& source) {
        auto result = apply(source);
        check(!StringRef(result).contains("add i64") && !StringRef(result).contains("sub i64") &&
                  StringRef(result).contains("select i1 %write"),
              result);
    };
    checkSeparateStores(replace(offsets, "e-p:64:64", "e-p:64:64:64:32"));
    checkSeparateStores(replace(offsets, "%q = getelementptr i8, ptr %base, i64 28",
                                "%q = getelementptr i8, ptr %base, i64 27"));
    // Opposite directions and a subtraction that would underflow one arm.
    auto opposite = replace(offsets, "ptr %base, i64 28", "ptr %base, i64 4");
    checkSeparateStores(opposite);
    checkSeparateStores(replace(opposite, "ptr %base, i64 12", "ptr %base, i64 -12"));
    // The same modular difference would cross the signed boundary.
    auto wrap = replace(offsets, "ptr %base, i64 28", "ptr %base, i64 -9223372036854775808");
    checkSeparateStores(replace(wrap, "ptr %base, i64 12", "ptr %base, i64 9223372036854775792"));
}

void projections(LLVMContext& context) {
    constexpr auto input = R"(
target datalayout = "e-p:64:64"
define i32 @read(i64 noundef %x, i64 noundef %y, i1 noundef %flip, i1 noundef %guard, ptr %p) {
entry:
  %bit = lshr i64 %x, 63
  %a = trunc nuw nsw i64 %bit to i8
  %pos = icmp sgt i64 %x, -1
  %b = zext i1 %pos to i8
  br i1 %guard, label %pick, label %join
pick:
  %value = select i1 %flip, i8 %b, i8 %a
  br label %join
join:
  %side = phi i8 [ %a, %entry ], [ %value, %pick ]
  %test = icmp eq i8 %side, 1
  br i1 %test, label %left, label %right
left:
  %lp = getelementptr i8, ptr %p, i64 4
  %l = load i32, ptr %lp, align 1
  ret i32 %l
right:
  %rp = getelementptr i8, ptr %p, i64 16
  %r = load i32, ptr %rp, align 1
  ret i32 %r
}
)";
    auto apply = [&](const std::string& source) {
        auto module = parse(context, source);
        auto result = expect(*module, true);
        check(StringRef(result).contains("select i1 %test, i64 4, i64 16"), result);
        expect(*module, false);
        return result;
    };
    auto folded = [&](const std::string& source, bool swapped = false) {
        auto result = apply(source);
        auto arms = swapped ? "select i1 %flip, i8 1, i8 0" : "select i1 %flip, i8 0, i8 1";
        check(StringRef(result).contains(arms) && StringRef(result).contains("xor i8 %b,") &&
                  !StringRef(result).contains("%value = select"),
              result);
    };
    folded(input);
    for (auto width : {"i16", "i32", "i64"}) {
        std::string source = input;
        if (StringRef(width) == "i64")
            source = replace(source, "%bit = lshr i64 %x, 63\n  %a = trunc nuw nsw i64 %bit to i8",
                             "%a = lshr i64 %x, 63");
        while (source.find("i8") < source.find("left:"))
            source = replace(source, "i8", width);
        auto result = apply(source);
        check(result.find("xor " + std::string(width) + " %b,") != std::string::npos, result);
    }
    folded(replace(input, "i8 %b, i8 %a", "i8 %a, i8 %b"), true);
    folded(replace(input, "sgt i64 %x, -1", "slt i64 -1, %x"));
    folded(replace(input, "sgt i64 %x, -1", "ult i64 %x, -9223372036854775808"));
    auto both = replace(input, "%a = trunc nuw nsw i64 %bit to i8",
                        "%other = icmp slt i64 %x, %y\n  %a = zext i1 %other to i8");
    folded(replace(both, "sgt i64 %x, -1", "sge i64 %x, %y"));
    folded(replace(both, "sgt i64 %x, -1", "sle i64 %y, %x"));
    expect(*parse(context, input), false, {}, false);

    auto separate = [&](const std::string& source) {
        auto result = apply(source);
        check(StringRef(result).contains("%value = select") &&
                  !StringRef(result).contains("xor i8"),
              result);
    };
    separate(both);
    separate(replace(input, "%pos = icmp sgt i64 %x, -1", "%pos = icmp slt i64 %x, 0"));
    separate(replace(input, "lshr i64 %x, 63", "lshr i64 %x, 63, !tag !0") + "!0 = !{}\n");
    separate(replace(input, "%x, 63", "%y, 63"));
    separate(replace(input, "%x, 63", "%x, 62"));
    separate(replace(input, "%x, -1", "%x, 0"));
    separate(replace(input, "i8 %b, i8 %a", "i8 %b, i8 %a, !extra !0") + "!0 = !{}\n");
    separate(replace(input, "br label %join", "%copy = or i8 %value, 4\n  br label %join"));
    separate(replace(input, "%test = icmp", "%copy = or i8 %side, 4\n  %test = icmp"));
    separate(replace(input, "br i1 %test", "%copy = or i1 %test, %guard\n  br i1 %test"));
    auto loop = replace(input, "[ %value, %pick ]",
                        "[ %value, %pick ], [ %b, %again ]\n"
                        "  br i1 %flip, label %again, label %done\n"
                        "again:\n  br label %join\ndone:");
    separate(loop);

    // The original branch's profile must not veto a verified marked access.
    // An upstream choice's own metadata stays attached to the original select.
    for (auto pair : {"i32 1000000, i32 1", "i32 1, i32 1000000"}) {
        auto weights = "!{!\"branch_weights\", " + std::string(pair) + "}\n";
        auto marked = replace(input, "label %right", "label %right, !prof !0") + "!0 = " + weights;
        folded(marked);
        auto result = apply(replace(marked, "i8 %b, i8 %a", "i8 %b, i8 %a, !prof !0"));
        check(StringRef(result).contains("%value = select i1 %flip, i8 %b, i8 %a, !prof !") &&
                  StringRef(result).contains(weights) && !StringRef(result).contains("xor i8"),
              result);
    }

    // An unsafe or unknown unselected value cannot be made unconditional.
    for (auto source :
         {replace(input, "%x, 63", "undef, 63"), replace(input, "%x, 63", "poison, 63"),
          replace(input, "i64 noundef %x", "i64 %x"), replace(input, "lshr i64", "lshr exact i64"),
          replace(input, "zext i1", "zext nneg i1"),
          replace(input, "%bit = lshr i64 %x", "%f = freeze i64 %x\n  %bit = lshr i64 %f")})
        expect(*parse(context, source), false);
}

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
    sharedOffsets(context);
    projections(context);
    bindings(context);
    decisions(context);
    joins(context);
    provenance(context);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
