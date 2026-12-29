#include "ebi/heap.hpp"

#include "ebi/interface.hpp"
#include "ebi/layout.hpp"
#include "ebi/slice_loans.hpp"
#include "ebi/updates.hpp"

#include <iomanip>
#include <sstream>

namespace ebi {
namespace {
// Stable type positions and declaring identities are part of the logical
// interface. Source locations and per-compilation resource/value IDs are not.
class Summary {
    const Program& program;
    std::ostringstream out;

    void payload(const std::string& key, const Ty& type) {
        if (heapTemplate(type)) {
            // An exported alias template carries a constraint only. Concrete
            // signatures and operation sites must still supply real layouts.
            out << "    cell " << std::quoted(key) << " parameter=" << std::quoted(show(type))
                << " abi=cells-v2\n";
            return;
        }
        auto [layout, identity, shape] =
            heapLayout(type, layoutAbi(program.wordBits, program.layoutAbiName), type->loc);
        out << "    cell " << std::quoted(key) << " identity=" << identity
            << " shape=" << std::quoted(shape) << " bytes=" << layout.size
            << " align=" << layout.alignment << " offsets=[";
        for (size_t i = 0; i < layout.offsets.size(); i++)
            out << (i ? "," : "") << layout.offsets[i].second;
        out << "] abi=cells-v2\n";
    }
    void typeAt(const std::string& key, const Ty& type) {
        if (!type)
            return;
        if (heapCell(type)) {
            payload(key, type->args[0]);
            return;
        }
        for (size_t i = 0; i < type->args.size(); ++i) {
            auto& child = type->args[i];
            if (child)
                typeAt(key + "." + std::to_string(i + 1), child);
        }
    }
    void signature(const std::string& key, const Signature& sig) {
        for (size_t i = 0; i < sig.inputs.size(); ++i)
            typeAt(key + " input " + std::to_string(i + 1), sig.inputs[i]);
        typeAt(key + " result", sig.output);
    }
    void function(const std::string& key, const Function& f) {
        if (!f.sig || !f.contract)
            return;
        signature(key, *f.sig);
        for (size_t i = 0; i < f.cellConstraints.size(); ++i)
            payload(key + " constraint " + std::to_string(i + 1), f.cellConstraints[i]);
        if ((f.checkedExport || (f.instanceOf && f.instanceOf->checkedExport)) &&
            !program.packages->legacyBufferInputs.contains(f.module))
            for (size_t i = 0; i < f.sig->inputs.size(); ++i)
                if (containsByteBuffer(f.sig->inputs[i]))
                    out << "    buffer-input-v1 " << std::quoted(key) << " argument=" << i + 1
                        << '\n';
        unsigned operation{}, raw{}, call{}, reference{};
        walk(f.clauses, [&](const Node& e) {
            if (e->op == Op::Call && !e->erased && !e->target && e->module == "ebi_mem" &&
                e->text == "alloc_uninit")
                out << "    initialization-v1 " << std::quoted(key) << " operation=" << ++raw
                    << " region=" << (e->args.size() == 1 ? "heap" : "arena") << '\n';
            // Both direct calls and callback references can select a generic
            // body with local cells absent from the signature.
            if ((e->op == Op::Call || e->op == Op::Ref) && !e->erased && e->target &&
                e->target->instanceOf && !e->target->instanceOf->cellConstraints.empty()) {
                const auto& source = *e->target->instanceOf;
                auto position = e->op == Op::Call ? " call " + std::to_string(++call)
                                                  : " reference " + std::to_string(++reference);
                auto site = key + position + " " + source.name();
                for (size_t i = 0; i < source.cellConstraints.size(); ++i)
                    payload(
                        site + " constraint " + std::to_string(i + 1),
                        substitute(source.cellConstraints[i], e->target->specialization.arguments));
            }
            if (e->op != Op::Call || e->module != "ebi_heap" || e->target || e->erased)
                return;
            auto t = heapPayload(e->type, e->args.front()->type, e->text == "alloc");
            if (!t)
                fail(e->loc, "E_INTERFACE: missing cell payload for " + key);
            payload(key + " operation " + std::to_string(++operation) + " " + e->text, t);
        });
        if (!f.contract->update)
            return;
        const auto& relation = *f.contract->update;
        out << "    update " << std::quoted(key) << " input=" << relation.input + 1
            << " result=root source=" << sourceName(relation.result)
            << " old=" << std::quoted(std::string(trafficName(relation.oldPayload)))
            << " unknown-calls=" << relation.unknownCalls
            << " writes-on-return=" << relation.writesOnReturn;
        if (auto& write = relation.checkedWrite) {
            if (write->record())
                out << " record=" << write->identity << " widths=" << std::quoted(write->widths)
                    << " value-from=" << write->data + 1;
            else if (relation.cell)
                out << " cell-bits=" << write->bits(0) << " value-from=" << write->data + 1;
            else if (write->offsetInput)
                out << " write-offset-from=" << *write->offsetInput + 1
                    << " bytes-from=" << write->data + 1;
            else
                out << " write-offset=" << write->offset << " bytes-from=" << write->data + 1;
        }
        for (auto name : {"in_place", "no_copy"})
            if (f.requirements.contains(name))
                out << " requires=" << name;
        out << '\n';
        for (auto& step : relation.steps)
            out << "      " << std::quoted(step.operation) << " object=" << sourceName(step.source)
                << " snapshot=" << step.mayCopyOld << " allocation=" << step.mayAllocate << '\n';
    }

public:
    explicit Summary(const Program& p) : program(p) {}
    std::string describe(const Module& m) {
        for (auto& [key, alias] : m.aliases)
            if (alias.exported && !alias.inductive)
                typeAt("type " + label(key), program.packages->publicTypes.at({m.name, key}));
        for (auto& [key, cb] : m.callbacks)
            signature("callback " + label(key), cb);
        std::map<std::pair<std::string, std::string>, const Function*> requested;
        for (auto& [key, f] : m.functions) {
            if (!f.instanceOf)
                function(f.name(), f);
            else if (!f.specialization.requests.empty())
                requested.emplace(std::pair{f.instanceOf->name(), f.instanceKey}, &f);
        }
        for (auto& [key, f] : requested)
            function(key.first + " instance=" + key.second, *f);
        auto text = out.str();
        return text.empty() ? text : "  heap-updates-v1\n" + text;
    }
};
} // namespace

std::string heapInterface(const Program& program, const Module& module) {
    return Summary(program).describe(module);
}
} // namespace ebi
